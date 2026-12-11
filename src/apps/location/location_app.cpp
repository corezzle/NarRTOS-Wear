/**
 * @file location_app.cpp
 * @brief Location (2026-12-07). Bkz. location_app.h; yöntem / güç: services/location_service.cpp, wifi-konum-plani §12.
 *
 * Düzen Workout uygulamasıyla aynı (Apple Watch liste düzeni): satır 88 px (HIG 44 pt), yazılar notif_font,
 * içerik köşe kavisinin içinde. Alt sayfalar üst görünüm (overlay); üst tuş bir geri. Genel kaydırma = uygulamadan
 * çıkış (app_manager; dokunma / kaydırma koduna dokunulmadı).
 * Güç: 1 sn yenileme zamanlayıcısı yalnız uygulama öndeyken (ekran kapalıyken LVGL çalışmaz). Wi-Fi yalnız konum
 * açıkken (ya da kullanıcı "Scan now" / kayıt yapınca) ve yalnız tarama süresince açılır.
 */
#include "../../services/mqtt_config.h"
#include "../card/card_app.h"
#include "location_app.h"
#include "../card/nar_keyboard.h"
#include "../../services/location_service.h"
#include "../../services/battery_profile.h"
#include "../../services/notif_visual.h"
#include "../../services/power_service.h"
#include "../../services/ui_service.h"

#include <esp_log.h>
#include <stdio.h>
#include <string.h>

static const char* TAG = "LocationApp";

#define W        410
#define H        502
#define PAD      20
#define CARD_W   (W - 2 * PAD)
#define TAP_H    88
#ifndef DISP_CORNER_R
#define DISP_CORNER_R 80
#endif

static const lv_color_t C_ROW   = LV_COLOR_MAKE(0x1C, 0x1C, 0x1E);
static const lv_color_t C_CARD  = LV_COLOR_MAKE(0x24, 0x24, 0x26);
static const lv_color_t C_GRAY  = LV_COLOR_MAKE(0x8E, 0x8E, 0x93);
static const lv_color_t C_BLUE  = LV_COLOR_MAKE(0x5A, 0xC8, 0xFA);
static const lv_color_t C_GREEN = LV_COLOR_MAKE(0x30, 0xD1, 0x58);
static const lv_color_t C_RED   = LV_COLOR_MAKE(0xFF, 0x45, 0x3A);

static const lv_font_t* F_HEAD(void) { return notif_font(NF_HEADLINE); }
static const lv_font_t* F_BODY(void) { return notif_font(NF_BODY); }
static const lv_font_t* F_FOOT(void) { return notif_font(NF_FOOTNOTE); }
static int32_t lh(const lv_font_t* f) { return lv_font_get_line_height(f); }

typedef enum { V_MAIN = 0, V_PRESET, V_PLACES, V_PLACE, V_REC } view_t;

static lv_obj_t*   s_scr = NULL;
static lv_obj_t*   s_list = NULL;
static lv_obj_t*   s_ov = NULL;
static view_t      s_view = V_MAIN;
static lv_timer_t* s_timer = NULL;
static bool        s_kb = false;         /* klavye açık */
static int         s_kb_mode = 0;        /* 1 yeni yer, 2 ad değiştir */
static int         s_sel = -1;           /* seçili yer */
static bool        s_del_armed = false;

/* ana sayfa canlı etiketleri */
static lv_obj_t *s_l_room = NULL, *s_l_sub = NULL, *s_l_last = NULL, *s_l_onoff = NULL, *s_l_cost = NULL;
/* kayıt sayfası */
static lv_obj_t *s_r_bar = NULL, *s_r_txt = NULL, *s_r_done = NULL;

static void build_main(void);
static void show_presets(void);
static void show_places(void);
static void show_place(int i);
static void show_rec(void);

/* ── yardımcılar (workout_app ile aynı biçim) ── */
static lv_obj_t* plain(lv_obj_t* p, int32_t x, int32_t y, int32_t w, int32_t h, lv_color_t bg, int32_t radius)
{
    lv_obj_t* o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, bg, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}
static lv_obj_t* text(lv_obj_t* p, const lv_font_t* f, lv_color_t c, const char* t)
{
    lv_obj_t* l = lv_label_create(p);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, c, 0);
    lv_label_set_text(l, t);
    return l;
}
static lv_obj_t* text1(lv_obj_t* p, const lv_font_t* f, lv_color_t c, const char* t, int32_t w)
{
    lv_obj_t* l = text(p, f, c, t);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_size(l, w, lh(f));
    return l;
}
static lv_obj_t* wrap(lv_obj_t* p, const lv_font_t* f, lv_color_t c, const char* t, int32_t w)
{
    lv_obj_t* l = text(p, f, c, t);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, w);
    return l;
}
static lv_obj_t* row(lv_obj_t* p, int32_t y, const char* left, lv_color_t lc, const char* right, lv_event_cb_t cb, void* ud,
                     lv_obj_t** right_lbl = NULL)
{
    lv_obj_t* r = plain(p, PAD, y, CARD_W, TAP_H, C_ROW, 28);
    lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(r, C_CARD, LV_STATE_PRESSED);
    lv_obj_t* l = text1(r, F_BODY(), lc, left, right ? 200 : CARD_W - 48);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 24, 0);
    if (right) {
        lv_obj_t* v = text1(r, F_BODY(), C_GRAY, right, 130);
        lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align(v, LV_ALIGN_RIGHT_MID, -24, 0);
        if (right_lbl) *right_lbl = v;
    }
    if (cb) lv_obj_add_event_cb(r, cb, LV_EVENT_CLICKED, ud);
    return r;
}
static void bottom_pad(lv_obj_t* p, int32_t y)
{
    lv_obj_t* pad = lv_obj_create(p);
    lv_obj_remove_style_all(pad);
    lv_obj_set_size(pad, 10, DISP_CORNER_R);
    lv_obj_set_pos(pad, 0, y);
}
static lv_obj_t* scroller(lv_obj_t* parent)
{
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, W, H);
    lv_obj_set_style_bg_color(o, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scroll_dir(o, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(o, LV_SCROLLBAR_MODE_OFF);
    return o;
}
static void title(lv_obj_t* p, const char* t)
{
    lv_obj_t* l = text1(p, F_HEAD(), C_BLUE, t, 300);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 22);
}
static void fmt_iv(char* o, size_t n, unsigned s)
{
    if (s < 60) snprintf(o, n, "%u s", s);
    else if (s < 3600) snprintf(o, n, "%u min", s / 60);
    else snprintf(o, n, "%u h", s / 3600);
}
static void preset_iv(int p, const loc_status_t* st, unsigned* mv, unsigned* sl)
{
    const loc_preset_info_t* pi = location_preset_info(p);
    *mv = p == LOC_PRESET_CUSTOM ? st->custom_move_s : pi->move_s;
    *sl = p == LOC_PRESET_CUSTOM ? st->custom_still_s : pi->still_s;
}

/* ── üst görünüm ── */
static void ov_close(void)
{
    if (s_ov) { lv_obj_delete_async(s_ov); s_ov = NULL; }
    s_view = V_MAIN;
    s_r_bar = s_r_txt = s_r_done = NULL;
    s_del_armed = false;
}
static lv_obj_t* ov_open(view_t v, const char* t)
{
    ov_close();
    s_view = v;
    s_ov = scroller(s_scr);
    if (t) title(s_ov, t);
    return s_ov;
}

/* ── ana sayfa ── */
/* 2026-12-07 (akıcılık): LVGL 9.2 lv_label_set_text metin aynı olsa da etiketi geçersiz kılar ve yeniden düzenler;
 * zamanlayıcıdan her turda çağrılan yenileme yalnız değişen metni yazar (boşuna çizim yok). */
static void lbl_set(lv_obj_t* l, const char* t)
{
    if (!l || !t) return;
    const char* cur = lv_label_get_text(l);
    if (cur && strcmp(cur, t) == 0) return;
    lv_label_set_text(l, t);
}

static void refresh_main(void)
{
    if (!s_l_room) return;
    loc_status_t st; location_get_status(&st);
    char nm[LOC_NAME_MAX + 1], b[96];
    const int np = location_place_count();
    if (!st.enabled) {
        lbl_set(s_l_room, "Off");
        lbl_set(s_l_sub, np ? "Turn on to find your room" : "Add places, then turn on");
    } else if (np == 0) {
        lbl_set(s_l_room, "No places");
        lbl_set(s_l_sub, "Add a place to start");
    } else {
        if (st.room >= 0 && location_place_name(st.room, nm, sizeof nm)) lbl_set(s_l_room, nm);
        else lbl_set(s_l_room, st.last_scan_age_s == 0xFFFFFFFFu ? "Searching..." : "Unknown");
        if (st.last_scan_age_s == 0xFFFFFFFFu) snprintf(b, sizeof b, "Waiting for first scan");
        else if (st.room >= 0)
            snprintf(b, sizeof b, "Confidence %d%%, %lu min ago", (int)(st.room_conf * 100 + 0.5f),
                     (unsigned long)(st.last_scan_age_s / 60));
        else if (st.last_scan_age_s < 60) snprintf(b, sizeof b, "Last scan just now");   /* "0 min ago" yerine */
        else snprintf(b, sizeof b, "Last scan %lu min ago", (unsigned long)(st.last_scan_age_s / 60));
        lbl_set(s_l_sub, b);
    }
    loc_match_t m;
    if (st.busy) lbl_set(s_l_last, "Scanning...");
    else if (location_last_match(&m)) {
        if (m.place >= 0 && location_place_name(m.place, nm, sizeof nm))
            snprintf(b, sizeof b, "%s %d%% \xC2\xB7 %u Wi-Fi", nm, (int)(m.conf * 100 + 0.5f), (unsigned)m.n_ap);   /* 2026-12-09: kırpılıyordu */
        else snprintf(b, sizeof b, "Unknown \xC2\xB7 %u Wi-Fi", (unsigned)m.n_ap);
        lbl_set(s_l_last, b);
    } else lbl_set(s_l_last, "");
    if (s_l_onoff) lbl_set(s_l_onoff, st.enabled ? "On" : "Off");
    if (s_l_onoff) lv_obj_set_style_text_color(s_l_onoff, st.enabled ? C_GREEN : C_GRAY, 0);
    if (s_l_cost) {
        const bat_profile_cfg_t* bp = battery_profile_cfg(battery_profile_get());
        snprintf(b, sizeof b, "%s: +%.2f mA, battery ~%.1f days (%s profile). Wi-Fi is on only while scanning.",
                 location_preset_info(st.preset)->name, (double)location_preset_extra_ma(st.preset),
                 (double)location_preset_days(st.preset), bp ? bp->name : "");
        lbl_set(s_l_cost, b);
    }
}

static void onoff_cb(lv_event_t*) { loc_status_t st; location_get_status(&st); location_set_enabled(!st.enabled); refresh_main(); }
static void mode_cb(lv_event_t*) { show_presets(); }
static void places_cb(lv_event_t*) { show_places(); }
static void scan_cb(lv_event_t*) { location_scan_now(); refresh_main(); }

static void server_open_async(void*) { card_app_request_portal(); app_manager_launch(APP_ID_CARD); }
static void server_cb(lv_event_t*) { lv_async_call(server_open_async, NULL); }

static void build_main(void)
{
    if (!s_scr) return;
    if (s_list) { lv_obj_delete(s_list); s_list = NULL; }
    s_list = scroller(s_scr);
    lv_obj_move_background(s_list);
    title(s_list, "Location");
    lv_obj_t* card = plain(s_list, PAD, 64, CARD_W, 150, C_ROW, 28);
    s_l_room = text1(card, &lv_font_montserrat_36, lv_color_white(), "", CARD_W - 48);
    lv_obj_align(s_l_room, LV_ALIGN_TOP_LEFT, 24, 18);
    s_l_sub = text1(card, F_FOOT(), C_GRAY, "", CARD_W - 48);
    lv_obj_align(s_l_sub, LV_ALIGN_TOP_LEFT, 24, 70);
    s_l_last = text1(card, F_FOOT(), C_BLUE, "", CARD_W - 48);
    lv_obj_align(s_l_last, LV_ALIGN_TOP_LEFT, 24, 104);

    loc_status_t st; location_get_status(&st);
    char cnt[8]; snprintf(cnt, sizeof cnt, "%d", location_place_count());
    int32_t y = 226;
    row(s_list, y, "Location", lv_color_white(), st.enabled ? "On" : "Off", onoff_cb, NULL, &s_l_onoff); y += TAP_H + 8;
    row(s_list, y, "Mode", lv_color_white(), location_preset_info(st.preset)->name, mode_cb, NULL); y += TAP_H + 8;
    row(s_list, y, "Places", lv_color_white(), cnt, places_cb, NULL); y += TAP_H + 8;
    {   /* 2026-12-07: MQTT sunucu bilgisi telefondan (QR + sayfa); saat ekranından yazılmaz */
        mqtt_cfg_t mc; const bool has = mqtt_config_get(&mc);
        row(s_list, y, "Server", lv_color_white(), has ? mc.host : "Set up", server_cb, NULL); y += TAP_H + 8;
    }
    row(s_list, y, "Scan now", C_BLUE, NULL, scan_cb, NULL); y += TAP_H + 14;
    s_l_cost = wrap(s_list, F_FOOT(), C_GRAY, "", CARD_W - 40);
    lv_obj_set_pos(s_l_cost, PAD + 20, y);
    bottom_pad(s_list, y + 3 * lh(F_FOOT()) + 10);
    refresh_main();
    app_manager_enable_gestures(s_scr);
}

/* ── kullanım ayarı (Mode) ── */
static const uint16_t k_move_opts[]  = { 10, 30, 60, 120, 300, 600 };
static const uint16_t k_still_opts[] = { 60, 300, 600, 900, 1800, 3600 };

static void preset_pick_cb(lv_event_t* e)
{
    location_set_preset((int)(intptr_t)lv_event_get_user_data(e));
    lv_async_call([](void*) { if (s_view == V_PRESET) show_presets(); }, NULL);
}
static void cycle_cb(lv_event_t* e)
{
    const bool still = (intptr_t)lv_event_get_user_data(e) != 0;
    loc_status_t st; location_get_status(&st);
    const uint16_t* o = still ? k_still_opts : k_move_opts;
    const uint16_t cur = still ? st.custom_still_s : st.custom_move_s;
    int i = 0; while (i < 6 && o[i] <= cur) i++;
    const uint16_t nv = o[i % 6];
    if (still) location_set_custom(st.custom_move_s, nv); else location_set_custom(nv, st.custom_still_s);
    lv_async_call([](void*) { if (s_view == V_PRESET) show_presets(); }, NULL);
}

static void show_presets(void)
{
    const int32_t keep = s_view == V_PRESET && s_ov ? lv_obj_get_scroll_y(s_ov) : 0;
    lv_obj_t* o = ov_open(V_PRESET, "Mode");
    loc_status_t st; location_get_status(&st);
    int32_t y = 64;
    /* ekran sırası: Factory 30s, Factory'nin hemen altında (dizin sona eklendi) */
    static const int order[LOC_PRESET_COUNT] = { LOC_PRESET_PATIENT, LOC_PRESET_STAFF, LOC_PRESET_FACTORY,
                                                 LOC_PRESET_FACTORY_FAST, LOC_PRESET_PET, LOC_PRESET_LIVE, LOC_PRESET_CUSTOM };
    for (int oi = 0; oi < LOC_PRESET_COUNT; oi++) {
        const int p = order[oi];
        unsigned mv, sl; preset_iv(p, &st, &mv, &sl);
        /* 2026-12-07 (kullanıcı: açıklamalar okunmuyordu): iki satır — aralıklar ve pil; kesilmeden */
        char a[16], b[16], l1[64], l2[64];
        fmt_iv(a, sizeof a, mv); fmt_iv(b, sizeof b, sl);
        if (p == LOC_PRESET_LIVE) snprintf(l1, sizeof l1, "Every %s, always", a);
        else snprintf(l1, sizeof l1, "Moving: every %s", a);
        if (p == LOC_PRESET_LIVE) snprintf(l2, sizeof l2, "+%.1f mA  \xC2\xB7  ~%.1f days", (double)location_preset_extra_ma(p),
                                           (double)location_preset_days(p));
        else snprintf(l2, sizeof l2, "Still: every %s", b);
        char l3[64];
        snprintf(l3, sizeof l3, "+%.2f mA  \xC2\xB7  ~%.1f days", (double)location_preset_extra_ma(p),
                 (double)location_preset_days(p));
        const bool live = p == LOC_PRESET_LIVE;
        const int32_t fh = lh(F_FOOT());
        const int32_t rh = 14 + lh(F_BODY()) + 4 + (live ? 2 : 3) * fh + 14;
        lv_obj_t* r = plain(o, PAD, y, CARD_W, rh, C_ROW, 28);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(r, C_CARD, LV_STATE_PRESSED);
        lv_obj_t* l = text1(r, F_BODY(), lv_color_white(), location_preset_info(p)->name, CARD_W - 90);
        lv_obj_align(l, LV_ALIGN_TOP_LEFT, 24, 14);
        int32_t ty = 14 + lh(F_BODY()) + 4;
        lv_obj_t* s1 = text1(r, F_FOOT(), C_GRAY, l1, CARD_W - 48);
        lv_obj_align(s1, LV_ALIGN_TOP_LEFT, 24, ty); ty += fh;
        lv_obj_t* s2 = text1(r, F_FOOT(), live ? C_BLUE : C_GRAY, l2, CARD_W - 48);
        lv_obj_align(s2, LV_ALIGN_TOP_LEFT, 24, ty); ty += fh;
        if (!live) { lv_obj_t* s3 = text1(r, F_FOOT(), C_BLUE, l3, CARD_W - 48); lv_obj_align(s3, LV_ALIGN_TOP_LEFT, 24, ty); }
        if (p == st.preset) {
            lv_obj_t* ck = text(r, &lv_font_montserrat_24, C_GREEN, LV_SYMBOL_OK);
            lv_obj_align(ck, LV_ALIGN_TOP_RIGHT, -22, 18);
        }
        lv_obj_add_event_cb(r, preset_pick_cb, LV_EVENT_CLICKED, (void*)(intptr_t)p);
        y += rh + 8;
    }
    if (st.preset == LOC_PRESET_CUSTOM) {
        char a[16];
        fmt_iv(a, sizeof a, st.custom_move_s);
        row(o, y, "Moving every", lv_color_white(), a, cycle_cb, (void*)(intptr_t)0); y += TAP_H + 8;
        fmt_iv(a, sizeof a, st.custom_still_s);
        row(o, y, "Still every", lv_color_white(), a, cycle_cb, (void*)(intptr_t)1); y += TAP_H + 8;
    }
    lv_obj_t* n = wrap(o, F_FOOT(), C_GRAY, "Scans only when you move; when still, a slow \"still here\" scan. "
                                            "Estimates, not yet measured.", CARD_W - 40);
    lv_obj_set_pos(n, PAD + 20, y + 6);
    bottom_pad(o, y + 3 * lh(F_FOOT()) + 16);
    if (keep) lv_obj_scroll_to_y(o, keep, LV_ANIM_OFF);
}

/* ── yerler ── */
static void kb_done(const char* txt, bool ok);
static void add_now(void*)
{
    if (!s_scr) return;
    s_kb = true; s_kb_mode = 1;
    nar_kb_open(s_scr, "Place name", "", LOC_NAME_MAX, kb_done);
}
static void add_cb(lv_event_t*) { lv_async_call(add_now, NULL); }
static void place_cb(lv_event_t* e) { show_place((int)(intptr_t)lv_event_get_user_data(e)); }

static void show_places(void)
{
    lv_obj_t* o = ov_open(V_PLACES, "Places");
    const int n = location_place_count();
    int32_t y = 64;
    if (n < LOC_MAX_PLACES) { row(o, y, "+ Add Place", C_BLUE, NULL, add_cb, NULL); y += TAP_H + 8; }
    for (int i = 0; i < n; i++) {
        char nm[LOC_NAME_MAX + 1], r[16];
        location_place_name(i, nm, sizeof nm);
        snprintf(r, sizeof r, "%u Wi-Fi", (unsigned)location_place_aps(i));
        row(o, y, nm, lv_color_white(), r, place_cb, (void*)(intptr_t)i); y += TAP_H + 8;
    }
    lv_obj_t* h = wrap(o, F_FOOT(), C_GRAY, n ? "Tap a place to re-record, rename or delete."
                                              : "Stand in a room and tap Add Place. Repeat for each room.", CARD_W - 40);
    lv_obj_set_pos(h, PAD + 20, y + 6);
    bottom_pad(o, y + 2 * lh(F_FOOT()) + 16);
}

static void rerec_cb(lv_event_t*)
{
    if (location_record_start(NULL, s_sel)) show_rec();
}
static void ren_now(void*)
{
    if (!s_scr || s_sel < 0) return;
    char nm[LOC_NAME_MAX + 1]; location_place_name(s_sel, nm, sizeof nm);
    s_kb = true; s_kb_mode = 2;
    nar_kb_open(s_scr, "Rename", nm, LOC_NAME_MAX, kb_done);
}
static void ren_cb(lv_event_t*) { lv_async_call(ren_now, NULL); }
static void del_cb(lv_event_t* e)
{
    if (!s_del_armed) {
        s_del_armed = true;
        lv_obj_t* r = (lv_obj_t*)lv_event_get_current_target(e);
        lv_obj_t* l = lv_obj_get_child(r, 0);
        if (l) lv_label_set_text(l, "Tap again to delete");
        return;
    }
    location_place_delete(s_sel);
    s_sel = -1;
    lv_async_call([](void*) { show_places(); }, NULL);
}

static void show_place(int i)
{
    char nm[LOC_NAME_MAX + 1];
    if (!location_place_name(i, nm, sizeof nm)) { show_places(); return; }
    s_sel = i;
    lv_obj_t* o = ov_open(V_PLACE, nm);
    char b[64]; snprintf(b, sizeof b, "%u Wi-Fi points in this fingerprint", (unsigned)location_place_aps(i));
    lv_obj_t* l = wrap(o, F_FOOT(), C_GRAY, b, CARD_W - 40);
    lv_obj_set_pos(l, PAD + 20, 64);
    int32_t y = 64 + lh(F_FOOT()) + 18;
    row(o, y, "Re-record", C_BLUE, NULL, rerec_cb, NULL); y += TAP_H + 8;
    row(o, y, "Rename", lv_color_white(), NULL, ren_cb, NULL); y += TAP_H + 8;
    row(o, y, "Delete", C_RED, NULL, del_cb, NULL); y += TAP_H + 8;
    bottom_pad(o, y);
}

/* ── kayıt ilerlemesi ── */
static void rec_done_cb(lv_event_t*) { lv_async_call([](void*) { show_places(); }, NULL); }
static void show_rec(void)
{
    lv_obj_t* o = ov_open(V_REC, "Recording");
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* h = wrap(o, F_BODY(), lv_color_white(), "Stand still in this room.", CARD_W - 40);
    lv_obj_set_style_text_align(h, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(h, LV_ALIGN_TOP_MID, 0, 120);
    s_r_bar = lv_bar_create(o);
    lv_obj_set_size(s_r_bar, CARD_W - 60, 14);
    lv_obj_align(s_r_bar, LV_ALIGN_TOP_MID, 0, 210);
    lv_bar_set_range(s_r_bar, 0, 5);
    lv_obj_set_style_bg_color(s_r_bar, C_CARD, 0);
    lv_obj_set_style_bg_color(s_r_bar, C_BLUE, LV_PART_INDICATOR);
    s_r_txt = text1(o, F_FOOT(), C_GRAY, "Scanning...", CARD_W - 40);
    lv_obj_set_style_text_align(s_r_txt, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_r_txt, LV_ALIGN_TOP_MID, 0, 244);
    s_r_done = row(o, 330, "Done", C_BLUE, NULL, rec_done_cb, NULL);
    lv_obj_add_flag(s_r_done, LV_OBJ_FLAG_HIDDEN);
}

static void refresh_rec(void)
{
    if (!s_r_bar) return;
    power_service_user_activity(POWER_WAKE_SRC_TOUCH);   /* kayıt sırasında ekran kararmasın (~15 sn) */
    int done = 0, total = 5, idx = -1;
    const int st = location_record_progress(&done, &total, &idx);
    lv_bar_set_range(s_r_bar, 0, total);
    lv_bar_set_value(s_r_bar, done, LV_ANIM_OFF);
    char b[64];
    if (st == 2) {
        snprintf(b, sizeof b, "Saved " LV_SYMBOL_OK "  %u Wi-Fi points", (unsigned)location_place_aps(idx));
        lbl_set(s_r_txt, b);
        lv_obj_set_style_text_color(s_r_txt, C_GREEN, 0);
        lv_obj_remove_flag(s_r_done, LV_OBJ_FLAG_HIDDEN);
    } else if (st == 3) {
        lbl_set(s_r_txt, "Could not record (no Wi-Fi found)");
        lv_obj_set_style_text_color(s_r_txt, C_RED, 0);
        lv_obj_remove_flag(s_r_done, LV_OBJ_FLAG_HIDDEN);
    } else if (st == 1) {
        snprintf(b, sizeof b, "Scan %d of %d", done < total ? done + 1 : total, total);
        lbl_set(s_r_txt, b);
    }
}

static void kb_after(void*)
{
    if (!s_scr) return;
    if (s_kb_mode == 1 && s_view == V_REC) return;
    if (s_kb_mode == 2 && s_sel >= 0) show_place(s_sel); else show_places();
}
static void kb_done(const char* txt, bool ok)
{
    s_kb = false;
    if (ok && txt && txt[0]) {
        if (s_kb_mode == 1) { if (location_record_start(txt, -1)) { show_rec(); return; } }
        else if (s_kb_mode == 2 && s_sel >= 0) location_place_rename(s_sel, txt);
    }
    lv_async_call(kb_after, NULL);   /* klavyenin async silinmesinden sonra */
}

/* ── zamanlayıcı ve yaşam döngüsü ── */
static void tick_cb(lv_timer_t*)
{
    if (s_kb) return;
    if (s_view == V_REC) refresh_rec();
    else if (s_view == V_MAIN) refresh_main();
}
static void timer_on(void)  { if (!s_timer) s_timer = lv_timer_create(tick_cb, 1000, NULL); }
static void timer_off(void) { if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; } }

static void on_start(lv_obj_t* screen)
{
    s_scr = screen;
    lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    s_view = V_MAIN; s_ov = NULL; s_list = NULL;
    build_main();
    timer_on();
    ESP_LOGI(TAG, "acildi");
}
static void on_resume(void)
{
    if (!s_scr) return;
    /* 2026-12-07 (kullanıcı: "Location'a dokununca direk Add Places sayfası açılıyor"): uygulama duraklatılınca alt sayfa
     * açık kalıyordu. Her girişte ana sayfa; yalnız sürmekte olan oda kaydı ya da klavye korunur. */
    if (!s_kb && s_view != V_REC) { if (s_view != V_MAIN) ov_close(); build_main(); }
    timer_on();
}
static void on_pause(void)
{
    timer_off();
    if (s_kb) { ui_service_lock_swipe(false); s_kb = false; }
}
static void on_stop(void)
{
    on_pause();
    s_scr = s_list = s_ov = NULL;
    s_l_room = s_l_sub = s_l_last = s_l_onoff = s_l_cost = NULL;
    s_r_bar = s_r_txt = s_r_done = NULL;
    s_view = V_MAIN;
}
static bool on_event(const os_event_t* ev)
{
    /* Üst tuş kısa: alt sayfada bir geri (yer → yerler → ana). Ana sayfada tüketilmez → uygulamadan çıkılır. */
    if (ev->type != EVENT_BTN_TOP || ev->data != 0 || s_kb) return false;
    switch (s_view) {
    case V_PLACE: show_places(); return true;
    case V_REC: show_places(); return true;   /* kayıt arka planda sürer */
    case V_PRESET: case V_PLACES: ov_close(); build_main(); return true;
    default: return false;
    }
}

static const app_interface_t s_iface = {
    .on_start = on_start, .on_resume = on_resume, .on_pause = on_pause,
    .on_stop = on_stop, .on_event = on_event, .name = "Location",
};
const app_interface_t* location_app_get_interface(void) { return &s_iface; }
