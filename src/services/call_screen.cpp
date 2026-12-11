/**
 * @file call_screen.cpp
 * @brief Gelen arama ekranı (2026-12-06): iPhone'a arama gelince saat tam ekran gösterir, aç / reddet.
 *
 * Kaynak: ANCS "IncomingCall" kategorisi (notification_store dinleyicisi). Tuşlar ANCS Control Point'e
 * PerformNotificationAction yollar (olumlu = aç, olumsuz = reddet). ESP32-S3'te klasik Bluetooth (HFP) yok:
 * konuşma iPhone'da ya da kulaklıkta sürer; saat "uzaktan aç/reddet" yapar (ilk Apple Watch davranışı gibi).
 * Arama telefonda açılır/kapanırsa iOS bildirimi kaldırır (REMOVED) → ekran kapanır.
 * Titreşim: GPIO18 motoru (fall_service çıkış olarak kurar), Apple zil ritmi.
 */
#include "call_screen.h"
#include "notification_store.h"
#include "notif_prefs.h"
#include "ancs_service.h"
#include "power_service.h"
#include "ui_service.h"
#include "../assets/app_icons.h"
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS
#include "../assets/ttf/ttf_fonts.h"
#endif
#include <driver/gpio.h>
#include <esp_log.h>
#include <lvgl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char* TAG = "Call";

#define CALL_PIN_MOTOR 18

#define RING_MAX_MS     45000   /* telefon ~30-40 sn çalar; güvenlik sınırı */
#define DONE_SHOW_MS    2200

static lv_obj_t*   s_root = NULL;
static lv_obj_t*   s_status = NULL;
static lv_obj_t*   s_btns[2] = {NULL, NULL};
static lv_timer_t* s_ring = NULL;
static lv_timer_t* s_close_t = NULL;
static uint32_t    s_uid = 0;
static uint32_t    s_ring_ms = 0;
static const lv_font_t* s_f_name = NULL;
static const lv_font_t* s_f_sub = NULL;
static const lv_font_t* s_f_ini = NULL;

static void motor(bool on)
{
#if CALL_PIN_MOTOR >= 0
    gpio_set_level((gpio_num_t)CALL_PIN_MOTOR, on ? 1 : 0);
#else
    (void)on;
#endif
}

static void fonts(void)
{
    if (s_f_name) return;
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS && LV_USE_TINY_TTF
    s_f_name = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 36, LV_FONT_KERNING_NORMAL, 64);
    s_f_sub  = lv_tiny_ttf_create_data_ex(ttf_poppins_medium, ttf_poppins_medium_size, 22, LV_FONT_KERNING_NORMAL, 64);
    s_f_ini  = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 50, LV_FONT_KERNING_NORMAL, 8);
#endif
    if (!s_f_name) s_f_name = &lv_font_montserrat_32;
    if (!s_f_sub)  s_f_sub  = &lv_font_montserrat_22;
    if (!s_f_ini)  s_f_ini  = &lv_font_montserrat_48;
}

static void close_now(void)
{
    if (s_ring) { lv_timer_delete(s_ring); s_ring = NULL; }
    if (s_close_t) { lv_timer_delete(s_close_t); s_close_t = NULL; }
    motor(false);
    if (s_root) { lv_obj_delete(s_root); s_root = NULL; }
    s_status = NULL; s_btns[0] = s_btns[1] = NULL;
    s_uid = 0;
    ui_service_lock_swipe(false);
}

static void close_timer_cb(lv_timer_t* t) { (void)t; s_close_t = NULL; close_now(); }

/* Apple zil ritmi: 0,6 sn titreşim, 1,4 sn sessiz; ekran açık kalsın */
static void ring_cb(lv_timer_t* t)
{
    (void)t;
    s_ring_ms += 100;
    const uint32_t ph = s_ring_ms % 2000;
    motor(ph < 600 && notif_prefs_call_haptic());   /* 2026-12-07: Sessiz Mod → titreşimsiz zil (ekran yine açılır) */
    if (s_ring_ms % 1000 == 0) power_service_user_activity(POWER_WAKE_SRC_NOTIF);
    if (s_ring_ms >= RING_MAX_MS) close_now();
}

static void show_done(const char* txt)
{
    if (s_ring) { lv_timer_delete(s_ring); s_ring = NULL; }
    motor(false);
    for (int i = 0; i < 2; i++) if (s_btns[i]) lv_obj_add_flag(s_btns[i], LV_OBJ_FLAG_HIDDEN);
    if (s_status) lv_label_set_text(s_status, txt);
    if (!s_close_t) { s_close_t = lv_timer_create(close_timer_cb, DONE_SHOW_MS, NULL); lv_timer_set_repeat_count(s_close_t, 1); }
}

static void btn_cb(lv_event_t* e)
{
    const bool accept = (bool)(uintptr_t)lv_event_get_user_data(e);
    const uint32_t uid = s_uid;
    const esp_err_t r = ancs_service_perform(uid, accept);
    ESP_LOGI(TAG, "%s uid=%lu → %s", accept ? "AC" : "REDDET", (unsigned long)uid, esp_err_to_name(r));
    if (r != ESP_OK) { show_done("Can't reach iPhone"); return; }
    if (accept) show_done("Answered on iPhone");
    else close_now();
}

static lv_obj_t* round_btn(lv_obj_t* parent, int32_t cx, lv_color_t col, const lv_image_dsc_t* ic, bool accept)
{
    lv_obj_t* b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 112, 112);
    lv_obj_set_pos(b, cx - 56, 352);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, col, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    /* basılı görünüm: koyulaş + hafif küçül (Apple) */
    lv_obj_set_style_bg_color(b, lv_color_mix(col, lv_color_black(), 170), LV_STATE_PRESSED);
    lv_obj_set_style_transform_pivot_x(b, 56, 0);
    lv_obj_set_style_transform_pivot_y(b, 56, 0);
    lv_obj_set_style_transform_scale(b, 256, 0);
    lv_obj_set_style_transform_scale(b, 236, LV_STATE_PRESSED);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(b, btn_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)accept);
    lv_obj_t* im = lv_image_create(b);
    lv_image_set_src(im, ic);
    lv_obj_set_style_image_recolor(im, lv_color_white(), 0);
    lv_obj_set_style_image_recolor_opa(im, LV_OPA_COVER, 0);
    lv_image_set_scale(im, 256 * 52 / 68);
    lv_obj_center(im);
    lv_obj_clear_flag(im, LV_OBJ_FLAG_CLICKABLE);
    return b;
}

static void initials(const char* name, char* out, size_t n)
{
    /* İlk iki kelimenin ilk harfi (UTF-8 güvenli: ilk karakterin tüm baytları) */
    size_t o = 0; bool start = true; int words = 0;
    for (const unsigned char* p = (const unsigned char*)name; *p && words < 2 && o + 4 < n; p++) {
        if (*p == ' ') { start = true; continue; }
        if (start && (*p == '+' || (*p >= '0' && *p <= '9'))) { out[0] = 0; return; }   /* numara: baş harf yok */
        if (start) {
            int len = (*p >= 0xF0) ? 4 : (*p >= 0xE0) ? 3 : (*p >= 0xC0) ? 2 : 1;
            for (int k = 0; k < len && p[k]; k++) out[o++] = (char)p[k];
            p += len - 1; start = false; words++;
        }
    }
    out[o] = 0;
}

static void show(uint32_t uid)
{
    const notification_entry_t* n = notification_store_get(uid);
    if (!n || n->category != NOTIF_CAT_INCOMING_CALL || !n->alert || !n->title[0]) return;
    /* 2026-12-07 (Apple DND: aramalar sessiz): Rahatsız Etmeyin ya da Telefon uygulaması "Center" ise arama ekranı
     * açılmaz; bildirim Bildirim Merkezi'nde kalır, cevapsız arama iPhone'dan ayrıca gelir. */
    if (!notif_prefs_call_allowed(n)) { ESP_LOGI(TAG, "arama sessiz (DND / uygulama ayari) uid=%lu", (unsigned long)uid); return; }
    if (s_root && s_uid == uid) return;
    close_now();
    fonts();
    s_uid = uid;

    s_root = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);    /* alttaki ekrana dokunuş geçmesin */
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_GESTURE_BUBBLE);

    /* monogram: gri daire + baş harfler (numaraysa telefon simgesi) */
    lv_obj_t* av = lv_obj_create(s_root);
    lv_obj_remove_style_all(av);
    lv_obj_set_size(av, 124, 124);
    lv_obj_align(av, LV_ALIGN_TOP_MID, 0, 46);
    lv_obj_set_style_radius(av, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(av, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_bg_grad_color(av, lv_color_hex(0x5A5A5F), 0);
    lv_obj_set_style_bg_grad_dir(av, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(av, LV_OPA_COVER, 0);
    lv_obj_clear_flag(av, LV_OBJ_FLAG_CLICKABLE);
    char ini[12]; initials(n->title, ini, sizeof ini);
    if (ini[0]) {
        lv_obj_t* l = lv_label_create(av);
        lv_label_set_text(l, ini);
        lv_obj_set_style_text_font(l, s_f_ini, 0);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_center(l);
    } else {
        lv_obj_t* im = lv_image_create(av);
        lv_image_set_src(im, &app_icon_call);
        lv_obj_set_style_image_recolor(im, lv_color_white(), 0);
        lv_obj_set_style_image_recolor_opa(im, LV_OPA_COVER, 0);
        lv_obj_center(im);
    }

    lv_obj_t* name = lv_label_create(s_root);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_width(name, 350);
    lv_label_set_text(name, n->title);
    lv_obj_set_style_text_font(name, s_f_name, 0);
    lv_obj_set_height(name, lv_font_get_line_height(lv_obj_get_style_text_font(name, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
    lv_obj_set_style_text_color(name, lv_color_white(), 0);
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(name, LV_ALIGN_TOP_MID, 0, 186);

    s_status = lv_label_create(s_root);
    lv_label_set_text(s_status, n->subtitle[0] ? n->subtitle : "iPhone · Incoming call");
    lv_obj_set_style_text_font(s_status, s_f_sub, 0);
    lv_obj_set_style_text_color(s_status, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_width(s_status, 350);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_height(s_status, lv_font_get_line_height(lv_obj_get_style_text_font(s_status, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, 238);

    s_btns[0] = round_btn(s_root, 112, lv_color_hex(0xFF3B30), &app_icon_call_end, false);
    s_btns[1] = round_btn(s_root, 298, lv_color_hex(0x30D158), &app_icon_call, true);
    if (!n->has_positive_action) lv_obj_add_flag(s_btns[1], LV_OBJ_FLAG_HIDDEN);   /* iOS izin vermiyorsa */

    ui_service_lock_swipe(true);
    power_service_user_activity(POWER_WAKE_SRC_NOTIF);
    s_ring_ms = 0;
    s_ring = lv_timer_create(ring_cb, 100, NULL);
    ESP_LOGI(TAG, "gelen arama uid=%lu \"%s\" (olumlu=%d olumsuz=%d)", (unsigned long)uid, n->title,
             n->has_positive_action, n->has_negative_action);
}

static void async_show(void* arg) { show((uint32_t)(uintptr_t)arg); }
static void async_removed(void* arg)
{
    const uint32_t uid = (uint32_t)(uintptr_t)arg;
    if (s_root && uid == s_uid && !s_close_t) {
        /* telefonda açıldı ya da arayan kapattı */
        show_done("Call ended");
    }
}

static void listener(notif_event_type_t evt, uint32_t uid, void* ud)
{
    (void)ud;
    if (evt == NOTIF_EVENT_ADDED || evt == NOTIF_EVENT_MODIFIED) lv_async_call(async_show, (void*)(uintptr_t)uid);
    else if (evt == NOTIF_EVENT_REMOVED) lv_async_call(async_removed, (void*)(uintptr_t)uid);
}

void call_screen_init(void)
{
    notification_store_add_listener(listener, NULL);
    ESP_LOGI(TAG, "hazir");
}

bool call_screen_is_showing(void) { return s_root != NULL; }

/* Geliştirme: "cagri <ad>" komutu sahte gelen arama ekler (uid 0xCA11xxxx); ANCS eylemi gerçek iPhone'a gitmez. */
void call_screen_simulate(const char* name)
{
    static uint32_t n = 0;
    notification_entry_t e = {};
    e.uid = 0xCA110000u + (n++ & 0xFFFF);
    e.category = NOTIF_CAT_INCOMING_CALL;
    strncpy(e.app_id, "com.apple.mobilephone", sizeof e.app_id - 1);
    strncpy(e.title, name && name[0] ? name : "Test Call", sizeof e.title - 1);
    e.has_positive_action = e.has_negative_action = true;
    e.alert = true;
    e.date = (int64_t)time(NULL);
    notification_store_add(&e, false);
}
