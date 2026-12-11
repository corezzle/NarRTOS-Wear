#pragma once
/**
 * @file dada_core.h
 * @brief DADA (Driving Activity Detection Algorithm) özniteliği, tek 10 sn patlama için. Donanımdan bağımsız (yalnız
 *        matematik); bilgisayarda da derlenir (Python referansıyla karşılaştırma). Yöntem ve kaynak dada_core.cpp başında.
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DADA_FS_HZ     50.0f
#define DADA_N         500          /* 10 sn @ 50 Hz */
#define DADA_NFFT      512          /* sıfır dolgulu */

typedef struct {
    float* cbuf;     /* 2 × DADA_NFFT float (karmaşık, iç içe) */
    float* tw;       /* DADA_NFFT float (dsp_fft_twiddle) */
    float* hann;     /* DADA_N float */
    float* pref;     /* DADA_NFFT/2 + 2 float (önek toplamı) */
    float  hann_pow; /* Σ w² */
} dada_ws_t;

typedef struct {
    float R;         /* harmonik bant alanı / toplam alan (güç spektrumu) */
    float fstar;     /* en iyi temel frekans (Hz) */
    float hf_rms_g;  /* 8 Hz..Nyquist bandı rms (g) */
    float vm_mean_g; /* ortalama ivme büyüklüğü (g); ~1 beklenir (ölçek denetimi) */
    float bb_ratio;  /* 2026-12-07 geniş bant şartı: P(16-25 Hz) / P(8-12 Hz); araç ≥ 0,1, dar bant titreme altında */
    float floor_g;   /* 2026-12-07 mikro hareket tabanı: 1 sn'lik 10 pencerede VM std'sinin en küçüğü (g). Masada duran
                      * saatte ≈ IMU gürültüsü (~0,3-0,5 mg); bilekte araçta titreşim sürekli → belirgin üstünde. */
} dada_feat_t;

/** Tabloları doldurur (ws işaretçileri çağıran tarafından ayrılmış olmalı). */
void dada_ws_init(dada_ws_t* ws);
/** xyz: DADA_N örnek, ham LSB; lsb_per_g: 4096 (±8 g). */
void dada_feature(dada_ws_t* ws, const int16_t (*xyz)[3], float lsb_per_g, dada_feat_t* out);

#ifdef __cplusplus
}
#endif
