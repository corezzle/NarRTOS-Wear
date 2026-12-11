/**
 * @file power_service.cpp
 * @brief Batarya izleme ve uyku durum makinesi.
 *
 * State machine (test modu zamanlamaları):
 *   ACTIVE ──(8 sn)──► DIM ──(7 sn)──► DISPLAY_OFF ──(15 sn)──► DEEP_SLEEP
 *      ▲                  │                  │
 *      └─(buton/touch)────┘◄─────────────────┘ (sadece buton — ESP RTC'den uyanır)
 *
 * ACTIVE:      Ekran tam parlaklık.
 * DIM:         Ekran %15 parlaklığa düşer (co5300_set_brightness).
 * DISPLAY_OFF: Display SLPIN + parlaklık 0; FreeRTOS hâlâ koşar; touch ile
 *              uyandırılabilir (FT3168 INT GPIO 38 → MCU IRQ).
 * DEEP_SLEEP:  axp2101_prepare_deep_sleep() (display rayları OFF) →
 *              esp_deep_sleep_start(). Sadece BTN_TOP/BTN_BOTTOM (RTC IO)
 *              ile uyanılabilir; touch GPIO 38 RTC-capable değil.
 *
 * ─── Audit #5 (v1.2.2 review, 2026-05-19) — CLOSED-BY-DESIGN ──────────────────
 *
 * Bu dosyada 4 yerde (ACTIVE→DIM, DIM→OFF, wake from OFF/DIM, deep sleep entry)
 * şu pattern var:
 *
 *   ui_service_lock();          // LVGL durur, flush_cb yeni DMA QUEUE'LAYAMAZ
 *   vTaskDelay(pdMS_TO_TICKS(15));  // ~15 ms: kuyrukta bekleyen DMA drain olur
 *   co5300_set_brightness(...);     // SPI tx_param güvenle gönderilir
 *   ui_service_unlock();
 *
 * Audit raporunda "vTaskDelay LVGL kilidi tutarken — touch debounce window'unu
 * aşıyor, fix: vTaskDelay'ı lock öncesi yap" şeklinde flag edildi. Ama:
 *
 *   1. Önerilen düzeltme (lock öncesi delay) YANLIŞ: delay sırasında flush_cb
 *      aktif olduğu için yeni DMA push edilebilir → 15 ms sonra lock alınınca
 *      kuyrukta hâlâ pending transaction var → SPI cmd/data race.
 *
 *   2. Pratik etki ölçülmüş ihmal edilebilir:
 *      - DIM/OFF geçişleri: kullanıcı idle (saate bakmıyor) → 15 ms freeze
 *        görünmez. Touch IRQ donanım seviyesinde tetiklenir, LVGL queue'da
 *        beklenen 30 ms read period içinde işlenir → event kaybolmaz.
 *      - Wake (L.271): wake zaten 120 ms CO5300 SLPOUT datasheet delay'i
 *        alıyor → 15 ms o blokun yanında toz.
 *      - Deep sleep entry (L.441): 20 ms sonra esp_deep_sleep_start() →
 *        CPU dönmez, "geç freeze" diye bir şey yok.
 *
 *   3. 15 ms keyfi değil ölçülmüş: trans_queue_depth=10 + full-frame flush
 *      ~8 ms → 15 ms tek transaction drain için güvenli margin (8 ms + 7 ms).
 *      Aşağı çekmek (örn 8 ms) SPI race riski yaratır; tasarruf ~7 ms ×
 *      4 yer = görünmez kazanç, risk yüksek.
 *
 *   4. "Doğru" fix DMA-completion semaphore'u olur (on_color_trans_done
 *      ISR'da `xSemaphoreGiveFromISR` + power_service `xSemaphoreTake`).
 *      Ama: ISR-mutex etkileşim riski + reset race + 5-8 ms görünmez kazanç.
 *      Maliyet > fayda.
 *
 * Karar: pattern bilinçli tasarım. Dokunma. v1.2.2 paketinde audit #5 bulgusu
 * **closed-by-design** olarak kapatıldı. Gelecekte SPI driver'ın native
 * `spi_device_acquire_bus` ile drain primitif'i kullanılabilir hâle gelirse
 * tekrar değerlendirilir.
 */

#include "../apps/watchface/watchface_app.h"
#include "notification_banner.h"
#include "power_service.h"
#include "mqtt_service.h"
#include <time.h>
#include "evlog.h"
#include <esp_pm.h>
#include <stdio.h>
#include "pwrkey_service.h"
#include <string.h>
#include "../drivers/power/axp2101_driver.h"
#include "../drivers/display/co5300_driver.h"
#include "../drivers/imu/icm42670_driver.h"
#include "../drivers/touch/ft3168_driver.h"
#include "../core/event_bus.h"
#include "../core/button_handler.h"
#include "ui_service.h"
#include "time_service.h"
#include "alarm_service.h"     // v1.0.1 fix (Bug #4): alarm-aware deep sleep
#include "ble_service.h"
#include "fall_service.h"
#include "battery_profile.h"
#include "workout_service.h"
#include "location_service.h"
#include <driver/usb_serial_jtag.h>

#include <esp_attr.h>          // RTC_DATA_ATTR (v1.0.1 fix)
#include <esp_sleep.h>
#include <esp_log.h>
#include <math.h>
#include <esp_timer.h>
#include <stdio.h>
#ifndef BATT_LOG_CAPACITY_MAH
#define BATT_LOG_CAPACITY_MAH 300
#endif
#include <esp_wifi.h>          // Adım 3 (B): esp_wifi_stop before deep sleep
#include <nvs.h>               // Session 34: kullanıcı parlaklık seviyesi
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

/* Adım 5 (2026-05-14): USB disconnect during deep sleep.
 * USB peripheral'ı tamamen disable etmek + D+/D- pinlerini high-Z'ye almak
 * için kullanılan IDF API'leri. */
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_private/periph_ctrl.h>
#include <soc/periph_defs.h>

/* Adım 10 (2026-05-14): USB-Serial-JTAG PHY pad disable.
 * ESP32-S3'ün ESP-IDF console monitor'ü için kullandığı USB-Serial-JTAG
 * peripheral'ı, Adım 5'teki PERIPH_USB_MODULE'den FARKLI. Onu doğrudan
 * PHY seviyesinde kapatıyoruz. */
#include <hal/usb_serial_jtag_ll.h>

/* Adım 11 (2026-05-14): VCC3V3-direct chip kontrol pin'lerini disable state'e zorla.
 * Audio PA (GPIO 46), Motor (GPIO 18), SD CS (GPIO 17) — bunlar VCC3V3'ten
 * beslenen chip'leri kontrol eden ESP32 GPIO pin'leri. Default state float,
 * chip'in internal pull-up'ı pin'i çekebilir → chip yanlışlıkla enabled. */

/* 2026-12-09: ekran kapalıyken ölçülen hafif uyku oranı (EMA, 5 dk pencereler; < 0 = henüz yok) */
static float s_kapali_uyku = -1.0f;
static bool  s_kapali_uyku_mqtt = false;
float power_service_kapali_uyku(bool* mqtt_acikken) { if (mqtt_acikken) *mqtt_acikken = s_kapali_uyku_mqtt; return s_kapali_uyku; }

static const char* TAG = "PowerSvc";

// ─── Zaman Eşikleri ───────────────────────────────────────────────────────────
// TEST MODU — kısa süreler. Üretimde 30s / 5s / 10dk gibi değerler önerilir.
#ifndef TIMEOUT_DIM_MS
#define TIMEOUT_DIM_MS          (8  * 1000)        //  8 sn → DIM
#endif
#ifndef TIMEOUT_DISPLAY_OFF_MS
#define TIMEOUT_DISPLAY_OFF_MS  (15 * 1000)        // 15 sn → DISPLAY_OFF (wake glow burada test edilir)
#endif
#ifndef TIMEOUT_DEEP_SLEEP_MS
#define TIMEOUT_DEEP_SLEEP_MS   (30 * 1000)        // 30 sn → DEEP_SLEEP (DISPLAY_OFF'tan ~15 sn sonra ESP uyur)
#endif

// Deep sleep'ten RTC timer'la yeniden uyanma aralığı (saniye). Test için
// 60 sn — saat uyuyor → 60 sn'de uyanır → OTA check + (varsa) install +
// (yoksa) tekrar uyu. Üretimde ~3600 (saatte bir) makul.
#ifndef POWER_DEEP_SLEEP_SYNC_INTERVAL_S
#define POWER_DEEP_SLEEP_SYNC_INTERVAL_S  60
#endif

// ─── State ────────────────────────────────────────────────────────────────────
static power_state_t  s_state             = POWER_STATE_ACTIVE;
/* 2026-12-05: pil profili (Ayarlar → Battery) bu değerleri çalışma anında değiştirir; varsayılanlar derlemeden. */
static uint32_t       s_dim_ms            = TIMEOUT_DIM_MS;
static uint32_t       s_off_ms            = TIMEOUT_DISPLAY_OFF_MS;
/* 2026-12-07 (kullanıcı): "Tap to Wake" profilden bağımsız; açıkken ekran kapalıyken dokunmatik uyutulmaz
 * (dokununca uyanır, ~0,5 mA model). Varsayılan açık. NVS pwr/tapwake. */
static bool           s_tap_wake          = true;
#if defined(NAR_TOUCH_SLEEP)
static bool           s_touch_sleep       = true;
#else
static bool           s_touch_sleep       = false;
#endif
static bool           s_touch_suspended   = false;
#if defined(NAR_WRIST_RAISE) && NAR_WRIST_RAISE
static bool           s_wrist_raise       = true;
#else
static bool           s_wrist_raise       = false;
#endif
static uint16_t       s_off_poll_ms       = 250;
static uint32_t       s_last_activity_ms  = 0;

// Sync wake flag — main.cpp boot path'i (handle_wakeup_reason) TIMER cause
// tespit ettiğinde true'ya çevirir. sync_wake_task bunu okur, OTA check
// + tekrar sleep akışını çalıştırır.
static bool           s_sync_wake_active  = false;

/* v1.0.1 fix (Bug #4): Alarm wake flag — RTC slow memory'de yaşar
 * (RTC_DATA_ATTR) → deep sleep boyunca korunur. Deep sleep'e girerken bir
 * sonraki alarm sync interval'dan erken ise true'ya set edilir.
 * handle_wakeup_reason bunu görüp UI'yi normal spawn eder; alarm_service_init
 * consume eder. Normal .bss static'lerinin aksine bu, chip reset'inde
 * silinmez. */
RTC_DATA_ATTR static bool s_wake_for_alarm = false;

static QueueHandle_t  s_low_bat_queue     = NULL;
static QueueHandle_t  s_btn_top_queue     = NULL;
static QueueHandle_t  s_btn_bot_queue     = NULL;
static QueueHandle_t  s_wom_queue         = NULL;
static QueueHandle_t  s_tilt_queue        = NULL;

static uint8_t        s_last_bat_pct      = 100;

/* Pil tüketim kaydı: son kesintisiz pil dilimi (USB/şarj yokken) */
/* 2026-12-05: pil dilimi RTC belleğinde (yeniden başlatmada kalır; güç kesilince sıfırlanır). Süre gerçek saatten. */
typedef struct { bool valid; uint32_t seg_s; uint8_t seg_pct0, seg_pct1; uint16_t seg_mv0, seg_mv1;
                 uint32_t on_ms;                               /* pilde ekran açık (ACTIVE+DIM) süresi */
                 uint16_t wakes[POWER_WAKE_SRC_COUNT];         /* pilde ekran kapalıdan uyanma sayısı */
                 uint32_t t0;                                  /* dilim başlangıcı (time_t), 0 = dilim yok */
                 uint32_t magic; } bat_slice_t;
RTC_NOINIT_ATTR static bat_slice_t s_bl;
static bool s_on_bat = false;
/* 2026-12-07 DADA: USB (veri) bağlı ya da PMIC şarj ediyor / dolu → harici besleme. Güç turunda güncellenir (I²C yok). */
static volatile bool s_ext_pwr = false;
bool power_service_ext_power(void) { return s_ext_pwr || usb_serial_jtag_is_connected(); }

static TaskHandle_t s_power_task = NULL;
void power_service_set_task(TaskHandle_t t) { s_power_task = t; }

void power_service_set_profile(uint32_t dim_ms, uint32_t off_ms, bool touch_sleep, bool wrist_raise,
                               uint16_t off_poll_ms)
{
    if (dim_ms < 2000) dim_ms = 2000;
    if (off_ms <= dim_ms) off_ms = dim_ms + 1000;
    s_dim_ms = dim_ms; s_off_ms = off_ms;
    s_touch_sleep = touch_sleep;          /* ekran kapalıyken geçerli olur (bir sonraki kapanışta) */
    s_wrist_raise = wrist_raise;
    s_off_poll_ms = off_poll_ms < 100 ? 100 : off_poll_ms;
}
bool     power_service_touch_sleep(void)   { return s_touch_sleep && !s_tap_wake; }
uint16_t power_service_off_poll_ms(void)   { return s_off_poll_ms; }
void power_service_kick(void) { if (s_power_task) xTaskNotifyGive(s_power_task); }

void power_service_battery_log(char* out, size_t n)
{
    axp2101_bat_status_t b = {};
    int w = 0;
    if (axp2101_get_bat_status(&b) == ESP_OK)
        w = snprintf(out, n, "simdi %%%u %u mV %s | ", b.percent, b.voltage_mv,
                     b.charge_state == AXP_CHARGE_CHARGING ? "sarj oluyor" : "sarj yok");
    if (w < 0 || (size_t)w >= n) w = 0;
    out += w; n -= (size_t)w;
    if (!s_bl.valid || s_bl.seg_s < 60) { snprintf(out, n, "pil dilimi yok (USB'siz en az 1 dk gerekli)"); return; }
    const int dp = (int)s_bl.seg_pct0 - (int)s_bl.seg_pct1;
    const float h = s_bl.seg_s / 3600.0f;
    const float cap = (float)BATT_LOG_CAPACITY_MAH;
    const float ma = (dp > 0) ? (dp / 100.0f * cap / h) : 0.0f;
    snprintf(out, n, "pilde %.2f saat: %%%u -> %%%u (%d puan), %u -> %u mV | ort ~%.1f mA (%u mAh) -> ~%.1f gun%s",
             h, s_bl.seg_pct0, s_bl.seg_pct1, dp, s_bl.seg_mv0, s_bl.seg_mv1, ma, (unsigned)BATT_LOG_CAPACITY_MAH,
             ma > 0 ? cap * 0.9f / ma / 24.0f : 0.0f, (dp < 3) ? " [yetersiz: en az 3 puan dusus gerekli]" : "");
    /* 2026-12-05: tüketimi açıklayan kullanım: ekran açık oranı ve ekran kapalıdan uyanma kaynakları */
    size_t l = strlen(out); out += l; n -= l;
    const uint16_t* wk = s_bl.wakes;
    snprintf(out, n, " | ekran acik %u sn (%%%u) | uyanma: dokunma %u, tus %u, bilek %u, bildirim %u, diger %u",
             (unsigned)(s_bl.on_ms / 1000), s_bl.seg_s ? (unsigned)(s_bl.on_ms / 10 / s_bl.seg_s) : 0,
             (unsigned)(wk[POWER_WAKE_SRC_TOUCH_OFF] + wk[POWER_WAKE_SRC_TOUCH] + wk[POWER_WAKE_SRC_TOUCH_DIM]),
             (unsigned)(wk[POWER_WAKE_SRC_BTN_TOP] + wk[POWER_WAKE_SRC_BTN_BOTTOM]), (unsigned)wk[POWER_WAKE_SRC_WOM],
             (unsigned)wk[POWER_WAKE_SRC_NOTIF], (unsigned)wk[POWER_WAKE_SRC_UNKNOWN]);
}

// ─── Yardımcılar ─────────────────────────────────────────────────────────────

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static uint32_t elapsed_ms(void)
{
    return now_ms() - s_last_activity_ms;
}

// ─── power_service_init ──────────────────────────────────────────────────────

/* ─── Session 34: kullanıcı parlaklık seviyesi — TEK KAYNAK ───────────────────
 *
 * Daha önce seviye settings_app içinde static duruyordu ve power_service her
 * uyanışta co5300_set_brightness(255) yazdığı için kullanıcının seçimi ilk
 * ekran kapanışında kayboluyordu. Artık burada tutulur, NVS'e yazılır ve
 * uyanış/DIM yolları bu değeri temel alır → Control Center ile Ayarlar aynı
 * değeri paylaşır.
 * Alt sınır 10: 0 ekranı tamamen karartır, kullanıcı cihazı "bozuldu" sanar. */
#define BRIGHT_MIN   10
#define BRIGHT_DIM   40     /* ~%15 — DIM durumunda uygulanan tavan */

#ifndef DEFAULT_BRIGHTNESS
#define DEFAULT_BRIGHTNESS 255
#endif
static uint8_t s_user_brightness = DEFAULT_BRIGHTNESS;

uint8_t power_service_get_brightness(void) { return s_user_brightness; }

/* 2026-12-06 (kullanıcı: "karanlıktaki parlaklığı düşürebilirsin"): kartta ortam ışığı sensörü yok → gece saatlerinde
 * (varsayılan 21:00-07:00) ekran en çok s_night_bright ile açılır. Gündüz dışarıda okunurluk için kullanıcı parlaklığı
 * aynen kalır. Saat henüz ayarlı değilse (açılış, senkron yok) gece kuralı uygulanmaz. NVS pwr/n_bri, n_on, n_off;
 * komut `gece [bas bit parlaklik]`, `gece kapat`. */
static uint8_t s_night_bright = 60, s_night_on_h = 21, s_night_off_h = 7;
static bool    s_night_en = true;
static bool night_now(void)
{
    if (!s_night_en) return false;
    const time_t t = time(NULL);
    if (t < 1700000000) return false;
    struct tm tm; localtime_r(&t, &tm);
    const int h = tm.tm_hour;
    return (s_night_on_h > s_night_off_h) ? (h >= s_night_on_h || h < s_night_off_h)
                                          : (h >= s_night_on_h && h < s_night_off_h);
}
static uint8_t effective_brightness(void)
{
    return (night_now() && s_user_brightness > s_night_bright) ? s_night_bright : s_user_brightness;
}
void power_service_night_get(bool* en, uint8_t* on_h, uint8_t* off_h, uint8_t* bright)
{
    *en = s_night_en; *on_h = s_night_on_h; *off_h = s_night_off_h; *bright = s_night_bright;
}
void power_service_night_set(bool en, uint8_t on_h, uint8_t off_h, uint8_t bright)
{
    s_night_en = en; s_night_on_h = on_h % 24; s_night_off_h = off_h % 24;
    s_night_bright = bright < BRIGHT_MIN ? BRIGHT_MIN : bright;
    nvs_handle_t h;
    if (nvs_open("pwr", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "n_en", en); nvs_set_u8(h, "n_on", s_night_on_h); nvs_set_u8(h, "n_off", s_night_off_h);
        nvs_set_u8(h, "n_bri", s_night_bright); nvs_commit(h); nvs_close(h);
    }
}

uint8_t power_service_get_effective_brightness(void) { return effective_brightness(); }
bool    power_service_night_limit_active(void) { return night_now() && s_user_brightness > s_night_bright; }
void power_service_set_night_brightness(uint8_t level)
{
    if (level < BRIGHT_MIN) level = BRIGHT_MIN;
    if (level == s_night_bright) return;
    power_service_night_set(s_night_en, s_night_on_h, s_night_off_h, level);
    if (s_state == POWER_STATE_ACTIVE && night_now()) {
        ui_service_lock();
        co5300_set_brightness(effective_brightness());
        ui_service_unlock();
    }
}

void power_service_set_brightness(uint8_t level)
{
    if (level < BRIGHT_MIN) level = BRIGHT_MIN;
    if (level == s_user_brightness) return;
    s_user_brightness = level;

    /* Ekran açıkken anında uygula; DIM/kapalıyken yalnız kaydet — uyanışta
     * zaten bu değerle açılacak (aksi halde karanlıkta ekran parlar). */
    if (s_state == POWER_STATE_ACTIVE) {
        ui_service_lock();
        co5300_set_brightness(s_user_brightness);   /* elle ayar anında görünsün (gece sınırı bir sonraki uyanışta) */
        ui_service_unlock();
    }

    nvs_handle_t h;
    if (nvs_open("pwr", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "bright", s_user_brightness);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool power_service_tap_wake(void) { return s_tap_wake; }
void power_service_set_tap_wake(bool on)
{
    s_tap_wake = on;
    nvs_handle_t h;
    if (nvs_open("pwr", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "tapwake", on ? 1 : 0); nvs_commit(h); nvs_close(h); }
}

static void brightness_load(void)
{
    nvs_handle_t h;
    if (nvs_open("pwr", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v = 0;
    if (nvs_get_u8(h, "bright", &v) == ESP_OK && v >= BRIGHT_MIN) s_user_brightness = v;
    if (nvs_get_u8(h, "n_en", &v) == ESP_OK) s_night_en = v != 0;
    if (nvs_get_u8(h, "n_on", &v) == ESP_OK && v < 24) s_night_on_h = v;
    if (nvs_get_u8(h, "n_off", &v) == ESP_OK && v < 24) s_night_off_h = v;
    if (nvs_get_u8(h, "n_bri", &v) == ESP_OK && v >= BRIGHT_MIN) s_night_bright = v;
    if (nvs_get_u8(h, "tapwake", &v) == ESP_OK) s_tap_wake = v != 0;
    nvs_close(h);
}

#if defined(NAR_WRIST_RAISE) && NAR_WRIST_RAISE
/* 2026-12-06 bilek kaldırma eşikleri (bkz. power_service_update) */
#define WR_DOWN_Y   0.55f
#define WR_AWAY_Z   0.00f
#define WR_UP_Z     0.70f
#define WR_UP_Y     0.70f
#define WR_PRE_MS   2000u
static uint32_t           s_wr_last_down_ms = 0;
static uint32_t           s_wr_pend_ms = 0;
static bool               s_was_up = true;
static uint16_t           s_wr_hold_ms = 400;
static esp_timer_handle_t s_wr_timer = NULL;
static void wr_timer_cb(void*) { power_service_kick(); }
uint16_t power_service_wrist_hold_ms(void) { return s_wr_hold_ms; }
void power_service_set_wrist_hold_ms(uint16_t ms)
{
    if (ms > 2000) ms = 2000;
    s_wr_hold_ms = ms;
    nvs_handle_t h;
    if (nvs_open("pwr", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u16(h, "wr_hold", ms); nvs_commit(h); nvs_close(h); }
}
#else
uint16_t power_service_wrist_hold_ms(void) { return 0; }
void power_service_set_wrist_hold_ms(uint16_t) {}
#endif
uint16_t g_wr_rej_down = 0, g_wr_rej_hold = 0;   /* 5 dk özetinde sıfırlanır */

void power_service_init(void)
{
    s_last_activity_ms = now_ms();
    s_state = POWER_STATE_ACTIVE;

    brightness_load();                       /* Session 34: kayıtlı seviye */
    co5300_set_brightness(effective_brightness());

    // Event abonelikleri
    s_low_bat_queue = event_bus_subscribe(EVENT_LOW_BATTERY);
    s_btn_top_queue = event_bus_subscribe(EVENT_BTN_TOP);
    s_btn_bot_queue = event_bus_subscribe(EVENT_BTN_BOTTOM);
    s_wom_queue     = event_bus_subscribe(EVENT_GESTURE_WRIST_UP);
#if defined(NAR_WRIST_RAISE) && NAR_WRIST_RAISE
    s_tilt_queue    = event_bus_subscribe(EVENT_IMU_TILT);
    {
        nvs_handle_t h; uint16_t v = 0;
        if (nvs_open("pwr", NVS_READONLY, &h) == ESP_OK) { if (nvs_get_u16(h, "wr_hold", &v) == ESP_OK && v <= 2000) s_wr_hold_ms = v; nvs_close(h); }
        const esp_timer_create_args_t ta = { .callback = wr_timer_cb, .arg = NULL, .dispatch_method = ESP_TIMER_TASK,
                                             .name = "bilek", .skip_unhandled_events = true };
        esp_timer_create(&ta, &s_wr_timer);
    }
#endif

    ESP_LOGI(TAG, "Power service initialized");
}

// ─── power_service_update ────────────────────────────────────────────────────

#if defined(NAR_PWRON_HARD_OFF) && NAR_PWRON_HARD_OFF
/* 2026-12-05: PWRON > 10 sn donanım kapatması (saat donarsa acil kapatma). Açılışta (sürücü) kapalı; 15 sn sonra bit
 * temizlenir, 2,5 sn (> IRQLEVEL 1,5 sn) beklenir: uzun basış biti yeniden kalktıysa hat takılı (ya da tuş basılı) →
 * açılmaz, 60 sn sonra bir kez daha denenir. Takılı hatlı kartta özellik hiç açılmaz. */
static void pwron_hard_off_step(void)
{
    static int st = 0, tries = 0;
    static int64_t t = 0;
    const int64_t now = esp_timer_get_time();
    if (st == 0 && now > 15000000) { axp2101_pkey_long_clear(); t = now; st = 1; }
    else if (st == 1 && now - t > 2500000) {
        if (axp2101_pkey_long_pending()) {
            ESP_LOGW(TAG, "PWRON hatti dusuk/basili gorunuyor: donanim kapatmasi ACILMADI (%d. deneme)", ++tries);
            st = tries < 2 ? 3 : 2; t = now;
        } else { (void)axp2101_pwron_hard_off_enable(); st = 2; }
    }
    else if (st == 3 && now - t > 60000000) st = 0;
}
#endif

#if defined(CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS) && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
/* 2026-12-05 kara kutu: pil testi 5'te iki çekirdek %95 meşgul kaldı (uyku %1, ~30 mA); taze açılışta yok. Dakikada
 * bir görev başına işlemci kullanımı ölçülür; bir çekirdekten fazlası boşta değilse (IDLE0+IDLE1 < %170) en çok
 * kullanan 3 görev zaman damgasıyla RTC belleğine yazılır (yeniden başlatmada da kalır). `gorev log` okur. */
typedef struct { uint32_t up_s; uint16_t idle10; char name[3][12]; uint16_t pct10[3];
                 uint8_t sleep_pct, rtos0_pct, rtos1_pct, usb; uint32_t isr_imu, isr_pmic, isr_btn; } busy_rec_t;
extern volatile uint32_t g_isr_imu, g_isr_pmic, g_isr_btn;

/* esp_pm_dump_locks çıktısından birikimli süreler (µs): rtos0, rtos1 kilidi ve SLEEP kipi. */
static uint32_t s_pm_i2c_n = 0, s_pm_bt_n = 0;   /* 2026-12-06: son okumadaki birikimli I2C / BLE kilit sayıları */
static uint64_t s_pm_bt_t = 0;                     /* BLE APB kilidi birikimli süresi (µs) */
static bool pm_times(uint64_t* r0, uint64_t* r1, uint64_t* sl, uint64_t* up)
{
    static char buf[2048];
    FILE* f = fmemopen(buf, sizeof buf - 1, "w");
    if (!f) return false;
    esp_pm_dump_locks(f);
    long n = ftell(f); fclose(f);
    if (n <= 0) return false;
    buf[n < (long)sizeof buf - 1 ? n : (long)sizeof buf - 1] = 0;
    *r0 = *r1 = *sl = *up = 0;
    char* save = NULL;
    for (char* l = strtok_r(buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char nm[24], ty[24]; unsigned long long a = 0, b = 0, c = 0, t = 0;
        if (sscanf(l, "Time since bootup: %llu", &t) == 1) { *up = t; continue; }
        if (sscanf(l, "%23s %23s %llu %llu %llu %llu", nm, ty, &a, &b, &c, &t) == 6) {
            if (!strcmp(nm, "rtos0")) *r0 = t; else if (!strcmp(nm, "rtos1")) *r1 = t;
            else if (!strcmp(nm, "I2C_0")) s_pm_i2c_n = (uint32_t)c;
            else if (!strcmp(nm, "bt")) { s_pm_bt_n = (uint32_t)c; s_pm_bt_t = t; }
            continue;
        }
        if (sscanf(l, "SLEEP %llu M %llu", &a, &t) == 2) *sl = t;
    }
    return *up != 0;
}
#define BUSY_N 12
RTC_NOINIT_ATTR static busy_rec_t s_busy[BUSY_N];
RTC_NOINIT_ATTR static uint32_t   s_busy_n, s_busy_magic;

static void busy_watch(void)
{
    static int64_t t_last = 0;
    static TaskStatus_t a[40];
    static uint32_t ra = 0; static UBaseType_t na = 0;
    const int64_t now = esp_timer_get_time();
    if (s_busy_magic != 0xB5B5B5B7) { s_busy_magic = 0xB5B5B5B7; s_busy_n = 0; }
    if (t_last && now - t_last < 60000000) return;
    static uint64_t p_r0, p_r1, p_sl, p_up; static uint32_t p_imu, p_pmic, p_btn;
    /* ekran açık süresi (bu dakika): ekran açıkken uyumamak normaldir, kayda alınmaz */
    static int64_t s_on_us = 0, s_on_mark = 0, p_on_us = 0;
    if (s_state != POWER_STATE_DISPLAY_OFF && s_on_mark) s_on_us += now - s_on_mark;
    s_on_mark = now;
    uint64_t r0 = 0, r1 = 0, sl = 0, up = 0;
    const bool pm_ok = pm_times(&r0, &r1, &sl, &up);
    const uint32_t i_imu = g_isr_imu, i_pmic = g_isr_pmic, i_btn = g_isr_btn;
    static TaskStatus_t b[40]; uint32_t rb = 0;
    UBaseType_t nb = uxTaskGetSystemState(b, 40, &rb);
    if (t_last && na) {
        uint32_t dt = rb - ra; if (!dt) dt = 1;
        uint32_t idle = 0; int top[3] = {-1, -1, -1}; uint32_t topd[3] = {0, 0, 0};
        for (UBaseType_t i = 0; i < nb; i++) {
            uint32_t prev = 0;
            for (UBaseType_t j = 0; j < na; j++) if (a[j].xHandle == b[i].xHandle) { prev = a[j].ulRunTimeCounter; break; }
            uint32_t d = b[i].ulRunTimeCounter - prev;
            if (!strncmp(b[i].pcTaskName, "IDLE", 4)) { idle += d; continue; }
            for (int k = 0; k < 3; k++) if (d > topd[k]) {
                for (int m = 2; m > k; m--) { topd[m] = topd[m - 1]; top[m] = top[m - 1]; }
                topd[k] = d; top[k] = (int)i; break;
            }
        }
        uint32_t idle10 = (uint32_t)((uint64_t)idle * 1000 / dt);   /* iki çekirdek: en çok 2000 */
        const uint64_t dup = (pm_ok && up > p_up) ? up - p_up : 0;
        const unsigned slp = dup ? (unsigned)((sl - p_sl) * 100 / dup) : 0;
        const unsigned c0 = dup ? (unsigned)((r0 - p_r0) * 100 / dup) : 0, c1 = dup ? (unsigned)((r1 - p_r1) * 100 / dup) : 0;
        const bool usb = usb_serial_jtag_is_connected();
        /* kayıt: görev meşgul, ya da pildeyken uyku oranı düşük (kesme fırtınası görev tablosunda görünmez) */
        const unsigned scr = dup ? (unsigned)((s_on_us - p_on_us) / 10000 / (dup / 1000000 ? dup / 1000000 : 1)) : 0;
        if (scr < 20 && (idle10 < 1700 || (!usb && dup && slp < 30))) {
            busy_rec_t* r = &s_busy[s_busy_n % BUSY_N];
            r->up_s = (uint32_t)(now / 1000000); r->idle10 = (uint16_t)idle10;
            for (int k = 0; k < 3; k++) {
                if (top[k] >= 0) { strncpy(r->name[k], b[top[k]].pcTaskName, 11); r->name[k][11] = 0;
                                   r->pct10[k] = (uint16_t)((uint64_t)topd[k] * 1000 / dt); }
                else { r->name[k][0] = 0; r->pct10[k] = 0; }
            }
            r->sleep_pct = (uint8_t)slp; r->rtos0_pct = (uint8_t)c0; r->rtos1_pct = (uint8_t)c1; r->usb = usb;
            r->isr_imu = i_imu - p_imu; r->isr_pmic = i_pmic - p_pmic; r->isr_btn = i_btn - p_btn;
            s_busy_n++;
            evlog_add(EV_BUSY, (uint8_t)slp, (uint16_t)idle10);
            ESP_LOGW(TAG, "[mesgul] bosta %%%u.%u/200: %s %%%u, %s %%%u, %s %%%u", idle10 / 10, idle10 % 10,
                     r->name[0], r->pct10[0] / 10, r->name[1], r->pct10[1] / 10, r->name[2], r->pct10[2] / 10);
        }
    }
    /* 2026-12-06 (pil testi 9 raporu §5): 5 dk'lık özet olay günlüğüne. Pil eğrisini (PIL, 5 dk) uyku / ekran /
     * BLE / I2C / IMU / kare süresiyle eşleştirip akım katsayılarını ayırmak için. Mevcut dakikalık tura biner,
     * yeni uyanma yok; 5 dk'da 3 kayıt (24 bayt) flash. */
    if (t_last && pm_ok && up > p_up) {
        static uint64_t a_up = 0, a_sl = 0, a_on = 0; static uint32_t a_imu = 0, a_min = 0;
        static uint32_t q_i2c = 0, q_bt = 0; static uint64_t q_bt_t = 0; static bool q_ok = false;
        a_up += up - p_up; a_sl += sl - p_sl; a_on += (uint64_t)(s_on_us - p_on_us); a_imu += i_imu - p_imu; a_min++;
        if (a_min >= 5) {
            const unsigned slp5 = (unsigned)(a_sl * 100 / a_up);
            {   /* 2026-12-09: ekran kapalıyken ölçülen uyku oranı (pil tahmini; USB'deyken uyku farklı → alınmaz) */
                const uint64_t kapali = a_up > a_on ? a_up - a_on : 0;
                if (kapali >= 120000000ULL && !power_service_ext_power()) {
                    float s = (float)a_sl / (float)kapali;
                    if (s > 1.0f) s = 1.0f;
                    s_kapali_uyku = s_kapali_uyku < 0.0f ? s : 0.7f * s_kapali_uyku + 0.3f * s;
                    s_kapali_uyku_mqtt = mqtt_service_enabled();
                }
            }
            const unsigned on_s = (unsigned)(a_on / 1000000);
            if (q_ok) {
                const unsigned bt_pct = (unsigned)((s_pm_bt_t - q_bt_t) * 100 / a_up);
                const uint32_t i2c = s_pm_i2c_n - q_i2c;
                extern volatile uint32_t g_ui_hmax5;
                const uint32_t hm = g_ui_hmax5 / 4; g_ui_hmax5 = 0;
                evlog_add(EV_STAT_A, (uint8_t)(slp5 > 100 ? 100 : slp5), (uint16_t)(on_s > 65535 ? 65535 : on_s));
                evlog_add(EV_STAT_B, (uint8_t)(bt_pct > 100 ? 100 : bt_pct), (uint16_t)(i2c > 65535 ? 65535 : i2c));
                evlog_add(EV_STAT_C, (uint8_t)(hm > 255 ? 255 : hm), (uint16_t)(a_imu > 65535 ? 65535 : a_imu));
                extern uint16_t g_wr_rej_down, g_wr_rej_hold;
                if (g_wr_rej_down || g_wr_rej_hold)
                    evlog_add(EV_WR_REJ, (uint8_t)(g_wr_rej_down > 255 ? 255 : g_wr_rej_down), g_wr_rej_hold);
                g_wr_rej_down = 0; g_wr_rej_hold = 0;
            }
            q_i2c = s_pm_i2c_n; q_bt = s_pm_bt_n; q_bt_t = s_pm_bt_t; q_ok = true; (void)q_bt;
            a_up = a_sl = a_on = 0; a_imu = 0; a_min = 0;
        }
    }
    memcpy(a, b, sizeof(TaskStatus_t) * nb); na = nb; ra = rb; t_last = now;
    if (pm_ok) { p_r0 = r0; p_r1 = r1; p_sl = sl; p_up = up; }
    p_on_us = s_on_us;
    p_imu = i_imu; p_pmic = i_pmic; p_btn = i_btn;
}

void power_service_busy_log(void (*out)(const char*))
{
    char l[256];
    uint32_t n = s_busy_magic == 0xB5B5B5B7 ? s_busy_n : 0;
    snprintf(l, sizeof l, "mesgul kaydi: %lu (son %d)", (unsigned long)n, BUSY_N); out(l);
    {   /* ayrıştırma sağlaması: açılıştan beri birikimli oranlar */
        uint64_t r0, r1, sl, up;
        if (pm_times(&r0, &r1, &sl, &up))
            snprintf(l, sizeof l, "  aciliştan beri: uyku %%%u, rtos0 %%%u, rtos1 %%%u | kesme imu %lu pmic %lu tus %lu",
                     (unsigned)(sl * 100 / up), (unsigned)(r0 * 100 / up), (unsigned)(r1 * 100 / up),
                     (unsigned long)g_isr_imu, (unsigned long)g_isr_pmic, (unsigned long)g_isr_btn);
        else snprintf(l, sizeof l, "  pm istatistigi okunamadi");
        out(l);
    }
    for (uint32_t i = n > BUSY_N ? n - BUSY_N : 0; i < n; i++) {
        const busy_rec_t* r = &s_busy[i % BUSY_N];
        snprintf(l, sizeof l, "  %lus%s uyku %%%u rtos %%%u/%%%u kesme/dk imu %lu pmic %lu tus %lu | bosta %%%u.%u/200 | "
                 "%s %%%u.%u | %s %%%u.%u | %s %%%u.%u", (unsigned long)r->up_s, r->usb ? " usb" : " pil",
                 r->sleep_pct, r->rtos0_pct, r->rtos1_pct, (unsigned long)r->isr_imu, (unsigned long)r->isr_pmic,
                 (unsigned long)r->isr_btn, r->idle10 / 10, r->idle10 % 10, r->name[0], r->pct10[0] / 10, r->pct10[0] % 10,
                 r->name[1], r->pct10[1] / 10, r->pct10[1] % 10, r->name[2], r->pct10[2] / 10, r->pct10[2] % 10);
        out(l);
    }
}
#else
void power_service_busy_log(void (*out)(const char*)) { out("mesgul kaydi: derlemede kapali"); }
#endif

/* 2026-12-06: ayar değişikliği kalıcı günlüğe (profil, bilek, dokunmatik uykusu, parlaklık). 3 sn sabit kalınca yazılır
 * (parlaklık kaydırıcısı her adımda yazmasın); açılıştaki ilk değer de yazılır. */
static void setting_watch(void)
{
    static uint32_t last = 0xFFFFFFFFu, cand = 0xFFFFFFFFu, cand_ms = 0;
    uint8_t a = (uint8_t)(battery_profile_get() & 0x0F);
#if defined(NAR_WRIST_RAISE) && NAR_WRIST_RAISE
    a |= (uint8_t)((s_wrist_raise ? 1 : 0) << 4) | (uint8_t)(1 << 6);
#endif
    a |= (uint8_t)((power_service_touch_sleep() ? 1 : 0) << 5);
    const uint32_t v = ((uint32_t)a << 8) | s_user_brightness;
    if (v == last) { cand = v; return; }
    if (v != cand) { cand = v; cand_ms = now_ms(); return; }
    if (now_ms() - cand_ms >= 3000) { last = v; evlog_add(EV_SETTING, a, s_user_brightness); }
}

/* 2026-12-06: Workout otomatik algılama (workout_service, spor-modu-plani §9): mevcut güç turunda 10 sn'de bir;
 * yalnız RAM okumaları (adım önbelleği + kürek periyodiklik sonucu), I²C yok, yeni zamanlayıcı yok. Olay varsa ve
 * ilgili hatırlatma açıksa ekran BURADA uyandırılır (LVGL ekran kapalıyken çalışmaz; eskiden lv_async_call ekran
 * açılana kadar bekliyordu), sonra arayüz UI görevinde kurulur (workout_prompt.cpp). */
void workout_prompt_event(void* ev);   // apps/workout/workout_prompt.cpp (C++), lv_async_call geri çağrısı
static void auto_walk_step(void)
{
    static int64_t t_last = 0;
    static wo_det_ev_t s_ev[4]; static int s_ev_i = 0;   /* async kuyruğunda bekleyen olaylar için kalıcı yer */
    const int64_t now = esp_timer_get_time();
    if (t_last && now - t_last < 10000000) return;
    t_last = now;
    wo_det_ev_t ev;
    if (!workout_detect_tick(&ev)) return;
    wo_settings_t cfg; workout_settings_get(&cfg);
    /* bitiş / hedef: ayarı açıksa olay zaten gelir. Sessiz algılayıcı (sürüş, 2026-12-07) başlangıçta uyandırmaz. */
    const wo_det_info_t* di = workout_detector(ev.det);
    const bool wake = ev.kind == WD_START ? (cfg.start_rem != 0 && !(di && di->quiet)) : true;
    if (wake) power_service_user_activity(POWER_WAKE_SRC_NOTIF);
    wo_det_ev_t* slot = &s_ev[s_ev_i]; s_ev_i = (s_ev_i + 1) % 4;
    *slot = ev;
    ui_service_lock(); lv_async_call(workout_prompt_event, slot); ui_service_unlock();
}

void power_service_update(void)
{
    setting_watch();
    auto_walk_step();
    location_service_tick();   /* 2026-12-07 Wi-Fi oda bulma: kapalıysa ilk satırda döner; açıksa zaman + hareket kapısı */
#if defined(CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS) && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    busy_watch();
#endif
#if defined(NAR_PWRON_HARD_OFF) && NAR_PWRON_HARD_OFF
    pwron_hard_off_step();
#endif
#if defined(PWRKEY_LONG_OFF) && PWRKEY_LONG_OFF
    pwrkey_service_pmic_poll();   /* 2026-12-05: ekran kapalıyken de */
#endif
    // 1. Batarya durumunu oku ve event yayımla
    axp2101_charge_thermal_guard();   /* yalniz lineer surum PMIC (0x47) + sarj + yuksek sicaklikta etkin */
    axp2101_bat_status_t bat;
    if (axp2101_get_bat_status(&bat) == ESP_OK) {
        /* 2026-12-05: pilde geçen süre ve yakıt göstergesi düşüşü (akım ADC'si yok → ortalama tahmini) */
        {
            const bool on_bat = bat.bat_present && bat.charge_state != AXP_CHARGE_CHARGING &&
                                !usb_serial_jtag_is_connected();
            const uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
            static int64_t s_last_us = 0;
            const int64_t now_us = esp_timer_get_time();
            if (s_bl.magic != 0xBA77511Cu) { memset(&s_bl, 0, sizeof s_bl); s_bl.magic = 0xBA77511Cu; }
            const time_t wall = time(NULL);
            const bool wall_ok = wall > 1700000000;
            (void)now_s;
            if (on_bat && wall_ok) {
                if (!s_bl.t0) {
                    s_bl.t0 = (uint32_t)wall; s_bl.seg_pct0 = bat.percent; s_bl.seg_mv0 = bat.voltage_mv;
                    s_bl.on_ms = 0; memset(s_bl.wakes, 0, sizeof s_bl.wakes); s_last_us = now_us;
                }
                if (!s_last_us) s_last_us = now_us;   /* yeniden başlatmadan sonra devam */
                if (s_state != POWER_STATE_DISPLAY_OFF) s_bl.on_ms += (uint32_t)((now_us - s_last_us) / 1000);
                s_bl.seg_s = (uint32_t)wall - s_bl.t0; s_bl.seg_pct1 = bat.percent; s_bl.seg_mv1 = bat.voltage_mv;
                s_bl.valid = true;
            } else if (!on_bat) {
                s_bl.t0 = 0;   /* şarja takıldı: son pil dilimi okunabilir kalır, yeni dilim pile dönünce başlar */
            }
            s_last_us = now_us;
            s_on_bat = on_bat;
        }
        /* 2026-12-05: şarj durumu değişince de yayımla (eskiden yalnız yüzde değişince: USB çıkarılıp %100'de
         * kalınca menüdeki şarj simgesi bir sonraki yüzde düşüşüne kadar yanık kalıyordu). */
        static int s_last_chg = -1;
        {   /* kalıcı günlük: 15 dk'da bir pil, USB takılıp çıkarılınca olay */
            static int64_t s_bat_ev = -1; static int s_usb_prev = -1;
            const int64_t nus = esp_timer_get_time();
            if (s_bat_ev < 0 || nus - s_bat_ev >= 300000000LL) { s_bat_ev = nus; evlog_add(EV_BAT, bat.percent, bat.voltage_mv); }   /* 2026-12-06: 15 → 5 dk (pil ömrü testi çözünürlüğü) */
            const int usb = usb_serial_jtag_is_connected() || bat.charge_state == AXP_CHARGE_CHARGING ? 1 : 0;
            s_ext_pwr = usb || bat.charge_state == AXP_CHARGE_FULL;
            if (usb != s_usb_prev) { if (s_usb_prev >= 0) evlog_add(EV_CHG, (uint8_t)usb, bat.voltage_mv); s_usb_prev = usb; }
        }
        if (bat.percent != s_last_bat_pct || (int)bat.charge_state != s_last_chg) {
            s_last_bat_pct = bat.percent;
            s_last_chg = (int)bat.charge_state;
            event_bus_publish(EVENT_BATTERY_LEVEL, bat.percent);
            event_bus_publish(EVENT_CHARGING_STATE, (uint32_t)bat.charge_state);
            ESP_LOGD(TAG, "Battery: %d%% %dmV %s",
                bat.percent, bat.voltage_mv,
                bat.charge_state == AXP_CHARGE_CHARGING ? "CHG" : "DCH");
        }

        // TEST MODU: Deep sleep devre dışı
        // if (bat.is_low && ...) { power_service_enter_deep_sleep(); }
    }

    // 2. Kullanıcı etkileşim event'lerini kontrol et (buton, WOM)
    //    NOT: Source ayrı tutulur ki sahte wake'i log'dan teşhis edebilelim
    //    (örn. USB-CDC trafiği GPIO 0 boot pinine kuplaj yapıp BTN_TOP fire
    //    ediyorsa wake-source log "BTN_TOP" olarak görünür).
    {
        os_event_t ev;
        if (event_bus_receive(s_btn_top_queue, &ev, 0)) {
            power_service_user_activity(POWER_WAKE_SRC_BTN_TOP);
        }
        if (event_bus_receive(s_btn_bot_queue, &ev, 0)) {
            power_service_user_activity(POWER_WAKE_SRC_BTN_BOTTOM);
        }
#if defined(NAR_WRIST_RAISE) && NAR_WRIST_RAISE
        /* 2026-12-06 (pil testi 9: 316 açılışın 257'si bilek, günde ~1100): bilek kaldırma yeniden.
         * Eski kural "yüz yukarı ve az önce değildi" masada / yatakta her kol oynamasında açıyordu. Yeni kural:
         *  1) ÖNCE kol aşağıda (y ≥ WR_DOWN_Y, kol yanda sarkık) ya da yüz dönük değil (z ≤ WR_AWAY_Z) olmalı,
         *     en çok WR_PRE_MS önce (kendi okumalarımız + düşme servisinin 1 sn'lik kol yönü kaydı),
         *  2) SONRA yüz yukarı (z ≥ WR_UP_Z, |y| ≤ WR_UP_Y),
         *  3) yüz yukarı s_wr_hold_ms boyunca kalmalı (anlık dönüşler sayılmaz; ayar: `bilek bekle <ms>`).
         * Yatakta yatarken kol sarkık olmadığından uyandırmaz. Kalibrasyon (2026-12-05): kol aşağıda
         * y=+0,99 z=+0,14; saate bakış x=-0,31 y=+0,09 z=+0,96. Reddedilen tetikler 5 dk özetinde (BILEK-RED). */
        {
            bool trig = false;
            while (event_bus_receive(s_wom_queue,  &ev, 0)) trig = true;
            while (event_bus_receive(s_tilt_queue, &ev, 0)) trig = true;
            const uint32_t tnow = now_ms();
            if (!s_wrist_raise || s_state == POWER_STATE_ACTIVE) s_wr_pend_ms = 0;
            if ((trig || s_wr_pend_ms) && s_wrist_raise && s_state != POWER_STATE_ACTIVE) {
                icm42670_data_t d;
                if (icm42670_read(&d) == ESP_OK) {
                    const bool down = (d.accel_y >= WR_DOWN_Y) || (d.accel_z <= WR_AWAY_Z);
                    const bool up   = (d.accel_z >= WR_UP_Z) && (fabsf(d.accel_y) <= WR_UP_Y);
                    if (down) s_wr_last_down_ms = tnow ? tnow : 1;
                    if (s_wr_pend_ms) {
                        if (!up) { s_wr_pend_ms = 0; g_wr_rej_hold++; }
                        else if (tnow - s_wr_pend_ms >= s_wr_hold_ms) {
                            s_wr_pend_ms = 0;
                            ESP_LOGI(TAG, "bilek kaldirma: x=%+.2f y=%+.2f z=%+.2f", d.accel_x, d.accel_y, d.accel_z);
                            power_service_user_activity(POWER_WAKE_SRC_WOM);
                        }
                    } else if (up && !s_was_up) {
                        const bool pre = (s_wr_last_down_ms && tnow - s_wr_last_down_ms <= WR_PRE_MS) ||
                                         fall_service_arm_down_within(WR_PRE_MS, WR_DOWN_Y, WR_AWAY_Z);
                        if (pre) {
                            s_wr_pend_ms = tnow ? tnow : 1;
                            if (s_wr_timer) { esp_timer_stop(s_wr_timer); esp_timer_start_once(s_wr_timer, (uint64_t)s_wr_hold_ms * 1000); }
                        } else g_wr_rej_down++;
                    }
                    s_was_up = up;
                }
            }
        }
#else
        if (event_bus_receive(s_wom_queue,     &ev, 0)) {
            power_service_user_activity(POWER_WAKE_SRC_WOM);
        }
#endif
    }

    // 3. IRQ üzerinden gelen low-bat event'ini kontrol et
    {
        os_event_t ev;
        if (event_bus_receive(s_low_bat_queue, &ev, 0)) {
            ESP_LOGD(TAG, "PMIC IRQ received, status refreshed");
        }
    }

    // 3b. [wake-trace] Buton ISR'ı yutulan glitch sayaçlarını her ~5 sn'de
    //     bir log'la. >0 değer demek ki donanım glitch reject sahte kenarları
    //     yakalıyor — eğer aynı anda ekran "açılıyorsa" reject yetersiz
    //     (ör. delay'i artırmak gerekir).
    static uint32_t s_glitch_log_last_ms = 0;
    if ((now_ms() - s_glitch_log_last_ms) >= 5000) {
        s_glitch_log_last_ms = now_ms();
        uint32_t gt = 0, gb = 0;
        button_handler_drain_glitch_counts(&gt, &gb);
        if (gt || gb) {
            ESP_LOGI(TAG, "[wake-trace] btn glitches rejected last 5s: TOP=%lu BOTTOM=%lu",
                     (unsigned long)gt, (unsigned long)gb);
        }
    }

    // 4. İnaktivite state machine
    uint32_t idle = elapsed_ms();

    switch (s_state) {
        case POWER_STATE_ACTIVE:
            if (idle >= s_dim_ms) {
                ESP_LOGI(TAG, "Inactivity: ACTIVE → DIM");
                // SPI bus yarışına karşı LVGL kilidi + DMA drain (bkz. user_activity).
                // v1.2.2 audit #5: closed-by-design (lock + 15ms drain pattern). Detay → file header.
                ui_service_lock();
                vTaskDelay(pdMS_TO_TICKS(15));
                /* Session 34: kullanıcı seviyesi zaten DIM tavanının altındaysa
                 * DIM'e geçerken ekranı PARLATMA — o değerde bırak. */
                co5300_set_brightness((s_user_brightness < BRIGHT_DIM)
                                          ? s_user_brightness : BRIGHT_DIM);
                ui_service_unlock();
                s_state = POWER_STATE_DIM;
            }
            break;

        case POWER_STATE_DIM:
            if (idle >= s_off_ms) {
                ESP_LOGI(TAG, "Inactivity: DIM → DISPLAY_OFF");
                evlog_add(EV_SCREEN_OFF, 0, 0);
                // NOT: Display raylarını (DCDC2/LDO2) kapatmıyoruz.
                // Bu raylar FT3168 touch IC'yi de besliyor; kapatılırsa
                // ekran karardığında dokunmatik tamamen ölüyor → ekrana
                // dokunarak uyandırma çalışmıyor.
                // Onun yerine sadece display panelini sleep'e al + parlaklık 0.
                // v1.2.2 audit #5: closed-by-design (lock + 15ms drain pattern). Detay → file header.
                ui_service_lock();
                vTaskDelay(pdMS_TO_TICKS(15));
                notification_banner_on_display_off();   /* 2026-12-07: bildirim bandı / perdesi bir sonraki uyanışa kalmasın */
                watchface_app_close_selector();         /* 2026-12-07: kadran seçici de (Apple: düzenleme kipi ekran kapanınca biter) */
                co5300_set_brightness(0);
                co5300_sleep(true);
                /* 2026-12-05: dokunmatik ekran kapalıyken standby (~µA); uyandırma tuş / bildirim / bilek ile.
                 * Pil profili kapatabilir (dokununca açılma, ~0,5 mA). */
                if (s_touch_sleep && !s_tap_wake && ft3168_suspend() == ESP_OK) s_touch_suspended = true;
                ui_service_unlock();
                s_state = POWER_STATE_DISPLAY_OFF;
#if defined(NAR_LIGHT_SLEEP)
                ble_service_set_low_power(true);
#endif
            }
            break;

        case POWER_STATE_DISPLAY_OFF:
            /* 2026-12-05: USB'ye bağlıyken derin uyku yok (şarjda gereksiz; yazılım yüklemeyi de engelliyordu). */
            if (usb_serial_jtag_is_connected()) break;
#if defined(NAR_LIGHT_SLEEP)
            /* Hafif uyku kipi (A): ekran kapalıyken saat hafif uykuda bekler, BLE bağlantısı ayakta kalır.
             * Derin uyku yalnız telefona bağlı DEĞİLKEN ve NAR_LS_DEEP_AFTER_MS hareketsizlikten sonra. */
            if (ble_service_get_conn_handle() != 0xFFFF || idle < (uint32_t)(NAR_LS_DEEP_AFTER_MS)) break;
            /* 2026-12-10 kullanıcı onayı: derin uyku KAPALI. 27:8c'de gece ilk kez derin uykuya girdi (telefon bağlantısı
             * kopmuştu): 9,6 sa'te %100 → %19, ort. ~25 mA (hafif uykuda ~5-8 mA). İşlemci kapalıyken kartta bir yük açık
             * kalıyor / bir pin sızdırıyor; akım ölçümüyle bulununca bu satır kaldırılacak. Saat hafif uykuda kalır. */
            break;
#endif
            if (idle >= TIMEOUT_DEEP_SLEEP_MS) {
                ESP_LOGI(TAG, "Inactivity: DISPLAY_OFF → DEEP_SLEEP (with %us timer wake)",
                         (unsigned)POWER_DEEP_SLEEP_SYNC_INTERVAL_S);
                /* Timer wake ile uyu — periodic sync için. Button da hâlâ
                 * aktif, kullanıcı isterse manuel uyandırabilir. */
                power_service_enter_deep_sleep_with_timer(POWER_DEEP_SLEEP_SYNC_INTERVAL_S);
            }
            break;

        case POWER_STATE_DEEP_SLEEP:
            // Bu noktaya normalde ulaşılmaz; esp_deep_sleep_start() dönmez.
            break;
    }
}

// ─── power_service_get_state ─────────────────────────────────────────────────

power_state_t power_service_get_state(void)
{
    return s_state;
}

// ─── power_service_user_activity ─────────────────────────────────────────────

static const char* wake_src_str(power_wake_source_t s)
{
    switch (s) {
        case POWER_WAKE_SRC_TOUCH:      return "TOUCH";
        case POWER_WAKE_SRC_TOUCH_OFF:  return "TOUCH(off→on)";
        case POWER_WAKE_SRC_TOUCH_DIM:  return "TOUCH(dim→on)";
        case POWER_WAKE_SRC_BTN_TOP:    return "BTN_TOP";
        case POWER_WAKE_SRC_BTN_BOTTOM: return "BTN_BOTTOM";
        case POWER_WAKE_SRC_WOM:        return "WOM";
        case POWER_WAKE_SRC_NOTIF:      return "NOTIF";
        default:                        return "UNKNOWN";
    }
}

void power_service_user_activity(power_wake_source_t src)
{
    // [wake-trace] HER çağrıyı log'la — state ACTIVE olsa bile. Sahte
    // tetiklemeleri (USB-CDC kuplaj, EMI, vb.) teşhis için.
    ESP_LOGI(TAG, "[wake-trace] activity src=%s  state=%d  idle=%lu ms",
             wake_src_str(src), (int)s_state, (unsigned long)elapsed_ms());

    s_last_activity_ms = now_ms();

    bool waking_from_off = (s_state == POWER_STATE_DISPLAY_OFF);
    bool waking_from_dim = (s_state == POWER_STATE_DIM);
    if (waking_from_off && s_on_bat && src < POWER_WAKE_SRC_COUNT) s_bl.wakes[src]++;   /* pil testi: kim uyandırdı */

    if (waking_from_off || waking_from_dim) {
        // SPI bus yarışını önle:
        //   1. ui_service_lock → LVGL flush_cb yeni tx_color'ı kuyruğa ekleyemez.
        //   2. Kısa drain bekle → kuyruğa zaten girmiş DMA transaction'ları
        //      tamamlansın (her transaction'ın cmd fazı sırasında SPI driver
        //      bus'ı polling moduna kilitliyor; bu sırada tx_param yapamayız).
        //   trans_queue_depth=10 ve full-frame flush ~8ms olduğu için 15ms
        //   güvenli bir margine.
        // v1.2.2 audit #5: closed-by-design (ölçülmüş margin, audit raporundaki
        // "lock öncesi delay" önerisi yanlış — yeni DMA queue'lanır). Detay → file header.
        // Buradaki 15 ms wake'in toplam ~120 ms CO5300 SLPOUT süresinin yanında ihmal.
        ui_service_lock();
        vTaskDelay(pdMS_TO_TICKS(15));
        if (waking_from_off) {
            if (s_touch_suspended) {
                const int64_t tr0 = esp_timer_get_time();
                const esp_err_t rr = ft3168_resume(); s_touch_suspended = false;
                const uint32_t tr_ms = (uint32_t)((esp_timer_get_time() - tr0) / 1000);
                /* 2026-12-06: ~8 dk kapalı kaldıktan sonra dokunma tepkisiz bulgusu → yavaş / hatalı dönüş kalıcı günlüğe */
                if (rr != ESP_OK || tr_ms > 60) evlog_add_async(EV_TOUCH_WAKE, rr == ESP_OK ? 1 : 0, (uint16_t)tr_ms);
            }
            co5300_sleep(false);   // SLPOUT (kendi içinde 120ms delay)
        }
        co5300_set_brightness(effective_brightness());   /* Session 34 */
        ui_service_unlock();
    }

    if (s_state != POWER_STATE_ACTIVE) {
        // Wake kaynağını açıkça etiketle. Sahte wake'leri (örn. USB-CDC
        // trafiğinin boot pinine kuplajı) teşhis için kritik.
        ESP_LOGI(TAG, "User activity → ACTIVE  (src=%s)", wake_src_str(src));
        if (waking_from_off) evlog_add_async(EV_WAKE, (uint8_t)src, 0);   /* 2026-12-07: UI görevinde flash yazma yok */
    }
    s_state = POWER_STATE_ACTIVE;
#if defined(NAR_LIGHT_SLEEP)
    ble_service_set_low_power(false);
#endif

    // Apple Watch tarzı uyandırma çerçevesi — yalnızca ekran tamamen kapalıyken
    // tetiklenir (DIM'den dönüşte yapay görünüyor).
    if (waking_from_off) {
        ui_service_show_wake_glow();
    }
}

// ─── Adım 5 (2026-05-14): USB peripheral disconnect for deep sleep ──────────
//
// Hedef: USB host (Mac) saatin USB cihazı olarak "disconnected" gördüğünü
// algılaması → D+ pull-up pasifleşir → USB enumeration kalmaz → USB hattındaki
// akım PMIC + LED hardware baseline'a düşer (yazılım sınırı).
//
// Yapılanlar:
//   1. USB-Serial-JTAG controller clock'unu kes (PERIPH_USB_DEVICE_MODULE)
//      → ESP32-S3 download/console için kullandığımız peripheral. Disable
//      olunca D+ pull-up switch (internal) pasifleşir.
//   2. USB-OTG controller clock'unu kes (PERIPH_USB_MODULE) — defansif;
//      bu boardda USB-OTG aktif değil ama emin olalım.
//   3. GPIO 19 (D-) ve GPIO 20 (D+) — IO mux'u disable et + hold tut.
//      Deep sleep boyunca high-Z'de kalır, ESP32 driver'ları tekrar
//      çağrılana kadar (yani wake'te) sürmeye başlamaz.
//
// Wake davranışı: chip reset → bootloader → app_main → USB-CDC console
// init etmediği sürece USB peripheral kapalı kalır. CONFIG_ESP_CONSOLE_USB_CDC
// set ise app_main öncesi bootloader USB'yi tekrar aktive eder → boot
// log'larını USB üstünden görürüz. Sleep'e dönerken yine disable edilir.

static void usb_disconnect_for_sleep(void)
{
    /* 1) USB-OTG peripheral clock'u kes (Adım 5).
     *    Bu, USB-OTG controller'ı (PERIPH_USB_MODULE) kapatır.
     *    Ama ESP32-S3'te ayrı bir USB-Serial-JTAG var (aşağıda). */
    periph_module_disable(PERIPH_USB_MODULE);

    /* 2) Adım 10 (2026-05-14): USB-Serial-JTAG PHY pad disable.
     *    ESP-IDF console monitor'ü tarafından kullanılan AYRI peripheral.
     *    PERIPH_USB_MODULE bunu KAPSAMIYOR. Onun PHY pad'ini doğrudan
     *    kapatınca:
     *      - USB-Serial-JTAG D+ pull-up bırakılır
     *      - USB host "device disconnected" görür
     *      - PHY analog devresi güç kaybeder
     *    Tahmini: 5-15 mA tasarruf. */
    usb_serial_jtag_ll_phy_enable_pad(false);

    /* 3) D-/D+ pinlerini RTC IO seviyesinde isolate.
     *    rtc_gpio_isolate: IO mux + pull-up/down + input/output tamamen
     *    pasif. Deep sleep boyunca high-Z'de kalır. */
    rtc_gpio_isolate(GPIO_NUM_19);
    rtc_gpio_isolate(GPIO_NUM_20);

    ESP_LOGI(TAG, "USB disconnect: OTG off + Serial-JTAG PHY off + GPIO19/20 isolated");
}

/* Adım 7 (2026-05-14): Aggressive GPIO isolation + extra power domain shutdown
 * REVERTED — wake path'i kırdı:
 *   - rtc_gpio_isolate display pinlerini hold'da kilitledi → wake'te ekran açılmadı
 *   - VDDSDIO OFF Octal PSRAM domain'ini etkiledi → wake init unstable
 * v1.4.22 davranışına geri dönüldü. Yazılım sleep current optimizasyonu
 * tükendi; geri kalan ~20 mA hardware baseline (PWR LED + USB hattı). */

// ─── Adım 11 (2026-05-14): VCC3V3-direct chip control pin shutdown ──────────
//
// Audio PA chip, vibration motor driver, ve SD card adapter board üzerinde
// VCC3V3 (always-on rail) ile besleniyor. Bunları kontrol eden ESP32 GPIO
// pin'leri default state'te float — chip'in internal pull-up/down'a göre
// enabled veya disabled durumda olabilir. Audio sürücümüz olmadığı için
// hiç kontrol etmiyoruz → riskli durum.
//
// Sleep'e girerken bu pin'leri açıkça disable state'ine zorla + hold:
//   - GPIO 46 (PA_CTRL): LOW → PA shutdown
//   - GPIO 18 (MOTOR):   LOW → vibration off
//   - GPIO 17 (SDCS):    HIGH → SD card deselected
//
// Hold'lar wake'te main.cpp defansif unhold kodu tarafından temizlenir.

/* Adım 12 (2026-05-14): I²C bus drive LOW — REVERTED.
 *
 * Önceki fikir: I²C SDA/SCL'i output LOW + hold yaparak phantom power'ı
 * kesmek. Ama Codec schematic'inde R23 + R49 = 2.2 kΩ pull-up'lar VCC3V3'e
 * bağlı. ESP32 hatları LOW'a çekince → 3.3V / 2.2k × 2 hat = **3 mA boşa
 * harcama**. Phantom power kazancı belirsizdi (1-5 mA tahmin) → net zarar
 * veya break-even.
 *
 * Karar: Pull-up'ların pin'leri default HIGH çekmesine izin ver, drive
 * LOW yapma. Kod referans için tutuldu ama çağrılmıyor. */
#if 0
static void break_i2c_phantom_power_DISABLED(void)
{
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = (1ULL << GPIO_NUM_14) | (1ULL << GPIO_NUM_15);
    cfg.mode = GPIO_MODE_OUTPUT;
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&cfg);
    gpio_set_level(GPIO_NUM_14, 0);
    gpio_set_level(GPIO_NUM_15, 0);
    rtc_gpio_hold_en(GPIO_NUM_14);
    rtc_gpio_hold_en(GPIO_NUM_15);
}
#endif

static void disable_vcc3v3_control_pins(void)
{
    /* PA_CTRL (GPIO 46) → LOW. PA chip shutdown. */
    gpio_config_t pa_cfg = {};
    pa_cfg.pin_bit_mask = (1ULL << GPIO_NUM_46);
    pa_cfg.mode = GPIO_MODE_OUTPUT;
    pa_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    pa_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    pa_cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&pa_cfg);
    gpio_set_level(GPIO_NUM_46, 0);
    gpio_hold_en(GPIO_NUM_46);

    /* MOTOR (GPIO 18) → LOW. Vibration motor off. */
    gpio_config_t motor_cfg = pa_cfg;
    motor_cfg.pin_bit_mask = (1ULL << GPIO_NUM_18);
    gpio_config(&motor_cfg);
    gpio_set_level(GPIO_NUM_18, 0);
    gpio_hold_en(GPIO_NUM_18);

    /* SDCS (GPIO 17) → HIGH. SD card deselected (CS active-low). */
    gpio_config_t sd_cfg = pa_cfg;
    sd_cfg.pin_bit_mask = (1ULL << GPIO_NUM_17);
    gpio_config(&sd_cfg);
    gpio_set_level(GPIO_NUM_17, 1);
    gpio_hold_en(GPIO_NUM_17);

    /* Deep sleep boyunca digital pad hold global enable. */
    gpio_deep_sleep_hold_en();

    ESP_LOGI(TAG, "Adım 11: PA_CTRL=LOW + MOTOR=LOW + SDCS=HIGH (holds enabled)");
}

// ─── power_service_enter_deep_sleep ──────────────────────────────────────────

void power_service_enter_deep_sleep(void)
{
    ESP_LOGI(TAG, "Entering deep sleep...");
    s_state = POWER_STATE_DEEP_SLEEP;

    /* 0) Mevcut sistem zamanını NVS'e yedekle. AXP2101 deep sleep
     *    konfigürasyonu ALDO1'i AÇIK bırakıyor → PCF85063 RTC chip uyku
     *    boyunca saymaya devam etmeli. AMA kullanıcı pili tüketirse veya
     *    ileride sleep mode politikası değişirse NVS son güvenli sığınak
     *    olur: wake'te time_service_init NVS'ten en son bilinen TRT
     *    zamanını kurtarır. NVS write ~10ms, deep sleep'i geciktirmez. */
    time_service_save_to_nvs();

    // 1) UI task'ı kilitle → LVGL flush_cb yeni SPI DMA göndermesin.
    //    Ardından ortada zaten kuyruğa girmiş DMA transaction'ları
    //    bitebilsin diye kısa drain bekle.
    // v1.2.2 audit #5: closed-by-design. Deep sleep entry'de zaten esp_deep_sleep_start()
    // çağrılacak (CPU dönmez) → 20 ms blocking görünür etki yok. Detay → file header.
    ui_service_lock();
    vTaskDelay(pdMS_TO_TICKS(20));

    // 2) Display panelini SLPIN'e al (zaten kapalıysa zarar vermez).
    co5300_sleep(true);

    // 3) WiFi explicit stop — RF kalıntısı kalmaması için (Adım 3-F).
    //    Driver başlatılmamış olabilir → ESP_ERR_WIFI_NOT_INIT görmezden gel.
    (void)esp_wifi_stop();

    // 4) PMIC ray kapatma + IMU/Touch suspend + ADC off + AXP2101 SLEEP mode.
    //    Adım 2 (2026-05-13): ALDO1 dahil tüm yardımcı raylar OFF.
    //    Adım 3 (2026-05-13): AXP2101 SLEEP mode + ADC OFF.
    //    Hedef pille çalışırken: ~0.3-0.5 mA.
    axp2101_prepare_deep_sleep();

    // 4b) Adım 11 (2026-05-14): VCC3V3-direct chip control pins disable.
    //     Audio PA + Motor + SDCS — default float state'te chip'ler enabled
    //     olabilir → ~5-15 mA. Açıkça disable state'e zorla.
    disable_vcc3v3_control_pins();

    // 4b2) Adım 14 (2026-05-14): GPIO10 (SYS_OUT / BSS138 gate) LOW + hold.
    //      KEYS bloğunda BSS138 MOSFET T1, SYS_OUT (GPIO10) ile sürülüyor.
    //      Default state'te external pull-up HIGH → BSS138 ON → drain
    //      tarafındaki yük (bilinmeyen) sürekli akım çeker.
    //      LOW'a sürerek BSS138'i kapatıyoruz. GPIO10 wake mask'ta zaten yok
    //      (donanım sorunu nedeniyle çıkarılmıştı), bu yüzden hold etmek
    //      wake'i etkilemez.
    {
        gpio_config_t sys_out_cfg = {};
        sys_out_cfg.pin_bit_mask = (1ULL << GPIO_NUM_10);
        sys_out_cfg.mode = GPIO_MODE_OUTPUT;
        sys_out_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
        sys_out_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
        sys_out_cfg.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&sys_out_cfg);
        gpio_set_level(GPIO_NUM_10, 0);
        rtc_gpio_hold_en(GPIO_NUM_10);
        ESP_LOGI(TAG, "Adım 14: GPIO10 (SYS_OUT) LOW + hold (BSS138 OFF)");
    }

    // 4c) Adım 12 — REVERT (2026-05-14):
    //     Adım 12 (I²C drive LOW + hold) phantom power'ı kesmeye çalışıyordu
    //     ama codec schematic R23 + R49 = 2.2 kΩ I²C pull-up'ları VCC3V3'e.
    //     Driving I²C LOW → 3.3V / 2.2k × 2 hat = 3 mA boşa harcama (kesin).
    //     Phantom power kazancı belirsizdi (1-5 mA tahmin) → net zarar veya
    //     break-even. Reverted, pull-up'lar pin'leri default HIGH çekecek.
    // break_i2c_phantom_power();   ← ÇAĞRILMIYOR ARTIK

    // 5) Adım 5 (2026-05-14): USB peripheral disconnect.
    //    USB host'a "device disconnected" sinyali verir → D+ pull-up pasifleşir
    //    → USB hattında protokol akımı kalmaz. AXP2101 charge devresi üstünden
    //    geçmeyen, doğrudan VBUS→ESP32 yolu üzerindeki ~10-15 mA'ı hedefliyor.
    usb_disconnect_for_sleep();

    // 6) ESP32-S3 RTC peripheral domain'ini söndür (kullanmıyoruz).
    //    RTC_FAST_MEM (timer state) ve RTC_SLOW_MEM AUTO'da kalır — bunlara
    //    dokunmuyoruz, sadece RTC_PERIPH'i kapatıyoruz. ~100-200 µA tasarruf.
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_OFF);

    // 6b) Adım 14B (2026-05-14): VDDSDIO domain OFF — octal PSRAM power-down.
    //     ESP-IDF deep sleep'te VDDSDIO default'ta on kalıyor → octal PSRAM
    //     ACTIVE modda 10-30 mA çekiyor. PSRAM içeriği wake'te kayboluyor ama
    //     biz zaten boot'ta her şeyi yeniden init ediyoruz, sorun değil.
    //     Adım 7'de bu denenmişti ama GPIO holds wake'i kırıyordu — şimdi
    //     GPIO holds yok, sadece VDDSDIO OFF.
    /* 2026-10-30 (canlı teşhis, NAR-ESP32S3R16-32 dev kit): VDDSDIO OFF ile
     * derin uykudan uyanışta ROM flash'ı okuyamıyor → "invalid header:
     * 0xffffffff" döngüsü, yalnız güç kesilince düzeliyor (chip reset
     * düzeltmiyor). VDDSDIO bu SiP'te flash (GD25LQ256, 1,8 V) + 16 MB oktal
     * PSRAM'in ortak beslemesi; uyanışta flash hazır olmadan okunuyor ve
     * tanımsız duruma düşüyor. Zamanlayıcı uyanışıyla doğrulandı: ON iken
     * 0 invalid header. Bedeli: uykuda flash+PSRAM standby akımı. Saat
     * (AMOLED referans kartı) etkilenmiyor, orada 14B aynen kalıyor. */
    esp_sleep_pd_config(ESP_PD_DOMAIN_VDDSDIO, ESP_PD_OPTION_ON);
    ESP_LOGI(TAG, "VDDSDIO uykuda ON (NAR SiP: flash uyanista okunamiyordu, 2026-10-30)");

    ESP_LOGI(TAG, "Going to sleep. Goodbye.");
    vTaskDelay(pdMS_TO_TICKS(20));  // log + I2C drain için kısa bekleme

    /* ═══════════════════════════════════════════════════════════════════════
     * SLEEP MODE SEÇİMİ (v1.4.35'te normal deep sleep'e geri alındı)
     *
     * İki seçenek var, biri aktif:
     *
     * SEÇENEK A — esp_deep_sleep_start() — AKTİF, varsayılan davranış
     *   - ESP32 RTC slow domain canlı
     *   - Üst BOOT buton wake çalışır
     *   - Alarm + sync wake (timer) çalışır
     *   - Akım ~0.02 A (KEWEISI), tahmini gerçek ~10-15 mA
     *   - Standart wearable davranışı
     *
     * SEÇENEK B — axp2101_soft_power_off() — KILL MODE, ihtiyaç halinde
     *   - AXP2101 tüm rail'leri keser (DCDC1 dahil), ESP32 ölür
     *   - Akım ~0.00 A (KEWEISI), gerçek ~5 mA
     *   - Buton wake ÇALIŞMAZ (R11 pull-up VCC3V3'te ölü, hardware kısıtlaması)
     *   - Sadece USB unplug-replug ile açılır
     *   - Wearable için uygun değil, sadece "demo" veya "uzun depolama" için
     *
     * Seçeneği değiştirmek için: aşağıdaki iki satırın yorum durumunu çevir.
     * Ayrıntı: aşağıdaki adım notları (Adım 17).
     * ═══════════════════════════════════════════════════════════════════════ */

    // ── SEÇENEK A: Normal deep sleep (AKTİF) ──
    esp_deep_sleep_start();   /* DÖNMEZ — ESP32 deep sleep, RTC canlı */

    // ── SEÇENEK B: Soft Power Off (KILL MODE, devre dışı) ──
    // axp2101_soft_power_off();   /* DÖNMEZ — AXP tüm rail'leri keser */

    // Bu satıra ulaşılmaz (yukarıdaki fonksiyon dönmez).
    ESP_LOGE(TAG, "FATAL: deep sleep returned — should never happen");
}

// ─── power_service_enter_deep_sleep_with_timer ───────────────────────────────
// RTC timer wake + button (EXT1) wake birlikte aktif.
// Saat N saniye uyur, sonra TIMER cause ile uyanır → main.cpp sync_wake
// flow'unu tetikler → OTA check + (varsa) install + (yoksa) tekrar uyu.

void power_service_enter_deep_sleep_with_timer(uint32_t seconds)
{
    /* v1.0.1 fix (Bug #4): Alarm-aware wake.
     * Bir sonraki aktif alarm sync interval'dan erken ise alarm zamanına
     * kadar uyu (en az 2 sn — timer precision margin'i) ve s_wake_for_alarm
     * flag'ini RTC slow memory'de set et. main.cpp handle_wakeup_reason bu
     * flag'i görüp UI'yi normal spawn eder, sync_wake_task atlanır →
     * alarm_service tick_cb dakika sınırında alarmı fire eder, alarm
     * uygulaması ön plana çıkar. */
    s_wake_for_alarm = false;
    int64_t alarm_secs = alarm_service_seconds_to_next();
    uint32_t actual_seconds = seconds;
    if (alarm_secs > 0 && (uint64_t)alarm_secs < (uint64_t)seconds) {
        actual_seconds = (alarm_secs < 2) ? 2 : (uint32_t)alarm_secs;
        s_wake_for_alarm = true;
        ESP_LOGI(TAG, "Deep sleep: alarm in %llds, wake in %us (alarm wake)",
                 (long long)alarm_secs, (unsigned)actual_seconds);
    }

    ESP_LOGI(TAG, "Entering deep sleep WITH timer wakeup in %u seconds",
             (unsigned)actual_seconds);
    if (actual_seconds > 0) {
        esp_sleep_enable_timer_wakeup((uint64_t)actual_seconds * 1000000ULL);
    }
    // Button (EXT1) wake source'u zaten power_service_enter_deep_sleep
    // içinde axp2101_prepare_deep_sleep aşamasında konfigüre ediliyor.
    // Burada onu çağırarak aynı yolu yürürüz; timer config buraya eklendi.
    power_service_enter_deep_sleep();
    // Bu satıra ulaşılmaz.
}

// ─── v1.0.1 fix (Bug #4): Alarm wake flag accessors ──────────────────────────

bool power_service_is_alarm_wake(void)
{
    return s_wake_for_alarm;
}

bool power_service_consume_alarm_wake(void)
{
    bool was = s_wake_for_alarm;
    s_wake_for_alarm = false;
    return was;
}

bool power_service_is_sync_wake(void)
{
    return s_sync_wake_active;
}

// İç API — main.cpp'deki handle_wakeup_reason çağırır.
// Public API olmaması için header'da yok; extern "C" forward decl ile main
// dosyasından erişiyoruz.
extern "C" void power_service_mark_sync_wake(void)
{
    s_sync_wake_active = true;
}
