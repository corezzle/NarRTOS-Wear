/**
 * @file condensed_digits.c
 * @brief Ultra kadranı için ince-uzun (yatayda daraltılmış) rakamlar: TTF'ten bir kez A8 bitmap üretir.
 *
 * TinyTTF tek ölçek kullanır; stb_truetype ise x/y ölçeğini ayrı alır. Rakamlar (0-9 ve ':') açılışta PSRAM'e
 * çizilir, kadran bunları A8 görüntü olarak boyar (renk = recolor). LVGL belleğini kullanmaz.
 */
#include "condensed_digits.h"
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STB_TRUETYPE_STATIC
#define STBTT_malloc(x, u) ((void)(u), heap_caps_malloc((x), MALLOC_CAP_SPIRAM))
#define STBTT_free(x, u)   ((void)(u), heap_caps_free(x))
#include "src/libs/tiny_ttf/stb_truetype_htcw.h"

static const char* TAG = "CDig";
static const char  CHARS[] = "0123456789:";
#define NCH 11

static cdig_glyph_t s_g[NCH];
static bool         s_ready = false;
static float        s_h = 0, s_xs = 0;

bool cdig_init(const uint8_t* ttf, float digit_h, float xscale)
{
    if (s_ready && digit_h == s_h && xscale == s_xs) return true;
    for (int i = 0; i < NCH; i++) { heap_caps_free(s_g[i].buf); memset(&s_g[i], 0, sizeof s_g[i]); }
    s_ready = false;
    stbtt_fontinfo f;
    if (!stbtt_InitFont(&f, ttf, stbtt_GetFontOffsetForIndex(ttf, 0))) { ESP_LOGW(TAG, "font acilamadi"); return false; }
    /* ölçek: '0' rakamının yüksekliği digit_h olsun */
    int x0, y0, x1, y1;
    const int g0 = stbtt_FindGlyphIndex(&f, '0');
    stbtt_GetGlyphBox(&f, g0, &x0, &y0, &x1, &y1);
    const float sy = digit_h / (float)(y1 - y0), sx = sy * xscale;
    for (int i = 0; i < NCH; i++) {
        const int gi = stbtt_FindGlyphIndex(&f, CHARS[i]);
        int bx0, by0, bx1, by1, adv, lsb;
        stbtt_GetGlyphBitmapBox(&f, gi, sx, sy, &bx0, &by0, &bx1, &by1);
        stbtt_GetGlyphHMetrics(&f, gi, &adv, &lsb);
        const int w = bx1 - bx0, h = by1 - by0;
        cdig_glyph_t* g = &s_g[i];
        g->adv = (int)(adv * sx + 0.5f); g->ofs_x = bx0; g->ofs_y = by0;
        if (w <= 0 || h <= 0) continue;
        g->buf = (uint8_t*)heap_caps_calloc(1, (size_t)w * h, MALLOC_CAP_SPIRAM);
        if (!g->buf) continue;
        stbtt_MakeGlyphBitmap(&f, g->buf, w, h, w, sx, sy, gi);
        g->img.header.magic = LV_IMAGE_HEADER_MAGIC;
        g->img.header.cf = LV_COLOR_FORMAT_A8;
        g->img.header.w = (uint32_t)w; g->img.header.h = (uint32_t)h; g->img.header.stride = (uint32_t)w;
        g->img.data_size = (uint32_t)(w * h);
        g->img.data = g->buf;
    }
    s_h = digit_h; s_xs = xscale; s_ready = true;
    ESP_LOGI(TAG, "rakamlar hazir: yukseklik %.0f, x %.2f", digit_h, xscale);
    return true;
}

const cdig_glyph_t* cdig_get(char ch)
{
    if (!s_ready) return NULL;
    const char* p = strchr(CHARS, ch);
    return p && *p ? &s_g[p - CHARS] : NULL;
}
#else
bool cdig_init(const uint8_t* ttf, float digit_h, float xscale) { (void)ttf; (void)digit_h; (void)xscale; return false; }
const cdig_glyph_t* cdig_get(char ch) { (void)ch; return NULL; }
#endif
