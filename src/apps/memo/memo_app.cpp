/**
 * @file memo_app.cpp
 * @brief Voice Memos (2026-12-09): kayıt + telefonda dinleme (QR). Servis: memo_service.
 *
 * Düzen (Apple Voice Memos sadeliği): üstte başlık ve süre, ortada büyük kırmızı kayıt düğmesi (kayıtta kırmızı
 * kare = durdur) ve düzey çubuğu, altta "N recordings" ve "Listen on phone". Telefon akışı kartvizitle aynı:
 * 1. QR Wi-Fi'ye katılır, katılınca 2. QR http://192.168.4.1/memos sayfasını Safari'de açar.
 * Kayıt uygulamadan çıkınca da sürer; ekran kararsa da sürer (memo_service PM kilidi tutar).
 */
#include "memo_app.h"
#include "../../services/memo_service.h"
#include "../../services/card_paste_service.h"
#include "../../services/power_service.h"
#include "../../assets/memo_icons.h"
#include "../../services/notif_visual.h"   /* Türkçe/özel karakterli yazı tipi (· vb.) */
#include <lvgl.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define C_RED   lv_color_make(0xFF, 0x37, 0x5F)
#define C_GRAY  lv_color_make(0x9A, 0x9A, 0x9F)
#define C_CARD  lv_color_make(0x2C, 0x2C, 0x2E)
#define C_BLUE  lv_color_make(0x3A, 0x9C, 0xFF)

static lv_obj_t* s_screen = NULL;
static lv_obj_t *s_time = NULL, *s_btn = NULL, *s_btn_ic = NULL, *s_bar = NULL, *s_info = NULL, *s_err = NULL;
static lv_timer_t* s_t = NULL;
static int s_count = -1;

/* telefon ekranı */
static lv_obj_t *s_qr = NULL, *s_qr_title = NULL, *s_qr_hint = NULL;
static bool s_qr_url = false;
static bool s_phone = false;

static void build(void);
static void build_phone(void);
static void build_list(void);
static bool s_list = false;

static void say_guncelle(void)
{
    static memo_info_t a[64];
    s_count = memo_list(a, 64);
    if (!s_info) return;
    const uint32_t f = memo_free_secs();
    if (s_count == 0) lv_label_set_text_fmt(s_info, "No recordings  \xC2\xB7  ~%lu min free", (unsigned long)(f / 60));
    else lv_label_set_text_fmt(s_info, "%d recording%s  \xC2\xB7  ~%lu min free", s_count, s_count == 1 ? "" : "s", (unsigned long)(f / 60));
}

static void durum_guncelle(void)
{
    const bool rec = memo_recording();
    if (s_time) {
        const uint32_t ms = rec ? memo_record_ms() : 0;
        lv_label_set_text_fmt(s_time, "%02lu:%02lu.%lu", (unsigned long)(ms / 60000), (unsigned long)(ms / 1000 % 60), (unsigned long)(ms / 100 % 10));
        lv_obj_set_style_text_color(s_time, rec ? C_RED : lv_color_white(), 0);
    }
    if (s_btn_ic) {
        lv_image_set_src(s_btn_ic, rec ? &memo_icon_stop : &memo_icon_mic);
    }
    if (s_bar) lv_bar_set_value(s_bar, rec ? memo_level() : 0, LV_ANIM_OFF);
    if (s_err) {
        const char* e = memo_last_error();
        lv_label_set_text(s_err, e && e[0] ? e : "");
    }
}

static void tick(lv_timer_t*)
{
    if (s_phone) {
        power_service_user_activity(POWER_WAKE_SRC_TOUCH);   /* telefonla uğraşırken ekran kararmasın */
        if (!s_qr_url && s_qr && card_paste_client_joined()) {
            s_qr_url = true;
            static const char url[] = "http://192.168.4.1/memos";
            lv_qrcode_update(s_qr, url, sizeof url - 1);
            if (s_qr_title) lv_label_set_text(s_qr_title, "2. Scan again");
            if (s_qr_hint) lv_label_set_text(s_qr_hint, "Opens your recordings in Safari.");
        }
        if (!card_paste_running()) { s_phone = false; build(); }
        return;
    }
    if (s_list) return;
    static bool onceki = false;
    const bool rec = memo_recording();
    if (rec) power_service_user_activity(POWER_WAKE_SRC_TOUCH);   /* kayıtta ekran açık kalsın (süre görünsün) */
    if (memo_take_saved() || (onceki && !rec)) say_guncelle();
    onceki = rec;
    durum_guncelle();
}

static void rec_cb(lv_event_t*)
{
    if (memo_recording()) memo_record_stop();
    else memo_record_start();
    durum_guncelle();
}

static void phone_done_now(void*) { card_paste_stop(); s_phone = false; if (s_screen) build(); }
static void phone_done_cb(lv_event_t*) { lv_async_call(phone_done_now, NULL); }
static void phone_open_now(void*) { if (!s_screen) return; if (memo_recording()) memo_record_stop(); build_phone(); }
static void phone_cb(lv_event_t*) { lv_async_call(phone_open_now, NULL); }

static lv_obj_t* etiket(lv_obj_t* p, const lv_font_t* f, lv_color_t c, const char* t)
{
    lv_obj_t* l = lv_label_create(p);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, c, 0);
    lv_label_set_text(l, t);
    return l;
}

static lv_obj_t* hap(lv_obj_t* p, const char* text, const lv_image_dsc_t* ic, int32_t y, lv_event_cb_t cb)
{
    lv_obj_t* b = lv_button_create(p);
    lv_obj_set_size(b, 300, 60);
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, y);
    lv_obj_set_style_radius(b, 30, 0);
    lv_obj_set_style_bg_color(b, C_CARD, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(b, 10, 0);
    if (ic) {
        lv_obj_t* i = lv_image_create(b);
        lv_image_set_src(i, ic);
        lv_obj_set_style_image_recolor(i, C_BLUE, 0);
        lv_obj_set_style_image_recolor_opa(i, LV_OPA_COVER, 0);
        lv_obj_set_size(i, 32, 32);
        lv_image_set_inner_align(i, LV_IMAGE_ALIGN_CENTER);
        lv_image_set_scale(i, 256 * 32 / 40);
    }
    lv_obj_t* l = etiket(b, &lv_font_montserrat_20, C_BLUE, text);
    (void)l;
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

/* ── kayıt listesi (saatte) ─────────────────────────────────────────────── */
static memo_info_t s_items[64];
static int s_nitems = 0;
static lv_obj_t* s_modal = NULL;
static int s_sel = -1;

static void list_back_now(void*) { s_list = false; if (s_screen) build(); }
static void list_back_cb(lv_event_t*) { lv_async_call(list_back_now, NULL); }
static void modal_close(void) { if (s_modal) { lv_obj_delete(s_modal); s_modal = NULL; } s_sel = -1; }
static void del_cancel_cb(lv_event_t*) { modal_close(); }
static void del_now(void*) { if (s_sel >= 0 && s_sel < s_nitems) memo_delete(s_items[s_sel].name); modal_close(); if (s_screen && s_list) build_list(); }
static void del_ok_cb(lv_event_t*) { lv_async_call(del_now, NULL); }

static void tarih(const memo_info_t* m, char* b, size_t n)
{
    if (m->mtime > 1700000000u) {
        time_t tt = (time_t)m->mtime; struct tm tm; localtime_r(&tt, &tm);
        static const char* ay[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        snprintf(b, n, "%s %d, %02d:%02d  \xC2\xB7  %lu:%02lu", ay[tm.tm_mon % 12], tm.tm_mday, tm.tm_hour, tm.tm_min,
                 (unsigned long)(m->secs / 60), (unsigned long)(m->secs % 60));
    } else snprintf(b, n, "%lu:%02lu", (unsigned long)(m->secs / 60), (unsigned long)(m->secs % 60));
}

static void row_cb(lv_event_t* e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_nitems || s_modal) return;
    s_sel = i;
    s_modal = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_modal);
    lv_obj_set_size(s_modal, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_modal, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_90, 0);
    lv_obj_add_flag(s_modal, LV_OBJ_FLAG_CLICKABLE);
    char b[64]; snprintf(b, sizeof b, "Recording %d", atoi(s_items[i].name + 1));
    lv_obj_t* t = etiket(s_modal, &lv_font_montserrat_28, lv_color_white(), b);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 120);
    tarih(&s_items[i], b, sizeof b);
    lv_obj_t* s = etiket(s_modal, notif_font(NF_BODY), C_GRAY, b);
    lv_obj_align(s, LV_ALIGN_TOP_MID, 0, 164);
    lv_obj_t* d = hap(s_modal, "Delete", NULL, -100, del_ok_cb);
    lv_obj_set_style_text_color(lv_obj_get_child(d, 0), C_RED, 0);
    hap(s_modal, "Cancel", NULL, -30, del_cancel_cb);
}

static void build_list(void)
{
    if (!s_screen) return;
    s_list = true;
    s_modal = NULL; s_sel = -1;
    lv_obj_clean(s_screen);
    s_time = s_btn = s_btn_ic = s_bar = s_info = s_err = NULL;
    s_nitems = memo_list(s_items, 64);
    lv_obj_t* cont = lv_obj_create(s_screen);
    lv_obj_remove_style_all(cont);
    lv_obj_set_size(cont, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(cont, 24, 0);
    lv_obj_set_style_pad_bottom(cont, 40, 0);
    lv_obj_set_style_pad_row(cont, 10, 0);
    lv_obj_set_scroll_dir(cont, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_t* t = etiket(cont, &lv_font_montserrat_28, lv_color_white(), "Recordings");
    (void)t;
    if (s_nitems == 0) {
        lv_obj_t* l = etiket(cont, &lv_font_montserrat_20, C_GRAY, "No recordings yet");
        lv_obj_set_style_pad_top(l, 60, 0);
    }
    char b[64];
    for (int i = 0; i < s_nitems; i++) {
        lv_obj_t* r = lv_obj_create(cont);
        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, 360, 84);
        lv_obj_set_style_bg_color(r, C_CARD, 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(r, 22, 0);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
        snprintf(b, sizeof b, "Recording %d", atoi(s_items[i].name + 1));
        lv_obj_t* a = etiket(r, &lv_font_montserrat_20, lv_color_white(), b);
        lv_obj_align(a, LV_ALIGN_TOP_LEFT, 20, 14);
        tarih(&s_items[i], b, sizeof b);
        lv_obj_t* c = etiket(r, notif_font(NF_FOOTNOTE), C_GRAY, b);
        lv_obj_align(c, LV_ALIGN_BOTTOM_LEFT, 20, -14);
        lv_obj_add_event_cb(r, row_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
    }
    lv_obj_t* bk = lv_button_create(cont);
    lv_obj_set_size(bk, 200, 56);
    lv_obj_set_style_radius(bk, 28, 0);
    lv_obj_set_style_bg_color(bk, C_CARD, 0);
    lv_obj_set_style_shadow_width(bk, 0, 0);
    lv_obj_t* bl = etiket(bk, &lv_font_montserrat_20, C_BLUE, "Back");
    lv_obj_center(bl);
    lv_obj_add_event_cb(bk, list_back_cb, LV_EVENT_CLICKED, NULL);
}
static void list_open_now(void*) { if (s_screen && !memo_recording()) build_list(); }
static void list_cb(lv_event_t*) { lv_async_call(list_open_now, NULL); }

static void build(void)
{
    s_list = false;
    if (!s_screen) return;
    lv_obj_clean(s_screen);
    s_qr = s_qr_title = s_qr_hint = NULL;
    lv_obj_set_style_bg_color(s_screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* t = etiket(s_screen, &lv_font_montserrat_20, C_GRAY, "Voice Memos");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 26);

    s_time = etiket(s_screen, &lv_font_montserrat_48, lv_color_white(), "00:00.0");
    lv_obj_align(s_time, LV_ALIGN_TOP_MID, 0, 54);

    /* kayıt düğmesi: beyaz halka içinde kırmızı daire (Apple Voice Memos) */
    s_btn = lv_button_create(s_screen);
    lv_obj_set_size(s_btn, 140, 140);
    lv_obj_align(s_btn, LV_ALIGN_TOP_MID, 0, 118);
    lv_obj_set_style_radius(s_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_btn, C_RED, 0);
    lv_obj_set_style_border_color(s_btn, lv_color_make(0x48, 0x48, 0x4A), 0);
    lv_obj_set_style_border_width(s_btn, 6, 0);
    lv_obj_set_style_shadow_width(s_btn, 0, 0);
    s_btn_ic = lv_image_create(s_btn);
    lv_image_set_src(s_btn_ic, &memo_icon_mic);
    lv_obj_set_style_image_recolor(s_btn_ic, lv_color_white(), 0);
    lv_obj_set_style_image_recolor_opa(s_btn_ic, LV_OPA_COVER, 0);
    lv_obj_center(s_btn_ic);
    lv_obj_add_event_cb(s_btn, rec_cb, LV_EVENT_CLICKED, NULL);

    s_bar = lv_bar_create(s_screen);
    lv_obj_set_size(s_bar, 240, 8);
    lv_obj_align(s_bar, LV_ALIGN_TOP_MID, 0, 272);
    lv_bar_set_range(s_bar, 0, 100);
    lv_obj_set_style_bg_color(s_bar, C_CARD, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, C_RED, LV_PART_INDICATOR);

    s_err = etiket(s_screen, &lv_font_montserrat_16, C_RED, "");
    lv_obj_align(s_err, LV_ALIGN_TOP_MID, 0, 286);

    s_info = etiket(s_screen, notif_font(NF_FOOTNOTE), C_GRAY, "");
    lv_obj_align(s_info, LV_ALIGN_TOP_MID, 0, 310);

    hap(s_screen, "Recordings", &memo_icon_play, -100, list_cb);
    hap(s_screen, "Listen on phone", &memo_icon_phone, -30, phone_cb);
    say_guncelle();
    durum_guncelle();
}

static void build_phone(void)
{
    lv_obj_clean(s_screen);
    s_time = s_btn = s_btn_ic = s_bar = s_info = s_err = NULL;
    s_qr_url = false;
    if (card_paste_start() != ESP_OK) {
        lv_obj_t* l = etiket(s_screen, &lv_font_montserrat_20, lv_color_white(), "Wi-Fi could not start");
        lv_obj_center(l);
        hap(s_screen, "Back", NULL, -30, phone_done_cb);
        return;
    }
    s_phone = true;
    s_qr_title = etiket(s_screen, &lv_font_montserrat_20, lv_color_white(), "1. Scan to join Wi-Fi");
    lv_obj_align(s_qr_title, LV_ALIGN_TOP_MID, 0, 22);
    lv_obj_t* panel = lv_obj_create(s_screen);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 220, 220);
    lv_obj_set_style_bg_color(panel, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 20, 0);
    lv_obj_align(panel, LV_ALIGN_TOP_MID, 0, 56);
    s_qr = lv_qrcode_create(panel);
    lv_qrcode_set_size(s_qr, 186);
    lv_qrcode_set_dark_color(s_qr, lv_color_black());
    lv_qrcode_set_light_color(s_qr, lv_color_white());
    char w[96]; card_paste_wifi_qr(w, sizeof w);
    lv_qrcode_update(s_qr, w, (uint32_t)strlen(w));
    lv_obj_center(s_qr);
    s_qr_hint = etiket(s_screen, &lv_font_montserrat_16, C_GRAY, "Join the network.\nThen a second code appears.");
    lv_obj_set_width(s_qr_hint, 340);
    lv_label_set_long_mode(s_qr_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_qr_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_qr_hint, LV_ALIGN_TOP_MID, 0, 290);
    hap(s_screen, "Done", NULL, -30, phone_done_cb);
}

static void on_start(lv_obj_t* screen)
{
    s_screen = screen; s_phone = false;
    build();
    if (!s_t) s_t = lv_timer_create(tick, 100, NULL);
}
static void on_resume(void)
{
    if (!s_t) s_t = lv_timer_create(tick, 100, NULL);
    if (s_screen && !s_phone && !s_list) build();
}
static void on_pause(void)
{
    if (s_t) { lv_timer_delete(s_t); s_t = NULL; }
    if (s_phone) { card_paste_stop(); s_phone = false; }   /* Wi-Fi yalnız bu ekran açıkken */
}
static void on_stop(void) { on_pause(); s_screen = NULL; s_time = s_btn = s_btn_ic = s_bar = s_info = s_err = NULL; s_qr = s_qr_title = s_qr_hint = NULL; }
static bool on_event(const os_event_t* e) { (void)e; return false; }

static const app_interface_t s_iface = {
    .on_start  = on_start,
    .on_resume = on_resume,
    .on_pause  = on_pause,
    .on_stop   = on_stop,
    .on_event  = on_event,
    .name      = "Voice Memos",
};

const app_interface_t* memo_app_get_interface(void) { return &s_iface; }
