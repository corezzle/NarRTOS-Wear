/**
 * @file dsp_fft.cpp
 * @brief Radix-2 karmaşık FFT. Bkz. dsp_fft.h.
 */
#include "dsp_fft.h"

#include <math.h>

void dsp_fft_twiddle(float* tw, int n)
{
    const int h = n / 2;
    for (int k = 0; k < h; k++) {
        const double a = 2.0 * M_PI * k / n;
        tw[k] = (float)cos(a);
        tw[h + k] = (float)-sin(a);
    }
}

void dsp_fft_c32(float* x, int n, const float* tw)
{
    /* bit ters çevirme */
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = x[2 * i]; x[2 * i] = x[2 * j]; x[2 * j] = t;
            t = x[2 * i + 1]; x[2 * i + 1] = x[2 * j + 1]; x[2 * j + 1] = t;
        }
    }
    /* kelebekler: X[k] = Σ x[m] e^{-2πi km/n} */
    const int h = n / 2;
    for (int len = 2; len <= n; len <<= 1) {
        const int half = len / 2, step = n / len;
        for (int i = 0; i < n; i += len) {
            for (int k = 0; k < half; k++) {
                const float wr = tw[k * step], wi = tw[h + k * step];
                float* a = &x[2 * (i + k)];
                float* b = &x[2 * (i + k + half)];
                const float br = b[0] * wr - b[1] * wi;
                const float bi = b[0] * wi + b[1] * wr;
                b[0] = a[0] - br; b[1] = a[1] - bi;
                a[0] += br;       a[1] += bi;
            }
        }
    }
}
