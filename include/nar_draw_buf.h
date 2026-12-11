/**
 * @file nar_draw_buf.h
 * 2026-12-08: lv_draw_buf_init, hizasız (LV_DRAW_BUF_ALIGN = 16'ya denk gelmeyen) veriyle her çağrıda
 * "Data is not aligned, ignored" uyarısı basar (lv_draw_buf.c:273). Kompozitör satır tamponları (satır = 820 bayt)
 * ve kadran önbellekleri hizasız ama yazılım çizimi doğru çalışır; uyarı yalnız seri porta saniyede onlarca satır
 * yazıp işlemciyi yavaşlatıyordu (arkadaşın indirdiği derlemede de görüldü). Aynı alanlar, uyarısız.
 */
#pragma once
#include "lvgl.h"

static inline lv_result_t nar_draw_buf_init(lv_draw_buf_t* db, uint32_t w, uint32_t h, lv_color_format_t cf,
                                            uint32_t stride, void* data, uint32_t data_size)
{
    /* hizalı bir adresle başlat (uyarı yok), sonra gerçek veriyi yerleştir */
    lv_result_t r = lv_draw_buf_init(db, w, h, cf, stride, lv_draw_buf_align(data, cf), data_size);
    db->data = (uint8_t*)data;
    db->unaligned_data = data;
    return r;
}
