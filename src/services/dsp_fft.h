#pragma once
/**
 * @file dsp_fft.h
 * @brief Küçük radix-2 karmaşık FFT (float, yerinde), 2026-12-07. esp-dsp derlemede yok; DADA sürüş algılaması
 *        (workout_dada.cpp) için 512 nokta yeter. Cooley-Tukey, bit ters çevirme + kelebek; döndürme çarpanları
 *        çağıranın verdiği tablodan (n/2 cos + n/2 sin), yani yığında / iç RAM'de tablo yok.
 *        512 noktada ~9 × 256 kelebek ≈ 2 300 karmaşık çarpma (ESP32-S3 FPU, ~0,1-0,3 ms @ 80 MHz, tahmin).
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Döndürme tablosu: tw[k] = cos(2πk/n), tw[n/2 + k] = -sin(2πk/n), k < n/2. tw: n float. */
void dsp_fft_twiddle(float* tw, int n);
/** x: n karmaşık sayı, re/im iç içe (2n float). n 2'nin kuvveti. İleri dönüşüm, ölçekleme yok (numpy.fft ile aynı). */
void dsp_fft_c32(float* x, int n, const float* tw);

#ifdef __cplusplus
}
#endif
