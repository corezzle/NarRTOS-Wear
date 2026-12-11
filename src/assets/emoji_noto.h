#pragma once
/* Otomatik üretildi: tools/emoji_uret.py. Noto Emoji, 32x32 ARGB8888, 192 adet. */
#include <lvgl.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define EMOJI_NOTO_SIZE 32
const lv_image_dsc_t* emoji_noto_get(uint32_t cp);   /* yoksa NULL */
#ifdef __cplusplus
}
#endif
