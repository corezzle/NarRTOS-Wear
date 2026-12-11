/**
 * @file sleep_summary.h
 * @brief Uyku v1 (beta, yalnız ivme) ve günlük adım dağılımı: sleep_log dilimlerinden özet.
 *
 * Yöntem (docs/saglik-uyku-plani.md §3, van Hees 2015 + HDCZA 2018 sadeleştirilmiş):
 *  - Dilim (30 sn) "hareketsiz" sayılır: kol açısı değişimi ≤ 5°, adım yok, USB takılı değil, ekran kapalı.
 *  - En az 10 ardışık hareketsiz dilim (5 dk) = uyku. Kısa hareketler bölmez, yalnız o dilim uyanık sayılır.
 *  - Uyku blokları arasındaki ≤ 60 dk boşluklar birleştirilir; dün 18:00 ile bugün 14:00 arasındaki en uzun
 *    blok (≥ 60 dk) "dün gece"dir.
 *  - Takılı değil kaba ayıklaması (nabız yok): blok ≥ 3 sa ve saatte 0,5'ten az kol hareketi → masada duran saat.
 * Evreler (REM / çekirdek / derin) nabız sensörü gelince v2'de; burada yalnız uyanık / uykuda.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SLEEP_SUM_BINS 72

typedef struct {
    bool     valid;
    time_t   start, end;                 /* ilk uyku diliminin başı, son uyku diliminin sonu */
    uint16_t asleep_min, awake_min;      /* pencere içinde */
    uint8_t  bins[SLEEP_SUM_BINS];       /* hipnogram: 0 veri yok, 1 uyanık, 2 uykuda (pencere eşit bölünmüş) */
} sleep_night_t;

/** Geliştirme: kaydedilmeyen örnek gece (yalnız arayüz düzeni için). */
void sleep_summary_demo(bool on);

/** Dün gecenin özeti (5 dk önbellekli). Veri yoksa valid=false. */
bool sleep_summary_last_night(sleep_night_t* out);

/** Bugün gece yarısından beri 15 dk'lık 96 kutuda adım (5 dk önbellekli). Dönüş: toplam. */
uint32_t sleep_summary_steps_today(uint16_t bins[96]);

/** Bugün en az 1 dk hareket olan saat sayısı (Apple "ayakta" halkasının ivme karşılığı, 0..24). */
uint8_t sleep_summary_move_hours_today(void);

#ifdef __cplusplus
}
#endif
