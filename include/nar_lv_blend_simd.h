/*
 * SPDX-FileCopyrightText: 2024-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * NarRTOS değişikliği (2026-12-07): espressif/esp_lvgl_port 2.9.2'deki include/esp_lvgl_port_lv_blend.h'den
 * türetildi (kaynak ve lisans: third_party/esp_lvgl_port/). Değişenler:
 *   - LVGL 9.2 tür adları: `_lv_draw_sw_blend_fill_dsc_t` / `_lv_draw_sw_blend_image_dsc_t` (9.1) yerine
 *     `lv_draw_sw_blend_fill_dsc_t` / `lv_draw_sw_blend_image_dsc_t` (esp_lvgl_port SIMD'i yalnız 9.1.x için
 *     derliyor; 9.2'de değişen yalnız bu adlar, alanlar ve makro imzaları aynı).
 *   - Kconfig (CONFIG_LV_DRAW_SW_ASM_CUSTOM) denetimi yerine lv_conf.h'deki NAR_LV_SIMD.
 *   - Yalnız RGB565 ekran için gereken üç rutin: RGB565 düz dolgu, ARGB8888 düz dolgu (katmanlar),
 *     RGB565 → RGB565 görüntü kopyası. RGB888 rutinleri alınmadı.
 *
 * Bu dosya LVGL'in lv_draw_sw_blend_to_*.c dosyalarına LV_DRAW_SW_ASM_CUSTOM_INCLUDE ile girer; makro tanımlı
 * değilse LVGL kendi C yolunu kullanır. Rutinler her hizalamayı kendileri işler (16 bayt hizalı / 4 bayt / 2 bayt
 * yolları ve dar alanlar için skaler gövde); LV_RESULT_OK (1) döndürür, C yoluna düşüş yalnız LVGL'in koşul
 * dallarında olur (bkz. aşağıdaki makrolar).
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* LVGL bu başlığı lv_draw_sw.c ve lv_draw_sw_img.c'ye de ekler; karıştırma tanımlayıcıları yalnız
 * lv_draw_sw_blend_private.h içerilmişse bilinir (lv_draw_sw_blend_to_*.c). Diğerlerinde başlık boş kalır. */
#if defined(NAR_LV_SIMD) && NAR_LV_SIMD && defined(LV_DRAW_SW_BLEND_PRIVATE_H)

/* Düz dolgu, maske yok, opa >= LV_OPA_MAX (lv_draw_sw_blend_color_to_rgb565 "Simple fill" dalı) */
#ifndef LV_DRAW_SW_COLOR_BLEND_TO_RGB565
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565(dsc) \
    _lv_color_blend_to_rgb565_esp(dsc)
#endif

/* ARGB8888 katmana düz dolgu, maske yok, opa >= LV_OPA_MAX */
#ifndef LV_DRAW_SW_COLOR_BLEND_TO_ARGB8888
#define LV_DRAW_SW_COLOR_BLEND_TO_ARGB8888(dsc) \
    _lv_color_blend_to_argb8888_esp(dsc)
#endif

/* RGB565 görüntü → RGB565, NORMAL karışım, maske yok, opa >= LV_OPA_MAX (satır kopyası) */
#ifndef LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565
#define LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565(dsc)  \
    _lv_rgb565_blend_normal_to_rgb565_esp(dsc)
#endif

/* Assembly rutinlerinin beklediği tanımlayıcı (alan sırası .S dosyalarındaki l32i ofsetleriyle eşleşir) */
typedef struct {
    uint32_t opa;
    void *dst_buf;
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t dst_stride;
    const void *src_buf;
    uint32_t src_stride;
    const lv_opa_t *mask_buf;
    uint32_t mask_stride;
} asm_dsc_t;

extern int lv_color_blend_to_argb8888_esp(asm_dsc_t *asm_dsc);

static inline lv_result_t _lv_color_blend_to_argb8888_esp(lv_draw_sw_blend_fill_dsc_t *dsc)
{
    asm_dsc_t asm_dsc = {
        .dst_buf = dsc->dest_buf,
        .dst_w = dsc->dest_w,
        .dst_h = dsc->dest_h,
        .dst_stride = dsc->dest_stride,
        .src_buf = &dsc->color,
    };

    return lv_color_blend_to_argb8888_esp(&asm_dsc);
}

extern int lv_color_blend_to_rgb565_esp(asm_dsc_t *asm_dsc);

static inline lv_result_t _lv_color_blend_to_rgb565_esp(lv_draw_sw_blend_fill_dsc_t *dsc)
{
    asm_dsc_t asm_dsc = {
        .dst_buf = dsc->dest_buf,
        .dst_w = dsc->dest_w,
        .dst_h = dsc->dest_h,
        .dst_stride = dsc->dest_stride,
        .src_buf = &dsc->color,
    };

    return lv_color_blend_to_rgb565_esp(&asm_dsc);
}

extern int lv_rgb565_blend_normal_to_rgb565_esp(asm_dsc_t *asm_dsc);

static inline lv_result_t _lv_rgb565_blend_normal_to_rgb565_esp(lv_draw_sw_blend_image_dsc_t *dsc)
{
    asm_dsc_t asm_dsc = {
        .dst_buf = dsc->dest_buf,
        .dst_w = dsc->dest_w,
        .dst_h = dsc->dest_h,
        .dst_stride = dsc->dest_stride,
        .src_buf = dsc->src_buf,
        .src_stride = dsc->src_stride
    };

    return lv_rgb565_blend_normal_to_rgb565_esp(&asm_dsc);
}

#endif /* NAR_LV_SIMD && LV_DRAW_SW_BLEND_PRIVATE_H */

#ifdef __cplusplus
} /*extern "C"*/
#endif
