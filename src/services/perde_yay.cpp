/**
 * @file perde_yay.cpp
 * @brief 2026-12-07 perde yayı (açıklama perde_yay.h'de).
 */
#include "perde_yay.h"

#include <math.h>

#define YAY_PI 3.14159265f

static int32_t yay_yol(const lv_anim_t* a)
{
    const perde_yay_t* y = (const perde_yay_t*)a->user_data;
    const int32_t at = a->act_time;
    if (!y || at >= (int32_t)a->duration) return a->end_value;
    if (at <= 0) return a->start_value;
    const float t  = (float)at * 0.001f;
    const float az = y->zeta * y->w0;
    float x;
    if (y->zeta < 0.999f) {
        const float c = (az - y->v0) / y->wd;
        x = expf(-az * t) * (cosf(y->wd * t) + c * sinf(y->wd * t));
    } else {
        x = expf(-y->w0 * t) * (1.0f + (y->w0 - y->v0) * t);   /* kritik sönüm */
    }
    const float u = 1.0f - x;
    return a->start_value + (int32_t)lroundf(u * (float)(a->end_value - a->start_value));
}

uint32_t perde_yay_baslat(perde_yay_t* y, void* var, lv_anim_exec_xcb_t exec, int32_t from, int32_t to,
                          float v_px_s, float tepki_s, float sonum, lv_anim_completed_cb_t bitti)
{
    if (tepki_s < 0.05f) tepki_s = 0.05f;
    if (sonum < 0.1f) sonum = 0.1f;
    if (sonum > 1.0f) sonum = 1.0f;
    y->w0   = 2.0f * YAY_PI / tepki_s;
    y->zeta = sonum;
    y->wd   = y->w0 * sqrtf(fmaxf(1.0f - sonum * sonum, 1e-4f));
    const float yol = (float)(to - from);
    float v0 = (yol != 0.0f) ? v_px_s / yol : 0.0f;     /* hedefe doğru pozitif */
    if (v0 > 40.0f) v0 = 40.0f;
    if (v0 < -40.0f) v0 = -40.0f;
    y->v0 = v0;

    uint32_t ms = 0;
    const float d = fabsf(yol);
    if (d >= 1.0f) {
        const float az  = y->zeta * y->w0;
        const float c   = (y->zeta < 0.999f) ? (az - v0) / y->wd : 0.0f;
        const float amp = d * sqrtf(1.0f + c * c);
        float t = logf(fmaxf(amp / 0.5f, 1.0f)) / az;
        if (t < 0.12f) t = 0.12f;
        if (t > 1.0f) t = 1.0f;
        ms = (uint32_t)(t * 1000.0f + 0.5f);
    }

    lv_anim_delete(var, exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, var);
    lv_anim_set_exec_cb(&a, exec);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, ms);
    lv_anim_set_path_cb(&a, yay_yol);
    lv_anim_set_user_data(&a, y);
    if (bitti) lv_anim_set_completed_cb(&a, bitti);
    lv_anim_start(&a);
    return ms;
}
