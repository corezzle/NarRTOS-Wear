/**
 * @file pwrkey_service.cpp
 * @brief Güç menüsü (Apple Watch tarzı) — yan tuş / PMIC güç tuşu uzun basış. Bkz. pwrkey_service.h.
 *
 * 2026-12-06: eski "3 sn geri sayım + Cancel" yerine Apple'daki üç kaydırıcı:
 *   Power Off      → kaydırıcı sona çekilince kapatır (yanlışlıkla kapanma yok)
 *   Medical ID     → NVS "medid" (komut: medid set <alan> <metin>) bilgileri
 *   Emergency SOS  → 5 sn geri sayım + titreşim, iptal edilmezse telefona BLE "@SOS manual"
 * Kapatma: Cancel, yan tuşa kısa basma ya da 20 sn hareketsizlik.
 */
#include "pwrkey_service.h"
#include "power_service.h"
#include "../drivers/power/axp2101_driver.h"
#include "../core/os_config.h"
#include "../assets/app_icons.h"
#include "ui_service.h"
#include "ble_cmd_service.h"
#include "evlog.h"
#include "mqtt_service.h"
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS
#include "../assets/ttf/ttf_fonts.h"
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/gpio.h>
#include <nvs.h>

#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <stdio.h>
#include <string.h>

static const char* TAG = "PwrKey";

#define PWRKEY_BOOT_GUARD_US  (10 * 1000 * 1000)
#define BTN_HOLD_MENU_US      1200000   /* yan tuş bu kadar basılı → güç menüsü */
#define MENU_IDLE_MS          20000
#define SOS_COUNTDOWN_S       5

#define PIN_MOTOR 18

/* ── Görünüm ─────────────────────────────────────────────────────────────── */
#define SCR_W       410
#define TRACK_W     350
#define TRACK_H     92
#define KNOB        80
#define KNOB_PAD    6
#define KNOB_MAX    (TRACK_W - KNOB - KNOB_PAD)
#define C_TRACK     lv_color_hex(0x2C2C2E)
#define C_RED       lv_color_hex(0xFF3B30)

static lv_obj_t*   s_overlay = NULL;
static lv_timer_t* s_idle_t  = NULL;
static lv_timer_t* s_sos_t   = NULL;
static int         s_sos_left = 0;
static lv_obj_t*   s_sos_num = NULL;
static const char* s_src     = "?";   /* menüyü kim açtı (kayıt) */
static uint32_t    s_last_act_ms = 0;

static const lv_font_t* s_f_lbl = NULL;    /* kaydırıcı yazısı */
static const lv_font_t* s_f_ttl = NULL;    /* başlık */
static const lv_font_t* s_f_big = NULL;    /* SOS geri sayım */
static const lv_font_t* s_f_txt = NULL;    /* Medical ID alanları */

static void fonts(void)
{
    if (s_f_lbl) return;
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS && LV_USE_TINY_TTF
    s_f_lbl = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 27, LV_FONT_KERNING_NORMAL, 48);
    s_f_ttl = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 34, LV_FONT_KERNING_NORMAL, 32);
    s_f_big = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 120, LV_FONT_KERNING_NORMAL, 8);
    s_f_txt = lv_tiny_ttf_create_data_ex(ttf_poppins_medium, ttf_poppins_medium_size, 22, LV_FONT_KERNING_NORMAL, 64);
#endif
    if (!s_f_lbl) s_f_lbl = &lv_font_montserrat_28;
    if (!s_f_ttl) s_f_ttl = &lv_font_montserrat_32;
    if (!s_f_big) s_f_big = &lv_font_montserrat_48;
    if (!s_f_txt) s_f_txt = &lv_font_montserrat_20;
}

static void motor(bool on)
{
#if PIN_MOTOR >= 0
    gpio_set_level((gpio_num_t)PIN_MOTOR, on ? 1 : 0);
#else
    (void)on;
#endif
}

static void touch_activity(void)
{
    s_last_act_ms = lv_tick_get();
    power_service_user_activity(POWER_WAKE_SRC_BTN_TOP);   /* menü açıkken ekran kararmasın */
}

static void close_overlay(void)
{
    if (s_idle_t) { lv_timer_delete(s_idle_t); s_idle_t = NULL; }
    if (s_sos_t)  { lv_timer_delete(s_sos_t);  s_sos_t = NULL; }
    motor(false);
    s_sos_num = NULL;
    if (s_overlay) { lv_obj_delete(s_overlay); s_overlay = NULL; }
    ui_service_lock_swipe(false);
}

/* ── Ortak parçalar ──────────────────────────────────────────────────────── */
static lv_obj_t* new_page(void)
{
    if (s_overlay) lv_obj_clean(s_overlay);
    else {
        s_overlay = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(s_overlay);
        lv_obj_set_size(s_overlay, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_color(s_overlay, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);   /* alttaki ekrana dokunuş geçmesin */
        lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    }
    return s_overlay;
}

static lv_obj_t* label(lv_obj_t* parent, const char* txt, const lv_font_t* f, lv_color_t col)
{
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, col, 0);
    return l;
}

static lv_obj_t* pill_button(lv_obj_t* parent, const char* txt, int w, lv_event_cb_t cb)
{
    lv_obj_t* b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, w, 66);
    lv_obj_set_style_radius(b, 33, 0);
    lv_obj_set_style_bg_color(b, C_TRACK, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x48484A), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(b, 12);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* l = label(b, txt, s_f_lbl, lv_color_white());
    lv_obj_center(l);
    return b;
}

/* Not: sayfa/menü silme, olayın hedefi olan nesnenin kendi geri çağrısında yapılmaz; bir sonraki tura ertelenir. */
static void close_async(void*) { close_overlay(); }
static void cancel_cb(lv_event_t* e) { (void)e; ESP_LOGI(TAG, "guc menusu kapatildi"); lv_async_call(close_async, NULL); }

/* ── Eylemler ────────────────────────────────────────────────────────────── */
static void power_off_now(void)
{
    new_page();
    lv_obj_t* l = label(s_overlay, "Powering Off", s_f_ttl, lv_color_white());
    lv_obj_center(l);
    lv_refr_now(NULL);
    ESP_LOGW(TAG, "kapatiliyor (kaynak: %s)", s_src);
    {   /* bir sonraki açılışta neden kapandığı görülsün */
        nvs_handle_t h;
        if (nvs_open("pwrkey", NVS_READWRITE, &h) == ESP_OK) { nvs_set_str(h, "off", s_src); nvs_commit(h); nvs_close(h); }
    }
    evlog_add(EV_POWEROFF, s_src[0] == 'y' ? 1 : 2, 0);
    vTaskDelay(pdMS_TO_TICKS(400));
    axp2101_soft_power_off();     /* dönmez; dönerse kapatma başarısız */
    ESP_LOGE(TAG, "kapatma basarisiz");
    close_overlay();
}

/* Medical ID: NVS "medid" alanları (komut satırı / ileride telefon uygulaması doldurur) */
static const char* const MED_KEYS[]   = {"name", "born", "blood", "allergy", "cond", "meds", "contact"};
static const char* const MED_TITLES[] = {"Name", "Date of Birth", "Blood Type", "Allergies", "Conditions", "Medications",
                                         "Emergency Contact"};
#define MED_N 7

static void done_cb(lv_event_t* e) { (void)e; lv_async_call(close_async, NULL); }

static void show_medical(void)
{
    lv_obj_t* p = new_page();
    lv_obj_add_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(p, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(p, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(p, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_top(p, 46, 0);
    lv_obj_set_style_pad_bottom(p, 60, 0);
    lv_obj_set_style_pad_left(p, 34, 0);
    lv_obj_set_style_pad_right(p, 30, 0);
    lv_obj_set_style_pad_row(p, 4, 0);

    lv_obj_t* hdr = lv_obj_create(p);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_t* ic = lv_image_create(hdr);
    lv_image_set_src(ic, &app_icon_medical);
    lv_obj_set_style_image_recolor(ic, C_RED, 0);
    lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, -6, 0);
    lv_obj_t* t = label(hdr, "Medical ID", s_f_ttl, C_RED);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 44, 0);

    int shown = 0;
    nvs_handle_t h;
    const bool ok = nvs_open("medid", NVS_READONLY, &h) == ESP_OK;
    for (int i = 0; ok && i < MED_N; i++) {
        char v[96]; size_t n = sizeof v;
        if (nvs_get_str(h, MED_KEYS[i], v, &n) != ESP_OK || !v[0]) continue;
        lv_obj_t* k = label(p, MED_TITLES[i], s_f_txt, lv_color_hex(0x8E8E93));
        lv_obj_set_style_pad_top(k, 12, 0);
        lv_obj_t* val = label(p, v, s_f_lbl, lv_color_white());
        lv_label_set_long_mode(val, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(val, LV_PCT(100));
        shown++;
    }
    if (ok) nvs_close(h);
    if (!shown) {
        lv_obj_t* l = label(p, "Not set up", s_f_lbl, lv_color_white());
        lv_obj_set_style_pad_top(l, 24, 0);
        lv_obj_t* l2 = label(p, "Add your name, blood type, allergies and an emergency contact from the phone app.",
                             s_f_txt, lv_color_hex(0x8E8E93));
        lv_label_set_long_mode(l2, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l2, LV_PCT(100));
    }
    lv_obj_t* sp = lv_obj_create(p);
    lv_obj_remove_style_all(sp);
    lv_obj_set_size(sp, 10, 24);
    lv_obj_t* d = pill_button(p, "Done", 340, done_cb);
    (void)d;
}

/* Emergency SOS: 5 sn geri sayım (titreşimli), sonra telefona BLE "@SOS manual" */
static void sos_result(void)
{
    motor(false);
    const bool sent = ble_cmd_push("@SOS manual");
    evlog_add(EV_FALL_SOS, 1, 0);
    ESP_LOGW(TAG, "SOS (elle): telefona %s", sent ? "gonderildi" : "gonderilemedi (baglanti yok)");
    lv_obj_t* p = new_page();
    lv_obj_t* ic = lv_image_create(p);
    lv_image_set_src(ic, &app_icon_sos);
    lv_obj_set_style_image_recolor(ic, C_RED, 0);
    lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
    lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, 90);
    lv_obj_t* t = label(p, sent ? "SOS sent to iPhone" : "No iPhone connection", s_f_ttl, lv_color_white());
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 170);
    lv_obj_t* l = label(p, sent ? "Your phone will handle the emergency call."
                                : "Call emergency services from your phone.",
                        s_f_txt, lv_color_hex(0x8E8E93));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, 330);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 225);
    lv_obj_t* b = pill_button(p, "Done", 300, done_cb);
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -50);
}

static void sos_tick(lv_timer_t* t)
{
    (void)t;
    touch_activity();
    s_sos_left--;
    if (s_sos_left <= 0) {
        lv_timer_delete(s_sos_t); s_sos_t = NULL;
        sos_result();
        return;
    }
    if (s_sos_num) lv_label_set_text_fmt(s_sos_num, "%d", s_sos_left);
    motor(true);   /* her saniye kısa titreşim; kapatma bir sonraki çeyrekte */
    lv_timer_t* off = lv_timer_create([](lv_timer_t* o) { motor(false); lv_timer_delete(o); }, 350, NULL);
    (void)off;
}

static void show_sos(void)
{
    lv_obj_t* p = new_page();
    lv_obj_t* t = label(p, "Emergency SOS", s_f_ttl, lv_color_white());
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 60);
    lv_obj_t* ring = lv_obj_create(p);
    lv_obj_remove_style_all(ring);
    lv_obj_set_size(ring, 200, 200);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ring, C_RED, 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_COVER, 0);
    lv_obj_align(ring, LV_ALIGN_TOP_MID, 0, 120);
    s_sos_left = SOS_COUNTDOWN_S;
    s_sos_num = label(ring, "5", s_f_big, lv_color_white());
    lv_label_set_text_fmt(s_sos_num, "%d", s_sos_left);
    lv_obj_center(s_sos_num);
    lv_obj_t* b = pill_button(p, "Cancel", 300, cancel_cb);
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -50);
    motor(true);
    lv_timer_create([](lv_timer_t* o) { motor(false); lv_timer_delete(o); }, 350, NULL);
    s_sos_t = lv_timer_create(sos_tick, 1000, NULL);
}

/* ── Kaydırıcı ───────────────────────────────────────────────────────────── */
typedef enum { ACT_POWER = 0, ACT_MEDICAL, ACT_SOS, ACT_KOD0 } act_t;   /* ACT_KOD0 + i: hastane kodu i */
typedef struct { lv_obj_t* knob; lv_obj_t* text; int32_t x0; int32_t px0; act_t act; } slider_t;
static slider_t s_sl[4];
static void show_kod_geri(int i);
static void show_kodlar(void);

static void slider_set(slider_t* s, int32_t x)
{
    if (x < KNOB_PAD) x = KNOB_PAD;
    if (x > KNOB_MAX) x = KNOB_MAX;
    lv_obj_set_x(s->knob, x);
    /* Apple: yazı kaydırdıkça söner */
    const int32_t f = (x - KNOB_PAD) * 255 / (KNOB_MAX - KNOB_PAD);
    lv_obj_set_style_text_opa(s->text, (lv_opa_t)(255 - (f > 255 ? 255 : f)), 0);
}

static void anim_x_cb(void* var, int32_t v) { slider_set((slider_t*)var, v); }

static void knob_cb(lv_event_t* e)
{
    slider_t* s = (slider_t*)lv_event_get_user_data(e);
    const lv_event_code_t code = lv_event_get_code(e);
    lv_point_t p; lv_indev_get_point(lv_indev_active(), &p);
    touch_activity();
    if (code == LV_EVENT_PRESSED) {
        lv_anim_delete(s, anim_x_cb);
        s->x0 = lv_obj_get_x(s->knob); s->px0 = p.x;
    } else if (code == LV_EVENT_PRESSING) {
        slider_set(s, s->x0 + (p.x - s->px0));
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        const int32_t x = lv_obj_get_x(s->knob);
        if (code == LV_EVENT_RELEASED && x >= KNOB_MAX - 6) {
            ESP_LOGI(TAG, "kaydirici tamam: %d", (int)s->act);
            lv_async_call([](void* a) {
                const act_t act = (act_t)(intptr_t)a;
                if (act == ACT_POWER) power_off_now();
                else if (act == ACT_MEDICAL) show_medical();
                else if (act >= ACT_KOD0) show_kod_geri((int)act - (int)ACT_KOD0);
                else show_sos();
            }, (void*)(intptr_t)s->act);
            return;
        }
        lv_anim_t a; lv_anim_init(&a);   /* geri yaylan */
        lv_anim_set_var(&a, s);
        lv_anim_set_exec_cb(&a, anim_x_cb);
        lv_anim_set_values(&a, x, KNOB_PAD);
        lv_anim_set_duration(&a, 220);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_start(&a);
    }
}

/* 2026-12-08 hastane acil durum renk kodları (kullanıcı: "dört renk olsun, MQTT"). Türkiye: Mavi (kalp / solunum
 * durması, 2222), Beyaz (sağlık çalışanına şiddet, 1111), Pembe (bebek / çocuk kaçırma, 3333) Hasta ve Çalışan
 * Güvenliği Yönetmeliği 8/ç; Kırmızı (yangın) yaygın, numarası hastaneye göre. Gönderim: <önek>/saat/<cihaz>/olay
 * {"tur":"kod","renk":"mavi","no":"2222"}; bağlantı yoksa 10 dk boyunca yeniden denenir. Oda: panel saatin son
 * konumundan gösterir. */
typedef struct { const char* ad; const char* anahtar; uint32_t renk; const char* no; const char* aciklama; } kod_t;
static const kod_t KODLAR[4] = {
    { "Mavi Kod",    "mavi",    0x0A84FF, "2222", "Kalp / solunum durması" },
    { "Beyaz Kod",   "beyaz",   0xF2F2F7, "1111", "Sağlık çalışanına şiddet" },
    { "Pembe Kod",   "pembe",   0xFF5FA2, "3333", "Bebek / çocuk kaçırma" },
    { "Kırmızı Kod", "kirmizi", 0xFF3B30, "",     "Yangın" },
};
static int        s_kod = -1;          /* geri sayımdaki / gönderilecek kod */
static lv_timer_t* s_kod_tekrar = NULL; /* bağlantı yokken yeniden deneme */
static int        s_kod_deneme = 0;

static void make_slider(lv_obj_t* parent, int idx, int32_t y, act_t act, const char* txt)
{
    slider_t* s = &s_sl[idx];
    s->act = act;
    lv_obj_t* tr = lv_obj_create(parent);
    lv_obj_remove_style_all(tr);
    lv_obj_set_size(tr, TRACK_W, TRACK_H);
    lv_obj_set_pos(tr, (SCR_W - TRACK_W) / 2, y);
    lv_obj_set_style_radius(tr, TRACK_H / 2, 0);
    lv_obj_set_style_bg_color(tr, C_TRACK, 0);
    lv_obj_set_style_bg_opa(tr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(tr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(tr, LV_OBJ_FLAG_CLICKABLE);

    s->text = label(tr, txt, s_f_lbl, lv_color_white());
    lv_obj_align(s->text, LV_ALIGN_LEFT_MID, KNOB_PAD + KNOB + 16, 0);

    s->knob = lv_obj_create(tr);
    lv_obj_remove_style_all(s->knob);
    lv_obj_set_size(s->knob, KNOB, KNOB);
    lv_obj_set_pos(s->knob, KNOB_PAD, KNOB_PAD);
    lv_obj_set_style_radius(s->knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s->knob, act >= ACT_KOD0 ? lv_color_hex(KODLAR[act - ACT_KOD0].renk)
                                       : act == ACT_SOS ? C_RED : lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s->knob, LV_OPA_COVER, 0);
    lv_obj_add_flag(s->knob, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s->knob, 10);
    lv_obj_remove_flag(s->knob, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s->knob, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s->knob, knob_cb, LV_EVENT_PRESSED, s);
    lv_obj_add_event_cb(s->knob, knob_cb, LV_EVENT_PRESSING, s);
    lv_obj_add_event_cb(s->knob, knob_cb, LV_EVENT_RELEASED, s);
    lv_obj_add_event_cb(s->knob, knob_cb, LV_EVENT_PRESS_LOST, s);

    lv_obj_t* ic = lv_image_create(s->knob);
    lv_image_set_src(ic, act == ACT_POWER ? &app_icon_power : (act == ACT_MEDICAL ? &app_icon_medical : &app_icon_sos));
    lv_obj_set_style_image_recolor(ic, act == ACT_KOD0 + 1 ? lv_color_black()
                                       : (act == ACT_SOS || act >= ACT_KOD0) ? lv_color_white() : C_RED, 0);
    lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
    lv_obj_center(ic);
    lv_obj_remove_flag(ic, LV_OBJ_FLAG_CLICKABLE);
}

static void idle_cb(lv_timer_t* t)
{
    (void)t;
    if (s_sos_t) return;   /* SOS geri sayımı sürerken kapanmaz */
    if (lv_tick_elaps(s_last_act_ms) >= MENU_IDLE_MS) { ESP_LOGI(TAG, "guc menusu: zaman asimi"); close_overlay(); }
}

static void show_menu(void)
{
    if (s_overlay) return;
    fonts();
    touch_activity();
    ui_service_lock_swipe(true);   /* yatay kaydırma kaydırıcıları "geri" sanmasın */
    lv_obj_t* p = new_page();
    make_slider(p, 0, 30, ACT_POWER, "Power Off");
    make_slider(p, 1, 126, ACT_MEDICAL, "Medical ID");
    make_slider(p, 2, 222, ACT_SOS, "Emergency SOS");
    lv_obj_t* k = pill_button(p, "Hastane Kodu", TRACK_W, [](lv_event_t* e) { (void)e; lv_async_call([](void*) { show_kodlar(); }, NULL); });
    lv_obj_set_pos(k, (SCR_W - TRACK_W) / 2, 330);
    lv_obj_set_style_bg_color(k, lv_color_hex(0x3A1214), 0);   /* acil: koyu kırmızı zemin */
    lv_obj_t* b = pill_button(p, "Cancel", 200, cancel_cb);
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -24);
    s_idle_t = lv_timer_create(idle_cb, 1000, NULL);
    ESP_LOGI(TAG, "guc menusu acildi (%s)", s_src);
}

/* ── Hastane kodları ─────────────────────────────────────────────────────── */
static void show_kodlar(void)
{
    touch_activity();
    lv_obj_t* p = new_page();
    for (int i = 0; i < 4; i++) make_slider(p, i, 22 + i * 96, (act_t)(ACT_KOD0 + i), KODLAR[i].ad);
    lv_obj_t* b = pill_button(p, "Cancel", 200, cancel_cb);
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -24);
    ESP_LOGI(TAG, "hastane kodlari acildi");
}

static bool kod_gonder(int i)
{
    if (!mqtt_service_connected()) return false;
    char x[80];
    snprintf(x, sizeof x, "\"renk\":\"%s\",\"no\":\"%s\"", KODLAR[i].anahtar, KODLAR[i].no);
    mqtt_service_publish_event("kod", x);
    ESP_LOGW(TAG, "HASTANE KODU gonderildi: %s", KODLAR[i].ad);
    evlog_add(EV_HOSP_CODE, (uint8_t)i, 0);
    return true;
}

static void kod_sonuc(bool gitti)
{
    lv_obj_t* p = new_page();
    const kod_t& k = KODLAR[s_kod];
    lv_obj_t* ring = lv_obj_create(p);
    lv_obj_remove_style_all(ring);
    lv_obj_set_size(ring, 120, 120);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ring, lv_color_hex(k.renk), 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_COVER, 0);
    lv_obj_align(ring, LV_ALIGN_TOP_MID, 0, 70);
    lv_obj_t* t = label(p, gitti ? k.ad : "Bağlantı yok", s_f_ttl, lv_color_white());
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 210);
    lv_obj_t* l = label(p, gitti ? "Gönderildi. Ekip bulunduğun odaya yönlendirilecek."
                                 : "Sunucuya ulaşılamadı; 10 dk boyunca yeniden deneniyor. Dahili telefonu da kullan.",
                        s_f_txt, lv_color_hex(0x8E8E93));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, 330);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 262);
    lv_obj_t* b = pill_button(p, "Done", 300, done_cb);
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -40);
}

static void kod_tekrar_cb(lv_timer_t* tm)
{
    if (s_kod < 0) { lv_timer_delete(tm); s_kod_tekrar = NULL; return; }
    if (kod_gonder(s_kod)) {
        lv_timer_delete(tm); s_kod_tekrar = NULL;
        if (s_overlay) kod_sonuc(true);
        return;
    }
    if (++s_kod_deneme >= 300) { ESP_LOGE(TAG, "hastane kodu gonderilemedi (10 dk)"); lv_timer_delete(tm); s_kod_tekrar = NULL; }   /* 2026-12-09: 60 sn -> 10 dk (açılışta Wi-Fi geç bağlanıyor) */
}

static void kod_tick(lv_timer_t* t)
{
    (void)t;
    touch_activity();
    s_sos_left--;
    if (s_sos_left <= 0) {
        lv_timer_delete(s_sos_t); s_sos_t = NULL;
        const bool gitti = kod_gonder(s_kod);
        if (!gitti && !s_kod_tekrar) { s_kod_deneme = 0; s_kod_tekrar = lv_timer_create(kod_tekrar_cb, 2000, NULL); }
        kod_sonuc(gitti);
        return;
    }
    if (s_sos_num) lv_label_set_text_fmt(s_sos_num, "%d", s_sos_left);
    motor(true);
    lv_timer_create([](lv_timer_t* o) { motor(false); lv_timer_delete(o); }, 250, NULL);
}

/* Kaydırıcı tamam: 3 sn geri sayım (iptal edilebilir), sonra gönder */
static void show_kod_geri(int i)
{
    if (i < 0 || i >= 4) return;
    s_kod = i;
    const kod_t& k = KODLAR[i];
    lv_obj_t* p = new_page();
    lv_obj_t* t = label(p, k.ad, s_f_ttl, lv_color_white());
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);
    lv_obj_t* a = label(p, k.aciklama, s_f_txt, lv_color_hex(0x8E8E93));
    lv_obj_align(a, LV_ALIGN_TOP_MID, 0, 88);
    lv_obj_t* ring = lv_obj_create(p);
    lv_obj_remove_style_all(ring);
    lv_obj_set_size(ring, 180, 180);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ring, lv_color_hex(k.renk), 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_COVER, 0);
    lv_obj_align(ring, LV_ALIGN_TOP_MID, 0, 130);
    s_sos_left = 3;
    s_sos_num = label(ring, "3", s_f_big, i == 1 ? lv_color_black() : lv_color_white());
    lv_obj_center(s_sos_num);
    lv_obj_t* b = pill_button(p, "Cancel", 300, [](lv_event_t* e) { (void)e; s_kod = -1; cancel_cb(e); });
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -40);
    motor(true);
    lv_timer_create([](lv_timer_t* o) { motor(false); lv_timer_delete(o); }, 250, NULL);
    s_sos_t = lv_timer_create(kod_tick, 1000, NULL);
    ESP_LOGW(TAG, "hastane kodu geri sayim: %s", k.ad);
}

static void show_menu_pmic_async(void*) { s_src = "PMIC guc tusu"; show_menu(); }
static void show_menu_async(void*) { s_src = "yan tus"; show_menu(); }

/* Güç görevinden çağrılır (ekran kapalıyken de çalışır). */
void pwrkey_service_pmic_poll(void)
{
    if (!axp2101_pkey_long_pressed()) return;
    if (esp_timer_get_time() < PWRKEY_BOOT_GUARD_US) {
        ESP_LOGW(TAG, "acilista uzun basis kesmesi yok sayildi (guc hatti dusuk olabilir)");
        return;
    }
    ESP_LOGI(TAG, "guc tusu uzun basis");
    power_service_user_activity(POWER_WAKE_SRC_BTN_TOP);   /* ekran kapalıysa aç */
    ui_service_lock();
    lv_async_call(show_menu_pmic_async, NULL);
    ui_service_unlock();
}

/* Saatin yan tuşu GPIO0 (PIN_BTN_TOP). 1,2 sn basılı → güç menüsü; menü açıkken kısa basış → kapat.
 * UI görevinin döngüsünden çağrılır (ekran kapalıyken de 100 ms'de bir). */
void pwrkey_service_gpio_poll(void)
{
    static int64_t t0 = 0;
    static bool fired = false;
    static bool was_open = false;
    const bool down = gpio_get_level((gpio_num_t)PIN_BTN_TOP) == 0;
    const int64_t now = esp_timer_get_time();
    if (!down) {
        if (t0 && !fired && was_open) { ESP_LOGI(TAG, "yan tus kisa: menu kapat"); lv_async_call(close_async, NULL); }
        t0 = 0; fired = false; was_open = false;
        return;
    }
    if (!t0) { t0 = now; was_open = s_overlay != NULL; }
    if (!fired && !was_open && now - t0 >= BTN_HOLD_MENU_US && now >= PWRKEY_BOOT_GUARD_US) {
        fired = true;
        ESP_LOGI(TAG, "yan tus basili: guc menusu");
        lv_async_call(show_menu_async, NULL);
    }
}

void pwrkey_service_init(void)
{
    {   /* önceki kapanışın kaynağı (yazılım kapatması ise) */
        nvs_handle_t h; char b[32] = ""; size_t n = sizeof b;
        if (nvs_open("pwrkey", NVS_READWRITE, &h) == ESP_OK) {
            if (nvs_get_str(h, "off", b, &n) == ESP_OK) { ESP_LOGW(TAG, "onceki yazilim kapatmasi: %s", b); nvs_erase_key(h, "off"); nvs_commit(h); }
            nvs_close(h);
        }
    }
    (void)axp2101_pkey_long_pressed();   /* açılıştan kalan durum bitini temizle */
    ESP_LOGI(TAG, "guc menusu hazir (yan tus %d ms)", (int)(BTN_HOLD_MENU_US / 1000));
}

/* Geliştirme / test: menüyü komutla aç */
void pwrkey_service_show_menu(void)
{
    s_src = "komut";
    lv_async_call([](void*) { show_menu(); }, NULL);
}

bool pwrkey_service_acil_ekranda(void) { return s_overlay != NULL || s_sos_t != NULL; }
