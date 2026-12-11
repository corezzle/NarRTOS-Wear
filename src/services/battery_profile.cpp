/**
 * @file battery_profile.cpp
 * @brief Pil profili. Bkz. battery_profile.h.
 */
#include "battery_profile.h"
#include "power_service.h"
#include "ble_service.h"
#include "workout_detect.h"
#include "mqtt_service.h"
#include "location_service.h"
#include "wifi_service.h"
#include <esp_log.h>
#include <nvs.h>

static const char* TAG = "BatProf";

/* 2026-12-06 (kullanıcı): gündüz parlaklığı her profilde 200 (dışarıda okunurluk; 100 okunmuyordu, test 9'da elle 203).
 * Gece (21:00-07:00, power_service gece kuralı) ekran en çok 60 ile açılır: profiller gündüz değerini taşır. */
static const bat_profile_cfg_t k_cfg[BP_COUNT] = {
    /* name          desc                                  dim    off   br  ble lat touch  wrist poll */
    { "Performans",  "Parlak, dokununca a\xC3\xA7\xC4\xB1l\xC4\xB1r", 10000, 15000, 205,  0, 0, false, true, 250 },
    { "Dengeli",     "Bilek kald\xC4\xB1r\xC4\xB1nca a\xC3\xA7\xC4\xB1l\xC4\xB1r", 6000, 10000, 200, 150, 0, true,  true, 250 },
    { "Uzun",        "K\xC4\xB1sa ekran s\xC3\xBCresi", 4000,  6000, 200, 300, 0, true,  true, 250 },
    { "Maksimum",    "Yaln\xC4\xB1z tu\xC5\x9F ve uyar\xC4\xB1lar", 3000,  5000, 200, 500, 2, true,  false, 500 },
};

static bat_profile_t s_prof = BP_MAX;

/* ── Akım modeli: pil testi 9 ölçümüyle kalibre (2026-12-06; docs/pil-raporlari/2026-12-06-test9/RAPOR.md) ──
 * Ölçülen (test 9, Uzun, parlaklık 203, 6,93 sa): ortalama ~9,5 mA; ekran %12,6 açık, 45,6 açılış/sa (bilek %81),
 * açılış başına 8,5 sn (kapanma 6 sn + 2,5 sn etkileşim); ekran kapalıyken %10 uyanık (BLE olayı 7,8 ms APB kilidi
 * + IMU kesme fırtınası); bilek dışı açılışlar (tuş + bildirim + dokunma) 8,5/sa.
 * Ayrıştırma (RAPOR §3d, gösterge ±%20-30): ekran açık ~45 mA @203, uyanık ~30 mA, hafif uyku ~1,2 mA.
 * Bilek kaldırma düzeltmesi (bekleme 400 ms, sıkı eşikler) test 9'dan SONRA geldi: bilekli profillerde açılış hızı
 * ve uyanık payı burada test 9 değeriyle (düzeltme öncesi, kötü durum) alınır; test 10 ölçünce güncellenir.
 * Gün: 07-21 gündüz (profil parlaklığı), 21-23 akşam ve 23-07 uyku gece parlaklığıyla (en çok 60).
 * VARSAYIM (ölçülmedi, test 10'da gece ölçülecek): uykuda bilekli 5 açılış/sa, bileksiz 0,5/sa; bilek kapalıyken
 * BLE dışı uyanık pay %2. */
#define BM_ON_BASE_MA     21.8f   /* 30 + 40·b modeli test 9'daki 45 mA @203'e ölçeklendi (×0,728) */
#define BM_ON_PANEL_MA    29.1f
#define BM_AWAKE_MA       30.0f
#define BM_SLEEP_MA        1.2f
#define BM_TOUCH_SCAN_MA   0.5f
#define BM_BLE_LOCK_MS     7.8f   /* ölçüldü (test 9) */
#define BM_BLE_LOCK_MAX    0.159f /* 30 ms aralıkta ölçülen kilit payı */
#define BM_WAKE_WRIST_H   45.6f   /* ölçüldü (test 9, bilek düzeltmesi öncesi) */
/* 2026-12-10 test 10a (27:8c, Maksimum, 2,33 sa pilde, BLE bağlı): ort. 15,4 mA; ekran 440 sn (%5) açık; uyanma tuş 16 +
 * bildirim 11 = 11,6/sa; işlemci uykuda %70; Wi-Fi güç kilidi %13 (MQTT'nin konum kapalıyken 30 sn'de bir bağlanma
 * denemesi, düzeltildi). Ayrıştırma: ekran 440 sn × 44,6 mA → ekran kapalı ort. 13,8 mA; Wi-Fi %13 × ~90 mA ≈ 11,7 mA
 * → kalan ≈ 2,1 mA. Modelin Maksimum ekran kapalı değeri 1,9 mA: TABAN DOĞRULANDI (±0,5 mA, tek ölçüm).
 * Bilek dışı uyanma: test 9 (59 / 6,93 sa) + 10a (27 / 2,33 sa) birleşik = 86 / 9,26 sa = 9,3/sa. */
#define BM_WAKE_OTHER_H    9.3f   /* ölçüldü (test 9 + 10a birleşik) */
#define BM_WAKE_SLEEP_WR   5.0f   /* varsayım */
#define BM_WAKE_SLEEP_NO   0.5f   /* varsayım */
#define BM_AWAKE_WRIST     0.074f /* ölçüldü (test 9: %10 uyanık − %2,6 BLE) */
#define BM_AWAKE_NOWRIST   0.02f  /* varsayım */
#define BM_EXTRA_ON_S      2.5f   /* ölçüldü (test 9: 8,5 sn − 6 sn kapanma) — bilek kaldırmayla açılış */
/* 2026-12-10 test 10a: tuş / bildirimle bilerek açılan ekran daha uzun bakılıyor: 440 sn / 27 açılış = 16,3 sn
 * − 5 sn kapanma = 11,3 sn etkileşim. Bileksiz profillerde (Maksimum) tüm açılışlar bu türden. Tek oturum (n = 27);
 * gece / uzun testte güncellenecek. */
#define BM_EXTRA_ON_OTHER_S 11.3f
#define BM_NIGHT_BRIGHT    60

static float on_ma(uint8_t b) { return BM_ON_BASE_MA + BM_ON_PANEL_MA * (b / 255.0f); }

/* 2026-12-08 kullanıcı: "ekranın açık kalma süresini Battery'de ayarlayabilmem lazım; pil ömrüne etkisi otomatik
 * değişmeli". 0 = profilin kendi süresi; değilse saniye (karartma ~2/3'ünde). Model ve uygulama bu değeri kullanır. */
static uint16_t s_off_s = 0;
static bat_profile_cfg_t etkin(const bat_profile_cfg_t* c)
{
    bat_profile_cfg_t e = *c;
    if (s_off_s) { e.off_ms = (uint32_t)s_off_s * 1000u; e.dim_ms = e.off_ms * 2u / 3u; }
    return e;
}

/* Model: ekran kapalıyken ortalama akım (mA) */
static float model_off_ma(const bat_profile_cfg_t* c)
{
    const float itvl = c->ble_itvl_ms ? c->ble_itvl_ms : 30.0f;
    float ble = BM_BLE_LOCK_MS / (itvl * (c->ble_latency + 1));
    if (ble > BM_BLE_LOCK_MAX) ble = BM_BLE_LOCK_MAX;
    const float awake = ble + (c->wrist_raise ? BM_AWAKE_WRIST : BM_AWAKE_NOWRIST);
    return awake * BM_AWAKE_MA + (1.0f - awake) * BM_SLEEP_MA;
}

/* 2026-12-09 (kullanıcı: "pil ömrünü açık uygulamalara göre güncelle"): MQTT açıkken Wi-Fi sürekli bağlı, işlemci
 * ekran kapalıyken de az uyuyabiliyor (cihaz: %13). Ek akım = ölçülen ekran kapalı akım − modeldeki; ölçüm yoksa
 * TAHMİN (Wi-Fi STA bağlı, hafif uyku çoğunlukla engelli varsayımı). */
#define BM_MQTT_TAHMIN_MA 15.0f
/* 2026-12-10: MQTT açık ama Wi-Fi bağlı değil (ağ menzilde yok). Düzeltmeden önce ölçülen 11,9 mA (30 sn'de bir 15 sn
 * deneme, test 10a); düzeltmeyle aralık 15 dk'ya kadar uzar → ~15 sn / 900 sn × ~90 mA ≈ 1,5 mA + uyanma payı (TAHMİN). */
#define BM_MQTT_ARAMA_MA   1.6f
static float mqtt_ek_ma(const bat_profile_cfg_t* c)
{
    /* MQTT yalnız konum açık ve Wi-Fi tercihi açıkken çalışır (mqtt_service manager_task) */
    if (!mqtt_service_enabled() || !location_enabled() || !wifi_service_get_user_preference()) return 0.0f;
    if (!mqtt_service_connected() && !wifi_service_is_connected()) return BM_MQTT_ARAMA_MA;
    bool m = false;
    const float s = power_service_kapali_uyku(&m);
    if (s < 0.0f || !m) return BM_MQTT_TAHMIN_MA;
    const float olculen = s * BM_SLEEP_MA + (1.0f - s) * BM_AWAKE_MA;
    const float ek = (olculen - model_off_ma(c)) * 0.95f;   /* ekran kapalı pay günün ~%95'i */
    return ek > 0.0f ? ek : 0.0f;
}

/* Günlük mAh. */
static float day_mah_ham(const bat_profile_cfg_t* c);
static float day_mah(const bat_profile_cfg_t* c) { const bat_profile_cfg_t e = etkin(c); return day_mah_ham(&e); }
static float day_mah_ham(const bat_profile_cfg_t* c)
{
    const float per_wake_s = c->off_ms / 1000.0f + (c->wrist_raise ? BM_EXTRA_ON_S : BM_EXTRA_ON_OTHER_S);
    const float rate_awake = c->wrist_raise ? BM_WAKE_WRIST_H : BM_WAKE_OTHER_H;
    const float rate_sleep = c->wrist_raise ? BM_WAKE_SLEEP_WR : BM_WAKE_SLEEP_NO;
    const uint8_t b_night  = c->brightness < BM_NIGHT_BRIGHT ? c->brightness : BM_NIGHT_BRIGHT;
    const float on_day_s   = 14.0f * rate_awake * per_wake_s;
    const float on_night_s = (2.0f * rate_awake + 8.0f * rate_sleep) * per_wake_s;
    const float screen_mah = (on_day_s * on_ma(c->brightness) + on_night_s * on_ma(b_night)) / 3600.0f;
    const float off_h      = 24.0f - (on_day_s + on_night_s) / 3600.0f;
    const float itvl       = c->ble_itvl_ms ? c->ble_itvl_ms : 30.0f;
    float ble = BM_BLE_LOCK_MS / (itvl * (c->ble_latency + 1));
    if (ble > BM_BLE_LOCK_MAX) ble = BM_BLE_LOCK_MAX;
    const float awake = ble + (c->wrist_raise ? BM_AWAKE_WRIST : BM_AWAKE_NOWRIST);
    const float off_ma = awake * BM_AWAKE_MA + (1.0f - awake) * BM_SLEEP_MA + ((c->touch_sleep && !power_service_tap_wake()) ? 0.0f : BM_TOUCH_SCAN_MA);
    return screen_mah + off_h * off_ma;
}

/* 2026-12-07: açık Workout algılayıcılarının ek akımı (kürek, sürüş/DADA; workout_detect.h, TAHMİN, ölçülünce
 * güncellenecek). Ekran kapalıyken çalışan bir yük ve ekran kapalı pay günün ~%95'i → 24 saatlik ortalamaya doğrudan
 * eklenir (profilden bağımsız). Algılayıcı ayarı değişince Ayarlar > Battery ve `pil profil` yeni değeri gösterir. */
float battery_profile_avg_ma(bat_profile_t p)
{
    /* 2026-12-07: Wi-Fi oda bulma açıksa ayarının ek akımı (location_service.cpp; TAHMİN, tarama süresi ölçülünce
     * ölçülen süreyle) — ekran kapalıyken de çalışır, 24 saatlik ortalamaya doğrudan eklenir. */
    const bat_profile_cfg_t e = etkin(&k_cfg[p < BP_COUNT ? p : BP_BALANCED]);
    return day_mah(&k_cfg[p < BP_COUNT ? p : BP_BALANCED]) / 24.0f + workout_detect_extra_ma() + location_extra_ma() +
           mqtt_ek_ma(&e);
}

float battery_profile_full_days(bat_profile_t p)
{
    return (BATT_CAPACITY_MAH_NOMINAL * 0.9f) / battery_profile_avg_ma(p) / 24.0f;
}

const bat_profile_cfg_t* battery_profile_cfg(bat_profile_t p) { return &k_cfg[p < BP_COUNT ? p : BP_BALANCED]; }
bat_profile_t            battery_profile_get(void)           { return s_prof; }

static void apply(bat_profile_t p, bool set_brightness)
{
    const bat_profile_cfg_t ec = etkin(&k_cfg[p]);
    const bat_profile_cfg_t* c = &ec;
    power_service_set_profile(c->dim_ms, c->off_ms, c->touch_sleep, c->wrist_raise, c->sensor_poll_ms);
    /* Parlaklık yalnız profil seçilince ayarlanır; sonra kullanıcı Brightness'tan değiştirebilir (açılışta
     * kayıtlı parlaklık korunur). */
    if (set_brightness) power_service_set_brightness(c->brightness);
    ble_service_set_lp_params(c->ble_itvl_ms, c->ble_latency);
    ESP_LOGI(TAG, "profil %s: karartma %lu ms, kapanma %lu ms, parlaklik %u, BLE %u ms/%u, ~%.1f mA, ~%.1f gun",
             c->name, (unsigned long)c->dim_ms, (unsigned long)c->off_ms, c->brightness, c->ble_itvl_ms,
             c->ble_latency, battery_profile_avg_ma(p), battery_profile_full_days(p));
}

void battery_profile_set(bat_profile_t p)
{
    if (p >= BP_COUNT) return;
    s_prof = p;
    apply(p, true);
    nvs_handle_t h;
    if (nvs_open("batprof", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "p", (uint8_t)p); nvs_commit(h); nvs_close(h); }
}

void battery_profile_init(void)
{
    /* 2026-12-09 (kullanıcı kararı, son): varsayılan Maksimum + Tap to Wake açık (power_service) + Screen Timeout Auto
     * (s_off_s 0) + konum kapalı (location_service). Aynı gün kısa süre Uzun denendi, geri alındı.
     * Seçilmiş profil NVS'te varsa o kullanılır. */
    uint8_t v = BP_MAX;
    nvs_handle_t h;
    if (nvs_open("batprof", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "p", &v); nvs_close(h); }
    s_prof = (v < BP_COUNT) ? (bat_profile_t)v : BP_MAX;
    if (nvs_open("batprof", NVS_READONLY, &h) == ESP_OK) { nvs_get_u16(h, "off", &s_off_s); nvs_close(h); }
    if (s_off_s > 600) s_off_s = 0;
    apply(s_prof, false);
}

uint16_t battery_profile_timeout_s(void) { return s_off_s; }
uint32_t battery_profile_effective_off_ms(void) { return etkin(&k_cfg[s_prof]).off_ms; }
void battery_profile_set_timeout_s(uint16_t s)
{
    s_off_s = s > 600 ? 600 : s;
    apply(s_prof, false);
    nvs_handle_t h;
    if (nvs_open("batprof", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u16(h, "off", s_off_s); nvs_commit(h); nvs_close(h); }
}
