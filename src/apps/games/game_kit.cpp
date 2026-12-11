/**
 * @file game_kit.cpp
 * @brief Oyun motoru. Bkz. game_kit.h.
 */
#include "game_kit.h"
#include "../../drivers/imu/icm42670_driver.h"
#include "../../services/power_service.h"
#include "../../services/ui_service.h"
#include "../../drivers/display/co5300_driver.h"
#include "src/display/lv_display_private.h"   /* scr_to_load / prev_scr / rendering_in_progress (bkz. app_manager) */

#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <nvs.h>
#include <math.h>
#include <string.h>

/* ── Tampon ─────────────────────────────────────────────────────────────────── */
bool gk_fb_create(gk_fb_t* fb, lv_obj_t* parent)
{
    memset(fb, 0, sizeof *fb);
    fb->w = GK_W; fb->h = GK_H;
    const size_t bytes = (size_t)GK_W * GK_H * 2;
    fb->px = (uint16_t*)heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!fb->px) return false;
    memset(fb->px, 0, bytes);
    fb->dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    fb->dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
    fb->dsc.header.w      = GK_W;
    fb->dsc.header.h      = GK_H;
    fb->dsc.header.stride = GK_W * 2;
    fb->dsc.data_size     = bytes;
    fb->dsc.data          = (const uint8_t*)fb->px;
    fb->img = lv_image_create(parent);
    lv_image_set_src(fb->img, &fb->dsc);
    lv_obj_set_pos(fb->img, 0, 0);
    lv_obj_add_flag(fb->img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(fb->img, LV_OBJ_FLAG_SCROLLABLE);
    return true;
}

void gk_fb_destroy(gk_fb_t* fb)
{
    if (fb->px) { lv_image_cache_drop(&fb->dsc); heap_caps_free(fb->px); }
    fb->px = NULL; fb->img = NULL;
}

void gk_dirty_all(gk_fb_t* fb) { fb->direct = false; if (fb->img) lv_obj_invalidate(fb->img); }

void gk_dirty(gk_fb_t* fb, int x, int y, int w, int h)
{
    if (!fb->img || w <= 0 || h <= 0) return;
    if (fb->direct) { gk_dirty_all(fb); return; }   /* doğrudan kipten dönüş: bir kez tam yenileme */
    lv_area_t a = {x, y, x + w - 1, y + h - 1};
    lv_obj_invalidate_area(fb->img, &a);
}

/* ── Doğrudan aktarım ──────────────────────────────────────────────────────── */
static gk_present_stats_t s_pstat = {};

void gk_present_stats_take(gk_present_stats_t* out)
{
    if (out) *out = s_pstat;
    s_pstat = (gk_present_stats_t){};
}

/* Katmanda (lv_layer_top / lv_layer_sys) ekranda görünen bir nesne var mı? lv_obj_is_visible gizli bayrağını, ekran
 * dışına kaydırılmış konumu (kapalı perde / bant) ve ext_draw_size'ı (gölge) hesaba katar. */
static bool layer_busy(lv_obj_t* layer)
{
    if (!layer) return false;
    if (lv_obj_get_style_bg_opa(layer, LV_PART_MAIN) > LV_OPA_MIN) return true;
    const uint32_t n = lv_obj_get_child_count(layer);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* ch = lv_obj_get_child(layer, (int32_t)i);
        if (lv_obj_get_style_opa(ch, LV_PART_MAIN) <= LV_OPA_MIN) continue;
        if (lv_obj_is_visible(ch)) return true;
    }
    return false;
}

/* 2026-12-07: oyunun üstünde bildirim perdesi / bant / kontrol merkezi / güç menüsü görünüyor mu? Oyunlar bunu görünce
 * kendini duraklatıp kaydırma kilidini bırakır; yoksa perde yatay kaydırmayla kapanamıyordu (kilit oyunda kalıyordu). */
bool gk_overlay_visible(void)
{
    lv_display_t* d = lv_display_get_default();
    if (!d) return false;
    return layer_busy(lv_display_get_layer_top(d)) || layer_busy(lv_display_get_layer_sys(d));
}

static bool untransformed(lv_obj_t* o)
{
    return lv_obj_get_style_transform_scale_x(o, LV_PART_MAIN) == LV_SCALE_NONE &&
           lv_obj_get_style_transform_scale_y(o, LV_PART_MAIN) == LV_SCALE_NONE &&
           lv_obj_get_style_transform_rotation(o, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_transform_skew_x(o, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_transform_skew_y(o, LV_PART_MAIN) == 0;
}

/* Ekrandaki görüntü yalnız oyun tamponundan mı oluşuyor? (doğrudan aktarım koşulu) */
static bool direct_ok(const gk_fb_t* fb)
{
    lv_obj_t* img = fb->img;
    if (!img || !fb->px || !lv_obj_is_valid(img)) return false;
    lv_display_t* d = lv_obj_get_display(img);
    if (!d || d->rendering_in_progress) return false;
    if (d->scr_to_load || d->prev_scr || d->draw_prev_over_act) return false;   /* ekran geçiş animasyonu */
    if (lv_display_get_rotation(d) != LV_DISPLAY_ROTATION_0) return false;
    if (lv_display_get_horizontal_resolution(d) != GK_W || lv_display_get_vertical_resolution(d) != GK_H) return false;
    lv_obj_t* scr = lv_obj_get_screen(img);
    if (scr != lv_display_get_screen_active(d)) return false;

    /* görüntü tam ekran, opak, dönüşümsüz */
    if (lv_obj_has_flag(img, LV_OBJ_FLAG_HIDDEN)) return false;
    lv_area_t c; lv_obj_get_coords(img, &c);
    if (c.x1 != 0 || c.y1 != 0 || c.x2 != GK_W - 1 || c.y2 != GK_H - 1) return false;
    if (lv_obj_get_style_opa_recursive(img, LV_PART_MAIN) < LV_OPA_MAX) return false;
    if (lv_obj_get_style_image_opa(img, LV_PART_MAIN) < LV_OPA_MAX) return false;
    if (lv_obj_get_style_image_recolor_opa(img, LV_PART_MAIN) > LV_OPA_MIN) return false;
    if (lv_image_get_scale(img) != LV_SCALE_NONE || lv_image_get_rotation(img) != 0) return false;
    if (!untransformed(img) || !untransformed(scr)) return false;
    if (lv_obj_get_child_count(img) != 0) return false;

    /* aynı ekranda görüntünün ÜSTÜNDE (sonraki kardeşler) görünen nesne yok; alttakileri opak görüntü örter */
    const uint32_t n = lv_obj_get_child_count(scr);
    for (uint32_t i = (uint32_t)lv_obj_get_index(img) + 1; i < n; i++)
        if (lv_obj_is_visible(lv_obj_get_child(scr, (int32_t)i))) return false;

    /* üst katmanlar: bildirim bandı, kontrol merkezi, bildirim perdesi, arama, güç menüsü, düşme uyarısı... */
    if (layer_busy(lv_display_get_layer_top(d)) || layer_busy(lv_display_get_layer_sys(d))) return false;
    return true;
}

bool gk_present_area(gk_fb_t* fb, int x, int y, int w, int h)
{
    if (!fb->img || w <= 0 || h <= 0) return false;
    /* LVGL yuvarlayıcısıyla aynı hiza (ui_service even_rounder_cb): CO5300 çift başlangıç / genişlik ister */
    const int m = ui_service_get_round_align() - 1;
    int x1 = x & ~m, y1 = y & ~m, x2 = (x + w - 1) | m, y2 = (y + h - 1) | m;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > fb->w - 1) x2 = fb->w - 1;
    if (y2 > fb->h - 1) y2 = fb->h - 1;
    if (x2 < x1 || y2 < y1) return false;
    if (direct_ok(fb)) {
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t e = co5300_push_frame(fb->px, fb->w, x1, y1, x2 - x1 + 1, y2 - y1 + 1);
        const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
        if (e == ESP_OK) {
            fb->direct = true;
            s_pstat.direct++; s_pstat.sum_us += us;
            if (us > s_pstat.max_us) s_pstat.max_us = us;
            return true;
        }
        static uint32_t s_fail = 0;
        if (s_fail++ < 3) ESP_LOGW("game_kit", "dogrudan aktarim hatasi %s, LVGL yolu", esp_err_to_name(e));
    }
    /* LVGL yolu: doğrudan kipten çıkışta görüntünün tamamı, değilse yalnız bölge */
    s_pstat.fallback++;
    if (fb->direct) gk_dirty_all(fb);
    else gk_dirty(fb, x, y, w, h);
    return false;
}

bool gk_present(gk_fb_t* fb) { return gk_present_area(fb, 0, 0, fb->w, fb->h); }

void gk_clear(gk_fb_t* fb, uint16_t c) { gk_rect(fb, 0, 0, fb->w, fb->h, c); }

static inline bool clip(const gk_fb_t* fb, int* x, int* y, int* w, int* h)
{
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > fb->w) *w = fb->w - *x;
    if (*y + *h > fb->h) *h = fb->h - *y;
    return *w > 0 && *h > 0;
}

void gk_rect(gk_fb_t* fb, int x, int y, int w, int h, uint16_t c)
{
    if (!fb->px || !clip(fb, &x, &y, &w, &h)) return;
    uint16_t* row = fb->px + (size_t)y * fb->w + x;
    for (int i = 0; i < w; i++) row[i] = c;
    for (int j = 1; j < h; j++) memcpy(row + (size_t)j * fb->w, row, (size_t)w * 2);
}

void gk_rect_dither(gk_fb_t* fb, int x, int y, int w, int h, uint16_t c1, uint16_t c2, int cell)
{
    if (!fb->px || cell < 1) return;
    const int x0 = x, y0 = y;
    if (!clip(fb, &x, &y, &w, &h)) return;
    for (int j = 0; j < h; j++) {
        uint16_t* row = fb->px + (size_t)(y + j) * fb->w + x;
        const int cy = (y + j - y0) / cell;
        for (int i = 0; i < w; i++) row[i] = (((x + i - x0) / cell + cy) & 1) ? c2 : c1;
    }
}

void gk_vgrad(gk_fb_t* fb, int x, int y, int w, int h, uint16_t top, uint16_t bot)
{
    if (h <= 0) return;
    const lv_color_t a = lv_color_make(((top >> 11) & 31) << 3, ((top >> 5) & 63) << 2, (top & 31) << 3);
    const lv_color_t b = lv_color_make(((bot >> 11) & 31) << 3, ((bot >> 5) & 63) << 2, (bot & 31) << 3);
    for (int j = 0; j < h; j++) {
        const uint8_t mix = (uint8_t)(255 * j / (h > 1 ? h - 1 : 1));
        gk_rect(fb, x, y + j, w, 1, lv_color_to_u16(lv_color_mix(b, a, mix)));
    }
}

void gk_round_rect(gk_fb_t* fb, int x, int y, int w, int h, int r, uint16_t c)
{
    if (w <= 0 || h <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r <= 0) { gk_rect(fb, x, y, w, h, c); return; }
    gk_rect(fb, x, y + r, w, h - 2 * r, c);
    for (int j = 0; j < r; j++) {
        /* satır merkezinde çember: (r - j - 0.5)² + dx² = r² */
        const float dy = (float)r - (float)j - 0.5f;
        const int   in = r - (int)(sqrtf((float)(r * r) - dy * dy) + 0.5f);
        gk_rect(fb, x + in, y + j, w - 2 * in, 1, c);
        gk_rect(fb, x + in, y + h - 1 - j, w - 2 * in, 1, c);
    }
}

/* ── Karakterler ───────────────────────────────────────────────────────────── */
bool gk_sprite_make(gk_sprite_t* s, const char* const* rows, int nrows, const char* keys, const uint16_t* colors)
{
    memset(s, 0, sizeof *s);
    if (!rows || nrows <= 0) return false;
    const int w = (int)strlen(rows[0]);
    s->idx = (uint8_t*)heap_caps_malloc((size_t)w * nrows, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s->idx) return false;
    s->w = (uint8_t)w; s->h = (uint8_t)nrows;
    s->npal = (uint8_t)strlen(keys);
    if (s->npal > 16) s->npal = 16;
    for (int i = 0; i < s->npal; i++) s->pal[i] = colors[i];
    for (int j = 0; j < nrows; j++) {
        for (int i = 0; i < w; i++) {
            const char ch = rows[j][i];
            uint8_t v = 0;
            if (ch && ch != '.' && ch != ' ') {
                const char* k = strchr(keys, ch);
                if (k && (k - keys) < 16) v = (uint8_t)(k - keys + 1);
            }
            s->idx[j * w + i] = v;
        }
    }
    return true;
}

void gk_sprite_free(gk_sprite_t* s) { if (s->idx) heap_caps_free(s->idx); s->idx = NULL; }

static void blit_impl(gk_fb_t* fb, const gk_sprite_t* s, int x, int y, int sc, bool flip, bool tint, uint16_t tc)
{
    if (!fb->px || !s->idx || sc < 1) return;
    for (int j = 0; j < s->h; j++) {
        const int py = y + j * sc;
        if (py + sc <= 0 || py >= fb->h) continue;
        for (int i = 0; i < s->w; i++) {
            const uint8_t v = s->idx[j * s->w + (flip ? s->w - 1 - i : i)];
            if (!v) continue;
            gk_rect(fb, x + i * sc, py, sc, sc, tint ? tc : s->pal[v - 1]);
        }
    }
}

void gk_blit(gk_fb_t* fb, const gk_sprite_t* s, int x, int y, int scale, bool flip_x)
{
    blit_impl(fb, s, x, y, scale, flip_x, false, 0);
}

void gk_blit_tint(gk_fb_t* fb, const gk_sprite_t* s, int x, int y, int scale, bool flip_x, uint16_t c)
{
    blit_impl(fb, s, x, y, scale, flip_x, true, c);
}

/* ── 5×7 yazı ──────────────────────────────────────────────────────────────── *
 * Her karakter 5 sütun bayt (alt bit = üst satır). Özgün çizim. */
static const char     FONT_KEYS[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ :.-!?/x+";
static const uint8_t  FONT[][5] = {
    {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x62,0x51,0x49,0x49,0x46},{0x22,0x41,0x49,0x49,0x36},
    {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},
    {0x7E,0x09,0x09,0x09,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},{0x7F,0x41,0x41,0x22,0x1C},
    {0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},{0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},
    {0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},{0x7F,0x09,0x09,0x09,0x06},
    {0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},{0x01,0x01,0x7F,0x01,0x01},
    {0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x36,0x36,0x00,0x00},{0x00,0x60,0x60,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},
    {0x00,0x00,0x5F,0x00,0x00},{0x02,0x01,0x51,0x09,0x06},{0x20,0x10,0x08,0x04,0x02},{0x00,0x14,0x08,0x14,0x00},
    {0x08,0x08,0x3E,0x08,0x08},
};

int gk_text_width(const char* s, int scale) { int n = (int)strlen(s); return n ? (n * 6 - 1) * scale : 0; }

static const uint8_t* glyph(char ch)
{
    if (ch >= 'a' && ch <= 'z' && ch != 'x') ch = (char)(ch - 'a' + 'A');
    const char* k = ch ? strchr(FONT_KEYS, ch) : NULL;
    return k ? FONT[k - FONT_KEYS] : NULL;
}

int gk_text_dots(gk_fb_t* fb, int x, int y, const char* s, int cell, int dot, uint16_t on, int32_t off)
{
    const int x0 = x;
    for (; *s; s++) {
        const uint8_t* g = glyph(*s);
        if (g || off >= 0) {
            for (int col = 0; col < 5; col++)
                for (int row = 0; row < 7; row++) {
                    const bool lit = g && (g[col] & (1 << row));
                    if (lit || off >= 0)
                        gk_rect(fb, x + col * cell, y + row * cell, dot, dot, lit ? on : (uint16_t)off);
                }
        }
        x += 6 * cell;
    }
    return x - x0 - cell;
}

int gk_text(gk_fb_t* fb, int x, int y, const char* s, int scale, uint16_t c)
{
    const int x0 = x;
    for (; *s; s++) {
        char ch = *s;
        if (ch >= 'a' && ch <= 'z' && ch != 'x') ch = (char)(ch - 'a' + 'A');
        const char* k = strchr(FONT_KEYS, ch);
        if (k) {
            const uint8_t* g = FONT[k - FONT_KEYS];
            for (int col = 0; col < 5; col++)
                for (int row = 0; row < 7; row++)
                    if (g[col] & (1 << row)) gk_rect(fb, x + col * scale, y + row * scale, scale, scale, c);
        }
        x += 6 * scale;
    }
    return x - x0 - scale;
}

/* ── Giriş ─────────────────────────────────────────────────────────────────── */
#define GK_SWIPE_PX 40
#define GK_TAP_PX   14
#define GK_TAP_MS   350

static void in_cb(lv_event_t* e)
{
    gk_input_t* in = (gk_input_t*)lv_event_get_user_data(e);
    lv_indev_t* dev = lv_indev_active();
    lv_point_t p = {0, 0};
    if (dev) lv_indev_get_point(dev, &p);
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        in->down = true; in->p0 = in->p = p; in->t0_us = esp_timer_get_time();
        in->ev_press = true; in->swipe_fired = false;
        break;
    case LV_EVENT_PRESSING: {
        in->p = p;
        const int dx = p.x - in->p0.x, dy = p.y - in->p0.y;
        if (!in->swipe_fired && (LV_ABS(dx) > GK_SWIPE_PX || LV_ABS(dy) > GK_SWIPE_PX)) {
            in->swipe_fired = true;
            in->ev_swipe = LV_ABS(dx) > LV_ABS(dy) ? (dx < 0 ? GK_SWIPE_LEFT : GK_SWIPE_RIGHT)
                                                   : (dy < 0 ? GK_SWIPE_UP : GK_SWIPE_DOWN);
        }
        break;
    }
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST: {
        in->down = false; in->ev_release = true;
        const bool still = LV_ABS(in->p.x - in->p0.x) <= GK_TAP_PX && LV_ABS(in->p.y - in->p0.y) <= GK_TAP_PX;
        if (!in->swipe_fired && still && esp_timer_get_time() - in->t0_us < GK_TAP_MS * 1000LL) in->ev_tap = true;
        break;
    }
    default: break;
    }
}

void gk_input_attach(gk_input_t* in, lv_obj_t* obj)
{
    memset(in, 0, sizeof *in);
    lv_obj_add_event_cb(obj, in_cb, LV_EVENT_PRESSED,    in);
    lv_obj_add_event_cb(obj, in_cb, LV_EVENT_PRESSING,   in);
    lv_obj_add_event_cb(obj, in_cb, LV_EVENT_RELEASED,   in);
    lv_obj_add_event_cb(obj, in_cb, LV_EVENT_PRESS_LOST, in);
}

bool gk_input_take_press(gk_input_t* in)   { bool v = in->ev_press;   in->ev_press = false;   return v; }
bool gk_input_take_tap(gk_input_t* in)     { bool v = in->ev_tap;     in->ev_tap = false;     return v; }
bool gk_input_take_release(gk_input_t* in) { bool v = in->ev_release; in->ev_release = false; return v; }
gk_swipe_t gk_input_take_swipe(gk_input_t* in) { gk_swipe_t v = in->ev_swipe; in->ev_swipe = GK_SWIPE_NONE; return v; }
uint32_t gk_input_held_ms(const gk_input_t* in)
{
    return in->down ? (uint32_t)((esp_timer_get_time() - in->t0_us) / 1000) : 0;
}

bool gk_tilt(float* x, float* y)
{
    icm42670_data_t d;
    if (icm42670_read(&d) != ESP_OK) return false;
    /* race_app ile aynı işaret (2026-12-05 kullanıcı testi): ekranda sağa = -accel_x */
    if (x) *x = -d.accel_x;
    if (y) *y = d.accel_y;
    return true;
}

/* ── Yardımcılar ───────────────────────────────────────────────────────────── */
void gk_keepalive(void)
{
    static int64_t last = 0;
    const int64_t now = esp_timer_get_time();
    if (now - last > 3000000) { last = now; power_service_user_activity(POWER_WAKE_SRC_TOUCH); }
}

uint32_t gk_best_load(const char* ns)
{
    uint32_t v = 0; nvs_handle_t h;
    if (nvs_open(ns, NVS_READONLY, &h) == ESP_OK) { nvs_get_u32(h, "best", &v); nvs_close(h); }
    return v;
}

void gk_best_save(const char* ns, uint32_t v)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READWRITE, &h) == ESP_OK) { nvs_set_u32(h, "best", v); nvs_commit(h); nvs_close(h); }
}

uint32_t gk_rand(void) { return esp_random(); }

static void vib_off(lv_timer_t*) { gpio_set_level((gpio_num_t)18, 0); }
void gk_vibrate(int ms)
{
    if (ms <= 0) return;
    gpio_set_level((gpio_num_t)18, 1);
    lv_timer_t* t = lv_timer_create(vib_off, (uint32_t)ms, NULL);
    lv_timer_set_repeat_count(t, 1);
}
