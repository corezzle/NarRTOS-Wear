/**
 * @file workout_app.cpp
 * @brief Workout — Apple Watch Workout uygulaması düzeni (2026-12-06). Elle başlatma + otomatik algılama ayarları.
 *
 * Kaynak (Apple Watch User Guide, support.apple.com; 2026-12-06 açılıp okundu):
 *  - "Start a workout on Apple Watch" https://support.apple.com/guide/watch/start-a-workout-apdd16e8761a/watchos :
 *    Workout'u aç, antrenmana gel, başlat; "Workout order changes based on your choices" (son kullanılan üstte);
 *    duraklatma / bitirme "swipe right, then tap Pause / End"; bitince özet.
 *  - Aynı sayfanın watchOS 5 sürümü https://support.apple.com/guide/watch/start-a-workout-apd673ee7114/5.0 :
 *    "Tap More, then choose an open goal, or a calorie, time, or distance goal" → kartın "…" düğmesi.
 *  - "Adjust the workout settings on Apple Watch" https://support.apple.com/guide/watch/apde0be691be/8.0 :
 *    Start Workout Reminder / End Workout Reminder (ikisi varsayılan açık; ayrı ayrı), "Lock the screen during a
 *    workout to prevent unintended input".
 *  - 3-2-1 geri sayım ve dokununca atlama Apple sayfalarında yazılı değil; Apple saatindeki bilinen davranış.
 *  - Otomatik başlatmada hangi antrenmanların hatırlatıldığı (yürüyüş, koşu, eliptik, kürek, yüzme) yalnız ikincil
 *    kaynaklarda → doğrulanmadı. Bizdeki algılayıcılar ve eşikleri: workout_service.cpp, spor-modu-plani §9.
 *
 * Bizim uyarlamamız: Digital Crown yok → hedef değeri − / + düğmeleriyle; canlı ekranda sağa kaydırma Apple gibi
 * denetim sayfasını açar (genel "geri" kaydırması canlı ekranda ui_service_lock_swipe ile durdurulur; galeri ile aynı
 * mevcut API, dokunma koduna dokunulmadı); kilit üst tuşla ya da uzun basışla açılır. Simgeler: yürüyüş / koşu
 * Material Symbols (app_icons), diğer sporlarda baş harf (simge üretimi tools/ikon_uret.py ile ayrı iş).
 * Ölçüler: 1 pt ≈ 2 px, dokunma hedefi ≥ 88 px (HIG 44 pt), yazılar notif_font (Headline / Body / Footnote);
 * köşe yarıçapı DISP_CORNER_R = 80 → içerik köşe kavisinin içinde.
 * Güç: ekran kapalıyken iş yok; canlı ekranda 1 sn zamanlayıcı yalnız uygulama öndeyken. Flash yalnız başlatma /
 * bitirme / ayar değişince.
 */
#include "workout_app.h"
#include "../../core/app_manager.h"
#include "../../services/notif_visual.h"
#include "../../services/ui_service.h"
#include "../../services/ui_prescale.h"
#include "../../services/kompozitor.h"
#include "../../assets/app_icons.h"
#include "../../assets/car_icon.h"

#include <esp_log.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char* TAG = "WorkoutApp";

#define W        410
#define H        502
#define PAD      20
#define CARD_W   (W - 2 * PAD)
#define TAP_H    88                     /* HIG 44 pt */
#define LEFT_X   48                     /* sol hizalı metin (köşe kavisinin içinde) */
#ifndef DISP_CORNER_R
#define DISP_CORNER_R 80
#endif

static const lv_color_t C_CARD   = LV_COLOR_MAKE(0x24, 0x24, 0x26);
static const lv_color_t C_ROW    = LV_COLOR_MAKE(0x1C, 0x1C, 0x1E);
static const lv_color_t C_GRAY   = LV_COLOR_MAKE(0x8E, 0x8E, 0x93);
static const lv_color_t C_LIME   = LV_COLOR_MAKE(0xA6, 0xF2, 0x0C);   /* Apple Workout vurgu rengi (yaklaşık) */
static const lv_color_t C_LIME_D = LV_COLOR_MAKE(0x2A, 0x3D, 0x05);
static const lv_color_t C_YELLOW = LV_COLOR_MAKE(0xFF, 0xD6, 0x0A);
static const lv_color_t C_YEL_D  = LV_COLOR_MAKE(0x4A, 0x3F, 0x0C);
static const lv_color_t C_RED    = LV_COLOR_MAKE(0xFF, 0x45, 0x3A);
static const lv_color_t C_RED_D  = LV_COLOR_MAKE(0x4A, 0x14, 0x12);
static const lv_color_t C_PINK   = LV_COLOR_MAKE(0xFA, 0x11, 0x4F);
static const lv_color_t C_BLUE   = LV_COLOR_MAKE(0x0A, 0xC8, 0xFF);
static const lv_color_t C_GREEN  = LV_COLOR_MAKE(0x30, 0xD1, 0x58);

static const lv_font_t* F_HEAD(void) { return notif_font(NF_HEADLINE); }
static const lv_font_t* F_BODY(void) { return notif_font(NF_BODY); }
static const lv_font_t* F_FOOT(void) { return notif_font(NF_FOOTNOTE); }
static int32_t lh(const lv_font_t* f) { return lv_font_get_line_height(f); }

/* ── durum ── */
static lv_obj_t*   s_scr = NULL;
static lv_obj_t*   s_list = NULL;          /* ana liste (kayar) */
static lv_obj_t*   s_ov = NULL;            /* üstteki görünüm */
typedef enum { V_NONE = 0, V_GOAL, V_VALUE, V_SUB, V_COUNT, V_LIVE, V_SUMMARY, V_HIST, V_DETAIL, V_PROFILE } view_t;
static view_t      s_view = V_NONE;
static lv_timer_t* s_timer = NULL;         /* geri sayım ya da canlı güncelleme */
static bool        s_swipe_locked = false;
static bool        s_fg = false;             /* uygulama önde (on_start/on_resume … on_pause/on_stop) */
static bool        s_pending_summary = false;
static wo_live_t   s_sum;                  /* son özet */

/* başlatma seçimi */
static uint8_t  s_sp = 0; static int s_sub = 0; static uint8_t s_goal = 0; static uint16_t s_gval = 0;
static int      s_cd = 0;
static lv_obj_t* s_cd_num = NULL, *s_cd_arc = NULL, *s_val_lbl = NULL;

/* canlı ekran */
static lv_obj_t* s_pages = NULL, *s_dot[2] = {};
static lv_obj_t* s_l_name = NULL, *s_l_time = NULL, *s_l_goal = NULL, *s_bar = NULL;
static lv_obj_t* s_m_val[4] = {}, *s_m_unit[4] = {};
static lv_obj_t* s_pause_glyph = NULL, *s_pause_lbl = NULL;
static lv_obj_t* s_lock = NULL;
static int       s_lock_hold = 0;

/* ayarlar */
static lv_obj_t* s_sw_start = NULL, *s_sw_end = NULL, *s_auto_val = NULL, *s_sw_det[WO_DET_COUNT] = {};
/* profil */
static lv_obj_t* s_r_kg = NULL, *s_r_cm = NULL, *s_r_age = NULL, *s_sex_lbl = NULL;
static uint8_t   s_sex = 1;
static wo_rec_t  s_hist[20]; static int s_hist_n = 0;

static void build_list(void);
static void show_live(void);
static void show_summary(const wo_live_t* L, bool from_history);
static void show_history(void);
static void proceed(void);
static void ov_close(void);

/* ── küçük yardımcılar ───────────────────────────────────────────────────── */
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

/* Tek satır, taşarsa "…" (LONG_DOT sabit yükseklik ister; yoksa satır kayar ve alttakine biner). */
static lv_obj_t* text1(lv_obj_t* p, const lv_font_t* f, lv_color_t c, const char* t, int32_t w)
{
    lv_obj_t* l = text(p, f, c, t);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_size(l, w, lh(f));
    return l;
}

static lv_obj_t* pill(lv_obj_t* p, int32_t w, int32_t h, lv_color_t bg, const char* t, lv_color_t fg, lv_event_cb_t cb, void* ud)
{
    lv_obj_t* b = plain(p, 0, 0, w, h, bg, h / 2);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(b, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_t* l = text(b, F_HEAD(), fg, t);
    lv_obj_center(l);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    return b;
}

static void fmt_dur(char* o, size_t n, uint32_t s)
{
    if (s >= 3600) snprintf(o, n, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
    else snprintf(o, n, "%02lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
}
/* Sağlık uygulamasıyla aynı sayı biçimi: binlik ".", ondalık "," */
static void fmt_thou(char* o, size_t n, uint32_t v)
{
    if (v >= 1000) snprintf(o, n, "%lu.%03lu", (unsigned long)(v / 1000), (unsigned long)(v % 1000));
    else snprintf(o, n, "%lu", (unsigned long)v);
}
static void fmt_km(char* o, size_t n, uint32_t m) { const uint32_t c = (m + 5) / 10; snprintf(o, n, "%lu,%02lu", (unsigned long)(c / 100), (unsigned long)(c % 100)); }
static void fmt_pace(char* o, size_t n, uint32_t el, uint32_t m)
{
    if (m < 50 || !el) { snprintf(o, n, "--"); return; }
    const uint32_t spk = (uint32_t)((uint64_t)el * 1000 / m);
    if (spk >= 3600) { snprintf(o, n, "--"); return; }
    snprintf(o, n, "%lu'%02lu\"", (unsigned long)(spk / 60), (unsigned long)(spk % 60));
}
static void fmt_goal(char* o, size_t n, uint8_t g, uint16_t v)
{
    switch (g) {
    case WO_GOAL_TIME: snprintf(o, n, "%u min", v); break;
    case WO_GOAL_KCAL: snprintf(o, n, "%u kcal", v); break;
    case WO_GOAL_DIST: snprintf(o, n, "%u,%02u km", v / 100, v % 100); break;
    default: snprintf(o, n, "Open Goal"); break;
    }
}

static bool has_profile(void) { wo_profile_t p; return workout_profile_get(&p); }
static bool goal_allowed(uint8_t sp, uint8_t g)
{
    if (g == WO_GOAL_KCAL) return has_profile();
    if (g == WO_GOAL_DIST) return workout_sport_has_steps((wo_sport_t)sp);
    return true;
}

lv_obj_t* workout_sport_icon(lv_obj_t* parent, uint8_t sport, int32_t d)
{
    lv_obj_t* c = plain(parent, 0, 0, d, d, C_LIME_D, LV_RADIUS_CIRCLE);
    /* 2026-12-07: Driving harf "D" yerine araba simgesi (tools/araba_ikon_uret.py; öneri ekranı da bunu kullanır) */
    const lv_image_dsc_t* g = sport == WO_WALKING ? &app_icon_walk : (sport == WO_RUNNING ? &app_icon_run :
                              (sport == WO_DRIVING ? &app_icon_car : NULL));
    if (g) {
        lv_obj_t* im = lv_image_create(c);
        const int32_t sc = (int32_t)(256.0f * (d * 0.72f) / 68.0f);
        /* 2026-12-07 (akıcılık): sabit ölçek → bir kez önceden ölçeklenir, her karede dönüşüm yok (ui_prescale.h) */
        const lv_image_dsc_t* pre = ui_prescaled_image(g, sc);
        lv_image_set_src(im, pre ? pre : g);
        if (!pre) lv_image_set_scale(im, (uint32_t)sc);
        lv_obj_set_style_image_recolor(im, C_LIME, 0);
        lv_obj_set_style_image_recolor_opa(im, LV_OPA_COVER, 0);
        lv_obj_center(im);
    } else {
        char b[2] = { workout_sport_name((wo_sport_t)sport)[0], 0 };
        lv_obj_t* l = text(c, d >= 64 ? &lv_font_montserrat_36 : &lv_font_montserrat_24, C_LIME, b);
        lv_obj_center(l);
    }
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
    return c;
}

static void swipe_lock(bool on)
{
    if (on == s_swipe_locked) return;
    s_swipe_locked = on;
    ui_service_lock_swipe(on);   /* canlı ekranda yatay kaydırma sayfa değiştirir, genel "geri" değil (galeri gibi) */
}

static void timer_stop(void) { if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; } }

/* ── üst görünüm ─────────────────────────────────────────────────────────── */
static void ov_close(void)
{
    timer_stop();
    swipe_lock(false);
    if (s_ov) { lv_obj_delete_async(s_ov); s_ov = NULL; }   /* kendi düğmesinin olayından çağrılabilir → async */
    s_view = V_NONE;
    s_cd_num = s_cd_arc = s_val_lbl = NULL;
    s_pages = s_l_name = s_l_time = s_l_goal = s_bar = s_pause_glyph = s_pause_lbl = s_lock = NULL;
    memset(s_dot, 0, sizeof s_dot); memset(s_m_val, 0, sizeof s_m_val); memset(s_m_unit, 0, sizeof s_m_unit);
    s_r_kg = s_r_cm = s_r_age = s_sex_lbl = NULL;
}

static lv_obj_t* ov_open(view_t v, const char* title, bool scroll)
{
    ov_close();
    s_view = v;
    s_ov = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_ov);
    lv_obj_set_size(s_ov, W, H);
    lv_obj_set_style_bg_color(s_ov, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_ov, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_CLICKABLE);
    if (scroll) {
        lv_obj_set_scroll_dir(s_ov, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(s_ov, LV_SCROLLBAR_MODE_OFF);
    } else lv_obj_remove_flag(s_ov, LV_OBJ_FLAG_SCROLLABLE);
    if (title) {
        lv_obj_t* t = text1(s_ov, F_HEAD(), C_LIME, title, 300);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 22);
    }
    return s_ov;
}

/* Satır (88 px): sol metin, sağda isteğe bağlı değer metni. */
static lv_obj_t* row(lv_obj_t* p, int32_t y, const char* left, lv_color_t lc, const char* right, lv_event_cb_t cb, void* ud)
{
    lv_obj_t* r = plain(p, PAD, y, CARD_W, TAP_H, C_ROW, 28);
    lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(r, C_CARD, LV_STATE_PRESSED);
    lv_obj_t* l = text1(r, F_BODY(), lc, left, right ? 210 : CARD_W - 48);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 24, 0);
    if (right) {
        lv_obj_t* v = text1(r, F_BODY(), C_GRAY, right, 120);
        lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align(v, LV_ALIGN_RIGHT_MID, -24, 0);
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

/* ── geri sayım ve başlatma ──────────────────────────────────────────────── */
static void start_now(void)
{
    timer_stop();
    if (!workout_start((wo_sport_t)s_sp, s_sub)) { ESP_LOGW(TAG, "baslatilamadi"); ov_close(); build_list(); return; }
    if (s_goal != WO_GOAL_OPEN) workout_set_goal(s_goal, s_gval);
    workout_remember_choice((wo_sport_t)s_sp, s_sub, s_goal, s_gval);
    build_list();
    show_live();
}

static void cd_tick(lv_timer_t*)
{
    if (--s_cd <= 0) { start_now(); return; }
    if (s_cd_num) lv_label_set_text_fmt(s_cd_num, "%d", s_cd);
    if (s_cd_arc) lv_arc_set_value(s_cd_arc, s_cd * 100 / 3);
}
static void cd_skip_cb(lv_event_t*) { start_now(); }

static void show_countdown(void)
{
    lv_obj_t* o = ov_open(V_COUNT, NULL, false);
    lv_obj_add_event_cb(o, cd_skip_cb, LV_EVENT_CLICKED, NULL);   /* dokununca atla */
    lv_obj_t* r = text(o, F_FOOT(), C_GRAY, "Ready");
    lv_obj_align(r, LV_ALIGN_TOP_MID, 0, 40);
    s_cd_arc = lv_arc_create(o);
    lv_obj_set_size(s_cd_arc, 280, 280);
    lv_obj_align(s_cd_arc, LV_ALIGN_CENTER, 0, 0);
    lv_arc_set_rotation(s_cd_arc, 270);
    lv_arc_set_bg_angles(s_cd_arc, 0, 360);
    lv_arc_set_range(s_cd_arc, 0, 100);
    lv_arc_set_value(s_cd_arc, 100);
    lv_obj_remove_style(s_cd_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_cd_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_cd_arc, 18, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_cd_arc, 18, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_cd_arc, C_LIME_D, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_cd_arc, C_LIME, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_cd_arc, true, LV_PART_INDICATOR);
    s_cd_num = text(o, &lv_font_montserrat_48, lv_color_white(), "3");
    lv_obj_align(s_cd_num, LV_ALIGN_CENTER, 0, 0);
    lv_obj_t* k = text(o, F_FOOT(), C_GRAY, "Tap to skip");
    lv_obj_align(k, LV_ALIGN_BOTTOM_MID, 0, -40);
    s_cd = 3;
    s_timer = lv_timer_create(cd_tick, 1000, NULL);
}

/* ── alt tür ─────────────────────────────────────────────────────────────── */
static void sub_cb(lv_event_t* e) { s_sub = (int)(intptr_t)lv_event_get_user_data(e); show_countdown(); }

static void show_sub(void)
{
    lv_obj_t* o = ov_open(V_SUB, workout_sport_name((wo_sport_t)s_sp), true);
    const int n = workout_sub_count((wo_sport_t)s_sp);
    int32_t y = 78;
    for (int i = 0; i < n; i++) {
        const wo_sub_t* sb = workout_sub((wo_sport_t)s_sp, i);
        lv_obj_t* r = row(o, y, sb->name, i == s_sub ? C_LIME : lv_color_white(), NULL, sub_cb, (void*)(intptr_t)i);
        if (i == s_sub) {   /* son seçilen (montserrat: sembol glifi Poppins'te yok) */
            lv_obj_t* ok = text(r, &lv_font_montserrat_24, C_LIME, LV_SYMBOL_OK);
            lv_obj_align(ok, LV_ALIGN_RIGHT_MID, -24, 0);
        }
        y += TAP_H + 10;
    }
    lv_obj_t* f = text(o, F_FOOT(), C_GRAY, "Calories depend on the type.");
    lv_obj_set_pos(f, LEFT_X, y + 6);
    bottom_pad(o, y + 40);
}

static void proceed(void)
{
    if (workout_sub_count((wo_sport_t)s_sp) > 1) show_sub();
    else { s_sub = 0; show_countdown(); }
}

/* ── hedef ("…") ─────────────────────────────────────────────────────────── */
static uint16_t goal_step(uint8_t g) { return g == WO_GOAL_TIME ? 5 : 25; }   /* dk / kcal / 250 m */
static uint16_t goal_min(uint8_t g)  { return g == WO_GOAL_TIME ? 5 : 25; }
static uint16_t goal_max(uint8_t g)  { return g == WO_GOAL_TIME ? 600 : (g == WO_GOAL_KCAL ? 3000 : 10000); }
static uint16_t goal_def(uint8_t g)  { return g == WO_GOAL_TIME ? 30 : (g == WO_GOAL_KCAL ? 300 : 200); }
static const char* const k_goal_names[WO_GOAL_COUNT] = { "Open", "Time", "Calories", "Distance" };

static void val_update(void)
{
    if (!s_val_lbl) return;
    char b[24]; fmt_goal(b, sizeof b, s_goal, s_gval);
    lv_label_set_text(s_val_lbl, b);
}
static void val_step_cb(lv_event_t* e)
{
    const int dir = (int)(intptr_t)lv_event_get_user_data(e);
    int v = (int)s_gval + dir * goal_step(s_goal);
    if (v < goal_min(s_goal)) v = goal_min(s_goal);
    if (v > goal_max(s_goal)) v = goal_max(s_goal);
    s_gval = (uint16_t)v; val_update();
}
static void val_start_cb(lv_event_t*) { proceed(); }

static void show_value(void)
{
    lv_obj_t* o = ov_open(V_VALUE, k_goal_names[s_goal], false);
    if (s_gval < goal_min(s_goal) || s_gval > goal_max(s_goal)) s_gval = goal_def(s_goal);
    s_val_lbl = text(o, &lv_font_montserrat_48, lv_color_white(), "");
    lv_obj_align(s_val_lbl, LV_ALIGN_TOP_MID, 0, 120);
    val_update();
    lv_obj_t* m = pill(o, 96, 96, C_CARD, "-", lv_color_white(), val_step_cb, (void*)(intptr_t)-1);
    lv_obj_set_style_text_font(lv_obj_get_child(m, 0), &lv_font_montserrat_48, 0);
    lv_obj_align(m, LV_ALIGN_TOP_MID, -90, 210);
    lv_obj_t* p = pill(o, 96, 96, C_CARD, "+", lv_color_white(), val_step_cb, (void*)(intptr_t)1);
    lv_obj_set_style_text_font(lv_obj_get_child(p, 0), &lv_font_montserrat_48, 0);
    lv_obj_align(p, LV_ALIGN_TOP_MID, 90, 210);
    if (s_goal == WO_GOAL_DIST) {
        lv_obj_t* f = text(o, F_FOOT(), C_GRAY, "Estimated from steps");
        lv_obj_align(f, LV_ALIGN_TOP_MID, 0, 320);
    }
    lv_obj_t* st = pill(o, 300, TAP_H, C_LIME, "Start", lv_color_black(), val_start_cb, NULL);
    lv_obj_align(st, LV_ALIGN_BOTTOM_MID, 0, -40);
}

static void goal_pick_cb(lv_event_t* e)
{
    const uint8_t g = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    if (g == WO_GOAL_OPEN) { s_goal = WO_GOAL_OPEN; proceed(); return; }
    if (g != s_goal) s_gval = goal_def(g);
    s_goal = g;
    show_value();
}

static void show_goal(void)
{
    lv_obj_t* o = ov_open(V_GOAL, workout_sport_name((wo_sport_t)s_sp), true);
    int32_t y = 78;
    for (int g = 0; g < WO_GOAL_COUNT; g++) {
        if (!goal_allowed(s_sp, (uint8_t)g)) continue;
        char v[24] = "";
        if (g == s_goal && g != WO_GOAL_OPEN) fmt_goal(v, sizeof v, s_goal, s_gval);
        row(o, y, k_goal_names[g], g == s_goal ? C_LIME : lv_color_white(), v[0] ? v : NULL, goal_pick_cb, (void*)(intptr_t)g);
        y += TAP_H + 10;
    }
    if (!has_profile()) {
        lv_obj_t* f = text(o, F_FOOT(), C_GRAY, "Calorie goal needs a Profile.");
        lv_obj_set_pos(f, LEFT_X, y + 6);
        y += 44;
    }
    bottom_pad(o, y + 20);
}

/* ── liste: kart dokunuşu / "…" ─────────────────────────────────────────── */
static void choose_sport(uint8_t sp)
{
    s_sp = sp;
    workout_last_choice((wo_sport_t)sp, &s_sub, &s_goal, &s_gval);
    if (!goal_allowed(sp, s_goal)) s_goal = WO_GOAL_OPEN;
}
static void card_cb(lv_event_t* e)
{
    wo_live_t L; workout_live(&L);
    if (L.active) { show_live(); return; }
    choose_sport((uint8_t)(intptr_t)lv_event_get_user_data(e));
    proceed();
}
static void more_cb(lv_event_t* e)
{
    wo_live_t L; workout_live(&L);
    if (L.active) { show_live(); return; }
    choose_sport((uint8_t)(intptr_t)lv_event_get_user_data(e));
    show_goal();
}
static void active_cb(lv_event_t*) { show_live(); }
static void hist_cb(lv_event_t*) { show_history(); }

/* ── ayarlar ─────────────────────────────────────────────────────────────── */
static lv_obj_t* sw_make(lv_obj_t* r, bool on)
{
    lv_obj_t* sw = lv_switch_create(r);
    lv_obj_set_size(sw, 84, 48);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -20, 0);
    lv_obj_remove_flag(sw, LV_OBJ_FLAG_CLICKABLE);   /* satırın tamamı dokunma hedefi */
    lv_obj_set_style_bg_color(sw, lv_color_make(0x3A, 0x3A, 0x3C), LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, C_GREEN, (lv_style_selector_t)LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (on) lv_obj_add_state(sw, LV_STATE_CHECKED);
    return sw;
}
static void sw_set(lv_obj_t* sw, bool on) { if (!sw) return; if (on) lv_obj_add_state(sw, LV_STATE_CHECKED); else lv_obj_remove_state(sw, LV_STATE_CHECKED); }

static const char* auto_name(uint8_t m) { return m == WO_AUTO_AUTO ? "Automatically" : (m == WO_AUTO_OFF ? "Off" : "Ask"); }

static void settings_refresh(void)
{
    wo_settings_t c; workout_settings_get(&c);
    sw_set(s_sw_start, c.start_rem); sw_set(s_sw_end, c.end_rem);
    if (s_auto_val) lv_label_set_text(s_auto_val, auto_name(c.auto_mode));
    for (int d = 0; d < WO_DET_COUNT; d++) {
        sw_set(s_sw_det[d], (c.det >> d) & 1);
        if (s_sw_det[d]) lv_obj_set_style_opa(lv_obj_get_parent(s_sw_det[d]), c.auto_mode == WO_AUTO_OFF ? LV_OPA_40 : LV_OPA_COVER, 0);
    }
}

static void set_cb(lv_event_t* e)
{
    const int k = (int)(intptr_t)lv_event_get_user_data(e);
    wo_settings_t c; workout_settings_get(&c);
    if (k == 100) c.start_rem = !c.start_rem;
    else if (k == 101) c.auto_mode = (uint8_t)((c.auto_mode + 1) % 3);
    else if (k == 102) c.end_rem = !c.end_rem;
    else if (k >= 0 && k < WO_DET_COUNT) { if (c.auto_mode == WO_AUTO_OFF) return; c.det ^= 1u << k; }
    workout_settings_set(&c);
    settings_refresh();
}

static lv_obj_t* set_row(lv_obj_t* p, int32_t y, const char* name, int key, bool sw_on, lv_obj_t** sw_out)
{
    lv_obj_t* r = plain(p, PAD, y, CARD_W, TAP_H, C_ROW, 28);
    lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(r, C_CARD, LV_STATE_PRESSED);
    lv_obj_add_event_cb(r, set_cb, LV_EVENT_CLICKED, (void*)(intptr_t)key);
    lv_obj_t* l = text1(r, F_BODY(), lv_color_white(), name, sw_out ? 230 : 160);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 24, 0);
    if (sw_out) *sw_out = sw_make(r, sw_on);
    return r;
}

/* ── profil (Sağlık'tan taşındı) ─────────────────────────────────────────── */
static char s_opts_kg[1200], s_opts_cm[800], s_opts_age[400];
static void fill_opts(char* o, size_t n, int a, int b, const char* unit)
{
    size_t p = 0;
    for (int v = a; v <= b && p + 12 < n; v++) p += snprintf(o + p, n - p, "%d %s%s", v, unit, v < b ? "\n" : "");
}
static lv_obj_t* roller(lv_obj_t* p, const char* opts, int sel, int x)
{
    lv_obj_t* r = lv_roller_create(p);
    lv_roller_set_options(r, opts, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(r, 3);
    lv_obj_set_width(r, 118);
    lv_obj_set_style_text_font(r, &lv_font_montserrat_20, 0);
    lv_obj_set_style_bg_color(r, C_ROW, 0);
    lv_obj_set_style_text_color(r, lv_color_white(), 0);
    lv_obj_set_style_border_width(r, 0, 0);
    lv_obj_set_style_bg_color(r, C_LIME_D, LV_PART_SELECTED);
    lv_obj_set_style_text_color(r, C_LIME, LV_PART_SELECTED);
    lv_roller_set_selected(r, (uint32_t)(sel < 0 ? 0 : sel), LV_ANIM_OFF);
    lv_obj_align(r, LV_ALIGN_TOP_MID, x, 110);
    return r;
}
static void sex_cb(lv_event_t*) { s_sex = s_sex == 1 ? 2 : 1; if (s_sex_lbl) lv_label_set_text(s_sex_lbl, s_sex == 1 ? "Male" : "Female"); }
static void prof_save_cb(lv_event_t*)
{
    wo_profile_t p;
    p.kg10 = (uint16_t)((30 + lv_roller_get_selected(s_r_kg)) * 10);
    p.cm = (uint16_t)(120 + lv_roller_get_selected(s_r_cm));
    p.age = (uint8_t)(10 + lv_roller_get_selected(s_r_age));
    p.sex = s_sex;
    workout_profile_set(&p);
    ov_close();
    build_list();
}
static void prof_cancel_cb(lv_event_t*) { ov_close(); }
static void profile_cb(lv_event_t*)
{
    wo_profile_t p; const bool have = workout_profile_get(&p);
    lv_obj_t* o = ov_open(V_PROFILE, "Profile", false);
    lv_obj_t* h = text(o, F_FOOT(), C_GRAY, "weight      height      age");
    lv_obj_align(h, LV_ALIGN_TOP_MID, 0, 70);
    fill_opts(s_opts_kg, sizeof s_opts_kg, 30, 150, "kg");
    fill_opts(s_opts_cm, sizeof s_opts_cm, 120, 210, "cm");
    fill_opts(s_opts_age, sizeof s_opts_age, 10, 99, "y");
    s_r_kg = roller(o, s_opts_kg, have ? p.kg10 / 10 - 30 : 45, -126);
    s_r_cm = roller(o, s_opts_cm, have && p.cm ? p.cm - 120 : 55, 0);
    s_r_age = roller(o, s_opts_age, have && p.age ? p.age - 10 : 25, 126);
    s_sex = have && p.sex ? p.sex : 1;
    lv_obj_t* sx = pill(o, 220, 72, C_CARD, s_sex == 1 ? "Male" : "Female", lv_color_white(), sex_cb, NULL);
    s_sex_lbl = lv_obj_get_child(sx, 0);
    lv_obj_align(sx, LV_ALIGN_TOP_MID, 0, 262);
    lv_obj_t* note = text(o, F_FOOT(), C_GRAY, "Used for calories and distance.");
    lv_obj_align(note, LV_ALIGN_TOP_MID, 0, 344);
    lv_obj_t* cn = pill(o, 150, 80, C_CARD, "Cancel", C_GRAY, prof_cancel_cb, NULL);
    lv_obj_align(cn, LV_ALIGN_BOTTOM_MID, -82, -36);
    lv_obj_t* sv = pill(o, 150, 80, C_LIME, "Save", lv_color_black(), prof_save_cb, NULL);
    lv_obj_align(sv, LV_ALIGN_BOTTOM_MID, 82, -36);
}

/* ── ana liste ───────────────────────────────────────────────────────────── */
static int32_t build_card(lv_obj_t* p, int32_t y, uint8_t sp)
{
    int sub; uint8_t g; uint16_t v; workout_last_choice((wo_sport_t)sp, &sub, &g, &v);
    if (!goal_allowed(sp, g)) g = WO_GOAL_OPEN;
    const int32_t h = 16 + 72 + 8 + lh(F_HEAD()) + lh(F_FOOT()) + 14;
    lv_obj_t* c = plain(p, PAD, y, CARD_W, h, C_CARD, 32);
    lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(c, lv_color_make(0x33, 0x33, 0x36), LV_STATE_PRESSED);
    lv_obj_add_event_cb(c, card_cb, LV_EVENT_CLICKED, (void*)(intptr_t)sp);
    lv_obj_t* ic = workout_sport_icon(c, sp, 72);
    lv_obj_set_pos(ic, 20, 16);
    /* "…" (Apple More): görünen daire 64, dokunma alanı 88 */
    lv_obj_t* m = plain(c, CARD_W - 20 - 64, 14, 64, 64, lv_color_make(0x3A, 0x3A, 0x3C), LV_RADIUS_CIRCLE);
    lv_obj_add_flag(m, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(m, 12);
    lv_obj_set_style_bg_color(m, lv_color_make(0x55, 0x55, 0x58), LV_STATE_PRESSED);
    lv_obj_add_event_cb(m, more_cb, LV_EVENT_CLICKED, (void*)(intptr_t)sp);
    lv_obj_t* dots = text(m, &lv_font_montserrat_28, lv_color_white(), "...");
    lv_obj_align(dots, LV_ALIGN_CENTER, 0, -6);
    lv_obj_t* nm = text1(c, F_HEAD(), lv_color_white(), workout_sport_name((wo_sport_t)sp), CARD_W - 40);
    lv_obj_set_pos(nm, 20, 16 + 72 + 8);
    char gb[40], sb[24] = "";
    fmt_goal(gb, sizeof gb, g, v);
    if (workout_sub_count((wo_sport_t)sp) > 1) snprintf(sb, sizeof sb, "%s", workout_sub((wo_sport_t)sp, sub)->name);
    char line[72]; snprintf(line, sizeof line, "%s%s%s", gb, sb[0] ? " - " : "", sb);
    lv_obj_t* gl = text1(c, F_FOOT(), C_LIME, line, CARD_W - 40);
    lv_obj_set_pos(gl, 20, 16 + 72 + 8 + lh(F_HEAD()));
    return y + h + 12;
}

static void build_list(void)
{
    if (!s_list) return;
    const int32_t keep = lv_obj_get_scroll_y(s_list);
    lv_obj_clean(s_list);
    s_sw_start = s_sw_end = s_auto_val = NULL; memset(s_sw_det, 0, sizeof s_sw_det);
    lv_obj_t* t = text(s_list, F_HEAD(), C_LIME, "Workout");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 22);
    int32_t y = 78;
    wo_live_t L; workout_live(&L);
    if (L.active) {
        lv_obj_t* a = plain(s_list, PAD, y, CARD_W, TAP_H + 12, C_LIME_D, 32);
        lv_obj_add_flag(a, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(a, active_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t* ic = workout_sport_icon(a, L.sport, 56); lv_obj_align(ic, LV_ALIGN_LEFT_MID, 18, 0);
        char d[24]; fmt_dur(d, sizeof d, L.elapsed_s);
        char b[64]; snprintf(b, sizeof b, "%s  %s", L.paused ? "Paused" : "Now", d);
        lv_obj_t* l1 = text1(a, F_HEAD(), C_LIME, workout_sport_name((wo_sport_t)L.sport), 250); lv_obj_set_pos(l1, 90, 10);
        lv_obj_t* l2 = text1(a, F_FOOT(), lv_color_white(), b, 250); lv_obj_set_pos(l2, 90, 10 + lh(F_HEAD()));
        y += TAP_H + 24;
    }
    uint8_t order[WO_COUNT]; workout_sport_order(order);
    for (int i = 0; i < WO_COUNT; i++) y = build_card(s_list, y, order[i]);

    /* geçmiş */
    y += 8;
    s_hist_n = workout_history(s_hist, 20);
    char hc[16]; snprintf(hc, sizeof hc, "%d", s_hist_n);
    row(s_list, y, "History", lv_color_white(), hc, hist_cb, NULL);
    y += TAP_H + 28;

    /* ayarlar (Apple: Ayarlar > Workout; burada uygulamanın altında) */
    wo_settings_t c; workout_settings_get(&c);
    lv_obj_t* sh = text(s_list, F_FOOT(), C_GRAY, "SETTINGS"); lv_obj_set_pos(sh, LEFT_X, y); y += lh(F_FOOT()) + 6;
    set_row(s_list, y, "Start Reminders", 100, c.start_rem, &s_sw_start); y += TAP_H + 10;
    {
        lv_obj_t* r = set_row(s_list, y, "Auto Start", 101, false, NULL);
        s_auto_val = text1(r, F_BODY(), C_LIME, auto_name(c.auto_mode), 190);
        lv_obj_set_style_text_align(s_auto_val, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align(s_auto_val, LV_ALIGN_RIGHT_MID, -24, 0);
        y += TAP_H + 10;
    }
    lv_obj_t* dh = text(s_list, F_FOOT(), C_GRAY, "DETECT"); lv_obj_set_pos(dh, LEFT_X, y); y += lh(F_FOOT()) + 6;
    for (int d = 0; d < WO_DET_COUNT; d++) {
        set_row(s_list, y, workout_detector(d)->name, d, (c.det >> d) & 1, &s_sw_det[d]);
        y += TAP_H + 10;
    }
    set_row(s_list, y, "End Reminders", 102, c.end_rem, &s_sw_end); y += TAP_H + 10;
    row(s_list, y, "Profile", lv_color_white(), has_profile() ? NULL : "Not set", profile_cb, NULL); y += TAP_H + 14;
    lv_obj_t* note = text(s_list, F_FOOT(), C_GRAY,
        "Cycling, strength and fishing start manually. Driving (beta) checks motion once a minute while seated "
        "and asks quietly. Calories are estimates (no heart-rate sensor).");
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(note, CARD_W - 40);
    lv_obj_set_pos(note, PAD + 20, y);
    lv_obj_update_layout(note);
    y += lv_obj_get_height(note) + 10;
    bottom_pad(s_list, y);
    settings_refresh();
    lv_obj_update_layout(s_list);
    lv_obj_scroll_to_y(s_list, keep, LV_ANIM_OFF);
}

/* ── canlı ekran ─────────────────────────────────────────────────────────── */
static void metric_set(int i, const char* v, const char* unit, lv_color_t c)
{
    if (!s_m_val[i]) return;
    if (v) {
        lv_label_set_text(s_m_val[i], v); lv_label_set_text(s_m_unit[i], unit);
        lv_obj_set_style_text_color(s_m_val[i], c, 0);
        lv_obj_remove_flag(s_m_val[i], LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(s_m_unit[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_update_layout(s_m_val[i]);
        lv_obj_align_to(s_m_unit[i], s_m_val[i], LV_ALIGN_OUT_RIGHT_BOTTOM, 10, -4);
    } else { lv_obj_add_flag(s_m_val[i], LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(s_m_unit[i], LV_OBJ_FLAG_HIDDEN); }
}

static void live_update(lv_timer_t*)
{
    wo_live_t L; workout_live(&L);
    if (!s_l_time) return;
    if (!L.active) { ov_close(); build_list(); return; }
    char b[32], u[40];
    fmt_dur(b, sizeof b, L.elapsed_s); lv_label_set_text(s_l_time, b);
    lv_label_set_text(s_l_name, L.paused ? "Paused" : workout_sport_name((wo_sport_t)L.sport));
    lv_obj_set_style_text_color(s_l_name, L.paused ? C_YELLOW : C_LIME, 0);
    int i = 0;
    if (L.kcal < 0) metric_set(i++, "--", "KCAL (SET PROFILE)", C_PINK);
    else { snprintf(b, sizeof b, "%d", (int)(L.kcal + 0.5f)); metric_set(i++, b, "ACTIVE KCAL", C_PINK); }
    if (workout_sport_has_steps((wo_sport_t)L.sport)) {
        fmt_km(b, sizeof b, L.dist_m); metric_set(i++, b, "KM (EST.)", C_BLUE);
        fmt_pace(b, sizeof b, L.elapsed_s, L.dist_m); metric_set(i++, b, "/KM PACE", lv_color_white());
        fmt_thou(b, sizeof b, L.steps); snprintf(u, sizeof u, "STEPS  %u/MIN", L.cadence); metric_set(i++, b, u, lv_color_white());
    } else if (L.sport == WO_ROWING) {
        snprintf(b, sizeof b, "%lu", (unsigned long)L.reps); metric_set(i++, b, "STROKES", lv_color_white());
        snprintf(b, sizeof b, "%u", L.rate); metric_set(i++, b, "STROKES/MIN", lv_color_white());
    } else if (L.sport == WO_WORKOUT && L.sub <= 1) {
        snprintf(b, sizeof b, "%lu", (unsigned long)L.reps); metric_set(i++, b, "REPS", lv_color_white());
    }
    while (i < 4) metric_set(i++, NULL, NULL, C_GRAY);
    if (L.goal != WO_GOAL_OPEN && L.goal_val) {
        char g[24]; fmt_goal(g, sizeof g, L.goal, L.goal_val);
        const unsigned pc = L.goal_pm >= 1000 ? 100 : L.goal_pm / 10;
        if (pc >= 100) lv_label_set_text_fmt(s_l_goal, "GOAL %s  DONE", g);
        else lv_label_set_text_fmt(s_l_goal, "GOAL %s  %u%%", g, pc);
        lv_bar_set_value(s_bar, (int32_t)pc, LV_ANIM_OFF);
        lv_obj_remove_flag(s_l_goal, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    } else { lv_obj_add_flag(s_l_goal, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN); }
    if (s_pause_glyph) {
        lv_label_set_text(s_pause_glyph, L.paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
        lv_label_set_text(s_pause_lbl, L.paused ? "Resume" : "Pause");
    }
}

static void pages_scroll_cb(lv_event_t*)
{
    if (!s_pages) return;
    const int cur = (int)((lv_obj_get_scroll_x(s_pages) + W / 2) / W);
    for (int i = 0; i < 2; i++)
        if (s_dot[i]) lv_obj_set_style_bg_color(s_dot[i], i == cur ? lv_color_white() : lv_color_make(0x5F, 0x5E, 0x5A), 0);
}
static void to_metrics(void) { if (s_pages) lv_obj_scroll_to_x(s_pages, W, LV_ANIM_ON); }

static void pause_cb(lv_event_t*) { wo_live_t L; workout_live(&L); workout_pause(!L.paused); live_update(NULL); to_metrics(); }
static void end_cb(lv_event_t*)
{
    wo_live_t L;
    if (workout_end(&L)) { build_list(); show_summary(&L, false); }
}

static void unlock(void)
{
    if (!s_lock) return;
    lv_obj_delete_async(s_lock); s_lock = NULL; s_lock_hold = 0;
}
static void lock_hold_cb(lv_event_t* e)
{
    const lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED) s_lock_hold = 0;
    else if (c == LV_EVENT_LONG_PRESSED_REPEAT && ++s_lock_hold >= 12) unlock();   /* ~0,4 + 1,2 sn basılı tut */
}
static lv_obj_t* lock_glyph(lv_obj_t* p, lv_color_t c)
{
    lv_obj_t* g = lv_obj_create(p);
    lv_obj_remove_style_all(g);
    lv_obj_set_size(g, 40, 48);
    lv_obj_remove_flag(g, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_t* sh = lv_arc_create(g);   /* kilit halkası */
    lv_obj_set_size(sh, 28, 28);
    lv_obj_align(sh, LV_ALIGN_TOP_MID, 0, 0);
    lv_arc_set_bg_angles(sh, 180, 360);
    lv_arc_set_value(sh, 0);
    lv_obj_remove_style(sh, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(sh, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(sh, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_color(sh, c, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(sh, LV_OPA_TRANSP, LV_PART_INDICATOR);
    plain(g, 2, 18, 36, 28, c, 6);   /* gövde */
    return g;
}
static void lock_cb(lv_event_t*)
{
    if (s_lock || !s_ov) return;
    to_metrics();
    s_lock = lv_obj_create(s_ov);
    lv_obj_remove_style_all(s_lock);
    lv_obj_set_size(s_lock, W, H);
    lv_obj_add_flag(s_lock, LV_OBJ_FLAG_CLICKABLE);   /* dokunuşları yutar */
    lv_obj_remove_flag(s_lock, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_lock, lock_hold_cb, LV_EVENT_ALL, NULL);
    lv_obj_t* badge = plain(s_lock, (W - 64) / 2, 20, 64, 64, lv_color_make(0x0A, 0x84, 0xFF), LV_RADIUS_CIRCLE);
    lv_obj_t* g = lock_glyph(badge, lv_color_white()); lv_obj_center(g);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);
}

static lv_obj_t* ctl_button(lv_obj_t* p, int32_t cx, int32_t cy, lv_color_t bg, lv_color_t fg, const char* glyph,
                            const char* name, lv_event_cb_t cb, lv_obj_t** glyph_out, lv_obj_t** lbl_out)
{
    lv_obj_t* b = plain(p, cx - 60, cy - 60, 120, 120, bg, LV_RADIUS_CIRCLE);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(b, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    if (glyph) {
        lv_obj_t* g = text(b, &lv_font_montserrat_40, fg, glyph); lv_obj_center(g);
        if (glyph_out) *glyph_out = g;
    } else { lv_obj_t* g = lock_glyph(b, fg); lv_obj_center(g); }
    lv_obj_t* l = text(p, F_FOOT(), lv_color_white(), name);
    lv_obj_align_to(l, b, LV_ALIGN_OUT_BOTTOM_MID, 0, 6);
    if (lbl_out) *lbl_out = l;
    return b;
}

static lv_obj_t* live_page(lv_obj_t* parent)
{
    lv_obj_t* p = lv_obj_create(parent);
    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, W, H);
    lv_obj_remove_flag(p, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(p, LV_OBJ_FLAG_EVENT_BUBBLE);
    return p;
}

static void show_live(void)
{
    wo_live_t L; workout_live(&L);
    if (!L.active) { ov_close(); build_list(); return; }
    lv_obj_t* o = ov_open(V_LIVE, NULL, false);
    s_pages = lv_obj_create(o);
    lv_obj_remove_style_all(s_pages);
    lv_obj_set_size(s_pages, W, H);
    lv_obj_set_flex_flow(s_pages, LV_FLEX_FLOW_ROW);
    lv_obj_set_scroll_dir(s_pages, LV_DIR_HOR);
    lv_obj_set_scroll_snap_x(s_pages, LV_SCROLL_SNAP_START);
    lv_obj_add_flag(s_pages, LV_OBJ_FLAG_SCROLL_ONE);
    lv_obj_remove_flag(s_pages, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_set_scrollbar_mode(s_pages, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_pages, pages_scroll_cb, LV_EVENT_SCROLL, NULL);
#ifndef NAR_YATAY_KOMP
#define NAR_YATAY_KOMP 1
#endif
#if NAR_KOMPOZITOR && NAR_YATAY_KOMP
    kompozitor_yatay_bagla(s_pages, 28);   /* 2026-12-08: sayfa geçişi kompozitörde; alt 28 px = sayfa noktaları */
#endif

    /* sayfa 0: denetimler (Apple: "swipe right, then tap Pause / End") */
    lv_obj_t* c = live_page(s_pages);
    lv_obj_t* ct = text1(c, F_HEAD(), C_LIME, workout_sport_name((wo_sport_t)L.sport), 300);
    lv_obj_set_style_text_align(ct, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(ct, LV_ALIGN_TOP_MID, 0, 22);
    ctl_button(c, 120, 170, C_RED_D, C_RED, LV_SYMBOL_CLOSE, "End", end_cb, NULL, NULL);
    ctl_button(c, 290, 170, C_YEL_D, C_YELLOW, LV_SYMBOL_PAUSE, "Pause", pause_cb, &s_pause_glyph, &s_pause_lbl);
    ctl_button(c, 205, 340, lv_color_make(0x0A, 0x2A, 0x4A), lv_color_make(0x0A, 0x84, 0xFF), NULL, "Lock", lock_cb, NULL, NULL);

    /* sayfa 1: ölçüler (Apple: sol hizalı; süre sarı, büyük) */
    lv_obj_t* m = live_page(s_pages);
    s_l_name = text1(m, F_HEAD(), C_LIME, "", 300); lv_obj_set_pos(s_l_name, LEFT_X, 56);
    s_l_time = text(m, &lv_font_montserrat_48, C_YELLOW, "00:00"); lv_obj_set_pos(s_l_time, LEFT_X, 56 + lh(F_HEAD()));
    const int32_t y0 = 56 + lh(F_HEAD()) + 62;
    for (int i = 0; i < 4; i++) {
        s_m_val[i] = text(m, &lv_font_montserrat_36, lv_color_white(), ""); lv_obj_set_pos(s_m_val[i], LEFT_X, y0 + i * 52);
        s_m_unit[i] = text1(m, F_FOOT(), C_GRAY, "", 220);
    }
    s_l_goal = text1(m, F_FOOT(), C_LIME, "", 300);
    lv_obj_set_style_text_align(s_l_goal, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_l_goal, LV_ALIGN_TOP_MID, 0, 408);
    s_bar = lv_bar_create(m);
    lv_obj_set_size(s_bar, 230, 10);
    lv_obj_align(s_bar, LV_ALIGN_TOP_MID, 0, 408 + lh(F_FOOT()) + 2);
    lv_bar_set_range(s_bar, 0, 100);
    lv_obj_set_style_bg_color(s_bar, C_LIME_D, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, C_LIME, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_CLICKABLE);

    for (int i = 0; i < 2; i++) {
        s_dot[i] = plain(o, W / 2 - 14 + i * 20, H - 20, 8, 8, C_GRAY, LV_RADIUS_CIRCLE);
        lv_obj_remove_flag(s_dot[i], LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_update_layout(s_pages);
    lv_obj_scroll_to_x(s_pages, W, LV_ANIM_OFF);
    pages_scroll_cb(NULL);
    live_update(NULL);
    s_timer = lv_timer_create(live_update, 1000, NULL);
    if (s_fg) swipe_lock(true);   /* s_current on_start'tan sonra atanıyor → kendi bayrağımız */
}

/* ── özet ────────────────────────────────────────────────────────────────── */
static void done_cb(lv_event_t*)
{
    const bool hist = s_view == V_DETAIL;
    ov_close();
    if (hist) show_history();
}

static int32_t sum_row(lv_obj_t* o, int32_t y, const char* cap, const char* val, lv_color_t c)
{
    lv_obj_t* a = text1(o, F_FOOT(), C_GRAY, cap, 300); lv_obj_set_pos(a, LEFT_X, y);
    lv_obj_t* b = text1(o, &lv_font_montserrat_36, c, val, 320); lv_obj_set_pos(b, LEFT_X, y + lh(F_FOOT()));
    return y + lh(F_FOOT()) + 50;
}

static void show_summary(const wo_live_t* L, bool from_history)
{
    lv_obj_t* o = ov_open(from_history ? V_DETAIL : V_SUMMARY, NULL, true);
    lv_obj_t* ic = workout_sport_icon(o, L->sport, 64); lv_obj_set_pos(ic, LEFT_X, 34);
    lv_obj_t* nm = text1(o, F_HEAD(), C_LIME, workout_sport_name((wo_sport_t)L->sport), 240); lv_obj_set_pos(nm, LEFT_X + 76, 30);
    char when[48] = "";
    if (L->start_t) {
        time_t a = L->start_t, b = L->start_t + L->elapsed_s; struct tm ta, tb; localtime_r(&a, &ta); localtime_r(&b, &tb);
        snprintf(when, sizeof when, "%02d.%02d  %02d:%02d-%02d:%02d", ta.tm_mday, ta.tm_mon + 1, ta.tm_hour, ta.tm_min, tb.tm_hour, tb.tm_min);
    }
    lv_obj_t* wl = text1(o, F_FOOT(), C_GRAY, when, 240); lv_obj_set_pos(wl, LEFT_X + 76, 30 + lh(F_HEAD()));
    int32_t y = 120;
    char b[32];
    fmt_dur(b, sizeof b, L->elapsed_s); y = sum_row(o, y, "Workout Time", b, C_YELLOW);
    if (L->kcal < 0) y = sum_row(o, y, "Active Kilocalories", "--", C_PINK);
    else { snprintf(b, sizeof b, "%d KCAL", (int)(L->kcal + 0.5f)); y = sum_row(o, y, "Active Kilocalories", b, C_PINK); }
    if (workout_sport_has_steps((wo_sport_t)L->sport)) {
        char km[24]; fmt_km(km, sizeof km, L->dist_m); snprintf(b, sizeof b, "%s KM", km); y = sum_row(o, y, "Distance (est.)", b, C_BLUE);
        fmt_pace(b, sizeof b, L->elapsed_s, L->dist_m); y = sum_row(o, y, "Avg. Pace /km", b, lv_color_white());
        fmt_thou(b, sizeof b, L->steps); y = sum_row(o, y, "Steps", b, lv_color_white());
        if (L->elapsed_s >= 60) { snprintf(b, sizeof b, "%lu SPM", (unsigned long)(L->steps * 60 / L->elapsed_s)); y = sum_row(o, y, "Avg. Cadence", b, lv_color_white()); }
    } else if (L->sport == WO_ROWING) {
        snprintf(b, sizeof b, "%lu", (unsigned long)L->reps); y = sum_row(o, y, "Strokes", b, lv_color_white());
        if (L->elapsed_s >= 60) { snprintf(b, sizeof b, "%lu /MIN", (unsigned long)(L->reps * 60 / L->elapsed_s)); y = sum_row(o, y, "Avg. Stroke Rate", b, lv_color_white()); }
    } else if (L->sport == WO_WORKOUT && L->reps) {
        snprintf(b, sizeof b, "%lu", (unsigned long)L->reps); y = sum_row(o, y, "Reps", b, lv_color_white());
    }
    if (L->goal != WO_GOAL_OPEN && L->goal_val) { fmt_goal(b, sizeof b, L->goal, L->goal_val); y = sum_row(o, y, "Goal", b, C_LIME); }
    char foot[128];
    const bool subs = workout_sub_count((wo_sport_t)L->sport) > 1;
    snprintf(foot, sizeof foot, "%s%sCalories are estimates (no heart-rate sensor).",
             subs ? workout_sub((wo_sport_t)L->sport, L->sub < workout_sub_count((wo_sport_t)L->sport) ? L->sub : 0)->name : "",
             subs ? ". " : "");
    lv_obj_t* f = text(o, F_FOOT(), C_GRAY, foot);
    lv_label_set_long_mode(f, LV_LABEL_LONG_WRAP); lv_obj_set_width(f, CARD_W - 56); lv_obj_set_pos(f, LEFT_X, y);
    lv_obj_update_layout(f);
    y += lv_obj_get_height(f) + 14;
    if (L->auto_started) { lv_obj_t* a = text(o, F_FOOT(), C_LIME, "Auto-detected"); lv_obj_set_pos(a, LEFT_X, y); y += lh(F_FOOT()) + 10; }
    lv_obj_t* d = pill(o, 300, TAP_H, C_CARD, from_history ? "Back" : "Done", C_LIME, done_cb, NULL);
    lv_obj_set_pos(d, (W - 300) / 2, y);
    bottom_pad(o, y + TAP_H);
}

/* ── geçmiş ──────────────────────────────────────────────────────────────── */
static void rec_to_live(const wo_rec_t* r, wo_live_t* L)
{
    memset(L, 0, sizeof *L);
    L->sport = r->sport < WO_COUNT ? r->sport : 0; L->sub = r->sub; L->start_t = r->start_t; L->elapsed_s = r->dur_s;
    L->steps = r->steps; L->kcal = r->kcal10 == 0xFFFF ? -1.0f : r->kcal10 / 10.0f; L->reps = r->reps;
    L->dist_m = workout_rec_dist_m(r); L->goal = r->goal; L->auto_started = (r->flags & WO_REC_F_AUTO) != 0;
}
static void hist_row_cb(lv_event_t* e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_hist_n) return;
    wo_live_t L; rec_to_live(&s_hist[i], &L);
    show_summary(&L, true);
}

static void show_history(void)
{
    lv_obj_t* o = ov_open(V_HIST, "History", true);
    s_hist_n = workout_history(s_hist, 20);
    int32_t y = 78;
    if (!s_hist_n) { lv_obj_t* l = text(o, F_BODY(), C_GRAY, "No workouts yet"); lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 160); return; }
    const int32_t rh = 20 + lh(F_HEAD()) + lh(F_FOOT()) + 16;
    for (int i = 0; i < s_hist_n; i++) {
        const wo_rec_t* r = &s_hist[i];
        const uint8_t sp = r->sport < WO_COUNT ? r->sport : 0;
        lv_obj_t* c = plain(o, PAD, y, CARD_W, rh, C_ROW, 28);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(c, C_CARD, LV_STATE_PRESSED);
        lv_obj_add_event_cb(c, hist_row_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
        lv_obj_t* ic = workout_sport_icon(c, sp, 56); lv_obj_set_pos(ic, 16, (rh - 56) / 2);
        lv_obj_t* n = text1(c, F_HEAD(), lv_color_white(), workout_sport_name((wo_sport_t)sp), 190);
        lv_obj_set_pos(n, 88, 12);
        char ts[16] = "";
        if (r->start_t) { time_t t = r->start_t; struct tm tm; localtime_r(&t, &tm); snprintf(ts, sizeof ts, "%02d.%02d", tm.tm_mday, tm.tm_mon + 1); }
        lv_obj_t* tl = text(c, F_FOOT(), C_GRAY, ts); lv_obj_align(tl, LV_ALIGN_TOP_RIGHT, -20, 16);
        char d[24]; fmt_dur(d, sizeof d, r->dur_s);
        char k[48];
        if (r->kcal10 == 0xFFFF) snprintf(k, sizeof k, "%s", d);
        else snprintf(k, sizeof k, "%s  -  %u kcal", d, (unsigned)((r->kcal10 + 5) / 10));
        lv_obj_t* v = text1(c, F_FOOT(), C_LIME, k, 260); lv_obj_set_pos(v, 88, 12 + lh(F_HEAD()));
        y += rh + 10;
    }
    bottom_pad(o, y);
}

/* ── dış giriş noktaları ─────────────────────────────────────────────────── */
void workout_app_show_active(void)
{
    if (s_fg && s_scr) { build_list(); show_live(); }
    else app_manager_launch(APP_ID_WORKOUT);   /* on_start / on_resume açık oturumu gösterir */
}

void workout_app_show_summary(const wo_live_t* L)
{
    s_sum = *L;
    if (s_fg && s_scr) { build_list(); show_summary(&s_sum, false); }
    else { s_pending_summary = true; app_manager_launch(APP_ID_WORKOUT); }
}

static void enter(void)
{
    build_list();
    wo_live_t L; workout_live(&L);
    if (s_pending_summary) { s_pending_summary = false; show_summary(&s_sum, false); }
    else if (L.active) show_live();
    else if (s_view == V_LIVE) ov_close();
}

/* ── uygulama yaşam döngüsü ──────────────────────────────────────────────── */
static void on_start(lv_obj_t* screen)
{
    ESP_LOGI(TAG, "Workout starting");
    s_scr = screen;
    s_fg = true;
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    s_list = lv_obj_create(screen);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_size(s_list, W, H);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_GESTURE_BUBBLE);
    enter();
    app_manager_enable_gestures(screen);
}

static void on_resume(void)
{
    if (!s_scr) return;
    s_fg = true;
    if (s_view == V_LIVE || s_view == V_NONE || s_pending_summary) enter();
    else build_list();
    if (s_view == V_LIVE) { swipe_lock(true); if (s_timer) lv_timer_resume(s_timer); }
}

static void on_pause(void)
{
    s_fg = false;
    swipe_lock(false);
    if (s_view == V_COUNT) { ov_close(); return; }   /* geri sayım arka planda başlatmasın */
    if (s_timer) lv_timer_pause(s_timer);
}

static void on_stop(void)
{
    s_fg = false;
    ov_close();
    s_scr = s_list = NULL;
    s_sw_start = s_sw_end = s_auto_val = NULL; memset(s_sw_det, 0, sizeof s_sw_det);
}

static bool on_event(const os_event_t* ev)
{
    /* Üst tuş: kilit açıksa kilidi kaldırır; alt görünümde bir geri (Apple: Digital Crown / geri). Canlı ekranda ve
     * listede tüketilmez → uygulamadan çıkılır, oturum sürer. */
    if (ev->type != EVENT_BTN_TOP || ev->data != 0) return false;
    if (s_lock) { unlock(); return true; }
    switch (s_view) {
    case V_VALUE: show_goal(); return true;
    case V_SUB: case V_GOAL: case V_HIST: case V_PROFILE: case V_COUNT: case V_SUMMARY: ov_close(); return true;
    case V_DETAIL: show_history(); return true;
    default: return false;
    }
}

static const app_interface_t s_iface = {
    .on_start = on_start, .on_resume = on_resume, .on_pause = on_pause,
    .on_stop = on_stop, .on_event = on_event, .name = "Workout",
};
const app_interface_t* workout_app_get_interface(void) { return &s_iface; }
