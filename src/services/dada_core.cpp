/**
 * @file dada_core.cpp
 * @brief DADA özniteliği (tek pencere, güç spektrumu), 2026-12-07.
 *
 * Yöntem: Strączkiewicz M, Urbanek JK, Fadel WF, Crainiceanu CM, Harezlak J. "Automatic car driving detection using raw
 * accelerometry data." Physiol Meas 2016;37(10):1757-1769, doi:10.1088/0967-3334/37/10/1757 (PMC5360545):
 *   VM = √(x²+y²+z²) → Hann pencereli spektrum → f ∈ [10,16] Hz için f, 2f, 3f ± 1 Hz bant alanı → en büyük alanı veren
 *   f* → R = bant alanı / toplam alan.
 * Saate uyarlama ve eşikler: docs/arastirma/dada-dogrulama-2026-12-07.md (PhysioNet Karas 2021 verisiyle çevrimdışı
 * doğrulama; referans Python: dada.py `dada_ratio(..., spectrum="power", nfft=512)` ile birebir aynı hesap):
 *   - 50 Hz, 10 sn (500 örnek), 512 noktaya sıfır dolgu (Δf = 0,0977 Hz); aday f adımı Δf.
 *   - pencere ortalaması çıkarılır (yerçekimi), DC kutusu toplam alana girmez; toplam alan (0, 25] Hz.
 *   - Nyquist'i aşan bantlar atılır (`c − B ≥ fs/2` ise bant yok): 3f her zaman, 2f yalnız f < 13 Hz'de ve 25 Hz'de kesik.
 *     f ≥ 10 Hz'de f ± 1 ile 2f ± 1 bantları çakışmaz (2f − 1 > f + 1), birleşim = toplam.
 *   - genlik kapısı için 8 Hz..Nyquist rms: Parseval, Hann ile Σ|X|² = N·Σ(x² w²) → rms² = 2·Σ|X|²/(nfft·Σw²)
 *     (dada.py ile aynı ölçek).
 * Eşikler (R > 0,031; rms ≥ 2 mg) çağıran tarafta (workout_dada.cpp); ActiGraph verisiyle → saat verisiyle yeniden ayarlanacak.
 */
#include "dada_core.h"
#include "dsp_fft.h"

#include <math.h>
#include <string.h>

#define DADA_FMIN   10.0
#define DADA_FMAX   16.0
#define DADA_BAND   1.0
#define DADA_HF_LO  8.0

void dada_ws_init(dada_ws_t* ws)
{
    dsp_fft_twiddle(ws->tw, DADA_NFFT);
    ws->hann_pow = 0;
    for (int i = 0; i < DADA_N; i++) {
        /* numpy.hanning: 0,5 · (1 − cos(2πi / (L − 1))) */
        const float w = (float)(0.5 * (1.0 - cos(2.0 * M_PI * i / (DADA_N - 1))));
        ws->hann[i] = w;
        ws->hann_pow += w * w;
    }
}

void dada_feature(dada_ws_t* ws, const int16_t (*xyz)[3], float lsb_per_g, dada_feat_t* out)
{
    float* c = ws->cbuf;
    const float inv = 1.0f / lsb_per_g;
    double mean = 0;
    for (int i = 0; i < DADA_N; i++) {
        const float x = xyz[i][0] * inv, y = xyz[i][1] * inv, z = xyz[i][2] * inv;
        const float vm = sqrtf(x * x + y * y + z * z);
        c[2 * i] = vm; mean += vm;
    }
    mean /= DADA_N;
    {   /* mikro hareket tabanı (2026-12-07 saha: masada / elde tutulan saat). İki geçiş: VM ~1 g, varyans ~1e-7 g² →
         * tek geçişli Σx² float'ta çöker. Pencere ortalaması çıkarılır (yerçekimi + yavaş kol hareketi değil, ince titreşim
         * ve hareket ölçülür; yavaş kol dönüşü de std'ye girer, bu bilekte olmanın kanıtı sayılır). */
        const int W = (int)DADA_FS_HZ;           /* 50 örnek = 1 sn */
        double fl = 1e9;
        for (int w0 = 0; w0 + W <= DADA_N; w0 += W) {
            double m = 0, v = 0;
            for (int i = w0; i < w0 + W; i++) m += c[2 * i];
            m /= W;
            for (int i = w0; i < w0 + W; i++) { const double d = c[2 * i] - m; v += d * d; }
            const double sd = sqrt(v / W);
            if (sd < fl) fl = sd;
        }
        out->floor_g = (float)fl;
    }
    for (int i = 0; i < DADA_N; i++) { c[2 * i] = (c[2 * i] - (float)mean) * ws->hann[i]; c[2 * i + 1] = 0; }
    for (int i = DADA_N; i < DADA_NFFT; i++) { c[2 * i] = 0; c[2 * i + 1] = 0; }
    dsp_fft_c32(c, DADA_NFFT, ws->tw);

    const int K = DADA_NFFT / 2;                     /* 256 = Nyquist kutusu */
    const double df = (double)DADA_FS_HZ / DADA_NFFT;
    const double nyq = DADA_FS_HZ / 2.0;
    const int k_hf = (int)ceil(DADA_HF_LO / df - 1e-9);
    double total = 0, hf = 0;
    ws->pref[0] = 0; ws->pref[1] = 0;                /* pref[k] = Σ S[0..k-1], S[0] = 0 (DC hariç) */
    for (int k = 1; k <= K; k++) {
        const float p = c[2 * k] * c[2 * k] + c[2 * k + 1] * c[2 * k + 1];
        total += p;
        if (k >= k_hf) hf += p;
        ws->pref[k + 1] = ws->pref[k] + p;
    }
    out->vm_mean_g = (float)mean;
    out->hf_rms_g = (float)sqrt(hf * 2.0 / (DADA_NFFT * (double)ws->hann_pow));
    {   /* geniş bant oranı (docs/arastirma/dada-dogrulama-2026-12-07.md ek: titreme analizi) */
        auto band = [&](double lo, double hi) -> double {
            int a = (int)ceil(lo / df - 1e-9), b = (int)floor(hi / df + 1e-9);
            if (a < 1) a = 1;
            if (b > K) b = K;
            return b >= a ? (double)ws->pref[b + 1] - ws->pref[a] : 0.0;
        };
        const double lo = band(8.0, 12.0), hi = band(16.0, nyq);
        out->bb_ratio = lo > 0 ? (float)(hi / lo) : 0.0f;
    }

    double best = -1.0; double fbest = DADA_FMIN;
    for (int j = 0;; j++) {
        const double f = DADA_FMIN + j * df;
        if (f >= DADA_FMAX + df / 2) break;          /* numpy.arange(fmin, fmax + df/2, df) */
        double s = 0;
        for (int h = 1; h <= 3; h++) {
            const double cc = h * f;
            if (cc - DADA_BAND >= nyq) continue;
            int lo = (int)ceil((cc - DADA_BAND - 1e-9) / df);
            int hi = (int)floor((cc + DADA_BAND + 1e-9) / df);
            if (lo < 1) lo = 1;
            if (hi > K) hi = K;
            if (hi >= lo) s += ws->pref[hi + 1] - ws->pref[lo];
        }
        if (s > best) { best = s; fbest = f; }       /* numpy.argmax: ilk en büyük */
    }
    out->fstar = (float)fbest;
    out->R = total > 0 ? (float)(best / total) : 0.0f;
}
