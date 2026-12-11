/**
 * @file perde_yay.h
 * @brief 2026-12-07 perde hareketleri için yay (spring) eğrisi: bildirim bandı, Bildirim Merkezi, Kontrol Merkezi.
 *
 * Apple (SwiftUI / watchOS) yayı "response + dampingFraction" ile tanımlanır; varsayılan perde yayı response 0,35 s,
 * damping 0,85 (kritik altı sönümlü, ~%0,6 aşma). Eğri SÜRE TABANLIDIR: konum = f(geçen süre), kare hızından
 * bağımsız (LVGL animasyonu act_time'ı ms olarak tutar; kare atlansa da konum doğru zamana oturur).
 *
 *   ω0 = 2π / response,  ζ = damping,  ωd = ω0·√(1−ζ²)
 *   ilerleme u(t) = 1 − e^(−ζω0 t)·(cos ωd t + C·sin ωd t),  C = (ζω0 − v0) / ωd
 *   v0 = bırakma hızı, ilerleme birimi/sn (parmak hızı px/sn ÷ yol px); u(0) = 0, u'(0) = v0
 *   süre: zarf (e^(−ζω0 t)·√(1+C²)·yol) 0,5 px'in altına inene kadar, 120..1000 ms
 *
 * Kaynak: Apple "Animating views and transitions" / Animation.spring(response:dampingFraction:blendDuration:)
 * (SwiftUI belgeleri; watchOS 10 sistem perdeleri aynı yayı kullanır, ölçülmedi: göz kararı).
 */
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PERDE_YAY_TEPKI_S   0.35f    /* Apple varsayılanı */
#define PERDE_YAY_SONUM     0.85f    /* perdeler: aşma ~%0,6 (tam ekran perdede uçta kırpılır, görünmez) */
#define BANT_YAY_SONUM      0.72f    /* bildirim bandı: hafif aşma (~%3,5, 162 px yolda ~6 px) */

typedef struct {
    float w0, zeta, wd, v0;          /* v0: ilerleme birimi / sn */
} perde_yay_t;

/** var'ın değerini from → to yay eğrisiyle canlandırır (lv_anim; aynı var + exec için önceki animasyon silinir).
 *  v_px_s: başlangıç hızı, değer birimi/sn (ekranda +aşağı), işaret yönü belirler. y, animasyon süresince yaşamalı
 *  (çağıranın statik değişkeni). bitti NULL olabilir. Dönüş: süre (ms). */
uint32_t perde_yay_baslat(perde_yay_t* y, void* var, lv_anim_exec_xcb_t exec, int32_t from, int32_t to,
                          float v_px_s, float tepki_s, float sonum, lv_anim_completed_cb_t bitti);

#ifdef __cplusplus
}
#endif
