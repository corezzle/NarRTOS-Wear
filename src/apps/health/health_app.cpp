/**
 * @file health_app.cpp
 * @brief Sağlık uygulaması v1 (2026-12-05): Bugün / Uyku (beta) / Düşme. Plan: docs/saglik-uyku-plani.md §6,
 *        docs/dusme-algilama-plani.md §6. Dikey sayfa kaydırma (snap), sağda sayfa noktaları; köşe kuralı R=80.
 */
#include "../../core/app_manager.h"
#include "../../services/activity_service.h"
#include "../../services/evlog.h"
#include "../../services/sleep_log.h"
#include "../../services/sleep_summary.h"
#include "../../assets/app_icons.h"
#include "../workout/workout_app.h"
#include "../../services/notif_visual.h"
#include <lvgl.h>
#include <esp_log.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

static const char* TAG = "Health";

#define SCR_W     410
#define SCR_H     502
#define PAGES     4   /* 2026-12-06: + Workouts (sona; Uyku sayfa 1 kalsın, kadranlar ona açar). Antrenmanlar ayrı
                       * Workout uygulamasına taşındı (spor-modu-plani §5a, 2026-12-06); bu sayfa yalnız özet + bağlantı. */
#define STEP_GOAL 8000
#define STRIDE_M  0.75f

static lv_obj_t*   s_pages = NULL;
static lv_obj_t*   s_dots[PAGES] = {};
static lv_obj_t*   s_arc = NULL;
static lv_obj_t*   s_lbl_steps = NULL, *s_lbl_active = NULL, *s_lbl_km = NULL;
static lv_obj_t*   s_lbl_sleep = NULL;
/* Uyku sayfası (Apple Sleep düzeni) */
static lv_obj_t*   s_sl_data = NULL, *s_sl_empty = NULL, *s_sl_chart = NULL;
static lv_obj_t*   s_sl_h = NULL, *s_sl_m = NULL, *s_sl_t0 = NULL, *s_sl_t1 = NULL, *s_sl_awake = NULL, *s_sl_bed = NULL;
static sleep_night_t s_night;
static lv_obj_t*   s_lbl_falls = NULL;
static lv_obj_t*   s_fall_list = NULL;
static lv_timer_t* s_timer = NULL;
static void scroll_cb(lv_event_t*);
static int         s_req_page = -1;   /* kadran göstergesinden: açılınca bu sayfa (1 = Uyku) */

/* Kadran göstergesi Sağlık'ı belirli bir sayfada açmak isterse launch'tan önce çağırır. */
extern "C" void health_app_request_page(int page) { s_req_page = page; }
static void apply_req_page(void)
{
    if (s_req_page < 0 || !s_pages) return;
    lv_obj_update_layout(s_pages);
    lv_obj_scroll_to_y(s_pages, (int32_t)s_req_page * SCR_H, LV_ANIM_OFF);
    s_req_page = -1;
    scroll_cb(NULL);
}

static lv_color_t GRAY() { return lv_color_make(0xB4, 0xB2, 0xA9); }

static lv_obj_t* label(lv_obj_t* parent, const lv_font_t* f, lv_color_t c, const char* txt)
{
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, c, 0);
    lv_label_set_text(l, txt);
    return l;
}

static lv_obj_t* page(lv_obj_t* parent, const char* title)
{
    lv_obj_t* p = lv_obj_create(parent);
    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, SCR_W, SCR_H);
    lv_obj_clear_flag(p, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(p, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_t* t = label(p, &lv_font_montserrat_24, lv_color_white(), title);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 22);
    return p;
}

static void fmt_thousands(char* out, size_t n, uint32_t v)
{
    if (v >= 1000) snprintf(out, n, "%lu.%03lu", (unsigned long)(v / 1000), (unsigned long)(v % 1000));
    else snprintf(out, n, "%lu", (unsigned long)v);
}

/* ─── Sayfa 1: Bugün ─────────────────────────────────────────────────────── */
static void build_today(lv_obj_t* p)
{
    s_arc = lv_arc_create(p);
    lv_obj_set_size(s_arc, 250, 250);
    lv_obj_align(s_arc, LV_ALIGN_TOP_MID, 0, 72);
    lv_arc_set_rotation(s_arc, 270);
    lv_arc_set_bg_angles(s_arc, 0, 360);
    lv_arc_set_range(s_arc, 0, 1000);
    lv_obj_remove_style(s_arc, NULL, LV_PART_KNOB);
    lv_obj_clear_flag(s_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_arc, 20, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc, 20, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc, lv_color_make(0x2C, 0x2C, 0x2A), LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc, lv_color_make(0x1D, 0x9E, 0x75), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_arc, true, LV_PART_INDICATOR);

    s_lbl_steps = label(p, &lv_font_montserrat_48, lv_color_white(), "0");
    lv_obj_align_to(s_lbl_steps, s_arc, LV_ALIGN_CENTER, 0, -12);
    char g[32], gs[16]; fmt_thousands(gs, sizeof gs, STEP_GOAL); snprintf(g, sizeof g, "/ %s steps", gs);
    lv_obj_t* goal = label(p, &lv_font_montserrat_20, GRAY(), g);
    lv_obj_align_to(goal, s_arc, LV_ALIGN_CENTER, 0, 30);

    lv_obj_t* box = lv_obj_create(p);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 300, 80);
    lv_obj_align(box, LV_ALIGN_TOP_MID, 0, 340);
    lv_obj_clear_flag(box, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(box, LV_OBJ_FLAG_EVENT_BUBBLE);
    s_lbl_active = label(box, &lv_font_montserrat_32, lv_color_white(), "0");
    lv_obj_align(s_lbl_active, LV_ALIGN_TOP_LEFT, 10, 0);
    lv_obj_t* l1 = label(box, &lv_font_montserrat_16, GRAY(), "active min");
    lv_obj_align(l1, LV_ALIGN_TOP_LEFT, 10, 40);
    s_lbl_km = label(box, &lv_font_montserrat_32, lv_color_white(), "0,0");
    lv_obj_align(s_lbl_km, LV_ALIGN_TOP_RIGHT, -10, 0);
    lv_obj_t* l2 = label(box, &lv_font_montserrat_16, GRAY(), "km");
    lv_obj_align(l2, LV_ALIGN_TOP_RIGHT, -10, 40);
}

/* ─── Sayfa 2: Uyku (Apple Sleep düzeni) ────────────────────────────────────
 * Üstte "TIME ASLEEP" ve süre, ortada gece boyu Awake / Asleep zaman çizelgesi (geçişler ince çizgiyle bağlı),
 * altında yatış-kalkış saatleri ve dağılım. Evreler (REM / Core / Deep) nabız gerektirir: burada yalnız uyanık / uykuda. */
#define SL_AWAKE  lv_color_hex(0xFF7A5C)   /* Apple: uyanık mercan */
#define SL_ASLEEP lv_color_hex(0x3A86FF)   /* Apple: uyku mavisi */
#define CH_W 330
#define CH_H 132

static void chart_draw_cb(lv_event_t* e)
{
    lv_obj_t* o = (lv_obj_t*)lv_event_get_target(e);
    lv_layer_t* L = lv_event_get_layer(e);
    lv_area_t co; lv_obj_get_coords(o, &co);
    const int32_t rows_y[2] = {co.y1 + 18, co.y1 + 86};   /* Awake, Asleep satır üstleri */
    const int32_t bar_h = 30;
    /* satır kılavuz çizgileri (Apple: soluk noktalı) */
    lv_draw_line_dsc_t gl; lv_draw_line_dsc_init(&gl);
    gl.color = lv_color_hex(0x3A3A3C); gl.width = 1; gl.dash_width = 3; gl.dash_gap = 4;
    for (int r = 0; r < 2; r++) {
        gl.p1.x = co.x1; gl.p2.x = co.x2; gl.p1.y = gl.p2.y = rows_y[r] + bar_h / 2;
        lv_draw_line(L, &gl);
    }
    if (!s_night.valid) return;
    /* aynı durumdaki ardışık kutuları birleştir */
    lv_draw_rect_dsc_t rd; lv_draw_rect_dsc_init(&rd); rd.radius = 6; rd.bg_opa = LV_OPA_COVER;
    lv_draw_line_dsc_t cl; lv_draw_line_dsc_init(&cl); cl.color = lv_color_hex(0x8E8E93); cl.width = 2;
    int prev_state = 0; int32_t prev_x = 0;
    int k = 0;
    while (k < SLEEP_SUM_BINS) {
        const int st = s_night.bins[k];
        int e2 = k;
        while (e2 + 1 < SLEEP_SUM_BINS && s_night.bins[e2 + 1] == st) e2++;
        const int32_t x0 = co.x1 + (int32_t)((int64_t)CH_W * k / SLEEP_SUM_BINS);
        const int32_t x1 = co.x1 + (int32_t)((int64_t)CH_W * (e2 + 1) / SLEEP_SUM_BINS) - 1;
        if (st == 1 || st == 2) {
            const int r = st == 1 ? 0 : 1;
            if (prev_state && prev_state != st) {   /* geçiş: ince dikey bağ */
                cl.p1.x = cl.p2.x = x0;
                cl.p1.y = rows_y[0] + bar_h / 2; cl.p2.y = rows_y[1] + bar_h / 2;
                lv_draw_line(L, &cl);
            }
            rd.bg_color = st == 1 ? SL_AWAKE : SL_ASLEEP;
            lv_area_t a = {x0, rows_y[r], LV_MAX(x0 + 3, x1), rows_y[r] + bar_h};
            lv_draw_rect(L, &rd, &a);
            prev_state = st; prev_x = x1;
        }
        k = e2 + 1;
    }
    (void)prev_x;
}

static void fmt_hm(char* h, size_t hn, char* m, size_t mn, unsigned minutes)
{
    snprintf(h, hn, "%u", minutes / 60);
    snprintf(m, mn, "%u", minutes % 60);
}

static void build_sleep(lv_obj_t* p)
{
    /* veri varken */
    s_sl_data = lv_obj_create(p);
    lv_obj_remove_style_all(s_sl_data);
    lv_obj_set_size(s_sl_data, SCR_W, SCR_H - 60);
    lv_obj_set_pos(s_sl_data, 0, 60);
    lv_obj_clear_flag(s_sl_data, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(s_sl_data, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t* cap = label(s_sl_data, &lv_font_montserrat_16, lv_color_hex(0x8E8E93), "TIME ASLEEP");
    lv_obj_set_pos(cap, 40, 4);
    lv_obj_t* row = lv_obj_create(s_sl_data);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 330, 56);
    lv_obj_set_pos(row, 38, 24);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(row, 4, 0);
    lv_obj_clear_flag(row, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(row, LV_OBJ_FLAG_EVENT_BUBBLE);
    s_sl_h = label(row, &lv_font_montserrat_44, lv_color_white(), "0");
    lv_obj_t* u1 = label(row, &lv_font_montserrat_24, lv_color_white(), "hr ");
    lv_obj_set_style_pad_bottom(u1, 6, 0);
    s_sl_m = label(row, &lv_font_montserrat_44, lv_color_white(), "0");
    lv_obj_t* u2 = label(row, &lv_font_montserrat_24, lv_color_white(), "min");
    lv_obj_set_style_pad_bottom(u2, 6, 0);

    s_sl_chart = lv_obj_create(s_sl_data);
    lv_obj_remove_style_all(s_sl_chart);
    lv_obj_set_size(s_sl_chart, CH_W, CH_H);
    lv_obj_set_pos(s_sl_chart, (SCR_W - CH_W) / 2, 96);
    lv_obj_clear_flag(s_sl_chart, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(s_sl_chart, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(s_sl_chart, chart_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    s_sl_t0 = label(s_sl_data, &lv_font_montserrat_16, lv_color_hex(0x8E8E93), "");
    lv_obj_set_pos(s_sl_t0, (SCR_W - CH_W) / 2, 96 + CH_H + 4);
    s_sl_t1 = label(s_sl_data, &lv_font_montserrat_16, lv_color_hex(0x8E8E93), "");
    lv_obj_align(s_sl_t1, LV_ALIGN_TOP_RIGHT, -(SCR_W - CH_W) / 2, 96 + CH_H + 4);

    /* dağılım (Apple: renk noktası, ad, süre) */
    const struct { lv_color_t c; const char* n; lv_obj_t** v; } L[2] = {
        {SL_AWAKE, "Awake", &s_sl_awake}, {lv_color_hex(0x8E8E93), "In Bed", &s_sl_bed}};
    for (int i = 0; i < 2; i++) {
        const int32_t y = 270 + i * 44;
        lv_obj_t* d = lv_obj_create(s_sl_data);
        lv_obj_remove_style_all(d);
        lv_obj_set_size(d, 12, 12);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(d, L[i].c, 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_pos(d, 44, y + 8);
        lv_obj_t* n = label(s_sl_data, &lv_font_montserrat_20, lv_color_white(), L[i].n);
        lv_obj_set_pos(n, 66, y);
        *L[i].v = label(s_sl_data, &lv_font_montserrat_20, lv_color_hex(0x8E8E93), "");
        lv_obj_align(*L[i].v, LV_ALIGN_TOP_RIGHT, -44, y);
    }
    lv_obj_t* note = label(s_sl_data, &lv_font_montserrat_14, lv_color_hex(0x636366), "Movement-based. Stages need heart rate.");
    lv_obj_align(note, LV_ALIGN_TOP_MID, 0, 366);

    /* veri yokken */
    s_sl_empty = lv_obj_create(p);
    lv_obj_remove_style_all(s_sl_empty);
    lv_obj_set_size(s_sl_empty, SCR_W, SCR_H - 60);
    lv_obj_set_pos(s_sl_empty, 0, 60);
    lv_obj_clear_flag(s_sl_empty, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(s_sl_empty, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_t* img = lv_image_create(s_sl_empty);
    lv_image_set_src(img, &app_icon_moon);
    lv_obj_set_style_image_recolor(img, lv_color_hex(0x7F77DD), 0);
    lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
    lv_obj_align(img, LV_ALIGN_TOP_MID, 0, 50);
    lv_obj_t* t = label(s_sl_empty, &lv_font_montserrat_28, lv_color_white(), "No Sleep Data");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 140);
    s_lbl_sleep = label(s_sl_empty, &lv_font_montserrat_20, GRAY(), "Wear your watch to bed to track your sleep.");
    lv_label_set_long_mode(s_lbl_sleep, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_lbl_sleep, 320);
    lv_obj_set_style_text_align(s_lbl_sleep, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lbl_sleep, LV_ALIGN_TOP_MID, 0, 186);
}

/* 2026-12-07 (akıcılık): LVGL 9.2 lv_label_set_text metin aynı olsa da etiketi geçersiz kılar ve yeniden düzenler;
 * zamanlayıcıdan her turda çağrılan yenileme yalnız değişen metni yazar (boşuna çizim yok). */
static void lbl_set(lv_obj_t* l, const char* t)
{
    if (!l || !t) return;
    const char* cur = lv_label_get_text(l);
    if (cur && strcmp(cur, t) == 0) return;
    lv_label_set_text(l, t);
}
static void lbl_setf(lv_obj_t* l, const char* fmt, ...)
{
    char b[128];
    va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    lbl_set(l, b);
}

static void refresh_sleep(void)
{
    if (!s_sl_data) return;
    sleep_night_t n;
    const bool ok = sleep_summary_last_night(&n) && n.valid;
    if (ok) {
        const bool changed = memcmp(&n, &s_night, sizeof n) != 0;
        s_night = n;
        lv_obj_clear_flag(s_sl_data, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_sl_empty, LV_OBJ_FLAG_HIDDEN);
        char h[8], m[8];
        fmt_hm(h, sizeof h, m, sizeof m, n.asleep_min);
        lbl_set(s_sl_h, h);
        lbl_set(s_sl_m, m);
        struct tm a, b; localtime_r(&n.start, &a); localtime_r(&n.end, &b);
        lbl_setf(s_sl_t0, "%02d:%02d", a.tm_hour, a.tm_min);
        lbl_setf(s_sl_t1, "%02d:%02d", b.tm_hour, b.tm_min);
        lbl_setf(s_sl_awake, "%u min", (unsigned)n.awake_min);
        const unsigned bed = (unsigned)((n.end - n.start) / 60);
        lbl_setf(s_sl_bed, "%u hr %u min", bed / 60, bed % 60);
        if (changed && s_sl_chart) lv_obj_invalidate(s_sl_chart);
    } else {
        memset(&s_night, 0, sizeof s_night);
        lv_obj_add_flag(s_sl_data, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_sl_empty, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ─── Sayfa 3: Düşme ─────────────────────────────────────────────────────── */
static void build_falls(lv_obj_t* p)
{
    s_lbl_falls = label(p, &lv_font_montserrat_48, lv_color_white(), "0");
    lv_obj_align(s_lbl_falls, LV_ALIGN_TOP_MID, 0, 70);
    lv_obj_t* t = label(p, &lv_font_montserrat_20, GRAY(), "today");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 128);
    s_fall_list = lv_obj_create(p);
    lv_obj_remove_style_all(s_fall_list);
    lv_obj_set_size(s_fall_list, 330, 280);
    lv_obj_align(s_fall_list, LV_ALIGN_TOP_MID, 0, 170);
    lv_obj_set_flex_flow(s_fall_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_fall_list, 10, 0);
    lv_obj_clear_flag(s_fall_list, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(s_fall_list, LV_OBJ_FLAG_EVENT_BUBBLE);
}

/* Olay günlüğünden son düşmeler ve yanıtları (uyarıdan sonra 90 sn içinde I'm OK / SOS) */
static void refresh_falls(void)
{
    if (!s_fall_list) return;
    lv_obj_clean(s_fall_list);
    struct { uint32_t t; uint16_t cm; } al[8]; int na = 0;
    uint32_t ok_t[16]; int nok = 0; uint32_t sos_t[16]; int nsos = 0;
    const size_t n = evlog_count();
    for (size_t k = 0; k < n && k < 2000 && na < 8; k++) {
        ev_rec_t e; if (!evlog_get(k, &e) || (e.t & 0x80000000u)) continue;
        if (e.code == EV_FALL_ALERT) { al[na].t = e.t; al[na].cm = e.b; na++; }
        else if (e.code == EV_FALL_OK && nok < 16) ok_t[nok++] = e.t;
        else if (e.code == EV_FALL_SOS && nsos < 16) sos_t[nsos++] = e.t;
    }
    time_t now = time(NULL); struct tm tn; localtime_r(&now, &tn);
    int today = 0;
    for (int i = 0; i < na; i++) {
        time_t tt = (time_t)al[i].t; struct tm tm; localtime_r(&tt, &tm);
        if (tm.tm_yday == tn.tm_yday && tm.tm_year == tn.tm_year) today++;
        if (i >= 4) continue;
        const char* resp = "no answer";
        for (int j = 0; j < nok; j++) if (ok_t[j] >= al[i].t && ok_t[j] <= al[i].t + 90) resp = "I'm OK";
        for (int j = 0; j < nsos; j++) if (sos_t[j] >= al[i].t && sos_t[j] <= al[i].t + 120) resp = "SOS";
        lv_obj_t* row = lv_obj_create(s_fall_list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 330, 60);
        lv_obj_set_style_bg_color(row, lv_color_make(0x1C, 0x1C, 0x1E), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 14, 0);
        lv_obj_clear_flag(row, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
        lv_obj_add_flag(row, LV_OBJ_FLAG_EVENT_BUBBLE);
        char a[32], b[40];
        const bool same = tm.tm_yday == tn.tm_yday && tm.tm_year == tn.tm_year;
        if (same) snprintf(a, sizeof a, "Today %02d:%02d", tm.tm_hour, tm.tm_min);
        else snprintf(a, sizeof a, "%02d.%02d %02d:%02d", tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min);
        snprintf(b, sizeof b, "~%u cm  -  %s", al[i].cm, resp);
        lv_obj_t* la = label(row, &lv_font_montserrat_20, lv_color_white(), a);
        lv_obj_align(la, LV_ALIGN_TOP_LEFT, 16, 6);
        lv_obj_t* lb = label(row, &lv_font_montserrat_16, GRAY(), b);
        lv_obj_align(lb, LV_ALIGN_BOTTOM_LEFT, 16, -6);
    }
    if (na == 0) {
        lv_obj_t* l = label(s_fall_list, &lv_font_montserrat_20, GRAY(), "No falls recorded");
        lv_obj_set_width(l, 330);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    if (s_lbl_falls) lv_label_set_text_fmt(s_lbl_falls, "%d", today);
}

/* ─── Sayfa 4: Workouts (bağlantı) ───────────────────────────────────────────
 * 2026-12-06: antrenman arayüzü Workout uygulamasında (APP_ID_WORKOUT). Burada açık oturum ya da son antrenman ve
 * uygulamayı açan tek düğme. */
static lv_obj_t* s_wo_line1 = NULL, *s_wo_line2 = NULL;
static void wo_open_cb(lv_event_t*) { app_manager_launch(APP_ID_WORKOUT); }
static void build_workouts(lv_obj_t* p)
{
    lv_obj_t* card = lv_obj_create(p);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 370, 150);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 90);
    lv_obj_set_style_bg_color(card, lv_color_make(0x1C, 0x1C, 0x1E), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 32, 0);
    lv_obj_clear_flag(card, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(card, LV_OBJ_FLAG_EVENT_BUBBLE);
    s_wo_line1 = label(card, notif_font(NF_HEADLINE), lv_color_white(), "");
    lv_label_set_long_mode(s_wo_line1, LV_LABEL_LONG_DOT);
    lv_obj_set_size(s_wo_line1, 320, lv_font_get_line_height(notif_font(NF_HEADLINE)));
    lv_obj_set_pos(s_wo_line1, 24, 30);
    s_wo_line2 = label(card, notif_font(NF_FOOTNOTE), GRAY(), "");
    lv_label_set_long_mode(s_wo_line2, LV_LABEL_LONG_DOT);
    lv_obj_set_size(s_wo_line2, 320, lv_font_get_line_height(notif_font(NF_FOOTNOTE)));
    lv_obj_set_pos(s_wo_line2, 24, 30 + lv_font_get_line_height(notif_font(NF_HEADLINE)));
    lv_obj_t* b = lv_obj_create(p);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 300, 88);
    lv_obj_align(b, LV_ALIGN_TOP_MID, 0, 270);
    lv_obj_set_style_radius(b, 44, 0);
    lv_obj_set_style_bg_color(b, lv_color_make(0xA6, 0xF2, 0x0C), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(b, wo_open_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* bl = label(b, notif_font(NF_HEADLINE), lv_color_black(), "Open Workout");
    lv_obj_center(bl);
}
static void refresh_workouts(void)
{
    if (!s_wo_line1) return;
    wo_live_t L; workout_live(&L);
    char d[24];
    if (L.active) {
        const uint32_t e = L.elapsed_s;
        snprintf(d, sizeof d, "%02lu:%02lu", (unsigned long)(e / 60), (unsigned long)(e % 60));
        lbl_setf(s_wo_line1, "%s  %s", workout_sport_name((wo_sport_t)L.sport), d);
        lbl_set(s_wo_line2, L.paused ? "Paused" : "In progress");
        return;
    }
    wo_rec_t r;
    if (workout_history(&r, 1) == 1) {
        snprintf(d, sizeof d, "%02lu:%02lu", (unsigned long)(r.dur_s / 60), (unsigned long)(r.dur_s % 60));
        lbl_setf(s_wo_line1, "%s  %s", workout_sport_name((wo_sport_t)(r.sport < WO_COUNT ? r.sport : 0)), d);
        if (r.kcal10 == 0xFFFF) lbl_set(s_wo_line2, "Last workout");
        else lbl_setf(s_wo_line2, "Last workout  -  %u kcal", (unsigned)((r.kcal10 + 5) / 10));
    } else {
        lbl_set(s_wo_line1, "No workouts yet");
        lbl_set(s_wo_line2, "Walks and runs can start automatically");
    }
}

static void refresh(lv_timer_t*)
{
    uint32_t steps = 0, act = 0;
    activity_service_today(&steps, &act);
    char b[24]; fmt_thousands(b, sizeof b, steps);
    if (s_lbl_steps) lbl_set(s_lbl_steps, b);
    if (s_arc) lv_arc_set_value(s_arc, (int32_t)(steps >= STEP_GOAL ? 1000 : steps * 1000 / STEP_GOAL));
    if (s_lbl_active) lbl_setf(s_lbl_active, "%lu", (unsigned long)act);
    const float km = steps * STRIDE_M / 1000.0f;
    const unsigned d10 = (unsigned)(km * 10 + 0.5f);
    if (s_lbl_km) lbl_setf(s_lbl_km, "%u,%u", d10 / 10, d10 % 10);
    refresh_sleep();
    refresh_workouts();
}

static void scroll_cb(lv_event_t*)
{
    if (!s_pages) return;
    const int32_t y = lv_obj_get_scroll_y(s_pages);
    const int cur = (int)((y + SCR_H / 2) / SCR_H);
    for (int i = 0; i < PAGES; i++)
        if (s_dots[i]) lv_obj_set_style_bg_color(s_dots[i], i == cur ? lv_color_white() : lv_color_make(0x5F, 0x5E, 0x5A), 0);
}

[[maybe_unused]] static void dots_scroll_cb(lv_event_t* e)
{
    if (lv_event_get_target_obj(e) != s_pages) return;
    const bool gizle = lv_event_get_code(e) == LV_EVENT_SCROLL_BEGIN;
    for (int i = 0; i < PAGES; i++) {
        if (!s_dots[i]) continue;
        if (gizle) lv_obj_add_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_start(lv_obj_t* screen)
{
    ESP_LOGI(TAG, "Health starting");
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    s_pages = lv_obj_create(screen);
    lv_obj_remove_style_all(s_pages);
    lv_obj_set_size(s_pages, SCR_W, SCR_H);
    lv_obj_set_flex_flow(s_pages, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_pages, LV_DIR_VER);
    lv_obj_set_scroll_snap_y(s_pages, LV_SCROLL_SNAP_START);
    lv_obj_add_flag(s_pages, LV_OBJ_FLAG_SCROLL_ONE);
    lv_obj_clear_flag(s_pages, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_set_scrollbar_mode(s_pages, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_pages, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_pages, scroll_cb, LV_EVENT_SCROLL, NULL);
    /* 2026-12-09 kullanıcı: "Health geçişi aşağı slider daha stabil çalışıyordu" — 314a558'deki kompozitör yolu
     * (noktaları gizleyip hızlı kaydırma) geri alındı: noktalar görünür kalır, kompozitör reddeder, LVGL'in kendi
     * kaydırması (snap) çalışır. dots_scroll_cb bırakıldı (kullanılmıyor). */

    build_today(page(s_pages, "Health"));
    build_sleep(page(s_pages, "Sleep"));
    build_falls(page(s_pages, "Falls"));
    build_workouts(page(s_pages, "Workouts"));

    for (int i = 0; i < PAGES; i++) {
        lv_obj_t* d = lv_obj_create(screen);
        lv_obj_remove_style_all(d);
        lv_obj_set_size(d, 10, 10);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_pos(d, SCR_W - 24, SCR_H / 2 - 22 + i * 18);
        lv_obj_clear_flag(d, LV_OBJ_FLAG_CLICKABLE);
        s_dots[i] = d;
    }
    scroll_cb(NULL);
    refresh(NULL);
    refresh_falls();
    s_timer = lv_timer_create(refresh, 2000, NULL);
    app_manager_enable_gestures(screen);
    apply_req_page();
}

static void on_resume(void) { if (s_timer) lv_timer_resume(s_timer); refresh(NULL); refresh_falls(); apply_req_page(); }
static void on_pause(void)  { if (s_timer) lv_timer_pause(s_timer); }
static void on_stop(void)
{
    s_wo_line1 = s_wo_line2 = NULL;
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    s_pages = s_arc = s_lbl_steps = s_lbl_active = s_lbl_km = s_lbl_sleep = s_lbl_falls = s_fall_list = NULL;
    s_sl_data = s_sl_empty = s_sl_chart = s_sl_h = s_sl_m = s_sl_t0 = s_sl_t1 = s_sl_awake = s_sl_bed = NULL;
    memset(s_dots, 0, sizeof s_dots);
}
static bool on_event(const os_event_t*) { return false; }

static const app_interface_t s_iface = {
    .on_start = on_start, .on_resume = on_resume, .on_pause = on_pause,
    .on_stop = on_stop, .on_event = on_event, .name = "Health",
};
const app_interface_t* health_app_get_interface(void) { return &s_iface; }
