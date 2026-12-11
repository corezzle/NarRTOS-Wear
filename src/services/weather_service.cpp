/**
 * @file weather_service.cpp
 * @brief Hava durumu: telefondan (BLE) gelen veri, çoklu şehir önbelleği.
 *
 * 2026-12-06 (kullanıcı kararı): saatte hava yalnız eşlik uygulamasından gelir
 * (BLE "weather set/ext"; veri eskiyince "@WX?" ile istenir). Wi-Fi üzerinden
 * ip-api.com + Open-Meteo çekme yolu (HTTP görevi) silindi.
 *
 * Çoklu şehir (2026-05-05):
 *   - s_cities[] dizisi: Auto (telefonun konumu) + sabit şehirler.
 *   - Her şehir kendi weather_data_t snapshot'ına ve NVS blob cache'ine sahip.
 *   - "Primary" idx (kullanıcının seçtiği) NVS'te kalıcı; UI bunu sorar.
 */

#include "weather_service.h"
#include "time_service.h"
#include "../core/event_bus.h"
#include "ble_cmd_service.h"
#include <esp_timer.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>

#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <math.h>

static const char* TAG = "WeatherSvc";

#define NVS_NAMESPACE       "weather"
/* Auto şehir lokasyonu (legacy key isimleri korunuyor → eski cihazlar boot'ta
 * cache'lerini kaybetmesin). */
#define NVS_KEY_LAT         "lat"
#define NVS_KEY_LON         "lon"
#define NVS_KEY_CITY        "city"
/* Per-city weather snapshot blob — index'li ("data0", "data1", "data2"). Eski
 * "data" key'i de Auto için fallback olarak okunuyor (boot uyumluluğu). */
#define NVS_KEY_DATA_LEGACY "data"
#define NVS_KEY_DATA_FMT    "c%d"   /* 2026-12-06: şehir sırası değişti (İstanbul eklendi), eski "data%d" okunmaz */
/* Aktif (primary) şehir idx'i — kullanıcının liste menüsünden seçtiği. */
#define NVS_KEY_PRIMARY     "pri3"  /* 2026-12-06: varsayılan telefonun konumu (My Location), yedek İstanbul */

// ─── Çoklu şehir state ────────────────────────────────────────────────────────

typedef struct {
    char            name[32];   /* Görünür ad (UI). Auto için IP detect; sabit cities için sabit. */
    float           lat;
    float           lon;
    bool            valid_loc;  /* Auto için: konum NVS'te var mı? Sabit cities için: hep true. */
    weather_data_t  snapshot;   /* Son başarılı fetch sonucu */
} weather_city_t;

static bool              s_initialized = false;
static SemaphoreHandle_t s_mutex       = nullptr;
static weather_city_t    s_cities[WEATHER_CITY_COUNT];
static int               s_primary_idx = WEATHER_CITY_AUTO;

static void cities_init_defaults(void)
{
    /* Auto şehir — lat/lon NVS'ten veya IP detect'ten dolacak */
    strncpy(s_cities[WEATHER_CITY_AUTO].name, "My Location",
            sizeof(s_cities[WEATHER_CITY_AUTO].name) - 1);
    s_cities[WEATHER_CITY_AUTO].lat = NAN;
    s_cities[WEATHER_CITY_AUTO].lon = NAN;
    s_cities[WEATHER_CITY_AUTO].valid_loc = false;
    memset(&s_cities[WEATHER_CITY_AUTO].snapshot, 0, sizeof(weather_data_t));

    /* Istanbul — merkez */
    strncpy(s_cities[WEATHER_CITY_ISTANBUL].name, "Istanbul", sizeof(s_cities[WEATHER_CITY_ISTANBUL].name) - 1);
    s_cities[WEATHER_CITY_ISTANBUL].lat = 41.0082f;
    s_cities[WEATHER_CITY_ISTANBUL].lon = 28.9784f;
    s_cities[WEATHER_CITY_ISTANBUL].valid_loc = true;
    memset(&s_cities[WEATHER_CITY_ISTANBUL].snapshot, 0, sizeof(weather_data_t));
    strncpy(s_cities[WEATHER_CITY_ISTANBUL].snapshot.city, "Istanbul", sizeof(s_cities[WEATHER_CITY_ISTANBUL].snapshot.city) - 1);

    /* Ankara — center coordinates */
    strncpy(s_cities[WEATHER_CITY_ANKARA].name, "Ankara",
            sizeof(s_cities[WEATHER_CITY_ANKARA].name) - 1);
    s_cities[WEATHER_CITY_ANKARA].lat = 39.9334f;
    s_cities[WEATHER_CITY_ANKARA].lon = 32.8597f;
    s_cities[WEATHER_CITY_ANKARA].valid_loc = true;
    memset(&s_cities[WEATHER_CITY_ANKARA].snapshot, 0, sizeof(weather_data_t));
    strncpy(s_cities[WEATHER_CITY_ANKARA].snapshot.city, "Ankara",
            sizeof(s_cities[WEATHER_CITY_ANKARA].snapshot.city) - 1);

    /* Izmir — center coordinates */
    strncpy(s_cities[WEATHER_CITY_IZMIR].name, "Izmir",
            sizeof(s_cities[WEATHER_CITY_IZMIR].name) - 1);
    s_cities[WEATHER_CITY_IZMIR].lat = 38.4192f;
    s_cities[WEATHER_CITY_IZMIR].lon = 27.1287f;
    s_cities[WEATHER_CITY_IZMIR].valid_loc = true;
    memset(&s_cities[WEATHER_CITY_IZMIR].snapshot, 0, sizeof(weather_data_t));
    strncpy(s_cities[WEATHER_CITY_IZMIR].snapshot.city, "Izmir",
            sizeof(s_cities[WEATHER_CITY_IZMIR].snapshot.city) - 1);
}

// ─── NVS cache ───────────────────────────────────────────────────────────────

static void cache_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;

    /* Auto şehir lokasyonu (legacy keys) */
    size_t sz = sizeof(s_cities[WEATHER_CITY_AUTO].lat);
    nvs_get_blob(h, NVS_KEY_LAT, &s_cities[WEATHER_CITY_AUTO].lat, &sz);
    sz = sizeof(s_cities[WEATHER_CITY_AUTO].lon);
    nvs_get_blob(h, NVS_KEY_LON, &s_cities[WEATHER_CITY_AUTO].lon, &sz);
    sz = sizeof(s_cities[WEATHER_CITY_AUTO].name);
    if (nvs_get_str(h, NVS_KEY_CITY, s_cities[WEATHER_CITY_AUTO].name, &sz) == ESP_OK) {
        /* Auto için kullanıcıya gösterilen ad da snapshot.city'ye yansımalı */
        strncpy(s_cities[WEATHER_CITY_AUTO].snapshot.city,
                s_cities[WEATHER_CITY_AUTO].name,
                sizeof(s_cities[WEATHER_CITY_AUTO].snapshot.city) - 1);
    }
    if (!isnan(s_cities[WEATHER_CITY_AUTO].lat) &&
        !isnan(s_cities[WEATHER_CITY_AUTO].lon)) {
        s_cities[WEATHER_CITY_AUTO].valid_loc = true;
    }

    /* Per-city snapshot blobları. Auto için ek fallback: legacy "data" key'i. */
    for (int i = 0; i < WEATHER_CITY_COUNT; i++) {
        char keybuf[16];
        snprintf(keybuf, sizeof(keybuf), NVS_KEY_DATA_FMT, i);
        weather_data_t cached = {};
        sz = sizeof(cached);
        esp_err_t err = nvs_get_blob(h, keybuf, &cached, &sz);
        if (err != ESP_OK && i == WEATHER_CITY_AUTO) {
            /* Legacy key fallback (sadece auto için) */
            sz = sizeof(cached);
            err = nvs_get_blob(h, NVS_KEY_DATA_LEGACY, &cached, &sz);
        }
        if (err == ESP_OK && sz == sizeof(cached) && cached.valid) {
            s_cities[i].snapshot = cached;
            ESP_LOGI(TAG, "Cached snapshot[%d] %s loaded: %.1f°C cond=%d updated=%u",
                     i, s_cities[i].snapshot.city, s_cities[i].snapshot.temperature,
                     (int)s_cities[i].snapshot.condition,
                     (unsigned)s_cities[i].snapshot.updated_at_s);
        }
    }

    /* Primary idx — kullanıcının seçtiği */
    int8_t pri = 0;
    sz = sizeof(pri);
    if (nvs_get_i8(h, NVS_KEY_PRIMARY, &pri) == ESP_OK) {
        if (pri >= 0 && pri < WEATHER_CITY_COUNT) s_primary_idx = pri;
    }

    nvs_close(h);

    if (s_cities[WEATHER_CITY_AUTO].valid_loc) {
        ESP_LOGI(TAG, "Auto location: %.3f,%.3f (%s)",
                 s_cities[WEATHER_CITY_AUTO].lat,
                 s_cities[WEATHER_CITY_AUTO].lon,
                 s_cities[WEATHER_CITY_AUTO].name);
    }
    ESP_LOGI(TAG, "Primary city idx: %d (%s)",
             s_primary_idx, s_cities[s_primary_idx].name);
}

/* Bir şehrin tam snapshot'ını NVS'e yaz. Her başarılı fetch sonrası çağrılır.
 * Endurance: 15 dakikada bir × 3 şehir = 12 yazma/watch → günde 288 → yılda
 * ~105K. NVS partition'ında wear-leveling ile 600K toplam → ~5.7 yıl/key,
 * 3 key birlikte ~1.9 yıl key başına. Kabul edilebilir. */
static void cache_save_snapshot(int idx)
{
    if (idx < 0 || idx >= WEATHER_CITY_COUNT) return;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    char keybuf[16];
    snprintf(keybuf, sizeof(keybuf), NVS_KEY_DATA_FMT, idx);
    nvs_set_blob(h, keybuf, &s_cities[idx].snapshot, sizeof(weather_data_t));
    nvs_commit(h);
    nvs_close(h);
}

static void cache_save_primary(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    int8_t pri = (int8_t)s_primary_idx;
    nvs_set_i8(h, NVS_KEY_PRIMARY, pri);
    nvs_commit(h);
    nvs_close(h);
}

// ─── Public API ──────────────────────────────────────────────────────────────

void weather_service_init(void)
{
    if (s_initialized) return;

    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        ESP_LOGE(TAG, "Mutex create failed");
        return;
    }

    cities_init_defaults();

    /* 2026-12-06: telefonun konumundan hava. Konum verisi 30 dk'dan eskiyse 5 dk'da bir eşlik uygulamasından
     * iste ("@WX?" bildirimi); uygulama konumu alıp "weather set/ext" ile cevaplar. */
    {
        static esp_timer_handle_t s_ask = NULL;
        const esp_timer_create_args_t a = {
            .callback = [](void*) {
                weather_data_t d;
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                d = s_cities[WEATHER_CITY_AUTO].snapshot;
                xSemaphoreGive(s_mutex);
                const time_t now = time(NULL);
                const bool old = !d.valid || now < 1700000000 || (int64_t)now - (int64_t)d.updated_at_s > 30 * 60;
                if (old && ble_cmd_push("@WX?")) ESP_LOGI(TAG, "telefondan hava istendi");
            },
            .arg = NULL, .dispatch_method = ESP_TIMER_TASK, .name = "wx_ask", .skip_unhandled_events = true};
        if (!s_ask && esp_timer_create(&a, &s_ask) == ESP_OK) esp_timer_start_periodic(s_ask, 5ULL * 60 * 1000000);
    }

    /* Önbellek açılışta yüklenir (telefon verisi açılışta görünsün). */
    cache_load();
    if (s_cities[s_primary_idx].snapshot.valid)
        event_bus_publish(EVENT_WEATHER_UPDATE, (uint32_t)s_cities[s_primary_idx].snapshot.condition);
    s_initialized = true;
    ESP_LOGI(TAG, "Weather service initialized");
}

/* 2026-12-06: eski veri gösterilmez (kullanıcı: "test verisi olmasın"). 3 saatten eski ya da zamanı bilinmeyen
 * önbellek geçersiz sayılır; ekranlar "--" gösterir. Taze veri: iPhone eşlik uygulaması (BLE). */
#define WEATHER_MAX_AGE_S (3 * 3600)
static bool snapshot_fresh(const weather_data_t* d)
{
    const time_t now = time(NULL);
    if (!d->valid || now < 1700000000 || d->updated_at_s == 0) return false;
    const int64_t age = (int64_t)now - (int64_t)d->updated_at_s;
    return age >= -600 && age < WEATHER_MAX_AGE_S;
}

bool weather_service_get(weather_data_t* out)
{
    if (!out || !s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_cities[s_primary_idx].snapshot;
    bool valid = snapshot_fresh(out);
    /* Seçili şehir eskiyse ama telefondan/konumdan gelen "Auto" tazeyse onu göster (kullanıcının gerçek yeri) */
    if (!valid && s_primary_idx != WEATHER_CITY_AUTO && snapshot_fresh(&s_cities[WEATHER_CITY_AUTO].snapshot)) {
        *out = s_cities[WEATHER_CITY_AUTO].snapshot;
        valid = true;
    }
    /* Konum seçili ama telefondan taze veri yoksa: İstanbul (telefon İstanbul'dayken doldurmuş olabilir) */
    if (!valid && s_primary_idx == WEATHER_CITY_AUTO && snapshot_fresh(&s_cities[WEATHER_CITY_ISTANBUL].snapshot)) {
        *out = s_cities[WEATHER_CITY_ISTANBUL].snapshot;
        valid = true;
    }
    out->valid = valid;
    xSemaphoreGive(s_mutex);
    return valid;
}

bool weather_service_get_city(int idx, weather_data_t* out)
{
    if (!out || !s_mutex) return false;
    if (idx < 0 || idx >= WEATHER_CITY_COUNT) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_cities[idx].snapshot;
    bool valid = snapshot_fresh(out);
    out->valid = valid;
    xSemaphoreGive(s_mutex);
    return valid;
}

const char* weather_service_get_city_name(int idx)
{
    if (idx < 0 || idx >= WEATHER_CITY_COUNT) return "";
    return s_cities[idx].name;
}

int weather_service_get_primary_idx(void)
{
    return s_primary_idx;
}

void weather_service_set_primary_idx(int idx)
{
    if (idx < 0 || idx >= WEATHER_CITY_COUNT) return;
    if (idx == s_primary_idx) return;
    s_primary_idx = idx;
    cache_save_primary();
    ESP_LOGI(TAG, "Primary city -> %d (%s)", idx, s_cities[idx].name);
    /* UI'ye anında yeni şehrin snapshot'ı yansısın — cached varsa */
    if (s_cities[idx].snapshot.valid) {
        event_bus_publish(EVENT_WEATHER_UPDATE,
                          (uint32_t)s_cities[idx].snapshot.condition);
    }
}

void weather_service_refresh_now(void)
{
    /* 2026-12-06 (kullanıcı): saatte hava yalnız telefondan (BLE "weather set/ext"); Wi-Fi'dan çekilmez. */
    ble_cmd_push("@WX?");
}

// ─── WMO → kısa Türkçe açıklama (ASCII) ──────────────────────────────────────
const char* weather_desc_from_wmo(int wmo, bool is_night)
{
    switch (wmo) {
        case 0:  return is_night ? "Acik (Gece)"      : "Acik";
        case 1:  return is_night ? "Az Bulutlu"        : "Az Bulutlu";
        case 2:  return "Parcali Bulutlu";
        case 3:  return "Cogunlukla Bulutlu";
        case 45: return "Sisli";
        case 48: return "Buz Sisi";
        case 51: return "Hafif Cisenti";
        case 53: return "Cisenti";
        case 55: return "Yogun Cisenti";
        case 56: return "Donan Cisenti";
        case 57: return "Donan Cisenti";
        case 61: return "Hafif Yagmur";
        case 63: return "Yagmurlu";
        case 65: return "Siddetli Yagmur";
        case 66: return "Donan Yagmur";
        case 67: return "Donan Yagmur";
        case 71: return "Hafif Kar";
        case 73: return "Karli";
        case 75: return "Yogun Kar";
        case 77: return "Kar Taneleri";
        case 80: return "Saganak Yagis";
        case 81: return "Saganak Yagis";
        case 82: return "Siddetli Saganak";
        case 85: return "Hafif Kar Saganagi";
        case 86: return "Siddetli Kar Saganagi";
        case 95: return "Gok Gurultulu Firtina";
        case 96: return "Firtina ve Dolu";
        case 99: return "Siddetli Firtina";
        default: return "Hava Durumu";
    }
}


/* 2026-12-05: eşlik uygulaması (iPhone) Bluetooth ile hava durumu yollar: "weather set ..." komutu.
 * Wi-Fi gerekmez; veri "Auto" şehir yuvasına yazılır, şehir adı telefondan gelir. */
/* Telefondan gelen şehir adı sabit bir şehre uyuyorsa ("Istanbul", "İstanbul", "Istanbul, TR") o kart da dolsun.
 * Baş harf atlanır (İ/I farkı), küçük-büyük harf duyarsız. Bulunamazsa -1. */
static int fixed_slot_for(const char* city)
{
    if (!city || !city[0]) return -1;
    for (int i = 1; i < WEATHER_CITY_COUNT; i++) {
        const char* tail = s_cities[i].name + 1;
        const size_t n = strlen(tail);
        for (const char* p = city; *p; p++)
            if (strncasecmp(p, tail, n) == 0) return i;
    }
    return -1;
}

int weather_service_auto_fixed_slot(void)
{
    return fixed_slot_for(s_cities[WEATHER_CITY_AUTO].name);
}

void weather_service_set_from_phone(const char* city, int wmo, float temp, float tmax, float tmin,
                                    int humidity, float wind, int wind_dir, float uv, bool is_day)
{
    if (!s_mutex) return;
    weather_condition_t cond = weather_icon_from_wmo(wmo, !is_day);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    weather_city_t* c = &s_cities[WEATHER_CITY_AUTO];
    if (city && city[0]) { strncpy(c->name, city, sizeof(c->name) - 1); c->name[sizeof(c->name) - 1] = 0; }
    weather_data_t* d = &c->snapshot;
    d->condition = cond; d->wmo_code = wmo; d->temperature = temp; d->temp_max = tmax; d->temp_min = tmin;
    d->humidity = (humidity < 0 || humidity > 100) ? 0 : humidity; d->wind_speed = wind;
    d->wind_dir = ((wind_dir % 360) + 360) % 360; d->uv_index = uv; d->is_night = !is_day; d->valid = true;
    d->precip_prob = -1; d->cloud_cover = -1;   /* "weather ext" ayrıca gelir */
    d->updated_at_s = (uint32_t)time(NULL);
    strncpy(d->city, c->name, sizeof(d->city) - 1); d->city[sizeof(d->city) - 1] = 0;
    const int slot = fixed_slot_for(c->name);
    if (slot > 0) {
        s_cities[slot].snapshot = *d;
        strncpy(s_cities[slot].snapshot.city, s_cities[slot].name, sizeof(d->city) - 1);
    }
    xSemaphoreGive(s_mutex);
    cache_save_snapshot(WEATHER_CITY_AUTO);
    if (slot > 0) {
        cache_save_snapshot(slot);
        event_bus_publish(EVENT_WEATHER_UPDATE, ((uint32_t)slot << 16) | (uint32_t)cond);
    }
    ESP_LOGI(TAG, "Weather (telefon) %s: wmo=%d %.1f C", c->name, wmo, temp);
    event_bus_publish(EVENT_WEATHER_UPDATE, ((uint32_t)WEATHER_CITY_AUTO << 16) | (uint32_t)cond);
}

/* 2026-12-06 Modular kadran (gün batımı): Auto şehrin konumu; bilinmiyorsa false. */
bool weather_service_get_location(float* lat, float* lon)
{
    const weather_city_t* c = &s_cities[WEATHER_CITY_AUTO];
    if (isnan(c->lat) || isnan(c->lon)) return false;
    if (lat) *lat = c->lat;
    if (lon) *lon = c->lon;
    return true;
}

void weather_service_set_extra(int precip_prob, int cloud_cover)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    weather_data_t* d = &s_cities[WEATHER_CITY_AUTO].snapshot;
    d->precip_prob = (int8_t)((precip_prob < 0 || precip_prob > 100) ? -1 : precip_prob);
    d->cloud_cover = (int8_t)((cloud_cover < 0 || cloud_cover > 100) ? -1 : cloud_cover);
    const int slot = fixed_slot_for(s_cities[WEATHER_CITY_AUTO].name);
    if (slot > 0) { s_cities[slot].snapshot.precip_prob = d->precip_prob; s_cities[slot].snapshot.cloud_cover = d->cloud_cover; }
    xSemaphoreGive(s_mutex);
    cache_save_snapshot(WEATHER_CITY_AUTO);
    if (slot > 0) cache_save_snapshot(slot);
}
