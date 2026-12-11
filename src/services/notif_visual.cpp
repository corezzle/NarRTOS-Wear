/**
 * @file notif_visual.cpp
 * @brief Bildirim görselleri. Bkz. notif_visual.h.
 */
#include "notif_visual.h"
#include "../assets/app_icons.h"
#include "../assets/ttf/ttf_fonts.h"
#include "../assets/emoji_noto.h"
#include <ctype.h>
#include <strings.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <esp_timer.h>

LV_FONT_DECLARE(notif_font_16);
LV_FONT_DECLARE(notif_font_20);
LV_FONT_DECLARE(notif_font_24);

typedef struct { const char* key; const char* name; const lv_image_dsc_t* glyph; uint8_t r, g, b; } app_map_t;

/* Paket adında geçen parça → ad, genel simge, uygulamanın bilinen rengi */
static const app_map_t k_apps[] = {
    { "nar.wifi",    "Wi-Fi",     &ni_bell,     0x0A, 0x84, 0xFF },   /* 2026-12-10 sistem bildirimi */
    { "nar.bluetooth", "Bluetooth", &ni_bell,   0x0A, 0x84, 0xFF },
    { "whatsapp",    "WhatsApp",  &ni_chat,     0x25, 0xD3, 0x66 },
    { "mobilesms",   "Messages",  &ni_chat,     0x30, 0xD1, 0x58 },
    { "messages",    "Messages",  &ni_chat,     0x30, 0xD1, 0x58 },
    { "mobilemail",  "Mail",      &ni_mail,     0x0A, 0x84, 0xFF },
    { "gmail",       "Gmail",     &ni_mail,     0xEA, 0x43, 0x35 },
    { "outlook",     "Outlook",   &ni_mail,     0x0F, 0x6C, 0xBD },
    { "telegram",    "Telegram",  &ni_send,     0x2A, 0xAB, 0xEE },
    { "instagram",   "Instagram", &ni_camera,   0xE4, 0x40, 0x5F },
    { "facebook",    "Facebook",  &ni_thumb,    0x18, 0x77, 0xF2 },
    { "twitter",     "X",         &ni_bell,     0x3A, 0x3A, 0x3C },
    { "tweetie",     "X",         &ni_bell,     0x3A, 0x3A, 0x3C },
    { "getir",       "Getir",     &ni_bell,     0x5D, 0x3E, 0xBC },
    { "slack",       "Slack",     &ni_chat,     0x61, 0x1F, 0x69 },
    { "teams",       "Teams",     &ni_chat,     0x50, 0x59, 0xC9 },
    { "mobilephone", "Phone",     &ni_call,     0x30, 0xD1, 0x58 },
    { "facetime",    "FaceTime",  &ni_call,     0x30, 0xD1, 0x58 },
    { "mobilecal",   "Calendar",  &ni_calendar, 0xFF, 0x3B, 0x30 },
    { "calendar",    "Calendar",  &ni_calendar, 0xFF, 0x3B, 0x30 },
    { "reminders",   "Reminders", &ni_check,    0xFF, 0x9F, 0x0A },
    { "news",        "News",      &ni_news,     0xFF, 0x37, 0x5F },
};

static bool ci_contains(const char* h, const char* n)
{
    if (!h || !n) return false;
    const size_t hl = strlen(h), nl = strlen(n);
    if (!nl || nl > hl) return false;
    for (size_t i = 0; i + nl <= hl; i++) {
        size_t j = 0;
        while (j < nl && tolower((unsigned char)h[i + j]) == tolower((unsigned char)n[j])) j++;
        if (j == nl) return true;
    }
    return false;
}

void notif_visual_get(const notification_entry_t* e, notif_vis_t* o, char* nb, size_t nn)
{
    for (size_t i = 0; i < sizeof k_apps / sizeof k_apps[0]; i++) {
        if (ci_contains(e->app_id, k_apps[i].key)) {
            o->name = k_apps[i].name; o->glyph = k_apps[i].glyph;
            o->color = lv_color_make(k_apps[i].r, k_apps[i].g, k_apps[i].b);
            return;
        }
    }
    /* bilinmeyen: kategoriye göre simge, paket adının son parçası ad (com.example.myApp → MyApp) */
    switch (e->category) {
        case NOTIF_CAT_EMAIL:         o->glyph = &ni_mail;     o->color = lv_color_make(0x0A, 0x84, 0xFF); break;
        case NOTIF_CAT_SOCIAL:        o->glyph = &ni_chat;     o->color = lv_color_make(0x30, 0xD1, 0x58); break;
        case NOTIF_CAT_INCOMING_CALL:
        case NOTIF_CAT_MISSED_CALL:   o->glyph = &ni_call;     o->color = lv_color_make(0x30, 0xD1, 0x58); break;
        case NOTIF_CAT_SCHEDULE:      o->glyph = &ni_calendar; o->color = lv_color_make(0xFF, 0x3B, 0x30); break;
        case NOTIF_CAT_NEWS:          o->glyph = &ni_news;     o->color = lv_color_make(0xFF, 0x37, 0x5F); break;
        default:                      o->glyph = &ni_bell;     o->color = lv_color_make(0x63, 0x63, 0x66); break;
    }
    /* paket adının son anlamlı parçası: com.ntech.app → "Ntech", com.getir.ios → "Getir" (genel son ekler atlanır) */
    static const char* const k_generic[] = {"app", "ios", "iphone", "mobile", "panel", "client", "prod", "release", "main"};
    char tmp[64]; snprintf(tmp, sizeof tmp, "%s", e->app_id);
    const char* last = NULL;
    for (int guard = 0; guard < 4; guard++) {
        char* dot = strrchr(tmp, '.');
        last = dot ? dot + 1 : tmp;
        bool gen = false;
        for (size_t k = 0; k < sizeof k_generic / sizeof k_generic[0]; k++) if (!strcasecmp(last, k_generic[k])) gen = true;
        if (!gen || !dot) break;
        *dot = 0;
    }
    if (nb && nn) {
        snprintf(nb, nn, "%s", (last && last[0]) ? last : "Notification");
        if (nb[0]) nb[0] = (char)toupper((unsigned char)nb[0]);
        o->name = nb;
    } else o->name = "Notification";
}

lv_obj_t* notif_icon_create(lv_obj_t* parent, const notification_entry_t* e, int32_t d)
{
    notif_vis_t v; char nb[24]; notif_visual_get(e, &v, nb, sizeof nb);
    lv_obj_t* c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, d, d);
    lv_obj_set_style_radius(c, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(c, v.color, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_clear_flag(c, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_add_flag(c, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_t* im = lv_image_create(c);
    lv_image_set_src(im, v.glyph);
    /* simge dairenin ~%58'i (60 px kaynak) */
    const int32_t g = d * 58 / 100;
    lv_image_set_scale(im, (uint32_t)(256 * g / 60));
    lv_obj_set_style_image_recolor(im, lv_color_white(), 0);
    lv_obj_set_style_image_recolor_opa(im, LV_OPA_COVER, 0);
    lv_obj_center(im);
    return c;
}

#if LV_USE_IMGFONT
static const void* emoji_path_cb(const lv_font_t* font, uint32_t unicode, uint32_t unicode_next, int32_t* offset_y, void* ud)
{
    (void)font; (void)unicode_next; (void)ud;
    const lv_image_dsc_t* img = emoji_noto_get(unicode);
    if (img && offset_y) *offset_y = 0;
    return img;
}
#endif

#if LV_USE_IMGFONT && defined(NAR_TTF_FONTS) && NAR_TTF_FONTS && LV_USE_TINY_TTF
/* 2026-12-07: emoji önce TinyTTF'e soruluyordu; bulunamayınca her karede her emoji için stbtt araması + LV_LOG_ERROR
 * ("cache not allocated", seri porta ~1 ms) → bildirim ekranında 117 hata satırı, kare 120+ ms. Emoji görseli olan
 * karakterde TinyTTF hiç sorulmaz, LVGL doğrudan yedek emoji yazı tipine geçer. Satır ölçüleri TinyTTF'te kalır. */
static bool (*s_ttf_get_dsc)(const lv_font_t*, lv_font_glyph_dsc_t*, uint32_t, uint32_t) = NULL;
static bool ttf_get_dsc_skip_emoji(const lv_font_t* font, lv_font_glyph_dsc_t* dsc, uint32_t cp, uint32_t next)
{
    if (cp >= 0x2000 && emoji_noto_get(cp)) return false;
    return s_ttf_get_dsc(font, dsc, cp, next);
}
#endif

const lv_font_t* notif_font(notif_font_t f)
{
    static const lv_font_t* s_f[NF_COUNT] = {};
    if (!s_f[0]) {
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS && LV_USE_TINY_TTF
        /* 2026-12-06: kerning KAPALI — açıkken 20 satırlık liste ölçümü 8,6 sn donma yaptı (çift başına GPOS araması).
         * Apple xLarge: Headline 17 pt / Body 17 pt / Footnote 13-14 pt; 1 pt ≈ 2 px (Poppins, Türkçe harfli) */
        s_f[NF_HEADLINE]    = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 32, LV_FONT_KERNING_NONE, 96);
        s_f[NF_BODY]        = lv_tiny_ttf_create_data_ex(ttf_poppins_medium, ttf_poppins_medium_size, 30, LV_FONT_KERNING_NONE, 128);
        s_f[NF_FOOTNOTE]    = lv_tiny_ttf_create_data_ex(ttf_poppins_medium, ttf_poppins_medium_size, 24, LV_FONT_KERNING_NONE, 64);
        s_f[NF_SHORT_TITLE] = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 38, LV_FONT_KERNING_NONE, 64);
#endif
#if LV_USE_IMGFONT
        /* 2026-12-06: renkli emoji — yazı tipinde olmayan karakter için LVGL yedek yazı tipine bakar (font->fallback) */
        static lv_font_t* s_emoji = NULL;
        if (!s_emoji) s_emoji = lv_imgfont_create(EMOJI_NOTO_SIZE, emoji_path_cb, NULL);
        if (s_emoji) {
            for (int i = 0; i < NF_COUNT; i++)
                if (s_f[i]) {
                    lv_font_t* ff = (lv_font_t*)s_f[i];
                    ff->fallback = s_emoji;   /* TinyTTF yazı tipleri RAM'de, değiştirilebilir */
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS && LV_USE_TINY_TTF
                    if (!s_ttf_get_dsc) s_ttf_get_dsc = ff->get_glyph_dsc;
                    if (ff->get_glyph_dsc == s_ttf_get_dsc) ff->get_glyph_dsc = ttf_get_dsc_skip_emoji;
#endif
                }
        }
#endif
        if (!s_f[NF_HEADLINE])    s_f[NF_HEADLINE] = &notif_font_24;
        if (!s_f[NF_BODY])        s_f[NF_BODY] = &notif_font_20;
        if (!s_f[NF_FOOTNOTE])    s_f[NF_FOOTNOTE] = &notif_font_16;
        if (!s_f[NF_SHORT_TITLE]) s_f[NF_SHORT_TITLE] = &notif_font_24;
    }
    return s_f[f < NF_COUNT ? f : NF_BODY];
}

void notif_fmt_age(const notification_entry_t* e, char* out, size_t n)
{
    const time_t now = time(NULL);
    if (e->date > 1700000000 && now > 1700000000) {
        const long d = (long)(now - (time_t)e->date);
        if (d < 60) { snprintf(out, n, "now"); return; }
        if (d < 3600) { snprintf(out, n, "%ldm", d / 60); return; }
        struct tm a, b; time_t t = (time_t)e->date; localtime_r(&t, &a); localtime_r(&now, &b);
        if (a.tm_yday == b.tm_yday && a.tm_year == b.tm_year) snprintf(out, n, "%02d:%02d", a.tm_hour, a.tm_min);
        else snprintf(out, n, "%02d.%02d", a.tm_mday, a.tm_mon + 1);
        return;
    }
    const int64_t age_s = (esp_timer_get_time() - e->received_us) / 1000000;
    if (age_s < 60) snprintf(out, n, "now");
    else if (age_s < 3600) snprintf(out, n, "%lldm", (long long)(age_s / 60));
    else snprintf(out, n, "%lldh", (long long)(age_s / 3600));
}

void notif_short(const char* in, char* out, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; in && in[i] && o + 5 < n && o < 80; ) {
        const unsigned char c = (unsigned char)in[i];
        const size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (len == 1) { out[o++] = (c == '\n' || c == '\r') ? ' ' : (char)c; i++; continue; }
        if (o + len >= n) break;
        memcpy(out + o, in + i, len); o += len; i += len;
    }
    out[o] = 0;
}
