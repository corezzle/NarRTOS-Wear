/**
 * @file twai_driver.cpp
 * @brief ESP32-S3 dahili TWAI denetleyicisi (bkz. header). NarRTOS-Drive'dan taşındı.
 *
 *  - Varsayılan mod LISTEN-ONLY (2026-11-18): ne ACK ne hata frame'i; hız yanlış olsa bile hat
 *    bizi hissetmez. (NORMAL modda ACK alamayan gönderimler hatta hata frame'i üretir; bu, araç
 *    elektroniğini, örneğin göstergeleri etkileyebilir.) Gönderim yalnız `set can tx on` ile ve pasif dinlemede
 *    frame görüldükten (hız doğrulandıktan) sonra açılır; TEC 128'e dayanırsa TX kendini kapatır.
 *  - tx_queue_len = 4: yalnız komutla OBD-II sorgusu için (`can obd`, `can send`).
 *  - rx_queue_len = 64: 250 kbit/s yoğun hat ~2000 frame/sn; alıcı görev kendi
 *    çekirdeğinde ve yüksek öncelikte, kuyruk yalnız kısa tıkanmalar için.
 *  - Bus-off: hat arızasında denetleyici kendini kapatır; otomatik kurtarma başlatılır.
 *  - 2026-11-30: gönderim TEK ATIŞ (ss=1) — ACK gelmezse frame bir kez başarısız
 *    olur (TEC +8, araca tek hata frame'i). Eskiden denetleyici başarısız frame'i kendiliğinden
 *    ~30 kez tekrarlayıp birkaç ms'de bus-off oluyordu. TX koruması (TEC>=128 / bus-off) artık
 *    kurtarma başlatmadan sürücüyü güvenli sırayla kapatıp listen-only kurar; eskiden kurtarma
 *    sürerken uninstall başarısız olup sürücü yarım kalıyordu (twai=yok, INVALID_STATE).
 *    Durum, gönderim sonrası ve TEC koruması 200 ms'de bir denetlenir (yoğun hatta da).
 *  - Filtre yok: hangi PGN'lerin ilgilendiği sunucuda belli olur; cihazda süzmek bilgi atmaktır.
 */
#include "twai_driver.h"
#include "../../services/can_service.h"

#if defined(TRACKER_FEATURES) && ENABLE_CAN

#include "../display/co5300_driver.h"     /* co5300_is_ready(): GPIO 4-7 ekran QSPI hatları */
#include <driver/twai.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include <stdio.h>
#include <string.h>

/* NAR tasmasında dışarı verilen padler ekranın QSPI veri hatları (D0-D3 = GPIO 4-7). Ekran
 * takılı değil ama sürücü boot'ta bu pinleri kurar; TWAI'nin pinleri ekran init'i BİTTİKTEN
 * sonra devralması gerekir (piezo GPIO6 ile aynı kalıp). gpio_reset_pin() SPI'nin matris
 * çıkışını koparır; flush'lar artık bu iki pini süremez. */
#define CAN_SHARES_DISPLAY_PIN ((PIN_CAN_TX >= 4 && PIN_CAN_TX <= 7) || (PIN_CAN_RX >= 4 && PIN_CAN_RX <= 7))

static const char* TAG = "twai";
static bool         s_running = false;
static bool         s_booting = false;
static uint32_t     s_kbps    = CAN_BITRATE_DEFAULT_KBPS;
static TaskHandle_t s_task    = NULL;
static bool         s_tx_on   = false;   /* false = LISTEN_ONLY (varsayılan), true = NORMAL (gönderim açık) */
static uint32_t     s_koruma  = 0;       /* TX koruması kaç kez devreye girdi (get can) */

#define TWAI_TX_ALERTS (TWAI_ALERT_TX_SUCCESS | TWAI_ALERT_TX_FAILED)

static twai_timing_config_t timing_for(uint32_t kbps)
{
    switch (kbps) {
        case 125:  { twai_timing_config_t t = TWAI_TIMING_CONFIG_125KBITS();  return t; }
        case 500:  { twai_timing_config_t t = TWAI_TIMING_CONFIG_500KBITS();  return t; }
        case 1000: { twai_timing_config_t t = TWAI_TIMING_CONFIG_1MBITS();    return t; }
        default:   { twai_timing_config_t t = TWAI_TIMING_CONFIG_250KBITS();  return t; }
    }
}

static void twai_rx_task(void* arg)
{
    (void)arg;
    int64_t son_kontrol = 0;
    for (;;) {
        twai_message_t msg;
        esp_err_t err = twai_receive(&msg, pdMS_TO_TICKS(200));
        if (err == ESP_OK) {
            if (!msg.rtr)   /* uzaktan istek frame'inde veri yok */
                can_service_ingest(msg.identifier, msg.extd, msg.data, msg.data_length_code);
        } else if (err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "twai_receive: %s", esp_err_to_name(err));
        }
        /* Durum denetimi 200 ms'de bir — yoğun hatta receive hiç zaman aşımına düşmese de. */
        int64_t simdi = esp_timer_get_time();
        if (simdi - son_kontrol < 200000) continue;
        son_kontrol = simdi;
        twai_status_info_t st;
        if (twai_get_status_info(&st) != ESP_OK) continue;
        bool kotu = st.state == TWAI_STATE_BUS_OFF || st.state == TWAI_STATE_RECOVERING || st.tx_error_counter >= 128;
        if (s_tx_on && kotu) {
            /* TX koruması: kurtarma BAŞLATMADAN sürücüyü kapatıp listen-only kur (twai_teardown). */
            ESP_LOGW(TAG, "TEC=%lu durum=%d: hat gonderimi onaylamiyor, TX kapatilip listen-only'ye donuluyor",
                     (unsigned long)st.tx_error_counter, (int)st.state);
            s_koruma++;
            can_twai_set_tx(false);   /* sürücüyü yeniden kurar ve YENİ alıcı görev açar */
            vTaskDelete(NULL);        /* bu (eski) görev biter */
        }
        if (st.state == TWAI_STATE_BUS_OFF) {   /* listen-only'de beklenmez; yine de takılı kalmasın */
            ESP_LOGW(TAG, "bus-off - kurtarma baslatiliyor");
            twai_initiate_recovery();
        } else if (st.state == TWAI_STATE_STOPPED) {   /* kurtarma bitti: denetleyici durmuş bekler */
            ESP_LOGI(TAG, "kurtarma bitti, yeniden baslatiliyor");
            twai_start();
        }
    }
}

/* Sürücüyü güvenli sırayla kaldır. twai_driver_uninstall yalnız STOPPED ya da BUS_OFF durumunda
 * çalışır: RUNNING ise önce durdurulur, RECOVERING ise kurtarmanın bitmesi (STOPPED) beklenir. */
static esp_err_t twai_teardown(void)
{
    twai_status_info_t st;
    if (twai_get_status_info(&st) == ESP_OK) {
        if (st.state == TWAI_STATE_RUNNING) twai_stop();
        for (int i = 0; i < 50 && twai_get_status_info(&st) == ESP_OK && st.state == TWAI_STATE_RECOVERING; i++)
            vTaskDelay(pdMS_TO_TICKS(10));
    }
    esp_err_t e = twai_driver_uninstall();
    if (e != ESP_OK) {
        /* Son çare: kurtarma takıldıysa durdurmayı dene, sonra yeniden kaldır. */
        twai_stop();
        e = twai_driver_uninstall();
    }
    if (e != ESP_OK) ESP_LOGE(TAG, "surucu kaldirilamadi: %s (karti yeniden baslatin)", esp_err_to_name(e));
    return e;
}

static esp_err_t twai_install_mod(uint32_t kbps, twai_mode_t mod, bool gorev)
{
    if (s_running) return ESP_OK;
    /* Pinleri sıfırla: ekran SPI'sinin GPIO matrisindeki çıkış bağlantısı koparılır (TX'i
     * TWAI zaten üstüne yazar; RX için bu şart, yoksa her LVGL flush RX'e çöp basar). */
    gpio_reset_pin((gpio_num_t)PIN_CAN_TX);
    gpio_reset_pin((gpio_num_t)PIN_CAN_RX);
#if PIN_CAN_STBY >= 0
    gpio_reset_pin((gpio_num_t)PIN_CAN_STBY);
    gpio_set_direction((gpio_num_t)PIN_CAN_STBY, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)PIN_CAN_STBY, 0);    /* transceiver aktif (STBY=LOW) */
#endif
    twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT((gpio_num_t)PIN_CAN_TX, (gpio_num_t)PIN_CAN_RX,
                                                          mod);
    g.tx_queue_len = mod == TWAI_MODE_LISTEN_ONLY ? 0 : 4;   /* gönderim yalnız TX açıkken (can obd / can send) */
    g.alerts_enabled = TWAI_TX_ALERTS;    /* can_twai_send gönderim sonucunu bekler */
    g.rx_queue_len = 64;
    twai_timing_config_t t = timing_for(kbps);
    twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
    esp_err_t err = twai_driver_install(&g, &t, &f);
    if (err != ESP_OK) { ESP_LOGE(TAG, "driver_install: %s", esp_err_to_name(err)); return err; }
    err = twai_start();
    if (err != ESP_OK) { ESP_LOGE(TAG, "twai_start: %s", esp_err_to_name(err)); twai_driver_uninstall(); return err; }
    if (!gorev) { s_running = true; return ESP_OK; }      /* selftest: alıcı görev yok, frame'i kendisi okur */
    if (xTaskCreatePinnedToCore(twai_rx_task, "twai_rx", 3072, NULL, CAN_TASK_PRIORITY, &s_task, CAN_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "alici gorev olusturulamadi"); twai_stop(); twai_driver_uninstall(); return ESP_FAIL;
    }
    s_running = true;
    ESP_LOGI(TAG, "init OK (%lu kbit/s, %s, tx=%d rx=%d%s)", (unsigned long)kbps,
             s_tx_on ? "NORMAL: gonderim acik" : "LISTEN-ONLY: hatta gorunmez", PIN_CAN_TX, PIN_CAN_RX,
             CAN_SHARES_DISPLAY_PIN ? ", ekran D-hatlari devralindi" : "");
    return ESP_OK;
}

static esp_err_t twai_install(uint32_t kbps)
{
    return twai_install_mod(kbps, s_tx_on ? TWAI_MODE_NORMAL : TWAI_MODE_LISTEN_ONLY, true);
}

static void twai_boot_task(void* arg)
{
    (void)arg;
#if CAN_SHARES_DISPLAY_PIN
    /* Ekran init'ini bekle (UI task, Core 0). En fazla 20 sn; sonra yine kur. */
    for (int i = 0; i < 200 && !co5300_is_ready(); i++) vTaskDelay(pdMS_TO_TICKS(100));
    if (!co5300_is_ready()) ESP_LOGW(TAG, "ekran init bekleme asildi, pinler yine de devraliniyor");
    vTaskDelay(pdMS_TO_TICKS(200));
#endif
    esp_err_t e = twai_install(s_kbps);
    if (e != ESP_OK) ESP_LOGE(TAG, "baslatilamadi: %s", esp_err_to_name(e));
    s_booting = false;
    vTaskDelete(NULL);
}

esp_err_t can_twai_start(uint32_t kbps)
{
    if (s_running || s_booting) return ESP_OK;
    if (PIN_CAN_TX < 0 || PIN_CAN_RX < 0) {
        ESP_LOGE(TAG, "PIN_CAN_TX/RX tanimsiz - build flag ile verin");
        return ESP_ERR_INVALID_STATE;
    }
    s_kbps = kbps; s_booting = true;
    /* Kurulum ayrı görevde: ekran paylaşımı varsa init'i bekler, yoksa hemen kurar. */
    if (xTaskCreatePinnedToCore(twai_boot_task, "twai_boot", 3072, NULL, CAN_TASK_PRIORITY, NULL, CAN_TASK_CORE) != pdPASS) {
        s_booting = false; return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t can_twai_stop(void)
{
    if (!s_running) return ESP_OK;
    if (s_task) { vTaskDelete(s_task); s_task = NULL; }
    s_booting = false;
    esp_err_t e = twai_teardown(); s_running = false;
    return e;
}

bool can_twai_running(void) { return s_running; }

bool can_twai_tx_enabled(void) { return s_tx_on; }

esp_err_t can_twai_set_tx(bool on)
{
    if (on == s_tx_on && s_running) return ESP_OK;
    s_tx_on = on;
    if (s_booting) return ESP_OK;             /* henüz kurulmadı; kurulurken bu mod kullanılır */
    if (!s_running) return twai_install(s_kbps);   /* önceki kurulum başarısızdı: yeniden dene */
    /* Mod değişimi sürücünün yeniden kurulmasını ister. Alıcı görevi sürücü işaretçilerini
     * kullandığı için önce o durdurulur. */
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    if (s_task && s_task != me) { vTaskDelete(s_task); s_task = NULL; }
    esp_err_t d = twai_teardown(); s_running = false;
    if (s_task == me) s_task = NULL;           /* kendi görevimizden çağrıldı (TEC koruması) */
    if (d != ESP_OK) return d;
    esp_err_t e = twai_install(s_kbps);
    if (e != ESP_OK) ESP_LOGE(TAG, "mod degisimi sonrasi kurulamadi: %s", esp_err_to_name(e));
    return e;
}

esp_err_t can_twai_restart(uint32_t kbps)
{
    /* Hız taraması için: TX kapalı (listen-only) olarak yeniden kur. Alıcı görev yeniden açılır. */
    s_tx_on = false; s_kbps = kbps;
    if (s_running) {
        if (s_task) { vTaskDelete(s_task); s_task = NULL; }
        esp_err_t d = twai_teardown(); s_running = false;
        if (d != ESP_OK) return d;
    }
    return twai_install(kbps);
}

uint32_t can_twai_bitrate(void) { return s_kbps; }

esp_err_t can_twai_send(uint32_t id, bool ext, const uint8_t* data, uint8_t dlc)
{
    if (!s_running) return ESP_ERR_INVALID_STATE;
    if (!s_tx_on) { ESP_LOGW(TAG, "gonderim kapali (listen-only); once `set can tx on`"); return ESP_ERR_NOT_ALLOWED; }
    twai_status_info_t st = {};
    if (twai_get_status_info(&st) != ESP_OK || st.state != TWAI_STATE_RUNNING) return ESP_ERR_INVALID_STATE;
    if (st.tx_error_counter >= 96) {
        twai_clear_transmit_queue();
        ESP_LOGW(TAG, "TEC=%lu, gonderim reddedildi (hat bizi onaylamiyor)", (unsigned long)st.tx_error_counter);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (dlc > 8 || (!ext && id > 0x7FF) || id > 0x1FFFFFFFUL) return ESP_ERR_INVALID_ARG;
    twai_message_t m = {};
    m.identifier = id; m.extd = ext ? 1 : 0; m.data_length_code = dlc;
    m.ss = 1;                         /* tek atış: ACK yoksa tekrar yok (araca tek hata frame'i) */
    for (uint8_t i = 0; i < dlc; i++) m.data[i] = data[i];
    uint32_t a = 0;
    twai_read_alerts(&a, 0);          /* eski uyarıları temizle */
    esp_err_t e = twai_transmit(&m, pdMS_TO_TICKS(200));
    if (e != ESP_OK) { ESP_LOGW(TAG, "transmit: %s", esp_err_to_name(e)); return e; }
    /* Sonucu bekle: hat frame'i onayladı mı (ACK)? */
    int64_t son = esp_timer_get_time() + 300000;
    while (esp_timer_get_time() < son) {
        if (twai_read_alerts(&a, pdMS_TO_TICKS(50)) != ESP_OK) continue;
        if (a & TWAI_ALERT_TX_SUCCESS) return ESP_OK;
        if (a & TWAI_ALERT_TX_FAILED) { ESP_LOGW(TAG, "gonderim hatta onaylanmadi (ACK yok / bit hatasi)"); return ESP_ERR_INVALID_RESPONSE; }
    }
    return ESP_ERR_TIMEOUT;
}

uint32_t can_twai_koruma_sayisi(void) { return s_koruma; }

/* Masa testi: NO_ACK + kendi frame'ini alma. Gönderilen bitler alıcı-vericiden geçip RX'e dönmezse
 * (çip bekleme/sessiz kipte, TX hattı kopuk) bit hatası olur. Araç hattına bağlıyken YAPILMAZ:
 * son 3 sn'de frame görüldüyse reddedilir (NO_ACK modunda araç hattına gerçek frame basılır). */
esp_err_t can_twai_selftest(char* out, size_t cap)
{
    if (!out || !cap) return ESP_ERR_INVALID_ARG;
    if (!s_running) { snprintf(out, cap, "TWAI calismiyor"); return ESP_ERR_INVALID_STATE; }
    static can_frame_t son[1];
    if (can_service_snapshot(son, 1) == 1 && esp_timer_get_time() - son[0].last_us < 3000000) {
        snprintf(out, cap, "hatta frame var (son 3 sn): arac hattina bagli gorunuyor, selftest yapilmaz. Kabloyu aractan ayirin.");
        return ESP_ERR_NOT_ALLOWED;
    }
    bool eski_tx = s_tx_on;
    if (s_task) { vTaskDelete(s_task); s_task = NULL; }
    esp_err_t e = twai_teardown(); s_running = false;
    if (e != ESP_OK) { snprintf(out, cap, "surucu kaldirilamadi: %s", esp_err_to_name(e)); return e; }
    e = twai_install_mod(s_kbps, TWAI_MODE_NO_ACK, false);
    if (e != ESP_OK) { snprintf(out, cap, "test modu kurulamadi: %s", esp_err_to_name(e)); s_tx_on = false; twai_install(s_kbps); return e; }

    twai_message_t m = {};
    m.identifier = 0x7F0; m.data_length_code = 8; m.self = 1; m.ss = 1;
    const uint8_t desen[8] = { 0x4E, 0x41, 0x52, 0x55, 0xAA, 0x00, 0xFF, 0x5A };   /* "NARU" + değişken bitler */
    for (int i = 0; i < 8; i++) m.data[i] = desen[i];
    uint32_t a = 0; twai_read_alerts(&a, 0);
    bool gonderildi = false, basarisiz = false, geldi = false;
    e = twai_transmit(&m, pdMS_TO_TICKS(200));
    if (e == ESP_OK) {
        int64_t son_t = esp_timer_get_time() + 500000;
        while (esp_timer_get_time() < son_t && !gonderildi && !basarisiz)
            if (twai_read_alerts(&a, pdMS_TO_TICKS(50)) == ESP_OK) {
                gonderildi = a & TWAI_ALERT_TX_SUCCESS; basarisiz = a & TWAI_ALERT_TX_FAILED;
            }
        twai_message_t r;
        while (twai_receive(&r, pdMS_TO_TICKS(100)) == ESP_OK)
            if (r.identifier == 0x7F0 && r.data_length_code == 8 && memcmp(r.data, desen, 8) == 0) { geldi = true; break; }
    }
    twai_status_info_t st = {}; twai_get_status_info(&st);

    /* Eski hâle dön: listen-only (gönderim açık idiyse yine açık) */
    twai_teardown(); s_running = false; s_tx_on = eski_tx;
    esp_err_t g = twai_install(s_kbps);

    if (e != ESP_OK) snprintf(out, cap, "FAIL: frame kuyruga alinamadi (%s)", esp_err_to_name(e));
    else if (gonderildi && geldi)
        snprintf(out, cap, "PASS: TX ve RX yolu calisiyor (alici-verici aktif, bus_err=%lu)", (unsigned long)st.bus_error_count);
    else
        snprintf(out, cap, "FAIL: gonderilen bitler hatta gorunmuyor (bus_err=%lu, tx_err=%lu). Alici-verici bekleme/sessiz kipte "
                 "olabilir (SN65HVD230 Rs/8. ayak GND olmali) ya da kart pad%d -> cipin TXD hatti kopuk",
                 (unsigned long)st.bus_error_count, (unsigned long)st.tx_error_counter, PIN_CAN_TX);
    if (g != ESP_OK) { size_t n = strlen(out); snprintf(out + n, cap - n, " | UYARI: listen-only yeniden kurulamadi (%s)", esp_err_to_name(g)); }
    return (e == ESP_OK && gonderildi && geldi) ? ESP_OK : ESP_FAIL;
}

esp_err_t can_twai_counters(can_twai_counters_t* out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    if (!s_running) return ESP_ERR_INVALID_STATE;
    twai_status_info_t st;
    esp_err_t e = twai_get_status_info(&st);
    if (e != ESP_OK) return e;
    out->tx_err = st.tx_error_counter; out->rx_err = st.rx_error_counter;
    out->tx_failed = st.tx_failed_count; out->rx_missed = st.rx_missed_count;
    out->bus_err = st.bus_error_count; out->arb_lost = st.arb_lost_count;
    out->tx_queued = st.msgs_to_tx;
    return ESP_OK;
}

int can_twai_bus_state(void)
{
    if (!s_running) return -1;
    twai_status_info_t st;
    if (twai_get_status_info(&st) != ESP_OK) return -1;
    switch (st.state) {
        case TWAI_STATE_STOPPED:    return 0;
        case TWAI_STATE_RUNNING:    return 1;
        case TWAI_STATE_BUS_OFF:    return 2;
        case TWAI_STATE_RECOVERING: return 3;
        default:                    return -1;
    }
}

#else   /* ENABLE_CAN == 0 ya da tracker yok — donanım yok, servis `can inject` ile beslenir */

esp_err_t can_twai_start(uint32_t kbps) { (void)kbps; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t can_twai_stop(void)           { return ESP_OK; }
bool      can_twai_running(void)        { return false; }
int       can_twai_bus_state(void)      { return -1; }
esp_err_t can_twai_send(uint32_t id, bool ext, const uint8_t* data, uint8_t dlc)
{ (void)id; (void)ext; (void)data; (void)dlc; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t can_twai_counters(can_twai_counters_t* out) { (void)out; return ESP_ERR_INVALID_STATE; }
bool      can_twai_tx_enabled(void)     { return false; }
esp_err_t can_twai_set_tx(bool on)      { (void)on; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t can_twai_restart(uint32_t kbps) { (void)kbps; return ESP_ERR_NOT_SUPPORTED; }
uint32_t  can_twai_bitrate(void)        { return 0; }
uint32_t  can_twai_koruma_sayisi(void)  { return 0; }
esp_err_t can_twai_selftest(char* out, size_t cap) { if (out && cap) out[0] = 0; return ESP_ERR_NOT_SUPPORTED; }

#endif
