#pragma once
/**
 * @file notif_visual.h
 * @brief Bildirim görselleri (2026-12-06): uygulama adı, yuvarlak simge, yazı tipleri, zaman metni. Bant, liste ve
 *        ayrıntı (uzun görünüm) aynı kuralları kullanır.
 *
 * Kaynak: Apple Human Interface Guidelines — Notifications, App icons, Typography, Accessibility (watchOS):
 *  - simge yuvarlak (sistem kare simgeyi daireye maskeler), siyah zemin yok;
 *  - kısa görünüm: simge + uygulama adı + başlık; uzun görünüm: üstte simge + uygulama adlı şerit (sash), başlık
 *    (Headline), metin (Body), en altta Dismiss;
 *  - yazı boyları (45 mm, xLarge): Headline 17 pt semibold, Body 17 pt, Footnote 13-14 pt. Ekranımız 410×502 px,
 *    Apple Watch 45 mm 396×484 px → 1 pt ≈ 2 px;
 *  - dokunma hedefi en az 44 pt (≈ 88 px), varsayılan; en küçük 28 pt.
 * Simgeler marka logosu değildir: Material Symbols (Apache-2.0) genel simge + uygulamanın bilinen rengi.
 */
#include <lvgl.h>
#include "notification_store.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char*           name;    /* "WhatsApp", "Messages" … (bilinmiyorsa paket adından) */
    const lv_image_dsc_t* glyph;   /* A8 beyaz boyanır */
    lv_color_t            color;   /* simge dairesi / şerit rengi */
} notif_vis_t;

void        notif_visual_get(const notification_entry_t* e, notif_vis_t* out, char* name_buf, size_t name_n);
lv_obj_t*   notif_icon_create(lv_obj_t* parent, const notification_entry_t* e, int32_t diameter);

typedef enum { NF_HEADLINE = 0, NF_BODY, NF_FOOTNOTE, NF_SHORT_TITLE, NF_COUNT } notif_font_t;
const lv_font_t* notif_font(notif_font_t f);

/* "now", "5m", "2h", "13:05", "06.12" */
void notif_fmt_age(const notification_entry_t* e, char* out, size_t n);
/* tek satırlık önizleme: ilk ~80 karakter, UTF-8'i bölmeden, satır sonları boşluk (ölçüm maliyeti sınırlı) */
void notif_short(const char* in, char* out, size_t n);

#ifdef __cplusplus
}
#endif
