#pragma once
/**
 * @file location_service.h
 * @brief Saatte Wi-Fi ile oda bulma (2026-12-07). Yöntem, kaynaklar, güç: location_service.cpp başı ve
 *        docs/wifi-konum-plani.md §12 "Saatte oda bulma".
 *
 * Akış: Ayarlar > Location AÇIK (varsayılan KAPALI) → güç görevinin 1 sn turunda location_service_tick() zamanı ve
 * hareket kapısını denetler → vakit geldiyse kısa ömürlü tarama görevi: Wi-Fi tara (bilinen kanallar) → kayıtlı
 * yerlerle eşle → oda değiştiyse günlük + location_publish() → Wi-Fi kapat (esp_wifi_stop). Ağa bağlanılmaz.
 * Kapalıyken hiçbir şey çalışmaz, Wi-Fi açılmaz (guc-kurallari.md §2.7).
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOC_MAX_PLACES   20
#define LOC_NAME_MAX     23
#define LOC_FP_AP        20      /* parmak izi başına en çok AP (en güçlü / en kararlı) */

typedef enum {
    LOC_PRESET_PATIENT = 0,
    LOC_PRESET_STAFF,
    LOC_PRESET_FACTORY,
    LOC_PRESET_PET,
    LOC_PRESET_LIVE,
    LOC_PRESET_CUSTOM,
    LOC_PRESET_FACTORY_FAST,   /* 2026-12-07 (kullanıcı): fabrika, hareketliyken 30 sn; sona eklendi (NVS dizinleri kaymasın) */
    LOC_PRESET_COUNT
} loc_preset_t;

typedef enum { LOC_METHOD_KNN = 0, LOC_METHOD_PROB = 1 } loc_method_t;

typedef struct {
    const char* name;          /* arayüz (İngilizce) */
    const char* key;           /* komut anahtarı */
    uint16_t    move_s;        /* hareket varken tarama aralığı */
    uint16_t    still_s;       /* dururken ("hâlâ buradayım") aralığı */
    bool        gate;          /* hareket kapısı */
    float       move_frac;     /* pil tahmini için hareketli zaman payı (VARSAYIM, plan §3a) */
} loc_preset_info_t;

typedef struct {
    bool     valid;
    int8_t   place;            /* -1 = Unknown */
    float    conf;             /* 0..1: kNN'de pay (1 − d1/d2), olasılıkta sonsal olasılık */
    float    d1, d2;           /* en iyi / ikinci uzaklık (powed uzay) */
    float    rel;              /* d1 / |parmak izi| (göreli; büyükse "Unknown") */
    float    p1;               /* olasılıksal yöntemin en iyi sonsal olasılığı (bilgi) */
    int8_t   second;           /* ikinci aday */
    uint8_t  n_ap;             /* taramada görülen AP */
    uint16_t scan_ms;          /* tarama süresi */
    uint8_t  n_ch;             /* taranan kanal sayısı (0 = hepsi) */
} loc_match_t;

typedef struct {
    bool     enabled;
    uint8_t  preset;
    uint8_t  method;
    uint16_t custom_move_s, custom_still_s;
    int8_t   room;             /* kararlı oda (histerezisli), -1 Unknown */
    float    room_conf;
    uint32_t room_since_s;     /* bu odada kaç sn (esp_timer) */
    uint32_t last_scan_age_s;  /* 0xFFFFFFFF hiç */
    uint32_t scans, skipped;   /* bu açılışta: yapılan / hareket kapısıyla atlanan */
    bool     busy;             /* tarama / kayıt sürüyor */
    uint16_t ch_mask;          /* bilinen kanallar (bit n = kanal n) */
    uint32_t ram_min_wifi;     /* Wi-Fi açıkken görülen en düşük boş iç RAM (B) */
} loc_status_t;

/* ── yaşam döngüsü ── */
void location_service_init(void);          /* NVS'ten ayar + yerler (PSRAM) */
void location_service_tick(void);          /* güç görevinden, 1 sn; kapalıyken ilk satırda döner */

/* ── ayarlar ── */
const loc_preset_info_t* location_preset_info(int p);
void  location_set_enabled(bool on);
void  location_set_preset(int p);
void  location_set_custom(uint16_t move_s, uint16_t still_s);
void  location_set_method(int m);
void  location_get_status(loc_status_t* st);

/* ── pil modeli (battery_profile.cpp) ── */
float location_extra_ma(void);                         /* açık ayarın ek ortalama akımı (kapalı → 0) */
float location_preset_extra_ma(int p);                 /* verilen ayar açık olsaydı (Ayarlar'da gösterim) */
float location_preset_days(int p);                     /* etkin pil profiliyle tahmini gün (ayar açık olsaydı) */

/* ── yerler ── */
int         location_place_count(void);
bool        location_place_name(int i, char* out, size_t n);   /* kopya (görevler arası güvenli) */
int         location_place_find(const char* name);
uint8_t     location_place_aps(int i);
bool        location_place_delete(int i);
bool        location_place_rename(int i, const char* name);
/* 2026-12-07: bir saatte öğrenilen yerleri başka saate aktarma (aynı donanım + aynı anten varsayılır).
 * Satır biçimi (tek satır, ASCII): "<ad>|<tarama>|<zaman>|<bssid12hex>:<dBm>:<std4>:<görülme>:<kanal>,..." */
bool        location_place_export(int i, char* out, size_t n);
int         location_place_import(const char* line);   /* döner: yer dizini, <0 hata (-1 biçim, -2 dolu, -3 meşgul) */

/* Kayıt: n tarama, aralarında gap_ms (kullanıcı odada durur). Arka planda; ilerleme location_record_progress.
 * replace_idx ≥ 0 → o yerin üstüne ("Re-record"). Döner: başladı mı. */
bool location_record_start(const char* name, int replace_idx);
/* done/total tarama; state: 0 boşta, 1 sürüyor, 2 bitti (tamam), 3 hata. Bitince bir kez 2/3 döner, sonra 0. */
int  location_record_progress(int* done, int* total, int* place_idx);

/* Tek tarama + eşleme (komut / "Scan now"). Arka planda; sonuç location_last_match. */
bool location_scan_now(void);
bool location_last_match(loc_match_t* m);   /* false: henüz yok */

/* Satır biçimli durum (komut için) */
void location_status_line(char* out, size_t n);
/** 2026-12-10: konum servisi açık mı (MQTT yalnız açıkken Wi-Fi'a / sunucuya bağlanır). */
bool location_enabled(void);

/* Yayın kancası (2026-12-07): şimdilik yalnız günlük + BLE komut kanalına kısa satır. MQTT gönderimi sunucu bilgisi
 * gelince buraya eklenecek (wifi-konum-plani.md §1 adım 4). */
void location_publish(int place, float conf);

#ifdef __cplusplus
}
#endif
