/**
 * @file workout_prompt.cpp
 * @brief Otomatik algılama arayüzü (2026-12-06): başlangıç önerisi, otomatik başlatma bandı (Undo), bitiş hatırlatması,
 *        hedef bildirimi. lv_layer_top üzerinde; hangi uygulama açık olursa olsun görünür.
 *
 * Apple karşılığı ("Adjust the workout settings on Apple Watch", https://support.apple.com/guide/watch/apde0be691be/8.0):
 * Start Workout Reminder (hareketi algılayınca Workout'u açmayı önerir ve yapılmış egzersizi sayar → bizde başlangıç
 * algılama anına geri alınır), End Workout Reminder ("Did you finish?"). Öneri genel: algılayıcı tablosundan
 * (workout_detector) başlık / fiil / birim gelir; yeni algılayıcı (ör. "Driving (beta)") burada değişiklik istemez.
 * Titreşim: 150 ms tek darbe (eski yürüyüş önerisiyle aynı, guc-kurallari §2.9 kısa darbe).
 * Güç: yalnız olay gelince çalışır (güç görevinden lv_async_call); ekranı uyandırma kararı power_service'te.
 */
#include "workout_app.h"
#include "../../core/app_manager.h"
#include "../../services/notif_visual.h"
#include "../../services/power_service.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char* TAG = "WorkoutPrompt";

#define W 410
#define H 502
#define MOTOR_GPIO 18   /* titreşim motoru (eski workout_ui ile aynı) */
#define STALE_US (18LL * 60 * 1000000)   /* ekran geç açıldıysa: 18 dk'dan eski öneri gösterilmez */

static const lv_color_t C_LIME = LV_COLOR_MAKE(0xA6, 0xF2, 0x0C);
static const lv_color_t C_GRAY = LV_COLOR_MAKE(0x8E, 0x8E, 0x93);
static const lv_color_t C_CARD = LV_COLOR_MAKE(0x2C, 0x2C, 0x2E);
static const lv_color_t C_RED  = LV_COLOR_MAKE(0xFF, 0x45, 0x3A);

static lv_obj_t*   s_full = NULL;     /* tam ekran öneri */
static lv_obj_t*   s_banner = NULL;   /* üst bant */
static lv_timer_t* s_banner_t = NULL;
static wo_det_ev_t s_ev;              /* gösterilen olay */

/* ── titreşim ── */
static void buzz_off(lv_timer_t*) { gpio_set_level((gpio_num_t)MOTOR_GPIO, 0); }
void workout_haptic(uint32_t ms)
{
    gpio_set_level((gpio_num_t)MOTOR_GPIO, 1);
    lv_timer_t* t = lv_timer_create(buzz_off, ms, NULL);
    lv_timer_set_repeat_count(t, 1);
}

static lv_obj_t* text(lv_obj_t* p, const lv_font_t* f, lv_color_t c, const char* t)
{
    lv_obj_t* l = lv_label_create(p);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, c, 0);
    lv_label_set_text(l, t);
    return l;
}

static lv_obj_t* button(lv_obj_t* p, int32_t w, int32_t h, lv_color_t bg, const char* t, lv_color_t fg, lv_event_cb_t cb)
{
    lv_obj_t* b = lv_obj_create(p);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_bg_color(b, bg, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* l = text(b, notif_font(NF_HEADLINE), fg, t);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

static void full_close(void) { if (s_full) { lv_obj_delete_async(s_full); s_full = NULL; } }   /* düğme olayından → async */
static void banner_close(void)
{
    if (s_banner_t) { lv_timer_delete(s_banner_t); s_banner_t = NULL; }
    if (s_banner) { lv_obj_delete_async(s_banner); s_banner = NULL; }
}

/* Tam ekran: simge, başlık, metin, dipnot; altta iki düğme (88 px'e yakın dokunma hedefi). */
static lv_obj_t* full_open(uint8_t sport, const char* title, const char* body, const char* foot,
                           const char* b1, lv_color_t b1_bg, lv_color_t b1_fg, lv_event_cb_t cb1,
                           const char* b2, lv_event_cb_t cb2)
{
    full_close();
    s_full = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_full);
    lv_obj_set_size(s_full, W, H);
    lv_obj_set_style_bg_color(s_full, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_full, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_full, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_full, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* col = lv_obj_create(s_full);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, 350, 290);
    lv_obj_align(col, LV_ALIGN_TOP_MID, 0, 20);   /* 2026-12-07: alt satır Start düğmesinin altında kalıyordu */
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, 4, 0);
    lv_obj_remove_flag(col, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    workout_sport_icon(col, sport, 52);
    lv_obj_t* t = text(col, notif_font(NF_HEADLINE), C_LIME, title);
    (void)t;
    lv_obj_t* b = text(col, notif_font(NF_BODY), lv_color_white(), body);
    lv_label_set_long_mode(b, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(b, 340);
    lv_obj_set_style_text_align(b, LV_TEXT_ALIGN_CENTER, 0);
    if (foot && foot[0]) text(col, notif_font(NF_FOOTNOTE), C_GRAY, foot);
    lv_obj_t* x1 = button(s_full, 310, 72, b1_bg, b1, b1_fg, cb1);
    lv_obj_align(x1, LV_ALIGN_BOTTOM_MID, 0, -104);
    lv_obj_t* x2 = button(s_full, 310, 72, C_CARD, b2, lv_color_white(), cb2);
    lv_obj_align(x2, LV_ALIGN_BOTTOM_MID, 0, -24);
    return s_full;
}

static void banner_timeout(lv_timer_t*) { s_banner_t = NULL; banner_close(); }
static void banner_open_cb(lv_event_t*) { banner_close(); workout_app_show_active(); }

static lv_obj_t* banner_open(uint8_t sport, const char* title, const char* foot, const char* action, lv_event_cb_t action_cb,
                             uint32_t ms)
{
    banner_close();
    s_banner = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_banner);
    lv_obj_set_size(s_banner, W - 40, 132);
    lv_obj_set_pos(s_banner, 20, 28);
    lv_obj_set_style_radius(s_banner, 36, 0);
    lv_obj_set_style_bg_color(s_banner, C_CARD, 0);
    lv_obj_set_style_bg_opa(s_banner, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_banner, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_banner, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_banner, banner_open_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* ic = workout_sport_icon(s_banner, sport, 56);
    lv_obj_set_pos(ic, 22, 20);
    const int32_t tw = action ? 170 : 260;
    lv_obj_t* t = text(s_banner, notif_font(NF_HEADLINE), lv_color_white(), title);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_size(t, tw, lv_font_get_line_height(notif_font(NF_HEADLINE)));
    lv_obj_set_pos(t, 90, 22);
    lv_obj_t* f = text(s_banner, notif_font(NF_FOOTNOTE), C_GRAY, foot);
    lv_label_set_long_mode(f, LV_LABEL_LONG_DOT);
    lv_obj_set_size(f, tw, lv_font_get_line_height(notif_font(NF_FOOTNOTE)));
    lv_obj_set_pos(f, 90, 22 + lv_font_get_line_height(notif_font(NF_HEADLINE)));
    if (action) {
        lv_obj_t* a = button(s_banner, 100, 88, lv_color_make(0x3A, 0x3A, 0x3C), action, C_LIME, action_cb);
        lv_obj_align(a, LV_ALIGN_RIGHT_MID, -18, 0);
    }
    s_banner_t = lv_timer_create(banner_timeout, ms, NULL);
    lv_timer_set_repeat_count(s_banner_t, 1);
    return s_banner;
}

/* ── başlangıç ── */
/* 2026-12-10 kullanıcı: tek sürüş birkaç kayda bölündü (vitesli araç, sağ kol). Aynı spordan otomatik kayıt son
 * BIRLESTIR_S içinde bittiyse yeni kayıt açılmaz: o kayıt silinip başlangıcından geri tarihli yeniden açılır (aradaki
 * boşluk dahil tek oturum). Yalnız sürüş (diğerlerinde bilinçli ara olabilir). BİZİM: 10 dk. */
#define BIRLESTIR_S (10 * 60)
static uint32_t birlestirme_geri_s(void)
{
    if (s_ev.sport != WO_DRIVING) return 0;
    wo_rec_t r;
    if (workout_history(&r, 1) != 1 || r.sport != WO_DRIVING || !(r.flags & WO_REC_F_AUTO) || !r.start_t) return 0;
    const time_t simdi = time(NULL);
    if (simdi < 1700000000) return 0;
    const int64_t bitis = (int64_t)r.start_t + r.dur_s;
    if (simdi - bitis < 0 || simdi - bitis > BIRLESTIR_S) return 0;
    if (!workout_history_delete(r.start_t)) return 0;
    ESP_LOGI(TAG, "surus birlestirildi: %lld sn once biten kayit (%lu sn) devam ediyor", (long long)(simdi - bitis),
             (unsigned long)r.dur_s);
    return (uint32_t)(simdi - r.start_t);
}

static void start_backdated(void)
{
    const int64_t now = esp_timer_get_time();
    int64_t back = (now - s_ev.onset_us) / 1000000;
    if (back < 0) back = 0;
    if (back > 30 * 60) back = 30 * 60;
    const uint32_t birlesik = birlestirme_geri_s();
    if (birlesik > (uint32_t)back) back = birlesik;
    const uint32_t st = workout_detect_steps_now();
    const uint32_t back_steps = workout_sport_has_steps((wo_sport_t)s_ev.sport) && st >= s_ev.onset_steps ? st - s_ev.onset_steps : 0;
    if (workout_start_backdated((wo_sport_t)s_ev.sport, s_ev.sub, (uint32_t)back, back_steps)) {
        workout_mark_auto();
        workout_remember_choice((wo_sport_t)s_ev.sport, s_ev.sub, WO_GOAL_OPEN, 0);
        ESP_LOGI(TAG, "otomatik baslatildi: %s, %lld sn geri, %lu adim", workout_sport_name((wo_sport_t)s_ev.sport),
                 (long long)back, (unsigned long)back_steps);
    }
}
static void start_cb(lv_event_t*) { full_close(); start_backdated(); workout_app_show_active(); }
static void ignore_cb(lv_event_t*) { full_close(); workout_detect_snooze(); }
static void undo_cb(lv_event_t*) { banner_close(); workout_discard(); workout_detect_snooze(); }

/* ── bitiş ── */
static void end_cb(lv_event_t*)
{
    full_close();
    wo_live_t L;
    if (workout_end(&L)) workout_app_show_summary(&L);
}
static void keep_cb(lv_event_t*) { full_close(); workout_detect_end_snooze(); }

static void fmt_dur(char* o, size_t n, uint32_t s)
{
    if (s >= 3600) snprintf(o, n, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
    else snprintf(o, n, "%02lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

void workout_prompt_event(void* p)
{
    if (!p) return;
    s_ev = *(const wo_det_ev_t*)p;
    const wo_det_info_t* d = workout_detector(s_ev.det);
    wo_settings_t cfg; workout_settings_get(&cfg);
    wo_live_t L; workout_live(&L);
    char body[96], foot[64], title[48];
    switch (s_ev.kind) {
    case WD_START: {
        if (L.active || !d) return;
        if (cfg.auto_mode == WO_AUTO_AUTO) {
            start_backdated();
            snprintf(title, sizeof title, "%s started", workout_sport_name((wo_sport_t)s_ev.sport));
            const int64_t back = (esp_timer_get_time() - s_ev.onset_us) / 60000000;
            snprintf(foot, sizeof foot, "Auto-detected, from %lld min ago", (long long)back);
            banner_open(s_ev.sport, title, foot, "Undo", undo_cb, 10000);
        } else {
            if (esp_timer_get_time() - s_ev.onset_us > STALE_US) { ESP_LOGI(TAG, "eski oneri atlandi"); return; }
            snprintf(body, sizeof body, "It looks like you're %s. Record a workout?", d->verb);
            if (s_ev.metric) snprintf(foot, sizeof foot, "%u %s", s_ev.metric, d->unit); else foot[0] = 0;
            full_open(s_ev.sport, d->title, body, foot, "Start", C_LIME, lv_color_black(), start_cb, "Ignore", ignore_cb);
        }
        /* sessiz algılayıcı (sürüş, 2026-12-07): ekranı uyandırma, titretme; öneri ekran açılınca görünür */
        if (cfg.start_rem && !d->quiet) { power_service_user_activity(POWER_WAKE_SRC_NOTIF); workout_haptic(150); }
        break;
    }
    case WD_END: {
        if (!L.active) return;
        /* 2026-12-10 kullanıcı: "sürüş algılamayı otomatik kapatmıyor" — otomatik başlamış oturum bitince sormadan
         * kaydedilir ve kapanır (kısa bant). Elle başlatılan oturum Apple gibi "Did you finish?" ile sorulur. */
        if (L.auto_started) {
            /* 2026-12-10: çok kısa otomatik oturumlar (sahte algı ya da birkaç dakikalık yürüyüş) geçmişe yazılmaz.
             * Asgari süre BİZİM: sürüş / yürüyüş / koşu 5 dk, kürek 3 dk (Apple otomatik antrenmanı da ancak birkaç
             * dakikalık sürekli etkinlikten sonra önerir). */
            const uint32_t asgari = L.sport == WO_ROWING ? 180u : 300u;
            if (L.elapsed_s < asgari) {
                ESP_LOGI(TAG, "kisa otomatik oturum kaydedilmedi: %s %lu sn", workout_sport_name((wo_sport_t)L.sport),
                         (unsigned long)L.elapsed_s);
                workout_discard();
                break;
            }
            wo_live_t S;
            if (workout_end(&S)) {
                char dd[24]; fmt_dur(dd, sizeof dd, S.elapsed_s);
                snprintf(title, sizeof title, "%s ended", workout_sport_name((wo_sport_t)S.sport));
                snprintf(foot, sizeof foot, "Auto-saved  %s", dd);
                banner_open(S.sport, title, foot, NULL, NULL, 5000);
                if (!(d && d->quiet)) workout_haptic(80);
            }
            break;
        }
        snprintf(body, sizeof body, "It looks like you've stopped %s.", d && d->sport == L.sport ? d->verb : "moving");
        char dd[24]; fmt_dur(dd, sizeof dd, L.elapsed_s);
        snprintf(foot, sizeof foot, "%s  %s", workout_sport_name((wo_sport_t)L.sport), dd);
        full_open(L.sport, "Did you finish?", body, foot, "End", lv_color_make(0x4A, 0x14, 0x12), C_RED, end_cb,
                  "Keep Going", keep_cb);
        power_service_user_activity(POWER_WAKE_SRC_NOTIF);
        workout_haptic(150);
        break;
    }
    case WD_GOAL: {
        if (!L.active || L.goal == WO_GOAL_OPEN || L.goal_pm < 1000) return;   /* güç görevindeki yaklaşık değeri doğrula */
        snprintf(title, sizeof title, "Goal reached");
        snprintf(foot, sizeof foot, "%s", workout_sport_name((wo_sport_t)L.sport));
        banner_open(L.sport, title, foot, NULL, NULL, 5000);
        power_service_user_activity(POWER_WAKE_SRC_NOTIF);
        workout_haptic(300);
        break;
    }
    default: break;
    }
}
