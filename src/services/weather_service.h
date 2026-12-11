#pragma once
/**
 * @file weather_service.h
 * @brief Hava durumu servisi: telefondan (BLE "weather set/ext") gelen veri + önbellek.
 *
 * Çoklu şehir desteği (2026-05-05): kullanıcı Apple Watch tarzı bir liste
 * menüsünden farklı şehre geçebiliyor (Auto/Ankara/Izmir). Her şehrin kendi
 * snapshot'ı var; "primary" idx kalıcı (NVS) ve weather_service_get() o şehrin
 * verisini döndürüyor. Boot'ta tüm şehirlerin son cache'i RAM'e yükleniyor →
 * WiFi olmasa da tüm kartlar dolu görünüyor.
 *
 * 2026-12-06: Wi-Fi ile Open-Meteo çekme görevi silindi (kullanıcı kararı: saatte hava
 * yalnız telefondan). Tüm cache (lokasyon + snapshot) NVS'te kalıcı.
 *
 * Yayın:
 *   EVENT_WEATHER_UPDATE (0x32), data = weather_condition_t (uint8_t)
 *   (Primary şehir güncellendiğinde veya değiştirildiğinde tetiklenir.)
 */

#include "../assets/weather_icon.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    weather_condition_t condition;   // İkon için (override'lı: storm/rain)
    int                 wmo_code;    // Ham Open-Meteo WMO kodu (açıklama için)
    float               temperature; // Anlık °C
    float               temp_max;    // Günlük yüksek °C
    float               temp_min;    // Günlük düşük °C
    int                 humidity;    // 0..100 %
    float               wind_speed;  // km/h (10 m)
    int                 wind_dir;    // Derece, 0=Kuzey, 90=Doğu (rüzgârın geldiği yön)
    float               uv_index;    // Günlük max UV (0..~11)
    bool                is_night;
    bool                valid;       // true → en az bir başarılı çekim yapıldı
    uint32_t            updated_at_s;// unix saniye (son güncelleme)
    char                city[32];    // "Istanbul", "Ankara" ...
    int8_t              precip_prob; // 2026-12-06: bu saatin yağış olasılığı %, -1 = bilinmiyor
    int8_t              cloud_cover; // 2026-12-06: bulutluluk %, -1 = bilinmiyor
} weather_data_t;

/** Şehir indeksleri. Genişletmek için: enum'a yeni şehir ekle, .cpp'deki
 *  s_cities[] dizisine lat/lon/name yaz, WEATHER_CITY_COUNT'ı artır. */
typedef enum {
    WEATHER_CITY_AUTO     = 0,   /* telefon / IP konumu ("My Location") */
    WEATHER_CITY_ISTANBUL = 1,   /* 41.0082, 28.9784 (2026-12-06: varsayılan) */
    WEATHER_CITY_ANKARA   = 2,   /* 39.9334, 32.8597 */
    WEATHER_CITY_IZMIR    = 3,   /* 38.4192, 27.1287 */
} weather_city_idx_t;

#define WEATHER_CITY_COUNT  4

/** Başlat (idempotent): önbelleği yükler, veri eskiyse telefondan ister. */
void  weather_service_init(void);

/** Aktif (primary) şehrin son verisini kopyala. @return veri geçerliyse true. */
bool  weather_service_get(weather_data_t* out);

/** Belirli bir şehrin son verisini kopyala (menü kartları için). */
bool  weather_service_get_city(int idx, weather_data_t* out);

/** Şehrin görünür adı (UI menüsü). Auto için telefon/IP adı (yoksa "My Location"). */
const char* weather_service_get_city_name(int idx);

/** Aktif (primary) şehrin idx'i. NVS'te kalıcı, default WEATHER_CITY_ISTANBUL. */
int  weather_service_get_primary_idx(void);

/** Aktif şehri değiştir. NVS'e yazar, EVENT_WEATHER_UPDATE publish eder. */
void weather_service_set_primary_idx(int idx);

/** Telefondan taze veri iste ("@WX?" BLE bildirimi). */
void  weather_service_refresh_now(void);

/** Eşlik uygulamasından gelen hava durumu (Bluetooth, Wi-Fi'siz). Auto yuvasına yazılır. */
void  weather_service_set_from_phone(const char* city, int wmo, float temp, float tmax, float tmin,
                                     int humidity, float wind, int wind_dir, float uv, bool is_day);

/**
 * WMO → kısa Türkçe açıklama (ASCII karakterli — Montserrat fontunda
 * Türkçe glyph yok, ç/ı/ş yerine c/i/s kullanıldı).
 * Örn: 0 → "Acik", 1 → "Az Bulutlu", 2 → "Parcali Bulutlu" vs.
 */
/** Eşlik uygulamasından ek alanlar ("weather ext <yağış%> <bulut%>"), Auto yuvasına. */
void  weather_service_set_extra(int precip_prob, int cloud_cover);

/** Auto ("My Location") adı sabit bir şehirle aynıysa o şehrin idx'i (liste tekrarını önlemek için), değilse -1. */
int  weather_service_auto_fixed_slot(void);
/** Auto şehrin konumu (IP / NVS). Bilinmiyorsa false. */
bool weather_service_get_location(float* lat, float* lon);

const char* weather_desc_from_wmo(int wmo, bool is_night);

#ifdef __cplusplus
}
#endif
