/**
 * @file location_service.cpp
 * @brief Saatte Wi-Fi ile oda bulma (2026-12-07). Bkz. location_service.h, docs/wifi-konum-plani.md §12.
 *
 * ── Yöntem ve kaynaklar ──────────────────────────────────────────────────────────────────────────────────────────
 *  - Parmak izi + en yakın komşu (NNSS): RADAR, Bahl ve Padmanabhan 2000, IEEE INFOCOM,
 *    https://ieeexplore.ieee.org/document/832252 (plan §9'da doğrulandı). Konum başına birkaç taramanın ORTALAMASI
 *    tek örnekten belirgin iyi (RADAR) → kayıtta 5 tarama ortalanır. Yer başına tek vektör (ortalama), k = 1.
 *  - Sinyal temsili "powed": v = ((RSS − RMIN) / −RMIN)^β, β = e; görülmeyen AP → 0. Torres-Sospedra ve ark. 2015,
 *    Expert Systems with Applications 42(23):9263-9278, doi:10.1016/j.eswa.2015.08.013 (bibliyografya doğrulandı):
 *    ham dBm ile Öklid yerine doğrusal olmayan temsil ve başka uzaklıklar daha iyi sonuç veriyor. Formül ve β = e
 *    makalenin kendisinden değil, onu kullanan ikincil kaynaklardan (ör. Anagnostopoulos ve Kalousis 2019,
 *    arXiv:1908.06851) → "doğrulanacak". RMIN = −100 dBm bizim seçimimiz (ESP32 duyarlılık tabanına yakın; ölçülecek).
 *  - Olasılıksal puan (seçmeli, `konum ayar yontem olas`): Horus, Youssef ve Agrawala 2005, MobiSys, USENIX,
 *    s. 205-218, https://www.usenix.org/conference/mobisys2005/horus-wlan-location-determination-system — AP başına
 *    sinyal dağılımı, en büyük olabilirlik. Horus'un histogram / ilinti modeli yerine burada BİZİM sadeleştirmemiz:
 *    AP başına Gauss (ortalama, std; std tabanı 3 dB) × görülme olasılığı (Bernoulli). Sonsal = softmax (eşit önsel).
 *  - Eksik AP cezası: parmak izinde olup taramada görülmeyen AP RMIN sayılır (powed 0); taramada olup parmak izinde
 *    olmayan AP, yalnız parmak izinin en zayıf AP'sinden güçlüyse ceza (en güçlü K'ya girerdi). BİZİM seçimimiz.
 *  - "Unknown": en iyi yerin göreli uzaklığı d1 / |parmak izi| > LOC_REL_UNKNOWN ya da ortak AP < 2. Eşik ölçülecek.
 *  - Güven (kNN): pay = 1 − d1 / d2 (en iyi ile ikinci arası); tek yer varsa 1 − göreli uzaklık.
 *  - Histerezis: oda yalnız art arda 2 tarama aynı yeni sonucu verince değişir; aday çıkınca doğrulama taraması
 *    LOC_CONFIRM_S sonra (beklemek yerine). Bizim seçimimiz (oda düzeyi sistemlerde yaygın), ölçülecek.
 *
 * ── Güç (TAHMİN, kartta ölçülecek) ───────────────────────────────────────────────────────────────────────────────
 *  - Wi-Fi alma 88 mA: ESP32-S3 veri sayfası v2.2 Tablo 5-7 (plan §9, doğrulandı 2026-12-06).
 *  - Etkin taramada kanal başına en çok 120 ms: ESP-IDF 5.5 esp_wifi_types_generic.h
 *    WIFI_ACTIVE_SCAN_MAX_DEFAULT_TIME (BLE açıkken sürücü varsayılan süreyi kullanır).
 *  - Başlatma / durdurma + PHY ek süresi 0,25 sn: tahmin. Ölçülen tarama süresi (başlatma dahil) 3 taramadan sonra
 *    modelin yerine geçer (`konum` satırında "olculen").
 *  - Tarama başına: tüm 13 kanal ≈ (1,56 + 0,25) sn × 88 mA ≈ 159 mA·s (0,044 mAh); 3 kanal ≈ 54 mA·s (0,015 mAh).
 *  - Kapalıyken: tick ilk satırda döner, Wi-Fi hiç başlamaz → 0.
 *  - Açıkken ek uyanma YOK: güç görevinin mevcut 1 sn turunda birkaç karşılaştırma; tarama kısa ömürlü görevde
 *    (4 KB iç RAM yığın, iş bitince silinir). Wi-Fi her taramadan sonra esp_wifi_stop (Live dahil; bağlantı olmadan
 *    Wi-Fi'yi açık tutmanın kazancı yok, MQTT gelince Live bağlı kalacak: LOC_LIVE_KEEP_WIFI).
 */
#include "location_service.h"
#include "mqtt_service.h"
#include "wifi_service.h"
#include "konum_demo.h"
#include "card_paste_service.h"
#include "sensor_service.h"
#include "activity_service.h"
#include "battery_profile.h"
#include "ble_cmd_service.h"
#include "evlog.h"
#include "ui_service.h"
#include "fall_service.h"
#include "pwrkey_service.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <math.h>
#include <nvs.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char* TAG = "Konum";

/* ── parametreler (kaynak / durum yukarıda) ── */
#define LOC_RMIN_DBM        (-100.0f)   /* bizim seçimimiz, ölçülecek */
#define LOC_BETA            2.71828f    /* powed β = e (ikincil kaynak, doğrulanacak) */
#define LOC_REL_UNKNOWN     0.75f       /* ölçülecek */
#define LOC_MIN_COMMON      2           /* ortak AP en az */
#define LOC_HYST_N          2           /* art arda aynı sonuç */
#define LOC_CONFIRM_S       15          /* aday oda doğrulama taraması */
#define LOC_REC_SCANS       5           /* kayıt: tarama sayısı (RADAR: ortalama) */
#define LOC_REC_GAP_MS      2500        /* kayıt: taramalar arası */
#define LOC_SCAN_MAX        32          /* tarama başına en çok AP kaydı */
#define LOC_REC_TBL         48          /* kayıtta biriken farklı BSSID */
#define LOC_SIGMA_MIN_DB    3.0f        /* olasılıksal: std tabanı (ölçülecek) */
#define LOC_P_MIN           0.05f
#define LOC_P_MAX           0.95f
#define LOC_WIFI_MIN_FREE   (72 * 1024) /* Wi-Fi ilk kez başlarken gereken boş iç RAM (plan §11: ~40-58 KB alır) */
#define LOC_LIVE_KEEP_WIFI  0           /* MQTT gelince 1: Live'da Wi-Fi bağlı kalır */

#define LOC_I_RX_MA         88.0f       /* ESP32-S3 veri sayfası v2.2 Tablo 5-7 */
#define LOC_CH_S            0.120f      /* ESP-IDF varsayılan etkin tarama, kanal başına */
#define LOC_OVH_S           0.25f       /* tahmin */

/* Kullanım ayarları (plan §3a; tarama-yalnız). move_frac VARSAYIM (plan §3a hareket payları), pil tahmini için. */
static const loc_preset_info_t k_presets[LOC_PRESET_COUNT] = {
    { "Patient", "hasta",    60,  900, true,  0.10f },
    { "Staff",   "personel", 60,  300, true,  0.60f },
    { "Factory", "fabrika",  60,  600, true,  0.50f },
    { "Pet",     "evcil",   300, 1800, true,  0.30f },
    { "Live",    "anlik",    10,   10, false, 1.00f },
    { "Custom",  "ozel",     60,  600, true,  0.30f },
    /* 30 sn: yürüme ~1,3 m/sn → 30 sn'de ~40 m (yaklaşık bir bölüm/oda); tahliye / güvenlikte dakika altı tazelik
     * (plan §3a gerekçesi). Dururken 10 dk "hâlâ burada" (kullanıcı). Hareket payı fabrika ile aynı varsayım. */
    { "Factory 30s", "fabrika30", 30, 600, true, 0.50f },
};

typedef struct __attribute__((packed)) {
    uint8_t bssid[6];
    int8_t  mean;       /* dBm (görüldüğü taramaların ortalaması) */
    uint8_t std4;       /* std × 4 (dB) */
    uint8_t seen;       /* kaç taramada görüldü */
    uint8_t ch;
} loc_ap_t;

typedef struct {
    uint8_t  ver, n_ap, n_scans, rsv;
    uint32_t t_rec;
    char     name[LOC_NAME_MAX + 1];
    loc_ap_t ap[LOC_FP_AP];
} loc_place_t;

typedef struct __attribute__((packed)) {
    uint8_t  ver, en, preset, method;
    uint16_t cm, cs;
} loc_cfg_t;

#define NVS_NS "konum"

static bool              s_inited = false;
static SemaphoreHandle_t s_mx = NULL;
static loc_place_t*      s_pl = NULL;            /* PSRAM, LOC_MAX_PLACES */
static int               s_np = 0;
static loc_cfg_t         s_cfg = { 1, 0, LOC_PRESET_STAFF, LOC_METHOD_KNN, 60, 600 };
static uint16_t          s_mask = 0;             /* bilinen kanallar */

/* durum */
static volatile bool     s_busy = false;
static volatile int8_t   s_room = -1, s_cand = -2;
static volatile uint8_t  s_cand_n = 0;
static volatile float    s_room_conf = 0;
static int64_t           s_room_us = 0;
static int64_t           s_last_scan_us = 0;
static uint32_t          s_steps_at_scan = 0;
static volatile uint32_t s_scans = 0, s_skipped = 0;
static bool              s_skip_marked = false;
static loc_match_t       s_last;
static volatile bool     s_last_ok = false;
static uint32_t          s_ram_min = 0xFFFFFFFFu;
static uint32_t          s_scan_ms_sum = 0, s_scan_ms_n = 0;   /* ölçülen tarama süresi (başlatma dahil) */

/* kayıt */
typedef enum { JOB_AUTO = 0, JOB_NOW, JOB_RECORD } job_t;
static volatile int      s_rec_state = 0, s_rec_done = 0, s_rec_idx = -1;
static char              s_rec_name[LOC_NAME_MAX + 1];
static int               s_rec_replace = -1;

static void lock(void)   { if (s_mx) xSemaphoreTake(s_mx, portMAX_DELAY); }
static void unlock(void) { if (s_mx) xSemaphoreGive(s_mx); }

static inline float powed(float rss)
{
    if (rss <= LOC_RMIN_DBM) return 0.0f;
    return powf((rss - LOC_RMIN_DBM) / -LOC_RMIN_DBM, LOC_BETA);
}

/* ── kalıcılık ───────────────────────────────────────────────────────────────────────────────────────────────── */
static void save_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "cfg", &s_cfg, sizeof s_cfg);
    nvs_commit(h); nvs_close(h);
}

static void save_places_from(int first)   /* yalnız değişen ve sonraki anahtarlar (seyrek: kayıt / silme / ad) */
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    char k[16];
    for (int i = first; i < s_np; i++) { snprintf(k, sizeof k, "p%02d", i); nvs_set_blob(h, k, &s_pl[i], sizeof(loc_place_t)); }
    for (int i = s_np; i < LOC_MAX_PLACES; i++) { snprintf(k, sizeof k, "p%02d", i); nvs_erase_key(h, k); }
    nvs_set_u8(h, "n", (uint8_t)s_np);
    nvs_commit(h); nvs_close(h);
}

static void recompute_mask(void)
{
    uint16_t m = 0;
    for (int i = 0; i < s_np; i++)
        for (int a = 0; a < s_pl[i].n_ap; a++) if (s_pl[i].ap[a].ch >= 1 && s_pl[i].ap[a].ch <= 14) m |= (uint16_t)(1u << s_pl[i].ap[a].ch);
    s_mask = m;
}

void location_service_init(void)
{
    if (s_inited) return;
    s_mx = xSemaphoreCreateMutex();
    s_pl = (loc_place_t*)heap_caps_calloc(LOC_MAX_PLACES, sizeof(loc_place_t), MALLOC_CAP_SPIRAM);
    if (!s_mx || !s_pl) { ESP_LOGE(TAG, "bellek yok"); return; }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        loc_cfg_t c; size_t n = sizeof c;
        if (nvs_get_blob(h, "cfg", &c, &n) == ESP_OK && n == sizeof c && c.ver == 1 && c.preset < LOC_PRESET_COUNT) s_cfg = c;
        uint8_t np = 0; nvs_get_u8(h, "n", &np);
        if (np > LOC_MAX_PLACES) np = LOC_MAX_PLACES;
        char k[16];
        for (int i = 0; i < np; i++) {
            snprintf(k, sizeof k, "p%02d", i); size_t sz = sizeof(loc_place_t);
            if (nvs_get_blob(h, k, &s_pl[s_np], &sz) == ESP_OK && sz == sizeof(loc_place_t) && s_pl[s_np].ver == 1) {
                s_pl[s_np].name[LOC_NAME_MAX] = 0;
                if (s_pl[s_np].n_ap > LOC_FP_AP) s_pl[s_np].n_ap = LOC_FP_AP;
                s_np++;
            }
        }
        nvs_close(h);
    }
    recompute_mask();
    memset(&s_last, 0, sizeof s_last);
    s_inited = true;
    ESP_LOGI(TAG, "hazir: %s, ayar %s, %d yer", s_cfg.en ? "ACIK" : "kapali", k_presets[s_cfg.preset].key, s_np);
}

/* ── ayarlar ─────────────────────────────────────────────────────────────────────────────────────────────────── */
const loc_preset_info_t* location_preset_info(int p) { return &k_presets[(p >= 0 && p < LOC_PRESET_COUNT) ? p : 0]; }

static void preset_intervals(int p, uint16_t* mv, uint16_t* st, bool* gate)
{
    const loc_preset_info_t* i = location_preset_info(p);
    *mv = i->move_s; *st = i->still_s; *gate = i->gate;
    if (p == LOC_PRESET_CUSTOM) { *mv = s_cfg.cm; *st = s_cfg.cs; }
}

bool location_enabled(void) { return s_inited && s_cfg.en; }   /* 2026-12-10: MQTT bu servise bağlı */

void location_set_enabled(bool on)
{
    if (!s_inited || (bool)s_cfg.en == on) return;
    s_cfg.en = on ? 1 : 0;
    save_cfg();
    s_last_scan_us = 0; s_cand = -2; s_cand_n = 0;
    if (!on) { s_room = -1; s_room_conf = 0; }
    ESP_LOGI(TAG, "konum %s (ayar %s)", on ? "ACIK" : "kapali", k_presets[s_cfg.preset].key);
}

void location_set_preset(int p)
{
    if (!s_inited || p < 0 || p >= LOC_PRESET_COUNT) return;
    s_cfg.preset = (uint8_t)p; save_cfg();
    s_last_scan_us = 0;   /* yeni aralık hemen geçerli */
}

void location_set_custom(uint16_t mv, uint16_t st)
{
    if (!s_inited) return;
    if (mv < 3) mv = 3;   /* 2026-12-07: kablosuz takip denemesi için 3 sn'ye kadar (pil: ekranda gösterilir) */
    if (st < mv) st = mv;
    s_cfg.cm = mv; s_cfg.cs = st; save_cfg();
}

void location_set_method(int m) { if (s_inited && (m == LOC_METHOD_KNN || m == LOC_METHOD_PROB)) { s_cfg.method = (uint8_t)m; save_cfg(); } }

void location_get_status(loc_status_t* st)
{
    memset(st, 0, sizeof *st);
    st->enabled = s_cfg.en; st->preset = s_cfg.preset; st->method = s_cfg.method;
    st->custom_move_s = s_cfg.cm; st->custom_still_s = s_cfg.cs;
    st->room = s_room; st->room_conf = s_room_conf;
    st->room_since_s = s_room_us ? (uint32_t)((esp_timer_get_time() - s_room_us) / 1000000) : 0;
    st->last_scan_age_s = s_last_scan_us ? (uint32_t)((esp_timer_get_time() - s_last_scan_us) / 1000000) : 0xFFFFFFFFu;
    st->scans = s_scans; st->skipped = s_skipped; st->busy = s_busy; st->ch_mask = s_mask;
    st->ram_min_wifi = s_ram_min;
}

/* ── pil modeli ──────────────────────────────────────────────────────────────────────────────────────────────── */
static float scan_mas(void)   /* tarama başına mA·s */
{
    if (s_scan_ms_n >= 3) return (s_scan_ms_sum / (float)s_scan_ms_n / 1000.0f + 0.05f) * LOC_I_RX_MA;   /* ölçülen + durdurma */
    int nch = __builtin_popcount(s_mask);
    if (nch == 0) nch = 13;
    return (nch * LOC_CH_S + LOC_OVH_S) * LOC_I_RX_MA;
}

float location_preset_extra_ma(int p)
{
    uint16_t mv, st; bool gate; preset_intervals(p, &mv, &st, &gate);
    const float fr = gate ? location_preset_info(p)->move_frac : 1.0f;
    const float per_h = fr * 3600.0f / mv + (1.0f - fr) * 3600.0f / st;
    return scan_mas() * per_h / 3600.0f;
}

/* oda kaydı yoksa tarama atlanır (location_service_tick) → ek akım 0 (2026-12-07: modelde 1,46 mA sayılıyordu) */
float location_extra_ma(void) { return (s_inited && s_cfg.en && s_np > 0) ? location_preset_extra_ma(s_cfg.preset) : 0.0f; }

float location_preset_days(int p)
{
    const bat_profile_t bp = battery_profile_get();
    const float base = battery_profile_avg_ma(bp) - location_extra_ma();
    const float tot = base + location_preset_extra_ma(p);
    return tot > 0 ? (BATT_CAPACITY_MAH_NOMINAL * 0.9f) / tot / 24.0f : 0;
}

/* ── yerler ──────────────────────────────────────────────────────────────────────────────────────────────────── */
int location_place_count(void) { return s_np; }

bool location_place_name(int i, char* out, size_t n)
{
    if (!out || !n) return false;
    lock();
    const bool ok = i >= 0 && i < s_np;
    if (ok) snprintf(out, n, "%s", s_pl[i].name); else out[0] = 0;
    unlock();
    return ok;
}

uint8_t location_place_aps(int i) { return (i >= 0 && i < s_np) ? s_pl[i].n_ap : 0; }

int location_place_find(const char* name)
{
    if (!name) return -1;
    lock();
    int r = -1;
    for (int i = 0; i < s_np; i++) if (strcasecmp(s_pl[i].name, name) == 0) { r = i; break; }
    unlock();
    return r;
}

bool location_place_delete(int i)
{
    if (!s_inited || s_busy) return false;
    lock();
    if (i < 0 || i >= s_np) { unlock(); return false; }
    memmove(&s_pl[i], &s_pl[i + 1], (size_t)(s_np - i - 1) * sizeof(loc_place_t));
    s_np--;
    memset(&s_pl[s_np], 0, sizeof(loc_place_t));
    save_places_from(i);
    recompute_mask();
    /* oda dizinleri kaydı: silinen odaysa Unknown, sonrakiler bir geri */
    if (s_room == i) { s_room = -1; s_room_conf = 0; } else if (s_room > i) s_room = (int8_t)(s_room - 1);
    s_cand = -2; s_cand_n = 0; s_last_ok = false;
    unlock();
    return true;
}

bool location_place_rename(int i, const char* name)
{
    if (!s_inited || !name || !name[0]) return false;
    lock();
    if (i < 0 || i >= s_np) { unlock(); return false; }
    snprintf(s_pl[i].name, sizeof s_pl[i].name, "%s", name);
    save_places_from(i);
    unlock();
    return true;
}

/* ── tarama ──────────────────────────────────────────────────────────────────────────────────────────────────── */
typedef struct { uint8_t b[6]; int8_t r; uint8_t ch; } obs_t;
EXT_RAM_BSS_ATTR static obs_t s_obs[LOC_SCAN_MAX];
EXT_RAM_BSS_ATTR static char  s_line[LOC_SCAN_MAX * 22 + 64];
EXT_RAM_BSS_ATTR static float ll[LOC_MAX_PLACES], rel_of[LOC_MAX_PLACES];   /* match() çalışma alanı (kilit altında) */
EXT_RAM_BSS_ATTR static int   common_of[LOC_MAX_PLACES];

/* Döner: görülen AP (≥ 0) ya da −1 (Wi-Fi başlatılamadı / meşgul). */
static int do_scan(wifi_ap_record_t* rec, uint16_t mask, uint16_t* ms)
{
    if (!wifi_service_ready()) {
        const uint32_t fr = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (fr < LOC_WIFI_MIN_FREE) {
            printf("[konum] HATA wifi baslatilmadi: ic RAM bos %lu < %u B\n", (unsigned long)fr, (unsigned)LOC_WIFI_MIN_FREE);
            return -1;
        }
    }
    /* 2026-12-08 gece (kullanıcı: "MQTT önemli ama saat donarsa büyük sıkıntı"): Wi-Fi taraması ekran kayarken / parmak
     * ekrandayken en çok 3 sn ertelenir (tarama radyoyu ve 0. çekirdeği ~1 sn tutuyor, menü 60 → ~52 kare/sn).
     * MQTT bağlantısı ve iletiler beklemez; yalnız bu tarama kayar, sonra her durumda yapılır. */
    /* Acil durumda (düşme uyarısı, SOS menüsü / geri sayımı) hiç beklenmez: kullanıcı SOS'a basarken ekrana dokunuyor. */
    for (int i = 0; i < 60 && ui_service_ekran_mesgul() && !fall_service_alert_open() && !pwrkey_service_acil_ekranda(); i++)
        vTaskDelay(pdMS_TO_TICKS(50));
    const int64_t t0 = esp_timer_get_time();
    uint16_t n = LOC_SCAN_MAX;
    const esp_err_t e = wifi_service_scan_mask(rec, &n, mask);
    *ms = (uint16_t)((esp_timer_get_time() - t0) / 1000);
    const uint32_t fr = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (fr < s_ram_min) s_ram_min = fr;
    if (e != ESP_OK) { printf("[konum] HATA tarama: %s\n", esp_err_to_name(e)); return -1; }
    s_scan_ms_sum += *ms; s_scan_ms_n++;
    if (s_scan_ms_n > 1000) { s_scan_ms_sum /= 2; s_scan_ms_n /= 2; }
    /* Konum Planlayıcı satırı (konum_demo.h biçimi; zaman açılıştan beri ms) */
    int p = snprintf(s_line, sizeof s_line, "[demo] KT %lu - %u", (unsigned long)(esp_timer_get_time() / 1000), (unsigned)n);
    for (uint16_t k = 0; k < n; k++) {
        memcpy(s_obs[k].b, rec[k].bssid, 6); s_obs[k].r = rec[k].rssi; s_obs[k].ch = rec[k].primary;
        const uint8_t* b = rec[k].bssid;
        if (p < (int)sizeof s_line - 24)
            p += snprintf(s_line + p, sizeof s_line - p, " %02x%02x%02x%02x%02x%02x:%d:%u", b[0], b[1], b[2], b[3], b[4], b[5],
                          rec[k].rssi, rec[k].primary);
    }
    printf("%s\n", s_line);
    mqtt_service_publish_scan(s_line);   /* 2026-12-07 kablosuz takip (Konum Planlayıcı) */
    return n;
}

static int obs_find(int n, const uint8_t* b)
{
    for (int k = 0; k < n; k++) if (memcmp(s_obs[k].b, b, 6) == 0) return k;
    return -1;
}

/* Eşle (kilit altında çağrılır). */
static void match(int n, loc_match_t* m)
{
    memset(m, 0, sizeof *m);
    m->place = -1; m->second = -1; m->n_ap = (uint8_t)n;
    float best = 1e9f, second = 1e9f, best_rel = 1e9f; int bi = -1, si = -1, best_common = 0;
    float ll_max = -1e30f; int li = -1;
    for (int i = 0; i < s_np; i++) {
        const loc_place_t* P = &s_pl[i];
        const float ns = P->n_scans ? (float)P->n_scans : 1.0f;
        float sum = 0, norm = 0, logl = 0, weakest = 0;
        int common = 0;
        bool used[LOC_SCAN_MAX] = {};
        for (int a = 0; a < P->n_ap; a++) {
            const loc_ap_t* A = &P->ap[a];
            const float pr = A->seen / ns;
            const float ef = pr * powed(A->mean);                   /* beklenen powed değer */
            if (a == 0 || A->mean < weakest) weakest = A->mean;
            const int k = obs_find(n, A->bssid);
            const float vs = k >= 0 ? powed(s_obs[k].r) : 0.0f;
            if (k >= 0) { used[k] = true; if (pr >= 0.5f) common++; }
            sum += (vs - ef) * (vs - ef); norm += ef * ef;
            /* olasılıksal (Horus sadeleştirmesi) */
            float pc = pr < LOC_P_MIN ? LOC_P_MIN : (pr > LOC_P_MAX ? LOC_P_MAX : pr);
            if (k >= 0) {
                float sg = A->std4 / 4.0f; if (sg < LOC_SIGMA_MIN_DB) sg = LOC_SIGMA_MIN_DB;
                const float z = (s_obs[k].r - A->mean) / sg;
                logl += logf(pc) - 0.5f * z * z - logf(sg);
            } else logl += logf(1.0f - pc);
        }
        for (int k = 0; k < n; k++) {
            if (used[k] || s_obs[k].r <= weakest) continue;    /* parmak izinde olmayan ama onun en zayıfından güçlü AP */
            const float vs = powed(s_obs[k].r);
            sum += vs * vs;
            logl += logf(LOC_P_MIN) - logf(LOC_SIGMA_MIN_DB * 4.0f);
        }
        const float d = sqrtf(sum), rel = norm > 1e-9f ? d / sqrtf(norm) : 1e9f;
        ll[i] = logl; rel_of[i] = rel; common_of[i] = common;
        if (d < best) { second = best; si = bi; best = d; bi = i; best_rel = rel; best_common = common; }
        else if (d < second) { second = d; si = i; }
        if (logl > ll_max) { ll_max = logl; li = i; }
    }
    if (bi < 0) return;
    /* sonsal (eşit önsel) */
    float z = 0;
    for (int i = 0; i < s_np; i++) z += expf(ll[i] - ll_max);
    m->p1 = z > 0 ? 1.0f / z : 0;
    m->d1 = best; m->d2 = second < 1e8f ? second : 0;
    int pick = bi; float rel = best_rel; int common = best_common; float conf;
    if (s_cfg.method == LOC_METHOD_PROB && li >= 0) {
        pick = li; rel = rel_of[li]; common = common_of[li]; conf = m->p1;
        m->second = (int8_t)(li == bi ? si : bi);
    } else {
        conf = second < 1e8f && second > 1e-9f ? 1.0f - best / second : 1.0f - (rel > 1 ? 1 : rel);
        m->second = (int8_t)si;
    }
    m->rel = rel;
    if (rel > LOC_REL_UNKNOWN || common < LOC_MIN_COMMON) { m->place = -1; m->conf = 0; }
    else { m->place = (int8_t)pick; m->conf = conf < 0 ? 0 : (conf > 1 ? 1 : conf); }
    m->valid = true;
}

static void name_of(int i, char* o, size_t n) { if (i < 0 || i >= s_np) snprintf(o, n, "Unknown"); else snprintf(o, n, "%s", s_pl[i].name); }

void location_publish(int place, float conf)
{
    /* MQTT kancası (sonraki aşama): sunucu adresi / konu / kimlik gelince burada bağlan → yayınla → kapat
     * (wifi-konum-plani.md §1 adım 4, §6). Şimdilik günlük + BLE komut kanalına kısa satır (yalnız oda değişince:
     * guc-kurallari §2.6 seyrek ve koşullu gönderim). */
    char nm[LOC_NAME_MAX + 1]; lock(); name_of(place, nm, sizeof nm); unlock();
    char b[64];
    snprintf(b, sizeof b, "@LOC %s|%d|%lu", nm, (int)(conf * 100 + 0.5f), (unsigned long)time(NULL));
    ESP_LOGI(TAG, "yayin: %s", b);
    ble_cmd_push(b);
    mqtt_service_publish_room(place, nm, conf);   /* kapalıysa hiçbir şey yapmaz (konum + olay konuları) */
}

static void apply_result(const loc_match_t* m)
{
    const int8_t r = m->place;
    if (r == s_room) { s_cand = -2; s_cand_n = 0; s_room_conf = m->conf; return; }
    if (r == s_cand) { if (s_cand_n < 255) s_cand_n = (uint8_t)(s_cand_n + 1); } else { s_cand = r; s_cand_n = 1; }
    if (s_cand_n < LOC_HYST_N) return;
    s_room = r; s_room_conf = m->conf; s_room_us = esp_timer_get_time();
    s_cand = -2; s_cand_n = 0;
    char nm[LOC_NAME_MAX + 1]; lock(); name_of(r, nm, sizeof nm); unlock();
    printf("[konum] ODA %s guven %.2f\n", nm, (double)m->conf);
    evlog_add(EV_ROOM, (uint8_t)(r < 0 ? 0 : r + 1), (uint16_t)(m->conf * 1000));
    location_publish(r, m->conf);
}

static void scan_and_match(wifi_ap_record_t* rec, bool apply)
{
    uint16_t ms = 0;
    const uint16_t mask = s_mask;     /* bilinen kanallar; yer yoksa 0 = hepsi */
    const int n = do_scan(rec, mask, &ms);
    s_last_scan_us = esp_timer_get_time();
    if (n < 0) return;
    s_scans = s_scans + 1;
    loc_match_t m;
    lock(); match(n, &m); unlock();
    m.scan_ms = ms; m.n_ch = (uint8_t)__builtin_popcount(mask);
    s_last = m; s_last_ok = true;
    char a[LOC_NAME_MAX + 1], b[LOC_NAME_MAX + 1], best[LOC_NAME_MAX + 1];
    lock(); name_of(m.place, a, sizeof a); name_of(m.second, b, sizeof b); unlock();
    snprintf(best, sizeof best, "%s", m.valid ? a : "-");
    printf("[konum] TARA ap %u kanal %u sure %u ms sonuc %s guven %.2f d1 %.3f d2 %.3f rel %.2f p %.2f ikinci %s\n",
           (unsigned)m.n_ap, (unsigned)m.n_ch, (unsigned)ms, best, (double)m.conf, (double)m.d1, (double)m.d2,
           (double)m.rel, (double)m.p1, b);
    if (apply && m.valid) apply_result(&m);
}

/* Kayıt: LOC_REC_SCANS tam tarama → BSSID başına ortalama / std / görülme → en iyi LOC_FP_AP. */
typedef struct { uint8_t b[6]; uint8_t ch; uint8_t cnt; float s, s2; } acc_t;

static void do_record(wifi_ap_record_t* rec)
{
    acc_t* t = (acc_t*)heap_caps_calloc(LOC_REC_TBL, sizeof(acc_t), MALLOC_CAP_SPIRAM);
    if (!t) { s_rec_state = 3; return; }
    int nt = 0, ok_scans = 0;
    for (int sc = 0; sc < LOC_REC_SCANS; sc++) {
        uint16_t ms = 0;
        const int n = do_scan(rec, 0, &ms);
        if (n >= 0) {
            ok_scans++;
            for (int k = 0; k < n; k++) {
                int j = -1;
                for (int q = 0; q < nt; q++) if (memcmp(t[q].b, s_obs[k].b, 6) == 0) { j = q; break; }
                if (j < 0 && nt < LOC_REC_TBL) { j = nt++; memcpy(t[j].b, s_obs[k].b, 6); t[j].ch = s_obs[k].ch; }
                if (j < 0) continue;
                t[j].cnt++; t[j].s += s_obs[k].r; t[j].s2 += (float)s_obs[k].r * s_obs[k].r;
            }
        }
        s_rec_done = sc + 1;
        printf("[konum] KAYIT %s %d/%d ap %d\n", s_rec_name, sc + 1, LOC_REC_SCANS, n);
        if (sc + 1 < LOC_REC_SCANS) vTaskDelay(pdMS_TO_TICKS(LOC_REC_GAP_MS));
    }
    if (ok_scans == 0 || nt == 0) { heap_caps_free(t); s_rec_state = 3; printf("[konum] KAYIT HATA: AP yok\n"); return; }
    loc_place_t P; memset(&P, 0, sizeof P);
    P.ver = 1; P.n_scans = (uint8_t)ok_scans; P.t_rec = (uint32_t)time(NULL);
    snprintf(P.name, sizeof P.name, "%s", s_rec_name);
    /* sıralama ölçütü: beklenen powed değer (görülme × güç) — kararlı ve güçlü AP'ler önce */
    for (int sel = 0; sel < LOC_FP_AP; sel++) {
        int bj = -1; float bv = -1;
        for (int j = 0; j < nt; j++) {
            if (!t[j].cnt) continue;
            const float v = (t[j].cnt / (float)ok_scans) * powed(t[j].s / t[j].cnt);
            if (v > bv) { bv = v; bj = j; }
        }
        if (bj < 0) break;
        acc_t* A = &t[bj];
        const float mean = A->s / A->cnt;
        float var = A->s2 / A->cnt - mean * mean; if (var < 0) var = 0;
        loc_ap_t* o = &P.ap[P.n_ap++];
        memcpy(o->bssid, A->b, 6);
        o->mean = (int8_t)lroundf(mean); o->seen = A->cnt; o->ch = A->ch;
        const float s4 = sqrtf(var) * 4.0f; o->std4 = (uint8_t)(s4 > 255 ? 255 : s4 + 0.5f);
        A->cnt = 0;
    }
    heap_caps_free(t);
    lock();
    int idx = s_rec_replace;
    if (idx < 0) for (int i = 0; i < s_np; i++) if (strcasecmp(s_pl[i].name, P.name) == 0) { idx = i; break; }
    if (idx >= 0 && idx < s_np) { if (s_rec_replace >= 0) snprintf(P.name, sizeof P.name, "%s", s_pl[idx].name); s_pl[idx] = P; }
    else if (s_np < LOC_MAX_PLACES) { idx = s_np++; s_pl[idx] = P; }
    else idx = -1;
    if (idx >= 0) { save_places_from(idx); recompute_mask(); }
    s_cand = -2; s_cand_n = 0;
    unlock();
    s_rec_idx = idx;
    s_rec_state = idx >= 0 ? 2 : 3;
    printf("[konum] KAYIT %s %s: %u AP, %d tarama, kanal maskesi 0x%04x\n", P.name, idx >= 0 ? "TAMAM" : "HATA (yer dolu)",
           (unsigned)P.n_ap, ok_scans, (unsigned)s_mask);
}

static void worker(void* arg)
{
    const job_t job = (job_t)(intptr_t)arg;
    wifi_ap_record_t* rec = (wifi_ap_record_t*)heap_caps_malloc(sizeof(wifi_ap_record_t) * LOC_SCAN_MAX, MALLOC_CAP_SPIRAM);
    if (rec) {
        if (job == JOB_RECORD) do_record(rec);
        else scan_and_match(rec, s_cfg.en);   /* kapalıyken `konum tara` yalnız sonucu yazar, odayı / günlüğü değiştirmez */
        heap_caps_free(rec);
    } else if (job == JOB_RECORD) s_rec_state = 3;
    /* Wi-Fi kapanır (güç kuralı 7); Ayarlar'da bağlantı isteniyorsa / AP sayfası açıksa dokunulmaz */
    const bool keep = LOC_LIVE_KEEP_WIFI && s_cfg.en && s_cfg.preset == LOC_PRESET_LIVE;
    if (!keep && !konum_demo_running() && !card_paste_running()) wifi_service_idle_stop();
    s_busy = false;
    vTaskDelete(NULL);
}

static bool start_job(job_t j)
{
    if (!s_inited || s_busy || konum_demo_running() || card_paste_running()) return false;
    s_busy = true;
    /* 2026-12-07 (akıcılık): çekirdek 0 → 1. UI görevi çekirdek 0'da (UI_TASK_CORE); eşleme / günlük işi arayüzle
     * yarışmasın. (Wi-Fi sürücü görevi sdkconfig gereği çekirdek 0'da kalır.) */
    if (xTaskCreatePinnedToCore(worker, "konum_tara", 4096, (void*)(intptr_t)j, 3, NULL, UI_TASK_CORE ? 0 : 1) != pdPASS) {   /* UI'ın öbür çekirdeği */
        s_busy = false; return false;
    }
    return true;
}

bool location_scan_now(void) { return start_job(JOB_NOW); }   /* yer yoksa da tarar (KT satırı, sonuç "-") */

bool location_last_match(loc_match_t* m) { if (!s_last_ok) return false; *m = s_last; return true; }

bool location_record_start(const char* name, int replace_idx)
{
    if (!s_inited || s_busy) return false;
    if (replace_idx < 0 && (!name || !name[0])) return false;
    if (replace_idx < 0 && s_np >= LOC_MAX_PLACES && location_place_find(name) < 0) return false;
    snprintf(s_rec_name, sizeof s_rec_name, "%s", name ? name : "");
    if (replace_idx >= 0) location_place_name(replace_idx, s_rec_name, sizeof s_rec_name);
    s_rec_replace = replace_idx; s_rec_done = 0; s_rec_idx = -1; s_rec_state = 1;
    if (!start_job(JOB_RECORD)) { s_rec_state = 0; return false; }
    return true;
}

int location_record_progress(int* done, int* total, int* idx)
{
    if (done) *done = s_rec_done;
    if (total) *total = LOC_REC_SCANS;
    if (idx) *idx = s_rec_idx;
    const int st = s_rec_state;
    if (st >= 2) s_rec_state = 0;
    return st;
}

/* ── zamanlama: güç görevinin 1 sn turu ──────────────────────────────────────────────────────────────────────── */
void location_service_tick(void)
{
    if (!s_inited || !s_cfg.en) return;                      /* kapalı: maliyet ~0 */
    if (s_busy || s_np == 0) return;                         /* yer yoksa eşlenecek bir şey yok, Wi-Fi açılmaz */
    if (konum_demo_running() || card_paste_running()) return;
    uint16_t mv, st; bool gate; preset_intervals(s_cfg.preset, &mv, &st, &gate);
    const int64_t now = esp_timer_get_time();
    const uint32_t el = s_last_scan_us ? (uint32_t)((now - s_last_scan_us) / 1000000) : 0xFFFFFFFFu;
    uint32_t iv;
    bool moved = true;
    if (gate) {
        /* Hareket kapısı (plan §1 / §3a): son taramadan beri adım ya da hareket yoksa yalnız seyrek "hâlâ buradayım" */
        activity_t a; activity_service_get(&a);
        moved = sensor_service_get_steps() != s_steps_at_scan || a.since_motion_s < el;
    }
    iv = moved ? mv : st;
    if (s_cand_n > 0 && s_cand != s_room && iv > LOC_CONFIRM_S) iv = LOC_CONFIRM_S;   /* aday odayı çabuk doğrula */
    if (el < iv) {
        if (!moved && el >= mv && !s_skip_marked) { s_skipped = s_skipped + 1; s_skip_marked = true; }
        return;
    }
    s_skip_marked = false;
    s_steps_at_scan = sensor_service_get_steps();
    start_job(JOB_AUTO);
}

/* ── durum satırı ────────────────────────────────────────────────────────────────────────────────────────────── */
void location_status_line(char* out, size_t n)
{
    loc_status_t s; location_get_status(&s);
    char room[LOC_NAME_MAX + 1]; lock(); name_of(s.room, room, sizeof room); unlock();
    uint16_t mv, stl; bool gate; preset_intervals(s.preset, &mv, &stl, &gate);
    char age[16];
    if (s.last_scan_age_s == 0xFFFFFFFFu) snprintf(age, sizeof age, "yok"); else snprintf(age, sizeof age, "%lu sn", (unsigned long)s.last_scan_age_s);
    int p = snprintf(out, n, "%s, ayar %s (hareket %u sn / durgun %u sn%s), yontem %s, %d yer, oda %s guven %.2f, son tarama %s, "
                             "tarama %lu atlanan %lu, kanal 0x%04x, ek ~%.2f mA (%s), ~%.1f gun",
                     s.enabled ? "ACIK" : "kapali", k_presets[s.preset].key, mv, stl, gate ? "" : ", kapi yok",
                     s.method == LOC_METHOD_PROB ? "olas" : "knn", s_np, room, (double)s.room_conf, age,
                     (unsigned long)s.scans, (unsigned long)s.skipped, (unsigned)s.ch_mask,
                     (double)location_preset_extra_ma(s.preset), s_scan_ms_n >= 3 ? "olculen sure" : "model",
                     (double)location_preset_days(s.preset));
    if (p > 0 && p < (int)n && s.ram_min_wifi != 0xFFFFFFFFu)
        snprintf(out + p, n - p, ", wifi acikken en dusuk bos ic RAM %lu B", (unsigned long)s.ram_min_wifi);
}

/* ── yer aktarma (2026-12-07) ───────────────────────────────────────────────────────────────────────────────────── */
bool location_place_export(int i, char* out, size_t n)
{
    if (!out || n < 64 || i < 0) return false;
    if (s_mx) xSemaphoreTake(s_mx, portMAX_DELAY);
    bool ok = i < s_np;
    if (ok) {
        const loc_place_t* p = &s_pl[i];
        size_t o = (size_t)snprintf(out, n, "%s|%u|%lu|", p->name, (unsigned)p->n_scans, (unsigned long)p->t_rec);
        for (int k = 0; k < p->n_ap && o + 40 < n; k++) {
            const loc_ap_t* a = &p->ap[k];
            o += (size_t)snprintf(out + o, n - o, "%s%02x%02x%02x%02x%02x%02x:%d:%u:%u:%u", k ? "," : "",
                                  a->bssid[0], a->bssid[1], a->bssid[2], a->bssid[3], a->bssid[4], a->bssid[5],
                                  (int)a->mean, (unsigned)a->std4, (unsigned)a->seen, (unsigned)a->ch);
        }
    }
    if (s_mx) xSemaphoreGive(s_mx);
    return ok;
}

int location_place_import(const char* line)
{
    if (!line) return -1;
    const char* b1 = strchr(line, '|');
    const char* b2 = b1 ? strchr(b1 + 1, '|') : NULL;
    const char* b3 = b2 ? strchr(b2 + 1, '|') : NULL;
    if (!b1 || !b2 || !b3 || b1 == line || (size_t)(b1 - line) > LOC_NAME_MAX) return -1;
    loc_place_t p = {};
    p.ver = 1;
    memcpy(p.name, line, (size_t)(b1 - line));
    p.n_scans = (uint8_t)atoi(b1 + 1);
    p.t_rec = (uint32_t)strtoul(b2 + 1, NULL, 10);
    const char* c = b3 + 1;
    while (*c && p.n_ap < LOC_FP_AP) {
        unsigned bs[6]; int mean; unsigned std4, seen, ch; int used = 0;
        if (sscanf(c, "%2x%2x%2x%2x%2x%2x:%d:%u:%u:%u%n", &bs[0], &bs[1], &bs[2], &bs[3], &bs[4], &bs[5],
                   &mean, &std4, &seen, &ch, &used) != 10 || used <= 0) return -1;
        loc_ap_t* a = &p.ap[p.n_ap++];
        for (int k = 0; k < 6; k++) a->bssid[k] = (uint8_t)bs[k];
        a->mean = (int8_t)mean; a->std4 = (uint8_t)std4; a->seen = (uint8_t)seen; a->ch = (uint8_t)ch;
        c += used;
        if (*c == ',') c++;
    }
    if (!p.n_ap) return -1;
    if (s_busy) return -3;
    if (s_mx) xSemaphoreTake(s_mx, portMAX_DELAY);
    int idx = -1;
    for (int i = 0; i < s_np; i++) if (!strcmp(s_pl[i].name, p.name)) { idx = i; break; }
    if (idx < 0) { if (s_np >= LOC_MAX_PLACES) { if (s_mx) xSemaphoreGive(s_mx); return -2; } idx = s_np++; }
    s_pl[idx] = p;
    recompute_mask();
    if (s_mx) xSemaphoreGive(s_mx);
    save_places_from(idx);
    ESP_LOGI(TAG, "yer aktarildi: %s (%u AP)", p.name, (unsigned)p.n_ap);
    return idx;
}
