/**
 * @file card_app.cpp
 * @brief Kartvizit QR (2026-12-06). Bkz. card_app.h.
 *
 * QR: LVGL lv_qrcode (Nayuki QR Code generator, MIT), ISO/IEC 18004. Standart gereği QR'ın çevresinde en az
 * 4 modül boş "sessiz bölge" bırakılır ve koyu modüller açık zemin üstünde çizilir (telefon kameraları ters QR'ı
 * her zaman okumuyor). Beyaz alan AMOLED'de pahalı (guc-kurallari §2.8): yalnız bu ekran açıkken; tarama için ekran
 * en çok CARD_AWAKE_MS açık tutulur, sonra normal kararma / kapanma kuralı devreye girer.
 */
#include "card_app.h"
#include "../../services/power_service.h"
#include "../../services/ui_service.h"
#include "../../services/card_paste_service.h"
#include "../../services/wifi_service.h"
#include <esp_wifi.h>
#include "nar_keyboard.h"
#include <lvgl.h>
#include <nvs.h>
#include <string.h>
#include <esp_log.h>

static const char* TAG = "Card";

#define CARD_URL_MAX    200
#define CARD_AWAKE_MS   30000
#define CARD_QR_PX      272
#define CARD_QUIET_PX   20          /* ≥ 4 modül: 33 modüllük (sürüm 4) QR'da modül ~8 px */

static char       s_url[CARD_URL_MAX + 1];
static bool       s_loaded = false;
static lv_obj_t*  s_screen = NULL;
static lv_obj_t*  s_ta = NULL;
static lv_timer_t* s_awake_t = NULL;
static uint32_t   s_awake_t0 = 0;

static void load_url(void)
{
    if (s_loaded) return;
    s_loaded = true; s_url[0] = 0;
    nvs_handle_t h; size_t n = sizeof s_url;
    if (nvs_open("card", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, "url", s_url, &n) != ESP_OK) s_url[0] = 0;
        nvs_close(h);
    }
}

const char* card_app_get_url(void) { load_url(); return s_url; }

bool card_app_set_url(const char* url)
{
    load_url();
    while (url && (*url == ' ' || *url == '\t')) url++;
    nvs_handle_t h;
    if (nvs_open("card", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok;
    if (!url || !*url) { nvs_erase_key(h, "url"); s_url[0] = 0; ok = true; }
    else {
        if (strlen(url) > CARD_URL_MAX) { nvs_close(h); return false; }
        strncpy(s_url, url, CARD_URL_MAX); s_url[CARD_URL_MAX] = 0;
        size_t l = strlen(s_url);
        while (l && (s_url[l - 1] == '\r' || s_url[l - 1] == '\n' || s_url[l - 1] == ' ')) s_url[--l] = 0;
        ok = nvs_set_str(h, "url", s_url) == ESP_OK;
    }
    nvs_commit(h); nvs_close(h);
    ESP_LOGI(TAG, "link %s", s_url[0] ? "kaydedildi" : "silindi");
    return ok;
}

static void stop_awake(void) { if (s_awake_t) { lv_timer_delete(s_awake_t); s_awake_t = NULL; } }
static void awake_cb(lv_timer_t* t)
{
    (void)t;
    if (lv_tick_elaps(s_awake_t0) >= CARD_AWAKE_MS) { stop_awake(); return; }
    power_service_user_activity(POWER_WAKE_SRC_TOUCH);   /* tarama sırasında ekran kararmasın */
}

static void build(void);


static void open_editor_now(void*);
static void open_editor(lv_event_t* e)
{
    (void)e;
    lv_async_call(open_editor_now, NULL);   /* 2026-12-06: düğmenin kendi olayında ekranı temizleme */
}
static void kb_done(const char* text, bool ok)
{
    if (ok) card_app_set_url(text);
    s_ta = NULL;
    lv_async_call([](void*) { if (s_screen) build(); }, NULL);   /* klavyenin async silinmesinden sonra */
}

static void open_editor_now(void*)
{
    if (!s_screen) return;
    stop_awake();
    /* 2026-12-06: Apple Watch boyutlarında klavye + küçük tuş düzeltmesi (nar_keyboard.h) */
    s_ta = (lv_obj_t*)1;   /* düzenleyici açık işareti (on_resume yeniden kurmasın) */
    nar_kb_open(s_screen, "Card link", s_url[0] ? s_url : "https://", CARD_URL_MAX, kb_done);
}

static lv_obj_t* small_button(lv_obj_t* parent, const char* text, int32_t y, lv_event_cb_t cb = NULL, int32_t w = 180)
{
    lv_obj_t* b = lv_button_create(parent);
    lv_obj_set_size(b, w, 56);
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, y);
    lv_obj_set_style_radius(b, 28, 0);
    lv_obj_set_style_bg_color(b, lv_color_make(0x2C, 0x2C, 0x2E), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t* l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, lv_color_make(0x3A, 0x9C, 0xFF), 0);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb ? cb : open_editor, LV_EVENT_CLICKED, NULL);
    return b;
}

/* ── telefon bağlantısı (card_paste_service): link + fotoğraf + Wi-Fi tek sayfada ── */
static lv_timer_t* s_paste_t = NULL;
static lv_obj_t*   s_paste_st = NULL;
static lv_obj_t*   s_paste_qr = NULL, *s_paste_title = NULL, *s_paste_hint = NULL;
static bool        s_paste_url_shown = false;
static bool        s_link_got = false;
static char        s_net_s[33], s_net_p[65];
static bool        s_net_got = false;
static volatile int s_net_res = 0;   /* 0 yok, 1 deneniyor, 2 tamam, 3 olmadı */
static void paste_stop_ui(void) { if (s_paste_t) { lv_timer_delete(s_paste_t); s_paste_t = NULL; } card_paste_stop(); s_paste_st = s_paste_qr = s_paste_title = s_paste_hint = NULL; }
static void paste_status(void)
{
    if (!s_paste_st) return;
    const int ph = card_paste_photos();
    lv_label_set_text_fmt(s_paste_st, "%s   %s%d photo%s   %s%s", s_link_got ? "Link \xE2\x9C\x93" : "Link -",
                          ph ? "" : "", ph, ph == 1 ? "" : "s", s_net_got ? "Wi-Fi \xE2\x9C\x93" : "Wi-Fi -",
                          card_paste_mqtt_saved() ? "   Server \xE2\x9C\x93" : "");
}
static void paste_poll(lv_timer_t*)
{
    power_service_user_activity(POWER_WAKE_SRC_TOUCH);   /* telefonla uğraşırken ekran kararmasın */
    if (card_paste_take_done()) s_link_got = true;
    if (card_paste_take_net(s_net_s, sizeof s_net_s, s_net_p, sizeof s_net_p)) s_net_got = true;
    paste_status();
    if (!s_paste_url_shown && card_paste_client_joined() && s_paste_qr) {
        /* telefon katıldı → sayfanın adresi: kamerayla okutunca Safari'de yeni sekmede açılır */
        s_paste_url_shown = true;
        static const char url[] = "http://192.168.4.1/";
        lv_qrcode_update(s_paste_qr, url, sizeof url - 1);
        if (s_paste_title) lv_label_set_text(s_paste_title, "Now scan again");
        if (s_paste_hint) lv_label_set_text(s_paste_hint, "Opens the page in Safari:\ncard link, photos and Wi-Fi.");
    }
    if (!card_paste_running()) {   /* zaman aşımı */
        if (s_paste_t) { lv_timer_delete(s_paste_t); s_paste_t = NULL; }
        if (s_screen) build();
    }
}
static void net_result_cb(bool ok, void*) { s_net_res = ok ? 2 : 3; }
static void net_wait(lv_timer_t* t)
{
    if (s_net_res == 1) return;
    lv_timer_delete(t);
    wifi_service_disconnect();
    esp_wifi_stop();   /* Wi-Fi kendiliğinden açık kalmaz (güç kuralı 7); bilgi kayıtlı */
    if (s_paste_st) lv_label_set_text(s_paste_st, s_net_res == 2 ? "Wi-Fi saved and working \xE2\x9C\x93" : "Wi-Fi saved, but could not connect");
    lv_timer_t* bt = lv_timer_create([](lv_timer_t* x) { lv_timer_delete(x); if (s_screen) build(); }, 2500, NULL); (void)bt;
}
static void paste_done_now(void*)
{
    if (s_paste_t) { lv_timer_delete(s_paste_t); s_paste_t = NULL; }
    card_paste_stop();
    if (s_net_got && s_screen) {
        /* Wi-Fi bilgisi geldiyse bir kez dene: çalışıyorsa sürücü kaydeder (internet isteyen özellikler kullanır) */
        s_net_got = false; s_net_res = 1;
        if (s_paste_st) lv_label_set_text_fmt(s_paste_st, "Connecting to %s...", s_net_s);
        wifi_service_connect_to_ap(s_net_s, s_net_p, net_result_cb, NULL);
        lv_timer_create(net_wait, 300, NULL);
        return;
    }
    s_paste_st = NULL;
    if (s_screen) build();
}
static void paste_cancel_cb(lv_event_t*) { lv_async_call(paste_done_now, NULL); }
static void paste_open_now(void*)
{
    if (!s_screen) return;
    stop_awake();
    lv_obj_clean(s_screen);
    s_link_got = s_net_got = false; s_net_res = 0; s_paste_st = NULL;
    card_paste_set_ssid_hint(NULL);   /* Ayarlar'dan kalan hazır ağ adı taşınmasın */
    if (card_paste_start() != ESP_OK) {
        lv_obj_t* l = lv_label_create(s_screen);
        lv_label_set_text(l, "Wi-Fi could not start");
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_center(l);
        small_button(s_screen, "Back", -40, paste_cancel_cb);
        return;
    }
    lv_obj_t* t = lv_label_create(s_screen);
    s_paste_title = t; s_paste_url_shown = false;
    lv_obj_set_style_text_font(t, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_label_set_text(t, "1. Scan to join Wi-Fi");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 22);
    lv_obj_t* panel = lv_obj_create(s_screen);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 220, 220);
    lv_obj_set_style_bg_color(panel, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 20, 0);
    lv_obj_align(panel, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_t* qr = lv_qrcode_create(panel);
    s_paste_qr = qr;
    lv_qrcode_set_size(qr, 186);
    lv_qrcode_set_dark_color(qr, lv_color_black());
    lv_qrcode_set_light_color(qr, lv_color_white());
    char w[96]; card_paste_wifi_qr(w, sizeof w);
    lv_qrcode_update(qr, w, (uint32_t)strlen(w));
    lv_obj_center(qr);
    lv_obj_t* s = lv_label_create(s_screen);
    lv_obj_set_width(s, 340);
    lv_label_set_long_mode(s, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s, lv_color_make(0x9A, 0x9A, 0x9F), 0);
    s_paste_hint = s;
    lv_label_set_text(s, "Join the network.\nThen a second code appears.");
    lv_obj_align(s, LV_ALIGN_TOP_MID, 0, 284);
    s_paste_st = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_paste_st, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_paste_st, lv_color_make(0x30, 0xD1, 0x58), 0);
    lv_obj_align(s_paste_st, LV_ALIGN_TOP_MID, 0, 334);
    paste_status();
    small_button(s_screen, "Done", -30, paste_cancel_cb);
    s_paste_t = lv_timer_create(paste_poll, 500, NULL);
}
static void paste_open(lv_event_t*) { lv_async_call(paste_open_now, NULL); }

static void build(void)
{
    load_url();
    lv_obj_clean(s_screen);
    lv_obj_set_style_bg_color(s_screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    if (!s_url[0]) {
        lv_obj_t* t = lv_label_create(s_screen);
        lv_obj_set_style_text_font(t, &lv_font_montserrat_28, 0);
        lv_obj_set_style_text_color(t, lv_color_white(), 0);
        lv_label_set_text(t, "No card yet");
        lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 120);

        lv_obj_t* s = lv_label_create(s_screen);
        lv_obj_set_width(s, 330);
        lv_label_set_long_mode(s, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(s, lv_color_make(0x9A, 0x9A, 0x9F), 0);
        lv_label_set_text(s, "Paste the link you copied on your iPhone, or type it here.");
        lv_obj_align(s, LV_ALIGN_TOP_MID, 0, 175);
        small_button(s_screen, "Paste from iPhone", -112, paste_open, 300);
        small_button(s_screen, "Type it", -40, NULL, 300);
    } else {
        lv_obj_t* panel = lv_obj_create(s_screen);
        lv_obj_remove_style_all(panel);
        lv_obj_set_size(panel, CARD_QR_PX + 2 * CARD_QUIET_PX, CARD_QR_PX + 2 * CARD_QUIET_PX);
        lv_obj_set_style_bg_color(panel, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(panel, 24, 0);
        lv_obj_align(panel, LV_ALIGN_TOP_MID, 0, 40);
        lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* qr = lv_qrcode_create(panel);
        lv_qrcode_set_size(qr, CARD_QR_PX);
        lv_qrcode_set_dark_color(qr, lv_color_black());
        lv_qrcode_set_light_color(qr, lv_color_white());
        if (lv_qrcode_update(qr, s_url, (uint32_t)strlen(s_url)) != LV_RESULT_OK) ESP_LOGW(TAG, "QR uretilemedi");
        lv_obj_center(qr);

        lv_obj_t* s = lv_label_create(s_screen);
        lv_obj_set_width(s, 340);
        lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s, &lv_font_montserrat_16, 0);
        lv_obj_set_height(s, lv_font_get_line_height(lv_obj_get_style_text_font(s, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
        lv_obj_set_style_text_color(s, lv_color_make(0x9A, 0x9A, 0x9F), 0);
        const char* shown = strstr(s_url, "://"); shown = shown ? shown + 3 : s_url;
        lv_label_set_text(s, shown);
        lv_obj_align(s, LV_ALIGN_TOP_MID, 0, 40 + CARD_QR_PX + 2 * CARD_QUIET_PX + 12);
        lv_obj_t* be = small_button(s_screen, "Edit", -24, NULL, 150);
        lv_obj_align(be, LV_ALIGN_BOTTOM_MID, -82, -24);
        lv_obj_t* bp = small_button(s_screen, "Paste", -24, paste_open, 150);
        lv_obj_align(bp, LV_ALIGN_BOTTOM_MID, 82, -24);

        s_awake_t0 = lv_tick_get();
        stop_awake();
        s_awake_t = lv_timer_create(awake_cb, 3000, NULL);
    }
    app_manager_enable_gestures(s_screen);
}

static bool s_req_portal = false;
void card_app_request_portal(void) { s_req_portal = true; }   /* Galeri "Add from iPhone" → doğrudan telefon sayfası */
static void card_on_start(lv_obj_t* screen)
{
    s_screen = screen; build();
    if (s_req_portal) { s_req_portal = false; lv_async_call(paste_open_now, NULL); }
}
static void card_on_resume(void)
{
    if (s_screen && !s_ta) build();
    if (s_req_portal && s_screen) { s_req_portal = false; lv_async_call(paste_open_now, NULL); }
}
static void card_on_pause(void)  { stop_awake(); paste_stop_ui(); if (s_ta) { ui_service_lock_swipe(false); s_ta = NULL; } }
static void card_on_stop(void)   { card_on_pause(); s_screen = NULL; }
static bool card_on_event(const os_event_t* e) { (void)e; return false; }

static const app_interface_t s_iface = {
    .on_start  = card_on_start,
    .on_resume = card_on_resume,
    .on_pause  = card_on_pause,
    .on_stop   = card_on_stop,
    .on_event  = card_on_event,
    .name      = "Card",
};

const app_interface_t* card_app_get_interface(void) { return &s_iface; }
