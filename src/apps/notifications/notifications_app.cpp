/**
 * @file notifications_app.cpp
 * @brief Notifications app — ANCS-backed list + detail UI.
 *
 * v1 scope:
 *   - List view: app icon + sender + preview, en yenisi yukarıda
 *   - Detail view: tam mesaj, dismiss butonu
 *   - Empty state: BLE bağlantı durumuna göre yönlendirme
 *   - Live update: notification_store listener tetiklerse liste yenilenir
 *
 * v1 dışı:
 *   - Notification arrival animation (banner)
 *   - Per-app filter UI
 *   - Quick reply
 *   - Action buttons (Answer/Decline call)
 */

#include "../../services/notif_visual.h"
#include "notifications_app.h"
#include <time.h>
#include <stdio.h>
#include "../../core/app_manager.h"
#include "../../services/notification_store.h"
#include "../../services/ble_service.h"
#include "../../services/ancs_service.h"
#include <lvgl.h>
#include <esp_log.h>
#include <string.h>
#include <stdio.h>

/* v1.4.75 — Türkçe font'ları geçici kaldırdık. notif_font_* dosyaları
 * (kullanıcı şüphesi: display sorununa sebep olabilir, test edilecek) — şu
 * an LVGL'in stock montserrat font'larına geri dönüyoruz. Display çalışırsa
 * font integration sorunlu, çalışmazsa başka sebep. */
LV_FONT_DECLARE(notif_font_16);   /* 2026-12-05: Türkçe fontlar geri (ekran sorunu konnektörmüş) */
LV_FONT_DECLARE(notif_font_20);
LV_FONT_DECLARE(notif_font_24);

static const char* TAG = "Notif";

#define LIST_ROW_H 132   /* 2026-12-06 HIG: simge + ad/zaman + başlık + metin */
static lv_obj_t*  s_screen        = NULL;
static lv_obj_t*  s_list_view     = NULL;
static lv_obj_t*  s_detail_view   = NULL;
static lv_obj_t*  s_empty_view    = NULL;
static uint32_t   s_detail_uid    = 0;

/* ─── App icon / color mapping ─────────────────────────────────────────────── */

typedef struct {
    const char* bundle_substr;   /* e.g. "whatsapp" — case-insensitive substr match */
    const char* icon;            /* LV_SYMBOL glyph veya UTF-8 emoji */
    uint8_t     cr, cg, cb;
} app_visual_t;

/* v1.4.72 — Bundle ID substring match, iOS spec ile aligned:
 *   WhatsApp     net.whatsapp.WhatsApp     → "whatsapp"
 *   Calendar     com.apple.mobilecal       → "mobilecal"
 *   Mail         com.apple.mobilemail      → "mobilemail"
 *   Messages     com.apple.MobileSMS       → "mobilesms"
 *   Phone        com.apple.mobilephone     → "mobilephone"
 *   Reminders    com.apple.reminders       → "reminders"
 * LVGL'in built-in sembol seti sınırlı — en yakın anlamsal eşleşme + renk
 * kombinasyonuyla app ayırt edilir. */
static const app_visual_t s_app_visuals[] = {
    { "whatsapp",        LV_SYMBOL_ENVELOPE,0x25, 0xD3, 0x66 },  /* yeşil */
    { "mobilesms",       LV_SYMBOL_ENVELOPE,0x0A, 0x84, 0xFF },  /* iMessage mavi */
    { "messages",        LV_SYMBOL_ENVELOPE,0x0A, 0x84, 0xFF },
    { "mobilemail",      LV_SYMBOL_ENVELOPE,0x4F, 0xC3, 0xF7 },
    { "telegram",        LV_SYMBOL_ENVELOPE,0x2A, 0xAB, 0xEE },
    { "instagram",       LV_SYMBOL_IMAGE,   0xE4, 0x40, 0x5F },
    { "twitter",         LV_SYMBOL_BELL,    0x1D, 0xA1, 0xF2 },
    { "facebook",        LV_SYMBOL_HOME,    0x4E, 0x6C, 0xC4 },
    { "mobilephone",     LV_SYMBOL_CALL,    0x4C, 0xD9, 0x64 },
    { "mobilecal",       LV_SYMBOL_BELL,    0xFF, 0x3B, 0x30 },  /* takvim kırmızı */
    { "calendar",        LV_SYMBOL_BELL,    0xFF, 0x3B, 0x30 },
    { "reminders",       LV_SYMBOL_LIST,    0xFF, 0x9F, 0x0A },
};

/* Case-insensitive substring match. NULL safe. */
static bool ci_contains(const char* haystack, const char* needle)
{
    if (!haystack || !needle) return false;
    size_t hl = strlen(haystack);
    size_t nl = strlen(needle);
    if (nl == 0 || nl > hl) return false;
    for (size_t i = 0; i + nl <= hl; i++) {
        bool match = true;
        for (size_t j = 0; j < nl; j++) {
            char a = haystack[i+j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = a - 'A' + 'a';
            if (b >= 'A' && b <= 'Z') b = b - 'A' + 'a';
            if (a != b) { match = false; break; }
        }
        if (match) return true;
    }
    return false;
}

static const app_visual_t* resolve_visual(const notification_entry_t* e)
{
    if (!e) return NULL;
    for (size_t i = 0; i < sizeof(s_app_visuals)/sizeof(s_app_visuals[0]); i++) {
        if (ci_contains(e->app_id, s_app_visuals[i].bundle_substr)) {
            return &s_app_visuals[i];
        }
    }
    return NULL;
}

/* Default visual'lar (mapping yoksa kategoriden tahmin) */
static void category_fallback(const notification_entry_t* e,
                               const char** icon_out, uint8_t* r, uint8_t* g, uint8_t* b)
{
    switch (e->category) {
    case NOTIF_CAT_SOCIAL:        *icon_out = LV_SYMBOL_CALL;     *r=0x25;*g=0xD3;*b=0x66; break;
    case NOTIF_CAT_EMAIL:         *icon_out = LV_SYMBOL_ENVELOPE; *r=0x4F;*g=0xC3;*b=0xF7; break;
    case NOTIF_CAT_INCOMING_CALL: *icon_out = LV_SYMBOL_CALL;     *r=0x4C;*g=0xD9;*b=0x64; break;
    case NOTIF_CAT_SCHEDULE:      *icon_out = LV_SYMBOL_LIST;     *r=0xFF;*g=0x3B;*b=0x30; break;
    case NOTIF_CAT_NEWS:          *icon_out = LV_SYMBOL_FILE;     *r=0xFF;*g=0x9F;*b=0x0A; break;
    default:                       *icon_out = LV_SYMBOL_BELL;     *r=0x8E;*g=0x8E;*b=0x93; break;
    }
}

/* ─── Forward decls ────────────────────────────────────────────────────────── */

static void rebuild_list(void);
static void show_detail(uint32_t uid);
static void hide_detail(void);
static void show_empty(void);
static void hide_empty(void);

/* ─── Empty state ──────────────────────────────────────────────────────────── */

static void show_empty(void)
{
    if (s_empty_view) lv_obj_clear_flag(s_empty_view, LV_OBJ_FLAG_HIDDEN);
    if (s_list_view)  lv_obj_add_flag  (s_list_view,  LV_OBJ_FLAG_HIDDEN);
}

static void hide_empty(void)
{
    if (s_empty_view) lv_obj_add_flag(s_empty_view, LV_OBJ_FLAG_HIDDEN);
    if (s_list_view)  lv_obj_clear_flag(s_list_view, LV_OBJ_FLAG_HIDDEN);
}

static void build_empty(lv_obj_t* parent)
{
    s_empty_view = lv_obj_create(parent);
    lv_obj_remove_style_all(s_empty_view);
    lv_obj_set_size(s_empty_view, lv_pct(100), lv_pct(100));
    lv_obj_clear_flag(s_empty_view, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* icon = lv_label_create(s_empty_view);
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(icon, lv_color_make(0x3A, 0x3A, 0x3C), 0);
    lv_label_set_text(icon, LV_SYMBOL_BELL);
    lv_obj_align(icon, LV_ALIGN_CENTER, 0, -50);

    lv_obj_t* title = lv_label_create(s_empty_view);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_22, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_label_set_text(title, "No Notifications");
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 10);

    lv_obj_t* sub = lv_label_create(s_empty_view);
    lv_obj_set_style_text_color(sub, lv_color_make(0x8E, 0x8E, 0x93), 0);
    lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_16, 0);
    lv_obj_set_width(sub, 340);
    ble_state_t bs = ble_service_get_state();
    if (bs == BLE_STATE_BONDED) {
        lv_label_set_text(sub, "You're all caught up");
    } else if (bs == BLE_STATE_CONNECTED) {
        lv_label_set_text(sub, "Pairing with iPhone...");
    } else {
        lv_label_set_text(sub, "Pair your iPhone in Bluetooth settings");
    }
    lv_obj_align(sub, LV_ALIGN_CENTER, 0, 50);
}

/* ─── List view ────────────────────────────────────────────────────────────── */

static void list_row_click_cb(lv_event_t* e)
{
    uint32_t uid = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    show_detail(uid);
}

/* Satır sağ üstündeki zaman: bugün "14:32", dün "Dün", bu hafta "Pzt", daha eski "3 Ara". */
static void format_when(int64_t date, char* out, size_t cap)
{
    out[0] = 0;
    time_t now = time(NULL);
    if (date <= 0 || now < 1700000000) return;
    time_t d = (time_t)date;
    struct tm tn, td;
    localtime_r(&now, &tn);
    localtime_r(&d, &td);
    struct tm a = tn; a.tm_hour = 0; a.tm_min = 0; a.tm_sec = 0;
    struct tm b = td; b.tm_hour = 0; b.tm_min = 0; b.tm_sec = 0;
    long days = (long)((mktime(&a) - mktime(&b)) / 86400);
    static const char* const gun[7] = {"Paz", "Pzt", "Sal", "\xC3\x87ar", "Per", "Cum", "Cmt"};
    static const char* const ay[12] = {"Oca", "\xC5\x9Eub", "Mar", "Nis", "May", "Haz",
                                       "Tem", "A\xC4\x9Fu", "Eyl", "Eki", "Kas", "Ara"};
    if (days <= 0)      snprintf(out, cap, "%02d:%02d", td.tm_hour, td.tm_min);
    else if (days == 1) snprintf(out, cap, "D\xC3\xBCn");
    else if (days < 7)  snprintf(out, cap, "%s", gun[td.tm_wday]);
    else                snprintf(out, cap, "%d %s", td.tm_mday, ay[td.tm_mon]);
}

static void build_list_row(lv_obj_t* parent, const notification_entry_t* n, int32_t y)
{
    /* 2026-12-06 Apple HIG (notif_visual.h): %18 beyaz zemin, yuvarlak simge, uygulama adı + zaman (Footnote),
     * başlık (Headline), metnin ilk satırı (Body). */
    notif_vis_t vis; char vname[24]; notif_visual_get(n, &vis, vname, sizeof vname);
    lv_obj_t* row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
#ifdef DISP_CORNER_R
    lv_obj_set_size(row, 410 - 2 * 20, LIST_ROW_H);
    lv_obj_set_pos(row, 20, y);
#else
    lv_obj_set_size(row, lv_pct(96), LIST_ROW_H);
    lv_obj_set_pos(row, 8, y);
#endif
    /* 2026-12-08 Apple cam kart: beyaz %18 — perdenin buğulu zemini içinden görünür (kompozitör CAM_KART_OPA ile aynı) */
    lv_obj_set_style_bg_color(row, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(row, 46, 0);
    lv_obj_set_style_radius(row, 32, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(row, (void*)(uintptr_t)n->uid);
    lv_obj_add_event_cb(row, list_row_click_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)n->uid);

    lv_obj_t* ic = notif_icon_create(row, n, 60);
    lv_obj_set_pos(ic, 16, 16);

    lv_obj_t* an = lv_label_create(row);
    lv_obj_set_style_text_font(an, notif_font(NF_FOOTNOTE), 0);
    lv_obj_set_style_text_color(an, lv_color_make(0xA0, 0xA0, 0xA5), 0);
    lv_label_set_long_mode(an, LV_LABEL_LONG_DOT);
    lv_obj_set_height(an, lv_font_get_line_height(lv_obj_get_style_text_font(an, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
    lv_obj_set_width(an, 180);
    lv_label_set_text(an, vis.name);
    lv_obj_set_pos(an, 90, 12);

    char when[12]; notif_fmt_age(n, when, sizeof when);
    lv_obj_t* tl = lv_label_create(row);
    lv_obj_set_style_text_font(tl, notif_font(NF_FOOTNOTE), 0);
    lv_obj_set_style_text_color(tl, lv_color_make(0xA0, 0xA0, 0xA5), 0);
    lv_label_set_text(tl, when);
    lv_obj_align(tl, LV_ALIGN_TOP_RIGHT, -20, 12);

    lv_obj_t* title = lv_label_create(row);
    lv_obj_set_style_text_font(title, notif_font(NF_HEADLINE), 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_label_set_text(title, n->title[0] ? n->title : vis.name);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_height(title, lv_font_get_line_height(lv_obj_get_style_text_font(title, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
    lv_obj_set_width(title, 250);
    lv_obj_set_pos(title, 90, 42);

    if (n->message[0]) {
        lv_obj_t* prev = lv_label_create(row);
        lv_obj_set_style_text_font(prev, notif_font(NF_BODY), 0);
        lv_obj_set_style_text_color(prev, lv_color_make(0xEB, 0xEB, 0xF0), 0);
        { char m80[96]; notif_short(n->message, m80, sizeof m80); lv_label_set_text(prev, m80); }   /* tek satır: tamamını ölçme */
        lv_label_set_long_mode(prev, LV_LABEL_LONG_DOT);
        lv_obj_set_height(prev, lv_font_get_line_height(lv_obj_get_style_text_font(prev, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
        lv_obj_set_width(prev, 250);
        lv_obj_set_pos(prev, 90, 84);
    }
}

static void rebuild_list(void)
{
    if (!s_list_view) return;
    lv_obj_clean(s_list_view);

    size_t count = notification_store_count();
    if (count == 0) {
        show_empty();
        return;
    }
    hide_empty();

    /* Top spacer for "Notifications" header */
    lv_obj_t* header = lv_label_create(s_list_view);
    lv_obj_set_style_text_font(header, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(header, lv_color_white(), 0);
    lv_label_set_text(header, "Notifications");
#ifdef DISP_CORNER_R
    /* 2026-12-05: köşeleri yuvarlak ekran — başlık ortada, köşe eğrisine girmesin */
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 22);
    int32_t y = 70;
#else
    lv_obj_set_pos(header, 24, 16);
    int32_t y = 64;
#endif
    /* 2026-12-05: telefondaki zamana göre yeniden eskiye. Aynı zamanlılar geliş sırasını korur
     * (kararlı ekleme sıralaması; depo sırası 0 = en son gelen). */
    const notification_entry_t* order[NOTIF_STORE_CAPACITY];
    size_t m = 0;
    for (size_t i = 0; i < count && m < NOTIF_STORE_CAPACITY; i++) {
        const notification_entry_t* n = notification_store_at(i);
        if (!n) continue;
        if (!n->title[0] && !n->message[0]) continue;   /* içeriği henüz gelmemiş taslak ("(no title)") */
        size_t j = m++;
        while (j > 0 && order[j - 1]->date < n->date) { order[j] = order[j - 1]; j--; }
        order[j] = n;
    }
    for (size_t i = 0; i < m; i++) {
        build_list_row(s_list_view, order[i], y);
        y += LIST_ROW_H + 10;
    }
#ifdef DISP_CORNER_R
    {   /* son satır alt köşelerin üstüne kaydırılabilsin */
        lv_obj_t* pad = lv_obj_create(s_list_view);
        lv_obj_remove_style_all(pad);
        lv_obj_set_size(pad, 10, DISP_CORNER_R);
        lv_obj_set_pos(pad, 0, y);
    }
#endif
}

/* ─── Detail view ──────────────────────────────────────────────────────────── */

static void detail_back_cb(lv_event_t* e)
{
    (void)e;
    hide_detail();
}

static void detail_dismiss_cb(lv_event_t* e)
{
    (void)e;
    if (s_detail_uid != 0) {
        ancs_service_dismiss(s_detail_uid);
    }
    hide_detail();
}

static void show_detail(uint32_t uid)
{
    const notification_entry_t* n = notification_store_get(uid);
    if (!n) return;
    s_detail_uid = uid;

    if (!s_detail_view) {
        s_detail_view = lv_obj_create(s_screen);
        lv_obj_remove_style_all(s_detail_view);
        lv_obj_set_size(s_detail_view, lv_pct(100), lv_pct(100));
        /* 2026-12-08 cam zemin idi; 2026-12-10 kullanıcı: "BLE bildirimine tıklayınca üst üste binen bildirimler oluyor" —
         * buğulu zeminde arkadaki ekran ayrıntının altından görünüyordu. Apple uzun görünümü gibi opak siyah zemin. */
        lv_obj_set_style_bg_color(s_detail_view, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_detail_view, LV_OPA_COVER, 0);
        lv_obj_add_flag(s_detail_view, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scroll_dir(s_detail_view, LV_DIR_VER);
    } else {
        lv_obj_clean(s_detail_view);
        lv_obj_clear_flag(s_detail_view, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_list_view) lv_obj_add_flag(s_list_view, LV_OBJ_FLAG_HIDDEN);

    /* 2026-12-06 Apple HIG uzun görünüm: üstte uygulama renginde şerit (simge + ad + zaman; dokununca listeye döner),
     * başlık (Headline), alt başlık, metin (Body, tamamı, kaydırılır), en altta tam genişlik Dismiss (≥ 44 pt). */
    lv_obj_set_flex_flow(s_detail_view, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_detail_view, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(s_detail_view, 22, 0);
    lv_obj_set_style_pad_bottom(s_detail_view, 70, 0);
    lv_obj_set_style_pad_row(s_detail_view, 14, 0);
    notif_vis_t vis; char vname[24]; notif_visual_get(n, &vis, vname, sizeof vname);

    lv_obj_t* sash = lv_obj_create(s_detail_view);
    lv_obj_remove_style_all(sash);
    lv_obj_set_size(sash, 340, 84);
    lv_obj_set_style_radius(sash, 42, 0);
    lv_obj_set_style_bg_color(sash, lv_color_white(), 0);   /* 2026-12-08 cam kart (Apple) */
    lv_obj_set_style_bg_opa(sash, 46, 0);
    lv_obj_clear_flag(sash, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(sash, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sash, detail_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* ic = notif_icon_create(sash, n, 60);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_t* an = lv_label_create(sash);
    lv_obj_set_style_text_font(an, notif_font(NF_FOOTNOTE), 0);
    lv_obj_set_style_text_color(an, lv_color_white(), 0);
    lv_label_set_long_mode(an, LV_LABEL_LONG_DOT);
    lv_obj_set_height(an, lv_font_get_line_height(lv_obj_get_style_text_font(an, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
    lv_obj_set_width(an, 170);
    lv_label_set_text(an, vis.name);
    lv_obj_align(an, LV_ALIGN_LEFT_MID, 84, 0);
    char when[12]; notif_fmt_age(n, when, sizeof when);
    lv_obj_t* tm = lv_label_create(sash);
    lv_obj_set_style_text_font(tm, notif_font(NF_FOOTNOTE), 0);
    lv_obj_set_style_text_color(tm, lv_color_make(0xE0, 0xE0, 0xE5), 0);
    lv_label_set_text(tm, when);
    lv_obj_align(tm, LV_ALIGN_RIGHT_MID, -22, 0);

    lv_obj_t* title = lv_label_create(s_detail_view);
    lv_obj_set_style_text_font(title, notif_font(NF_HEADLINE), 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_set_width(title, 330);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_label_set_text(title, n->title[0] ? n->title : vis.name);

    if (n->subtitle[0]) {
        lv_obj_t* sub = lv_label_create(s_detail_view);
        lv_obj_set_style_text_font(sub, notif_font(NF_FOOTNOTE), 0);
        lv_obj_set_style_text_color(sub, lv_color_make(0xA0, 0xA0, 0xA5), 0);
        lv_obj_set_width(sub, 330);
        lv_label_set_long_mode(sub, LV_LABEL_LONG_WRAP);
        lv_label_set_text(sub, n->subtitle);
    }

    lv_obj_t* msg = lv_label_create(s_detail_view);
    lv_obj_set_style_text_font(msg, notif_font(NF_BODY), 0);
    lv_obj_set_style_text_color(msg, lv_color_white(), 0);
    lv_obj_set_width(msg, 330);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_label_set_text(msg, n->message[0] ? n->message : "");

    lv_obj_t* dismiss = lv_button_create(s_detail_view);
    lv_obj_set_size(dismiss, 330, 88);
    lv_obj_set_style_radius(dismiss, 44, 0);
    lv_obj_set_style_bg_color(dismiss, lv_color_white(), 0);   /* 2026-12-08 cam düğme */
    lv_obj_set_style_bg_opa(dismiss, 46, 0);
    lv_obj_set_style_bg_opa(dismiss, 90, LV_STATE_PRESSED);
    lv_obj_set_style_bg_grad_dir(dismiss, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_shadow_width(dismiss, 0, 0);
    lv_obj_set_style_margin_top(dismiss, 14, 0);
    lv_obj_add_event_cb(dismiss, detail_dismiss_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* dl = lv_label_create(dismiss);
    lv_obj_set_style_text_font(dl, notif_font(NF_BODY), 0);
    lv_obj_set_style_text_color(dl, lv_color_white(), 0);
    lv_label_set_text(dl, "Dismiss");
    lv_obj_center(dl);
    lv_obj_scroll_to_y(s_detail_view, 0, LV_ANIM_OFF);
}

static void hide_detail(void)
{
    s_detail_uid = 0;
    if (s_detail_view) {
        lv_obj_add_flag(s_detail_view, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_list_view) lv_obj_clear_flag(s_list_view, LV_OBJ_FLAG_HIDDEN);
}

/* ─── Store listener (called from BLE task — must lv_async_call) ──────────── */

static void async_refresh(void* /*arg*/)
{
    /* If detail view is open and target removed, close it */
    if (s_detail_uid != 0 && notification_store_get(s_detail_uid) == NULL) {
        hide_detail();
    }
    rebuild_list();
    notification_store_mark_all_read();   /* 2026-12-07: liste görünürken gelen de görüldü sayılır (Apple kırmızı nokta) */
}

static void store_listener(notif_event_type_t evt, uint32_t uid, void* /*user_data*/)
{
    (void)evt; (void)uid;
    /* BLE task'tan tetiklenir — LVGL'i doğrudan dokunma, async ile UI thread'e at */
    lv_async_call(async_refresh, NULL);
}

/* ─── App lifecycle ────────────────────────────────────────────────────────── */

static void on_start(lv_obj_t* screen)
{
    ESP_LOGI(TAG, "Notifications app start");
    s_screen = screen;
    s_detail_uid = 0;
    s_detail_view = NULL;

    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    /* Container: list view (scrollable) */
    s_list_view = lv_obj_create(screen);
    lv_obj_remove_style_all(s_list_view);
    lv_obj_set_size(s_list_view, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(s_list_view, LV_OPA_TRANSP, 0);
    lv_obj_set_scroll_dir(s_list_view, LV_DIR_VER);

    /* Empty state overlay */
    build_empty(screen);

    app_manager_enable_gestures(screen);

    /* Listener subscribe + initial render. v1.4.70: add_listener (multi). */
    notification_store_add_listener(store_listener, NULL);
    rebuild_list();
    /* 2026-12-07 (Apple: kırmızı nokta okunmamış bildirim demek): Bildirim Merkezi açılınca hepsi okundu */
    notification_store_mark_all_read();
}

static void on_resume(void)
{
    /* BLE state değişmiş olabilir, listeyi tazele */
    rebuild_list();
    notification_store_mark_all_read();
}

static void on_pause(void)  {}
static void on_stop(void)   {
    notification_store_remove_listener(store_listener, NULL);
    s_screen      = NULL;
    s_list_view   = NULL;
    s_detail_view = NULL;
    s_empty_view  = NULL;
    s_detail_uid  = 0;
}

static bool on_event(const os_event_t* /*e*/) { return false; }

static const app_interface_t s_iface = {
    .on_start  = on_start,
    .on_resume = on_resume,
    .on_pause  = on_pause,
    .on_stop   = on_stop,
    .on_event  = on_event,
    .name      = "Notifications",
};

const app_interface_t* notifications_app_get_interface(void) { return &s_iface; }


/* ─── 2026-12-05: bildirim merkezi perdesi için dış API ─────────────────────── */
bool notifications_app_list_scrollable_at_top(void)
{
    if (!s_list_view) return true;
    if (s_detail_view && !lv_obj_has_flag(s_detail_view, LV_OBJ_FLAG_HIDDEN)) return false;
    return lv_obj_get_scroll_y(s_list_view) <= 0;
}
bool notifications_app_detail_open(void)
{
    return s_detail_view && !lv_obj_has_flag(s_detail_view, LV_OBJ_FLAG_HIDDEN);
}
void notifications_app_close_detail(void)
{
    if (notifications_app_detail_open()) hide_detail();
}
void notifications_app_open_detail(uint32_t uid)
{
    if (uid && notification_store_get(uid)) show_detail(uid);
}
bool notifications_app_list_can_scroll(void)
{
    if (!s_list_view) return false;
    return lv_obj_get_scroll_y(s_list_view) > 0 || lv_obj_get_scroll_bottom(s_list_view) > 0;
}
