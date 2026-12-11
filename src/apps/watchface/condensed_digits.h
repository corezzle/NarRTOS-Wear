/** @file condensed_digits.h — bkz. condensed_digits.c */
#pragma once
#include <lvgl.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lv_image_dsc_t img;     /* A8, recolor ile boyanır */
    uint8_t*       buf;
    int            adv;     /* sonraki karakterin başlangıcı (px) */
    int            ofs_x;   /* taban çizgisine göre kutu */
    int            ofs_y;   /* (negatif = taban çizgisinin üstü) */
} cdig_glyph_t;

/** TTF'ten 0-9 ve ':' üret. digit_h: '0' yüksekliği (px); xscale: yatay daraltma (0,5 = yarı genişlik). */
bool cdig_init(const uint8_t* ttf, float digit_h, float xscale);
const cdig_glyph_t* cdig_get(char ch);

#ifdef __cplusplus
}
#endif
