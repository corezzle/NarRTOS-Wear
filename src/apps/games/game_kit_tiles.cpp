/**
 * @file game_kit_tiles.cpp
 * @brief game_kit eki: pişmiş (önceden ölçeklenmiş) görüntüler ve hızlı satır yardımcıları. Bkz. game_kit_tiles.h.
 */
#include "game_kit_tiles.h"

#include <esp_heap_caps.h>
#include <string.h>

bool gk_bake(gk_baked_t* b, const gk_sprite_t* s, int scale, bool flip_x)
{
    memset(b, 0, sizeof *b);
    if (!s || !s->idx || scale < 1) return false;
    const int w = s->w * scale, h = s->h * scale;
    b->px = (uint16_t*)heap_caps_malloc((size_t)w * h * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b->px) return false;
    b->w = w; b->h = h;
    for (int j = 0; j < s->h; j++) {
        uint16_t* row = b->px + (size_t)j * scale * w;
        for (int i = 0; i < s->w; i++) {
            const uint8_t v = s->idx[j * s->w + (flip_x ? s->w - 1 - i : i)];
            const uint16_t c = v ? s->pal[v - 1] : GK_KEY;
            if (!v) b->has_key = true;
            for (int k = 0; k < scale; k++) row[i * scale + k] = c;
        }
        for (int k = 1; k < scale; k++) memcpy(row + (size_t)k * w, row, (size_t)w * 2);
    }
    return true;
}

bool gk_bake_art(gk_baked_t* b, const char* const* rows, int nrows, const char* keys, const uint16_t* colors,
                 int scale, bool flip_x)
{
    gk_sprite_t s;
    if (!gk_sprite_make(&s, rows, nrows, keys, colors)) { memset(b, 0, sizeof *b); return false; }
    const bool ok = gk_bake(b, &s, scale, flip_x);
    gk_sprite_free(&s);
    return ok;
}

void gk_baked_free(gk_baked_t* b)
{
    if (b->px) heap_caps_free(b->px);
    memset(b, 0, sizeof *b);
}

/* Ortak kırpma: kaynak (sx, sy) ve hedef dikdörtgeni */
static bool clip_baked(const gk_fb_t* fb, const gk_baked_t* b, int* x, int* y, int* sx, int* sy, int* w, int* h)
{
    *sx = 0; *sy = 0; *w = b->w; *h = b->h;
    if (*x < 0) { *sx = -*x; *w += *x; *x = 0; }
    if (*y < 0) { *sy = -*y; *h += *y; *y = 0; }
    if (*x + *w > fb->w) *w = fb->w - *x;
    if (*y + *h > fb->h) *h = fb->h - *y;
    return *w > 0 && *h > 0;
}

void gk_draw_baked(gk_fb_t* fb, const gk_baked_t* b, int x, int y)
{
    if (!fb->px || !b->px) return;
    if (!b->has_key) { gk_draw_baked_opaque(fb, b, x, y); return; }
    int sx, sy, w, h;
    if (!clip_baked(fb, b, &x, &y, &sx, &sy, &w, &h)) return;
    for (int j = 0; j < h; j++) {
        const uint16_t* s = b->px + (size_t)(sy + j) * b->w + sx;
        uint16_t* d = fb->px + (size_t)(y + j) * fb->w + x;
        for (int i = 0; i < w; i++) if (s[i] != GK_KEY) d[i] = s[i];
    }
}

void gk_draw_baked_opaque(gk_fb_t* fb, const gk_baked_t* b, int x, int y)
{
    if (!fb->px || !b->px) return;
    int sx, sy, w, h;
    if (!clip_baked(fb, b, &x, &y, &sx, &sy, &w, &h)) return;
    for (int j = 0; j < h; j++)
        memcpy(fb->px + (size_t)(y + j) * fb->w + x, b->px + (size_t)(sy + j) * b->w + sx, (size_t)w * 2);
}

void gk_draw_baked_tint(gk_fb_t* fb, const gk_baked_t* b, int x, int y, uint16_t c)
{
    if (!fb->px || !b->px) return;
    int sx, sy, w, h;
    if (!clip_baked(fb, b, &x, &y, &sx, &sy, &w, &h)) return;
    for (int j = 0; j < h; j++) {
        const uint16_t* s = b->px + (size_t)(sy + j) * b->w + sx;
        uint16_t* d = fb->px + (size_t)(y + j) * fb->w + x;
        for (int i = 0; i < w; i++) if (s[i] != GK_KEY) d[i] = c;
    }
}

void gk_fill16(uint16_t* dst, uint16_t c, int n)
{
    if (n <= 0) return;
    if (((uintptr_t)dst & 2) != 0) { *dst++ = c; n--; }
    uint32_t* d32 = (uint32_t*)dst;
    const uint32_t c2 = ((uint32_t)c << 16) | c;
    int k = n >> 1;
    while (k >= 4) { d32[0] = c2; d32[1] = c2; d32[2] = c2; d32[3] = c2; d32 += 4; k -= 4; }
    while (k-- > 0) *d32++ = c2;
    if (n & 1) dst[n - 1] = c;
}

void gk_copy_wrap(uint16_t* dst, const uint16_t* src, int period, int off, int n)
{
    if (period <= 0 || n <= 0) return;
    off %= period;
    if (off < 0) off += period;
    while (n > 0) {
        int run = period - off;
        if (run > n) run = n;
        memcpy(dst, src + off, (size_t)run * 2);
        dst += run; n -= run; off = 0;
    }
}

void gk_darken(gk_fb_t* fb, int x, int y, int w, int h, int shift)
{
    if (!fb->px) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fb->w) w = fb->w - x;
    if (y + h > fb->h) h = fb->h - y;
    if (w <= 0 || h <= 0) return;
    const uint16_t mask = shift >= 2 ? 0x39E7 : 0x7BEF;   /* kanal sınırlarından taşan bitler silinir */
    const int sh = shift >= 2 ? 2 : 1;
    for (int j = 0; j < h; j++) {
        uint16_t* d = fb->px + (size_t)(y + j) * fb->w + x;
        for (int i = 0; i < w; i++) d[i] = (uint16_t)((d[i] >> sh) & mask);
    }
}
