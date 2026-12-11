#pragma once
/**
 * @file workout_service.h
 * @brief Çoklu spor oturumları (2026-12-06, docs/spor-modu-plani.md). Elle ya da otomatik algılamayla başlatılır;
 *        arayüz ayrı Workout uygulamasında (apps/workout, APP_ID_WORKOUT; §5a karar değişikliği 2026-12-06).
 *
 * Kalori = MET × kilo (kg) × süre (sa). MET: 2024 Adult Compendium (Herrmann ve ark. 2024, J Sport Health Sci
 * 13(1):6-12, doi:10.1016/j.jshs.2023.10.010; https://pacompendium.com/adult-compendium/), kodlar workout_service.cpp
 * tablosunda. Yürüyüşte MET dakikalık adım temposundan seçilir: < 100 / 100-129 / ≥ 130 adım/dk (Tudor-Locke ve ark.
 * 2019 IJBNPA 16:8; 2020 IJBNPA 17:137) → kodlar 17160 / 17200 / 17220. Kalp atış sensörü yok → kalori TAHMİN.
 * Profil (kilo) yoksa kalori hesaplanmaz. 60 yaş üstü için Older Adult Compendium tablosu henüz yok (yetişkin
 * değerleri kullanılır, ekranda belirtilir).
 * Güç: oturum sürerken periyodik iş yok; değerler okunurken hesaplanır (adım: APEX sayacı). Flash yalnız oturum sonunda
 * ve ayar / son seçim değişince. Otomatik algılama: workout_detect_tick (güç görevinin mevcut 10 sn turu) ve
 * workout_detect.h (sensör görevinin mevcut FIFO okuması); yeni zamanlayıcı / görev yok.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Sıra NVS geçmişinde dizin olarak saklanır: yeni spor yalnız sona eklenir. */
typedef enum { WO_ROWING = 0, WO_CYCLING, WO_WALKING, WO_WORKOUT, WO_FISHING, WO_DRIVING, WO_RUNNING, WO_COUNT } wo_sport_t;

typedef struct {
    const char* name;      /* ekran adı */
    float       met;
    const char* code;      /* Compendium kodu */
} wo_sub_t;

const char*     workout_sport_name(wo_sport_t s);
int             workout_sub_count(wo_sport_t s);
const wo_sub_t* workout_sub(wo_sport_t s, int i);
bool            workout_sport_has_steps(wo_sport_t s);   /* yürüyüş / koşu: adım, tempo, mesafe */

/* Hedef (Apple "…" → Open / Time / Calories / Distance). Değer birimi: dk, kcal, 10 m. */
typedef enum { WO_GOAL_OPEN = 0, WO_GOAL_TIME, WO_GOAL_KCAL, WO_GOAL_DIST, WO_GOAL_COUNT } wo_goal_t;

typedef struct {
    bool     active, paused;
    uint8_t  sport, sub;
    uint32_t start_t;       /* duvar saati (sn) */
    uint32_t elapsed_s;     /* duraklama hariç */
    uint32_t steps;         /* oturumdaki adım */
    uint16_t cadence;       /* son dakika adım/dk (yürüyüş / koşu) */
    float    kcal;          /* < 0: profil yok */
    uint32_t reps;          /* kürek çekişi / tekrar (RecoFit sayacı; yalnız kürek ve antrenmanda) */
    uint16_t rate;          /* çekiş / tekrar per dk (0 = periyodik hareket yok) */
    uint32_t dist_m;        /* adımdan TAHMİN (yürüyüş / koşu), 0 = yok */
    uint8_t  goal;          /* wo_goal_t */
    uint16_t goal_val;
    uint16_t goal_pm;       /* hedefin binde kaçı (0-1000+) */
    bool     auto_started;  /* otomatik algılamayla açıldı */
} wo_live_t;

bool workout_start(wo_sport_t s, int sub);
/* Otomatik algılamadan başlatma: başlangıç back_s saniye önceye alınır, o süredeki adımlar sayılır. */
bool workout_start_backdated(wo_sport_t s, int sub, uint32_t back_s, uint32_t back_steps);
void workout_set_goal(uint8_t goal, uint16_t val);   /* açık oturuma hedef (başlatmadan hemen sonra) */
void workout_mark_auto(void);                        /* geçmiş kaydına "otomatik" bayrağı */
void workout_pause(bool pause);
bool workout_end(wo_live_t* summary);   /* oturumu kaydeder, özeti döndürür */
void workout_discard(void);             /* kaydetmeden kapat (otomatik başlatmada Undo) */
void workout_live(wo_live_t* out);      /* anlık durum (hesaplar; yalnız UI görevinden) */

#define WO_REC_F_AUTO 0x01
typedef struct __attribute__((packed)) {
    uint32_t start_t, dur_s, steps;
    uint16_t kcal10;        /* kcal × 10, 0xFFFF = profil yok */
    uint8_t  sport, sub;
    uint16_t reps;          /* kürek çekişi / tekrar (0 = yok) */
    uint8_t  goal;          /* wo_goal_t */
    uint8_t  flags;         /* WO_REC_F_* */
} wo_rec_t;                 /* 2026-12-06 v2 (NVS "hist2"); eski "hist" (14 bayt) ilk okumada taşınır */
int  workout_history(wo_rec_t* out, int max);   /* en yeniden eskiye */
uint32_t workout_rec_dist_m(const wo_rec_t* r);
bool workout_history_delete(uint32_t start_t);   /* başlangıç zamanıyla tek kaydı siler */ /* adımdan mesafe tahmini (yürüyüş / koşu), yoksa 0 */

typedef struct { uint16_t kg10; uint16_t cm; uint8_t age; uint8_t sex; /* 0 yok, 1 erkek, 2 kadın */ } wo_profile_t;
bool workout_profile_get(wo_profile_t* p);       /* kilo girilmişse true */
void workout_profile_set(const wo_profile_t* p);

/* ── Algılayıcı tablosu (2026-12-06) ──
 * Yeni algılayıcı (ör. ileride "Driving (beta)", DADA, Strączkiewicz 2016) yalnız sona eklenir: enum + k_det tablosu
 * satırı + workout_service.cpp'de bir check_*() işlevi. Ayar, öneri ekranı ve komutlar tablodan genel çalışır. */
typedef enum { WO_DET_WALK = 0, WO_DET_RUN, WO_DET_ROW, WO_DET_DRIVE, WO_DET_COUNT } wo_det_t;   /* DRIVE: 2026-12-07 */
typedef struct {
    const char* key;        /* seri komut adı: walk / run / row */
    const char* name;       /* ayar satırı: "Walking", "Rowing (beta)" */
    const char* title;      /* öneri başlığı: "Rowing? (beta)" */
    const char* verb;       /* "walking" → "It looks like you're walking." */
    const char* unit;       /* metrik birimi: "steps/min", "strokes/min" */
    uint8_t     sport, sub; /* başlatılacak oturum */
    bool        beta;       /* doğrulanmadı: ekranda "(beta)" */
    bool        def_on;     /* varsayılan */
    bool        quiet;      /* başlangıç önerisi ekranı uyandırmaz, titretmez (sürüş: dikkat dağıtmasın); ekran
                               açılınca görünür. Bitiş hatırlatması normal (etkinlik bitmiştir). */
} wo_det_info_t;
const wo_det_info_t* workout_detector(int d);   /* d < WO_DET_COUNT */

/* ── Ayarlar (Workout uygulamasının altında; NVS "wo_cfg") ──
 * start_rem: başlangıç hatırlatması uyarır mı (ekranı uyandırır + titreşim). Kapalıyken öneri / otomatik başlatma
 *            sessizce hazırlanır, ekran açılınca görünür (Apple: Start Workout Reminder).
 * auto_mode: algılanınca ne olsun: Ask (sor, varsayılan) / Automatically (sormadan başlat, Undo bandı) / Off
 *            (algılayıcılar çalışmaz).
 * det:       algılayıcı başına aç / kapat (bit d = wo_det_t). Kürek deneysel (doğrulanmadı) → varsayılan KAPALI.
 *            Sürüş (DADA, beta, 2026-12-07) → varsayılan KAPALI (kapı açıkken ~58 µA, kullanıcı onayı; workout_dada.cpp).
 * end_rem:   "Did you finish?" (Apple: End Workout Reminder). */
typedef enum { WO_AUTO_ASK = 0, WO_AUTO_AUTO, WO_AUTO_OFF } wo_auto_mode_t;
typedef struct { uint8_t start_rem, auto_mode, end_rem; uint32_t det; } wo_settings_t;
void workout_settings_get(wo_settings_t* out);
void workout_settings_set(const wo_settings_t* in);

/* Son kullanılan en üstte (Apple: "Workout order changes based on your choices"). out: WO_COUNT spor dizini. */
void workout_sport_order(uint8_t* out);
/* Spor başına son seçim (alt tür, hedef) — sonraki başlatmada önerilir. */
void workout_last_choice(wo_sport_t s, int* sub, uint8_t* goal, uint16_t* val);
void workout_remember_choice(wo_sport_t s, int sub, uint8_t goal, uint16_t val);   /* NVS'e yalnız değişince */

/* ── Otomatik algılama (spor-modu-plani §9) ──
 * Güç görevinin mevcut turundan 10 sn'de bir çağrılır (power_service auto_walk_step). Ekran kapalıyken de çalışır;
 * yalnız RAM'deki adım sayacını (sensor_service, I²C yok) ve kürek periyodiklik sonucunu (workout_detect.h) okur.
 * Olay varsa true; olay UI görevinde (lv_async_call) işlenir ve orada workout_live ile doğrulanır. */
typedef enum { WD_NONE = 0, WD_START, WD_END, WD_GOAL } wo_det_kind_t;
typedef struct {
    uint8_t  kind;          /* wo_det_kind_t */
    uint8_t  det;           /* wo_det_t (WD_START / WD_END) */
    uint8_t  sport, sub;
    int64_t  onset_us;      /* etkinliğin başladığı an (esp_timer) → geriye dönük başlatma */
    uint32_t onset_steps;   /* o andaki sensor_service adım sayacı */
    uint16_t metric;        /* adım/dk ya da çekiş/dk (ekranda gösterilir) */
} wo_det_ev_t;
bool     workout_detect_tick(wo_det_ev_t* ev);
void     workout_detect_snooze(void);        /* Ignore: 30 dk sorma */
void     workout_detect_end_snooze(void);    /* Keep Going: etkinlik yeniden başlayıp durana kadar sorma */
uint32_t workout_detect_steps_now(void);     /* sensor_service sayacı (geriye dönük adım hesabı) */
/* Deneme (seri komut): algılanmış gibi olay üret. */
void     workout_detect_fake(wo_det_ev_t* ev, wo_det_kind_t kind, int det);
void     workout_detect_status(char* out, size_t n);

void     workout_counter_start(bool rowing);
void     workout_counter_stop(void);
uint32_t workout_counter_count(void);
uint16_t workout_counter_rate(void);

#ifdef __cplusplus
}
#endif
