/**
 * @file button_handler.cpp
 * @brief GPIO buton ISR + debounce + kısa/uzun basma algılaması.
 *
 * Akış (yeni — hızlı tıklamaları kaçırmayan):
 *   1. Negedge ISR → press_start_us = now, is_pressed = true (ANINDA)
 *   2. Posedge ISR → duration = now - press_start_us
 *      - duration < MIN_PRESS_US (15ms) → gürültü sayılır, iptal
 *      - duration ≥ LONG_PRESS_US (500ms) → uzun basma
 *      - aksi halde → kısa basma
 *   3. Basma/bırakma sonrası COOLDOWN_US (50ms) boyunca tüm kenarlar yok sayılır
 *      (release kontakt bounce'ını reddeder).
 *
 * Eski tasarım 50ms'den kısa tıklamaları kaçırıyordu: negedge-sonrası
 * 50ms debounce biterken kullanıcı bıraktıysa is_pressed hiç set edilmiyordu.
 */

#include <nvs.h>
#include "button_handler.h"
#include "os_config.h"
#include "event_bus.h"
#include "../services/power_service.h"

#include <driver/gpio.h>
#include <esp_timer.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_system.h>

static const char* TAG = "BtnHandler";

/* 2026-05-12: USB-CDC capacitive coupling 15ms'lik LOW pulse'lar üretebiliyor
 * → eski MIN_PRESS_US=15ms eşiği aşılıyor → sahte button event → ekran kendi
 * kendine açılıyor. Eşik 150ms'e yükseltildi: insan parmağı min 100-200ms tutar,
 * USB noise nadiren bu kadar uzun sürer. Glitch recheck 30µs → 300µs (USB noise
 * frequency'sini de yakalar). */
#define MIN_PRESS_US     150000   // 150ms — USB-CDC noise'u filtrele
#define COOLDOWN_US       50000   // 50ms — event sonrası bounce'a karşı sessiz süre
#define LONG_PRESS_US    500000   // 500ms uzun basma eşiği
#define GLITCH_RECHECK_US   300   // 300µs — kenar sonrası pin recheck (USB CDC noise için artırıldı)

// ─── Buton State ─────────────────────────────────────────────────────────────

typedef struct {
    gpio_num_t       pin;
    event_type_t     event_type;
    int64_t          press_start_us;   // negedge'de set edilir
    int64_t          last_event_us;    // son publish anı (cooldown için)
    bool             is_pressed;
    volatile uint32_t glitch_count;    // [wake-trace] ISR-içi recheck'te yutulan kenar sayısı
    esp_timer_handle_t zorla_tmr;      // 2026-12-08: 6 sn basılı → yeniden başlat
} btn_state_t;

/* 2026-12-08 kullanıcı: "6 saniye butona basarsam cihaz ekran bozuk olsa dahi kapanıp açılabilsin". Basış kesmeden
 * 6 sn'lik tek atımlık zamanlayıcı kurar (arayüz / LVGL donsa da esp_timer görevi çalışır), bırakış durdurur.
 * Üst tuş GPIO0 açılış (strap) pini: basılıyken yeniden başlarsa saat indirme kipinde açılır, kullanıcı ölü sanır.
 * O yüzden üst tuşta yeniden başlatma tuş bırakılınca yapılır; alt tuşta hemen. */
#define ZORLA_YENIDEN_US 6000000

static btn_state_t s_btn_top    = { .pin = (gpio_num_t)PIN_BTN_TOP,    .event_type = EVENT_BTN_TOP,    .press_start_us = 0, .last_event_us = 0, .is_pressed = false, .glitch_count = 0, .zorla_tmr = NULL };
static btn_state_t s_btn_bottom = { .pin = (gpio_num_t)PIN_BTN_BOTTOM, .event_type = EVENT_BTN_BOTTOM, .press_start_us = 0, .last_event_us = 0, .is_pressed = false, .glitch_count = 0, .zorla_tmr = NULL };

/* 2026-12-09: karta özel ters tuş (NVS "btn"/"ters": bit0 üst, bit1 alt). Bazı kartlarda alt tuş ters bağlı:
 * bırakılınca 0, basılınca 1 (BSS138 evirici). Basılı seviye 1 sayılır; iç çekme yukarı kalır. */
static volatile uint8_t s_ters = 0;
static volatile int64_t s_son_alt_us = 0;   /* GPIO'dan gelen son alt tuş olayı (PMIC kısa basışıyla çift tetiklemeyi önler) */
int64_t button_handler_last_bottom_us(void) { return s_son_alt_us; }
static inline int IRAM_ATTR basili_seviye(gpio_num_t pin) { return (s_ters & (pin == (gpio_num_t)PIN_BTN_TOP ? 1 : 2)) ? 1 : 0; }
bool button_handler_is_held(int pin) { return gpio_get_level((gpio_num_t)pin) == basili_seviye((gpio_num_t)pin); }

static void zorla_yeniden_cb(void* arg)
{
    btn_state_t* btn = (btn_state_t*)arg;
    if (gpio_get_level(btn->pin) != basili_seviye(btn->pin)) return;   /* bırakılmış (kenar kaçtıysa) */
    ESP_LOGW(TAG, "GPIO%d 6 sn basili: yeniden baslatiliyor", (int)btn->pin);
    if (btn->pin == (gpio_num_t)PIN_BTN_TOP) {               /* strap pini: bırakılmasını bekle (en çok 60 sn) */
        for (int i = 0; i < 3000 && gpio_get_level(btn->pin) == basili_seviye(btn->pin); i++) vTaskDelay(pdMS_TO_TICKS(20));
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    esp_restart();
}

// ─── GPIO ISR ────────────────────────────────────────────────────────────────

volatile uint32_t g_isr_btn = 0;   /* 2026-12-05 kara kutu: kesme sayacı */
/* 2026-12-09: karta özel tuş devre dışı (NVS "btn"/"kapali": bit0 üst, bit1 alt). Arızalı (sürekli basılı okunan) tuş
 * olay üretmez ve 6 sn yeniden başlatmayı tetiklemez. Komut: tus kapat <maske>. */
static volatile uint8_t s_kapali = 0;
static void IRAM_ATTR btn_isr(void* arg)
{
    g_isr_btn++;
    btn_state_t* btn = (btn_state_t*)arg;
    if (s_kapali & (btn->pin == (gpio_num_t)PIN_BTN_TOP ? 1 : 2)) return;
    int64_t now = esp_timer_get_time();

    // Event sonrası cooldown: release kontakt bounce'ını reddet
    if (now - btn->last_event_us < COOLDOWN_US) {
        return;
    }

    int level = gpio_get_level(btn->pin);

    // ── Donanım glitch reject ─────────────────────────────────────────────────
    // GPIO 0 (PIN_BTN_TOP) ESP32-S3 boot strap pini ve PCB'de USB-OTG
    // hatlarına yakın. USB-CDC monitor trafiği sırasında hızlı sinyallerden
    // kapasitif kuplaj alabiliyor → sahte negedge/posedge ISR'ları → ekran
    // kendi kendine uyanıyor. Çare: kenar görüldükten 30 µs sonra pini yeniden
    // oku; hâlâ aynı seviyede değilse glitch say ve event yayma. Gerçek bir
    // mekanik basışta level milisaniye'lerce stable kalır → recheck triviyal
    // şekilde geçer; kullanıcı hissetmez.
    esp_rom_delay_us(GLITCH_RECHECK_US);
    int level_after = gpio_get_level(btn->pin);
    if (level_after != level) {
        // Geçici darbe — yok say. Diagnostik için sayacı artır
        // (atomik: tek yazıcı ISR, tek okuyucu task = drain_glitch_counts).
        btn->glitch_count++;
        return;
    }

    if (level == basili_seviye(btn->pin)) {
        // Negedge: basma başladı (zaten basılıysa bounce, yok say)
        if (!btn->is_pressed) {
            btn->is_pressed     = true;
            btn->press_start_us = now;
            if (btn->zorla_tmr) { esp_timer_stop(btn->zorla_tmr); esp_timer_start_once(btn->zorla_tmr, ZORLA_YENIDEN_US); }
        }
    } else {
        // Posedge: bırakma
        if (btn->zorla_tmr) esp_timer_stop(btn->zorla_tmr);
        if (!btn->is_pressed) return;

        int64_t duration = now - btn->press_start_us;

        if (duration < MIN_PRESS_US) {
            // Çok kısa → bounce / gürültü; press'i iptal et, event yayma
            btn->is_pressed = false;
            return;
        }

        btn->is_pressed    = false;
        btn->last_event_us = now;

        uint32_t press_type = (duration >= LONG_PRESS_US) ? 1 : 0;  // 0=kısa, 1=uzun

        // ISR context'ten event yayımla
        if (btn == &s_btn_bottom) s_son_alt_us = now;
        event_bus_publish_from_isr(btn->event_type, press_type);

        // Ekranı uyandır (ISR'dan güvenli: sadece semaphore/queue işlemi)
        // power_service_user_activity() doğrudan çağrılamaz (FreeRTOS API içeriyor)
        // Bu event power_service tarafından dinlenecek ve activity tetiklenecek.
    }
}

// ─── button_handler_init ─────────────────────────────────────────────────────

static esp_err_t init_button(btn_state_t* btn)
{
    // GPIO yapılandır
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << btn->pin),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_ANYEDGE,   // hem basma hem bırakma
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));

    if (!btn->zorla_tmr) {
        const esp_timer_create_args_t a = { .callback = zorla_yeniden_cb, .arg = btn, .dispatch_method = ESP_TIMER_TASK,
                                            .name = "btn_zorla", .skip_unhandled_events = true };
        (void)esp_timer_create(&a, &btn->zorla_tmr);
    }
    // ISR handler ekle (gpio_install_isr_service daha önce çağrılmış olmalı)
    ESP_ERROR_CHECK(gpio_isr_handler_add(btn->pin, btn_isr, btn));

    ESP_LOGD(TAG, "Button GPIO%d initialized", btn->pin);
    return ESP_OK;
}

uint8_t button_handler_get_disabled(void) { return s_kapali; }
/* Devre dışı tuşun iç çekme direnci kapatılır: arızalı (toprağa kısa) pinde ~45 kΩ üzerinden sürekli ~70 µA akıyordu.
 * Pin kayan kalır; kesmesi ISR'de zaten yok sayılıyor. */
static void cekme_uygula(void)
{
    /* Ters tuşta da çekme YUKARI: devrede BSS138 tuş bırakılıyken iletimde, hattı GND'ye çeker; basınca kapanır ve hattı
     * yalnız bu çekme yukarı kaldırır (aşağı çekmeyle basış hiç okunmuyordu). Bedeli: beklemede ~70 µA (3,3 V / ~45 kΩ). */
    gpio_set_pull_mode((gpio_num_t)PIN_BTN_TOP,    (s_kapali & 1) ? GPIO_FLOATING : GPIO_PULLUP_ONLY);
    gpio_set_pull_mode((gpio_num_t)PIN_BTN_BOTTOM, (s_kapali & 2) ? GPIO_FLOATING : GPIO_PULLUP_ONLY);
}
void button_handler_set_disabled(uint8_t mask)
{
    s_kapali = (mask & 3) | 2;   /* alt tuş GPIO'su hep kapalı (yalnız PMIC) */
    cekme_uygula();
    if (s_kapali & 1) { if (s_btn_top.zorla_tmr) esp_timer_stop(s_btn_top.zorla_tmr); s_btn_top.is_pressed = false; }
    if (s_kapali & 2) { if (s_btn_bottom.zorla_tmr) esp_timer_stop(s_btn_bottom.zorla_tmr); s_btn_bottom.is_pressed = false; }
    nvs_handle_t h;
    if (nvs_open("btn", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "kapali", s_kapali); nvs_commit(h); nvs_close(h); }
}
uint8_t button_handler_get_inverted(void) { return s_ters; }
void button_handler_set_inverted(uint8_t mask)
{
    s_ters = mask & 1;   /* alt tuş GPIO'su kullanılmıyor */
    s_btn_top.is_pressed = s_btn_bottom.is_pressed = false;
    if (s_btn_top.zorla_tmr) esp_timer_stop(s_btn_top.zorla_tmr);
    if (s_btn_bottom.zorla_tmr) esp_timer_stop(s_btn_bottom.zorla_tmr);
    cekme_uygula();
    nvs_handle_t h;
    if (nvs_open("btn", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "ters", s_ters); nvs_commit(h); nvs_close(h); }
}
void button_handler_levels(int* top, int* bottom) { *top = gpio_get_level((gpio_num_t)PIN_BTN_TOP); *bottom = gpio_get_level((gpio_num_t)PIN_BTN_BOTTOM); }

esp_err_t button_handler_init(void)
{
    {
        nvs_handle_t h; uint8_t v = 0;
        uint8_t tv = 0;
        if (nvs_open("btn", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "kapali", &v); nvs_get_u8(h, "ters", &tv); nvs_close(h); }
        s_kapali = v & 3; s_ters = tv & 3;
        /* 2026-12-09 kullanıcı: "artık hiç BSS olmayacak, tüm kartlardan kaldıracağım" — alt tuş (PWRON) yalnız PMIC
         * kısa/uzun basış kesmesinden okunur (main.cpp yoklama, pwrkey_service). GPIO10 hiçbir kartta tuşa bağlı
         * değil: kesmesi yok sayılır, iç çekmesi kapalı (eski karttaki ters/kapalı NVS ayarları etkisiz). */
        s_kapali |= 2; s_ters &= (uint8_t)~2;
        if (s_ters) ESP_LOGW(TAG, "ters tus maskesi %u (NVS btn/ters)", (unsigned)s_ters);
        if (s_kapali) ESP_LOGW(TAG, "devre disi tus maskesi %u (NVS btn/kapali)", (unsigned)s_kapali);
    }
    ESP_LOGI(TAG, "Initializing buttons (GPIO%d, GPIO%d)", PIN_BTN_TOP, PIN_BTN_BOTTOM);

    // gpio_install_isr_service icm42670_init'te çağrılmıştı;
    // çift çağrıya karşı hata görmezden gelinir.
    gpio_install_isr_service(0);

    ESP_ERROR_CHECK(init_button(&s_btn_top));
    ESP_ERROR_CHECK(init_button(&s_btn_bottom));
    cekme_uygula();

    ESP_LOGI(TAG, "Buttons initialized");
    return ESP_OK;
}

void button_handler_drain_glitch_counts(uint32_t* out_top, uint32_t* out_bottom)
{
    // ISR sayacı 32-bit volatile; oku-sıfırla kombosu non-atomik (oku, sonra
    // yazana kadar yeni ISR fire ederse 1 sayı kaybedilir). Diagnostik amaç
    // için kabul edilebilir hata payı — ana fikir: glitch'lerin var olduğunu
    // göstermek, mutlak sayım vermek değil.
    if (out_top)    { *out_top    = s_btn_top.glitch_count;    s_btn_top.glitch_count    = 0; }
    if (out_bottom) { *out_bottom = s_btn_bottom.glitch_count; s_btn_bottom.glitch_count = 0; }
}

