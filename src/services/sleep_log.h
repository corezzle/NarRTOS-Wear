/**
 * @file sleep_log.h
 * @brief Uyku takibi adım 1 (2026-12-05): ivme FIFO'sundan 30 sn'lik dilim kayıtları, flash halkasında 7 gece.
 *
 * Plan: docs/saglik-uyku-plani.md. Bu katman yalnız veri toplar; uyku/uyanık kararı (v1 algoritması) sonraki adım.
 * Dilim içeriği van Hees 2015/2018 yöntemlerinin girdisi: 5 sn bloklarda z-açısı (kol açısı) değişimi ve ENMO.
 * Kayıt biçimi sürüm numaralı; nabız alanları v2 (sensör gelince) için ayrılmış, şimdi 0.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct __attribute__((packed)) {
    uint32_t t;      /* dilim başlangıcı (yerel saat, time_t) */
    uint8_t  dang;   /* dilimdeki en büyük 5 sn kol açısı değişimi, 0,5° birim (255 = ≥127,5°) */
    uint8_t  enmo;   /* ortalama ENMO, mg (255 sınır) */
    uint8_t  still;  /* bit0-3: değişimi ≤5° olan 5 sn blok sayısı (0-6); bit4 USB; bit5 ekran açık; bit6 eksik veri */
    uint8_t  steps;  /* dilimdeki adım (255 sınır) */
    int8_t   temp;   /* IMU sıcaklığı, °C (takılı değil algılaması için) */
    uint8_t  hr;     /* v2: ortalama nabız (bpm), 0 = yok */
    uint8_t  hrv;    /* v2: HRV (ms, RMSSD/2), 0 = yok */
    uint8_t  ver;    /* 1 */
} sleep_epoch_t;     /* 12 bayt */

#define SLEEP_STILL_MASK  0x0F
#define SLEEP_F_USB       0x10
#define SLEEP_F_SCREEN    0x20
#define SLEEP_F_GAP       0x40

void   sleep_log_init(void);           /* bölümü bul, yazma konumunu tara */
void   sleep_log_tick(void);           /* sensör görevinden her turda */
size_t sleep_log_count(void);          /* kayıtlı dilim sayısı */
/** Son `hours` saatin dilimlerini en eskiden yeniye verir; geri çağrı false dönerse durur. */
void   sleep_log_foreach(uint32_t hours, bool (*cb)(const sleep_epoch_t* e, void* ctx), void* ctx);
void   sleep_log_status(char* out, size_t n);
void   sleep_log_erase(void);
/** 2026-12-07 canlı "dinlenme / uyku" mandalı (DADA sürüş yanlış alarmı için; sleep_summary ile aynı dilim ölçütü:
 *  kol açısı değişimi ≤ 5°, adım yok, USB yok, ekran kapalı). Art arda ≥ 20 dk hareketsiz dilim (gece 22-08 arası
 *  ≥ 5 dk = uyku v1 MIN_RUN) mandalı kurar; mandal ≥ 20 adım atılınca ya da son hareketsiz dilimden 2 sa sonra düşer.
 *  Yataktaki kıpırdanma / uyanma mandalı düşürmez (adım yok). still_ago_s: son hareketsiz dilimden beri sn (NULL olabilir). */
bool   sleep_log_resting(uint32_t* still_ago_s);

#ifdef __cplusplus
}
#endif
