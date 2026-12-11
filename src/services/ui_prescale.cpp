/**
 * @file ui_prescale.cpp
 * @brief Önceden ölçeklenmiş görüntü önbelleği (bkz. ui_prescale.h). 2026-12-07.
 */
#include "ui_prescale.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <string.h>

static const char* TAG = "ui_prescale";

/* 2026-12-07: 32 → 640 (menü kenar simgeleri ölçek adımlarıyla önbellekte); dizi PSRAM'de (iç RAM dar) */
#define PRE_MAX 640
typedef struct {
    const lv_image_dsc_t* src;
    int32_t               scale;
    lv_image_dsc_t        dsc;
    bool                  ok;
} pre_t;
static pre_t* s_pre = NULL;
static int    s_pre_n = 0;

const lv_image_dsc_t* ui_prescaled_cached(const lv_image_dsc_t* src, int32_t scale)
{
    if (!s_pre || !src) return NULL;
    for (int i = 0; i < s_pre_n; i++)
        if (s_pre[i].src == src && s_pre[i].scale == scale) return s_pre[i].ok ? &s_pre[i].dsc : NULL;
    return NULL;
}

const lv_image_dsc_t* ui_prescaled_image(const lv_image_dsc_t* src, int32_t scale)
{
    if (!src || scale <= 0 || scale == LV_SCALE_NONE) return NULL;
    if (!s_pre) {
        s_pre = (pre_t*)heap_caps_calloc(PRE_MAX, sizeof(pre_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_pre) return NULL;
    }
    for (int i = 0; i < s_pre_n; i++)
        if (s_pre[i].src == src && s_pre[i].scale == scale) return s_pre[i].ok ? &s_pre[i].dsc : NULL;
    if (s_pre_n >= PRE_MAX) return NULL;
    pre_t* p = &s_pre[s_pre_n++];
    p->src = src; p->scale = scale; p->ok = false;   /* başarısızsa da kaydedilir: bir daha denenmez */

    const bool a8 = src->header.cf == LV_COLOR_FORMAT_A8;
    if (!a8 && src->header.cf != LV_COLOR_FORMAT_ARGB8888) return NULL;
    const int32_t sw = (int32_t)src->header.w, sh = (int32_t)src->header.h;

    /* Geçici görüntü nesnesi: ekranda olmalı (snapshot görüntüyü nesnenin koordinatlarında çizer). Üst katmana
     * konur, anında silinir; görünür bir kare çizilmez (çağrı LVGL görevinde, yenileme dışında). */
    lv_obj_t* t = lv_image_create(lv_layer_top());
    lv_image_set_src(t, src);
    lv_image_set_pivot(t, sw / 2, sh / 2);
    lv_image_set_antialias(t, true);
    lv_image_set_scale(t, (uint32_t)scale);
    if (a8) {
        lv_obj_set_style_image_recolor(t, lv_color_white(), 0);
        lv_obj_set_style_image_recolor_opa(t, LV_OPA_COVER, 0);
    }
    lv_obj_set_pos(t, 0, 0);
    lv_obj_update_layout(t);
    lv_draw_buf_t* db = lv_snapshot_take(t, LV_COLOR_FORMAT_ARGB8888);
    lv_obj_delete(t);
    if (!db) { ESP_LOGW(TAG, "snapshot alinamadi"); return NULL; }

    const int32_t W = (int32_t)db->header.w, H = (int32_t)db->header.h, stride = (int32_t)db->header.stride;
    const size_t sz = (size_t)W * H * (a8 ? 1 : 4);
    uint8_t* buf = (uint8_t*)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) { lv_draw_buf_destroy(db); return NULL; }
    for (int32_t y = 0; y < H; y++) {
        const uint8_t* row = db->data + (size_t)y * stride;
        if (a8) { for (int32_t x = 0; x < W; x++) buf[(size_t)y * W + x] = row[x * 4 + 3]; }
        else    memcpy(buf + (size_t)y * W * 4, row, (size_t)W * 4);
    }
    lv_draw_buf_destroy(db);

    memset(&p->dsc, 0, sizeof(p->dsc));
    p->dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    p->dsc.header.cf     = a8 ? LV_COLOR_FORMAT_A8 : LV_COLOR_FORMAT_ARGB8888;
    p->dsc.header.w      = (uint32_t)W;
    p->dsc.header.h      = (uint32_t)H;
    p->dsc.header.stride = (uint32_t)(W * (a8 ? 1 : 4));
    p->dsc.data_size     = (uint32_t)sz;
    p->dsc.data          = buf;
    p->ok = true;
    return &p->dsc;
}
