/**
 * @file workout_detect.cpp
 * @brief Kürek otomatik algılama — DENEYSEL ("Rowing? (beta)"), 2026-12-06. docs/spor-modu-plani.md §9.
 *
 * Bilekten kürek algılayan yayımlanmış bir algoritma bulunamadı (§8). Kullanılan parçalar ve kaynakları:
 *  - Periyodiklik testi: RecoFit (Morris, Saponas, Guillory, Kelner 2014, CHI, doi:10.1145/2556288.2557116)
 *    sayacındaki gibi ortalaması çıkarılmış ivmenin birinci ana bileşene (PC1) izdüşümü + özilişki tepesi.
 *  - Tempo aralığı 14-50 çekiş/dk (periyot 1,2-4,3 sn): Watts ve ark. 2022/2024, Proc IMechE Part P 238(3):242-250,
 *    doi:10.1177/17543371221099364 (bilek saatiyle çekiş temposu; süzgeç aralığı).
 *  - "Adım yok" koşulu: kürekte oturulur; yürürken kol sallanması aynı periyot aralığına düşebilir (adım periyodunun
 *    2 katı ≈ 1-1,3 sn) → adım varken kürek sayılmaz (workout_service.cpp, ürün kararı).
 * BİZİM (kaynaksız, "ölçülecek"): hareket eşiği 0,05 g std, özilişki eşiği 0,5, tempo kararlılığı ±%20,
 * art arda 12 pencere (2 dk). Birleşim bütün olarak doğrulanmadı → ayar varsayılan KAPALI, ekranda "(beta)".
 *
 * Veri: uyku kaydının ivme FIFO'su (25 Hz, sleep_log_tick 3 sn'de bir okur). 2'li ortalamayla 12,5 Hz'e indirilir
 * (kürek temeli ≤ 0,83 Hz; RecoFit 11 Hz alçak geçiren yerine bu yeterli, çünkü yalnız periyot aranıyor, tepe sayılmıyor).
 * Pencere 16 sn (200 örnek), 10 sn'de bir değerlendirilir (125 yeni örnek).
 *
 * Güç (TAHMİN, ölçülecek): ek uyanma YOK (sensör görevinin mevcut FIFO turu). Örnek başına birkaç toplama
 * (3 sn'de 75 örnek, ~10 µs). Değerlendirme 10 sn'de bir: hareketsizken yalnız varyans (~600 işlem, ~0,05 ms);
 * hareketliyken PC1 + 50 gecikmeli özilişki ≈ 10 bin çarpma-toplama ≈ 50 bin döngü ≈ 1,25 ms @ 40 MHz (DFS en düşük).
 * ~20 mA × 1,25 ms / 10 s ≈ 2,5 µA (hareketliyken), hareketsizken ~0,1 µA. Algılayıcı kapalıyken 0.
 * Bellek: 2 KB, ilk açılışta PSRAM'den (iç RAM kıt).
 */
#include "workout_detect.h"
#include "workout_service.h"

#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RW_N        200          /* 16 sn @ 12,5 Hz */
#define RW_EVAL     125          /* 10 sn'de bir */
#define RW_FS       12.5f
#define LAG_MIN     15           /* 1,2 sn = 50 çekiş/dk (Watts 2022) */
#define LAG_MAX     54           /* 4,3 sn = 14 çekiş/dk (Watts 2022) */
#define LAG_FAST    5            /* bundan kısa periyot: kürekten hızlı hareket (ör. yürürken kol) */
#define STD_MIN_G   0.05f        /* ölçülecek */
#define R_MIN       0.5f         /* ölçülecek */

typedef struct { int16_t v[RW_N][3]; float x[RW_N]; } rw_buf_t;
static rw_buf_t*         s_b = NULL;
static volatile bool     s_on = false;
static uint32_t          s_wr = 0, s_cnt = 0;
static int               s_half = 0;
static int32_t           s_acc[3] = {};
static volatile uint8_t  s_consec = 0;
static volatile uint16_t s_spm = 0;
static volatile uint8_t  s_r100 = 0;
static volatile int64_t  s_eval_us = 0;
static volatile bool     s_fed = false;

void workout_detect_row_enable(bool on)
{
    if (on && !s_b) s_b = (rw_buf_t*)heap_caps_calloc(1, sizeof(rw_buf_t), MALLOC_CAP_SPIRAM);
    if (on && !s_b) on = false;
    if (!on && s_on) { s_consec = 0; s_spm = 0; }
    s_on = on;
}

static void evaluate(void)
{
    /* ortalama ve kovaryans (LSB) */
    float m[3] = {}, c[3][3] = {};
    const uint32_t base = s_wr;                     /* en eski örnek (halka dolu) */
    for (int i = 0; i < RW_N; i++) { const int16_t* v = s_b->v[(base + i) % RW_N]; m[0] += v[0]; m[1] += v[1]; m[2] += v[2]; }
    for (int k = 0; k < 3; k++) m[k] /= RW_N;
    for (int i = 0; i < RW_N; i++) {
        const int16_t* v = s_b->v[(base + i) % RW_N];
        const float d[3] = { v[0] - m[0], v[1] - m[1], v[2] - m[2] };
        for (int a = 0; a < 3; a++) for (int b = a; b < 3; b++) c[a][b] += d[a] * d[b];
    }
    c[1][0] = c[0][1]; c[2][0] = c[0][2]; c[2][1] = c[1][2];
    const float var = (c[0][0] + c[1][1] + c[2][2]) / RW_N;
    bool periodic = false; uint16_t spm = 0; float rbest = 0;
    if (sqrtf(var) / 4096.0f >= STD_MIN_G) {
        /* PC1: kuvvet yinelemesi (RecoFit: izdüşüm ana bileşene) */
        float u[3] = {1, 1, 1};
        for (int it = 0; it < 10; it++) {
            float w[3] = {};
            for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) w[a] += c[a][b] * u[b];
            const float nn = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
            if (nn < 1e-6f) break;
            for (int a = 0; a < 3; a++) u[a] = w[a] / nn;
        }
        float e0 = 0;
        for (int i = 0; i < RW_N; i++) {
            const int16_t* v = s_b->v[(base + i) % RW_N];
            const float p = (v[0] - m[0]) * u[0] + (v[1] - m[1]) * u[1] + (v[2] - m[2]) * u[2];
            s_b->x[i] = p; e0 += p * p;
        }
        if (e0 > 1e-3f) {
            /* yansız özilişki r(L) = (Σ x_i x_{i+L} / (N-L)) / (e0 / N) */
            float r[LAG_MAX + 2] = {};
            for (int L = LAG_FAST; L <= LAG_MAX + 1; L++) {
                float s = 0; const float* x = s_b->x;
                for (int i = 0; i + L < RW_N; i++) s += x[i] * x[i + L];
                r[L] = (s / (RW_N - L)) / (e0 / RW_N);
            }
            int best = 0;
            for (int L = LAG_MIN; L <= LAG_MAX; L++)
                if (r[L] > r[L - 1] && r[L] >= r[L + 1] && r[L] > rbest) { rbest = r[L]; best = L; }
            /* harmonik: en iyinin %85'ine ulaşan daha kısa periyotlu tepe varsa o asıl periyottur */
            for (int L = LAG_MIN; L < best; L++)
                if (r[L] > r[L - 1] && r[L] >= r[L + 1] && r[L] >= 0.85f * rbest) { best = L; rbest = r[L]; break; }
            /* kürekten hızlı baskın periyot (ör. kol sallama / el hareketi; en iyinin %80'i) → değil */
            float rfast = 0;
            for (int L = LAG_FAST + 1; L < LAG_MIN; L++) if (r[L] > r[L - 1] && r[L] >= r[L + 1] && r[L] > rfast) rfast = r[L];
            if (best && rbest >= R_MIN && rfast < 0.8f * rbest) { periodic = true; spm = (uint16_t)(60.0f * RW_FS / best + 0.5f); }
        }
    }
    /* tempo kararlılığı: önceki pencereyle ±%20 (en az ±3) içinde */
    const uint16_t prev = s_spm;
    if (periodic && prev && (uint16_t)abs((int)spm - (int)prev) <= (prev / 5 > 3 ? prev / 5 : 3)) {
        if (s_consec < 255) s_consec = (uint8_t)(s_consec + 1);
    } else s_consec = periodic ? 1 : 0;
    s_spm = periodic ? spm : 0;
    s_r100 = (uint8_t)(rbest < 0 ? 0 : (rbest > 2.55f ? 255 : rbest * 100));
    s_eval_us = esp_timer_get_time();
}

void workout_detect_feed(const icm42670_fifo_sample_t* smp, int k)
{
    if (!s_on || !s_b) { s_cnt = 0; s_half = 0; s_acc[0] = s_acc[1] = s_acc[2] = 0; return; }
    if (k <= 0) return;
    s_fed = true;
    for (int i = 0; i < k; i++) {
        s_acc[0] += smp[i].x; s_acc[1] += smp[i].y; s_acc[2] += smp[i].z;
        if (++s_half < 2) continue;
        int16_t* o = s_b->v[s_wr];
        for (int a = 0; a < 3; a++) { o[a] = (int16_t)(s_acc[a] / 2); s_acc[a] = 0; }
        s_half = 0;
        s_wr = (s_wr + 1) % RW_N;
        s_cnt++;
        if (s_cnt >= RW_N && (s_cnt - RW_N) % RW_EVAL == 0) evaluate();
    }
}

bool workout_detect_row_get(uint8_t* consec, uint16_t* spm, uint8_t* r100, uint32_t* age_s)
{
    if (consec) *consec = s_consec;
    if (spm) *spm = s_spm;
    if (r100) *r100 = s_r100;
    if (age_s) *age_s = s_eval_us ? (uint32_t)((esp_timer_get_time() - s_eval_us) / 1000000) : 0xFFFFFFFFu;
#if defined(NAR_SLEEP_LOG) && NAR_SLEEP_LOG
    return s_fed;
#else
    return false;
#endif
}

/* 2026-12-07: pil modeli için açık algılayıcıların ek akımı (sabitler ve gerekçe workout_detect.h). Auto Start kapalıysa
 * (Off) hiçbir algılayıcı çalışmaz → 0. */
float workout_detect_extra_ma(void)
{
    wo_settings_t c; workout_settings_get(&c);
    if (c.auto_mode == WO_AUTO_OFF) return 0.0f;
    float ua = 0.0f;
    if (c.det & (1u << WO_DET_ROW))   ua += WO_ROW_EXTRA_UA;
    if (c.det & (1u << WO_DET_DRIVE)) ua += WO_DADA_EXTRA_UA;
    return ua / 1000.0f;
}
