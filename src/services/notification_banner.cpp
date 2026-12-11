/**
 * @file notification_banner.cpp
 * @brief Apple Watch-style notification banner overlay on lv_layer_top().
 *
 * Mimari:
 *   - notification_store'a listener register
 *   - NOTIF_EVENT_ADDED → lv_async_call ile UI thread'e geç
 *   - Banner object'i lv_layer_top()'a yaratılır → her app üstünde görünür
 *   - Slide-in animasyon (200ms ease-out)
 *   - 5sn sonra otomatik dismiss (lv_timer)
 *   - Tap → app_manager_launch(APP_ID_NOTIFY) + dismiss
 *
 * Thread safety: store listener BLE/ANCS task'tan çağrılabilir; lv_async_call
 * her zaman kullanılır. UI ops mutex'siz, LVGL tek thread (UI task) içinde.
 *
 * Banner sadece yeni gelen (ADDED) bildirimlerde gösterilir. MODIFIED ve
 * REMOVED için banner çıkarılmaz (zaten Notifications app'inde güncellenir).
 *
 * 2026-12-07 Apple bildirim aç/kapa mantığı (kaynaklar notif_prefs.cpp başında):
 *   bant / kısa görünüm, ekranı açma ve titreşim kararı notif_prefs_delivery() — uygulama ayarı (Allow / Center /
 *   Off), Sessiz Mod (titreşim yok), Rahatsız Etmeyin (bant, uyandırma, titreşim yok), Gizlilik (yalnız uygulama adı +
 *   "Notification"; dokununca ayrıntı), Tam Bildirim İçin Dokun (kapalıysa kısa görünümden birkaç sn sonra uzun
 *   görünüm). Bastırılan bildirim Bildirim Merkezi'ne okunmamış girer, ekranı UYANDIRMAZ (UI tekmesi de atılmaz,
 *   notification_banner_should_kick) → pil.
 */

#include "notif_visual.h"
#include "notification_banner.h"
#include "notification_store.h"
#include "power_service.h"
#include "notif_center.h"
#include "control_center.h"
#include "notif_prefs.h"
#include "kompozitor.h"
#include "perde_yay.h"
#include <driver/gpio.h>
#include <esp_timer.h>
#include "../core/app_manager.h"
#include "../core/os_config.h"
#include <lvgl.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <string.h>

/* v1.4.71: Türkçe karakter destekli özel Montserrat font'ları */
LV_FONT_DECLARE(notif_font_16);
LV_FONT_DECLARE(notif_font_20);

static const char* TAG = "NotifBnr";

#define BANNER_HEIGHT      140
#define SHORT_LOOK_MS     2500   /* yalnız "Tap to Show Full Notification" kapalıyken: kısa görünüm → uzun görünüm */
#define SHORT_LOOK_HOLD_MS 8000  /* kısa görünüm en çok bu kadar; ekran daha önce kapanırsa o an kapanır */
#define BANNER_AUTO_MS    5000
#define BANNER_ANIM_MS     220   /* 2026-12-07: kullanılmıyor — giriş yaylı (perde_yay.h, ~380 ms, hafif aşma) */
#define BANNER_EXIT_MS     250   /* 2026-12-07 (watchOS): kendiliğinden / yukarı itilince yukarı kayarak çıkış */
#ifdef DISP_CORNER_R
#define BANNER_TEXT_W      246
#else
#define BANNER_TEXT_W      260
#endif

#define NOTIF_HAPTIC_PIN    18    /* titreşim motoru GPIO18 / Q1 (NAR şeması) */
#define NOTIF_HAPTIC_MS     90    /* Apple "notification" dokunuşu: tek kısa darbe (süre ölçülecek / kulakla ayarlanacak) */

static lv_obj_t*   s_banner       = NULL;
static lv_timer_t* s_dismiss_tmr  = NULL;
static uint32_t    s_current_uid  = 0;

/* ─── App icon resolution (Notifications app'tekiyle paralel) ─────────────── */

typedef struct {
    const char* bundle_substr;
    const char* icon;
    uint8_t     cr, cg, cb;
} app_vis_t;

/* LVGL built-in symbol seti sınırlı (WhatsApp logosu yok); en yakın
 * semantik eşleşme + renk kombinasyonuyla ayırt edilebilir kıl. v1.4.72:
 * iOS bundle ID'leri tam string match yerine substring match — "net.whatsapp"
 * yakalanır. Calendar = "mobilecal" (com.apple.mobilecal). */
static const app_vis_t s_visuals[] = {
    { "whatsapp",        LV_SYMBOL_ENVELOPE,0x25, 0xD3, 0x66 },  /* yeşil chat */
    { "mobilesms",       LV_SYMBOL_ENVELOPE,0x0A, 0x84, 0xFF },  /* iMessage mavi */
    { "messages",        LV_SYMBOL_ENVELOPE,0x0A, 0x84, 0xFF },
    { "mobilemail",      LV_SYMBOL_ENVELOPE,0x4F, 0xC3, 0xF7 },
    { "telegram",        LV_SYMBOL_ENVELOPE,0x2A, 0xAB, 0xEE },
    { "instagram",       LV_SYMBOL_IMAGE,   0xE4, 0x40, 0x5F },
    { "facebook",        LV_SYMBOL_HOME,    0x4E, 0x6C, 0xC4 },
    { "mobilephone",     LV_SYMBOL_CALL,    0x4C, 0xD9, 0x64 },  /* telefon */
    { "mobilecal",       LV_SYMBOL_BELL,    0xFF, 0x3B, 0x30 },  /* takvim — kırmızı */
    { "calendar",        LV_SYMBOL_BELL,    0xFF, 0x3B, 0x30 },
    { "reminders",       LV_SYMBOL_LIST,    0xFF, 0x9F, 0x0A },
};

static bool ci_contains(const char* h, const char* n)
{
    if (!h || !n) return false;
    size_t hl = strlen(h), nl = strlen(n);
    if (!nl || nl > hl) return false;
    for (size_t i = 0; i + nl <= hl; i++) {
        bool m = true;
        for (size_t j = 0; j < nl; j++) {
            char a = h[i+j], b = n[j];
            if (a >= 'A' && a <= 'Z') a = a - 'A' + 'a';
            if (b >= 'A' && b <= 'Z') b = b - 'A' + 'a';
            if (a != b) { m = false; break; }
        }
        if (m) return true;
    }
    return false;
}

static void resolve_visual(const notification_entry_t* e,
                            const char** icon, uint8_t* r, uint8_t* g, uint8_t* b)
{
    for (size_t i = 0; i < sizeof(s_visuals)/sizeof(s_visuals[0]); i++) {
        if (ci_contains(e->app_id, s_visuals[i].bundle_substr)) {
            *icon = s_visuals[i].icon;
            *r = s_visuals[i].cr; *g = s_visuals[i].cg; *b = s_visuals[i].cb;
            return;
        }
    }
    /* Kategori fallback */
    switch (e->category) {
    case NOTIF_CAT_SOCIAL:        *icon = LV_SYMBOL_CALL;     *r=0x25;*g=0xD3;*b=0x66; break;
    case NOTIF_CAT_EMAIL:         *icon = LV_SYMBOL_ENVELOPE; *r=0x4F;*g=0xC3;*b=0xF7; break;
    case NOTIF_CAT_INCOMING_CALL: *icon = LV_SYMBOL_CALL;     *r=0x4C;*g=0xD9;*b=0x64; break;
    case NOTIF_CAT_SCHEDULE:      *icon = LV_SYMBOL_LIST;     *r=0xFF;*g=0x3B;*b=0x30; break;
    default:                       *icon = LV_SYMBOL_BELL;     *r=0x8E;*g=0x8E;*b=0x93; break;
    }
}

/* ─── Titreşim (2026-12-07) ────────────────────────────────────────────────────
 * Kapatma esp_timer tek atımıyla: LVGL ekran kapalıyken çalışmaz, motor açık kalmasın. Periyodik değil. */
static esp_timer_handle_t s_hap_tmr = NULL;
static void haptic_off_cb(void*) { gpio_set_level((gpio_num_t)NOTIF_HAPTIC_PIN, 0); }
static void notif_haptic(void)
{
    if (!s_hap_tmr) {
        const esp_timer_create_args_t a = { .callback = haptic_off_cb, .arg = NULL, .dispatch_method = ESP_TIMER_TASK,
                                            .name = "nhap", .skip_unhandled_events = true };
        if (esp_timer_create(&a, &s_hap_tmr) != ESP_OK) return;
    }
    esp_timer_stop(s_hap_tmr);
    gpio_set_level((gpio_num_t)NOTIF_HAPTIC_PIN, 1);
    esp_timer_start_once(s_hap_tmr, NOTIF_HAPTIC_MS * 1000);
}

/* Tam Bildirim İçin Dokun KAPALI: kısa görünümden birkaç sn sonra uzun görünüm (Apple) */
static lv_timer_t* s_long_tmr = NULL;

/* ─── Banner UI ────────────────────────────────────────────────────────────── */

static bool s_exiting = false;   /* 2026-12-07: çıkış animasyonu sürüyor */

static void banner_remove(void)
{
    s_exiting = false;
    if (s_long_tmr) { lv_timer_delete(s_long_tmr); s_long_tmr = NULL; }
    if (s_dismiss_tmr) {
        lv_timer_delete(s_dismiss_tmr);
        s_dismiss_tmr = NULL;
    }
    if (s_banner) {
        kompozitor_perde_bitir(s_banner);   /* 2026-12-07: hareket kompozitördeyse önce LVGL çizimine dön */
        /* panel aynası bandı hâlâ içerebilir: hemen ardından açılan perde (ör. bant dokunuşu → Bildirim Merkezi)
         * arka planı aynadan almasın */
        if (!lv_obj_has_flag(s_banner, LV_OBJ_FLAG_HIDDEN)) kompozitor_perde_ayna_eskidi();
        lv_anim_delete(s_banner, NULL);
        lv_obj_add_flag(s_banner, LV_OBJ_FLAG_HIDDEN);   /* silinene kadar başka kompozitör işini engellemesin */
        lv_obj_delete_async(s_banner);   /* 2026-12-06: kendi tıklama olayından da çağrılıyor */
        s_banner = NULL;
    }
    s_current_uid = 0;
}

/* ─── 2026-12-07 hareket (watchOS): yaylı giriş, yukarı kayarak çıkış; çizim kompozitörde (olmazsa LVGL) ─── */
EXT_RAM_BSS_ATTR static perde_yay_t s_bant_yay;   /* PSRAM: iç RAM eklenmesin */

static void bant_y(void* o, int32_t v) { lv_obj_set_y((lv_obj_t*)o, v); }

static void bant_komp_baslat(void)
{
    if (!s_banner) return;
    kompozitor_perde_t p = {};
    p.obj     = s_banner;
    p.yaricap = 40;               /* bandın köşe yarıçapı (aşağıdaki stil ile aynı) */
    (void)kompozitor_perde_baslat(&p);
}

static void bant_giris_bitti(lv_anim_t* a)
{
    (void)a;
    kompozitor_perde_bitir(s_banner);
}

static void bant_cikis_bitti(lv_anim_t* a)
{
    (void)a;
    s_exiting = false;
    banner_remove();
}

/* Kısa görünüm (tam ekran) ve ekran kapalıyken animasyonsuz kaldırılır. */
static void banner_exit(void)
{
    if (!s_banner || s_exiting) return;
    if (s_long_tmr) { lv_timer_delete(s_long_tmr); s_long_tmr = NULL; }
    if (s_dismiss_tmr) { lv_timer_delete(s_dismiss_tmr); s_dismiss_tmr = NULL; }
    if (lv_obj_get_height(s_banner) > BANNER_HEIGHT || power_service_get_state() == POWER_STATE_DISPLAY_OFF) {
        banner_remove();
        return;
    }
    s_exiting = true;
    lv_obj_remove_flag(s_banner, LV_OBJ_FLAG_CLICKABLE);   /* çıkarken dokunuş uzun görünüm açmasın */
    lv_anim_delete(s_banner, NULL);
    bant_komp_baslat();
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_banner);
    lv_anim_set_exec_cb(&a, bant_y);
    lv_anim_set_values(&a, lv_obj_get_y(s_banner), -BANNER_HEIGHT - 8);
    lv_anim_set_duration(&a, BANNER_EXIT_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_completed_cb(&a, bant_cikis_bitti);
    lv_anim_start(&a);
}

static void dismiss_timer_cb(lv_timer_t* t)
{
    (void)t;
    s_dismiss_tmr = NULL;   /* repeat 1: LVGL siler */
    banner_exit();
}

static void banner_click_cb(lv_event_t* e)
{
    uint32_t uid = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    ESP_LOGI(TAG, "tap → open Notifications, uid=%lu", (unsigned long)uid);
    banner_remove();
    notification_store_mark_read(uid);
#if defined(NOTIF_SHEET) && NOTIF_SHEET
    notif_center_open(uid);          /* 2026-12-05: perde açılır, o bildirimin ayrıntısıyla */
#else
    app_manager_launch(APP_ID_NOTIFY);
#endif
}

static void long_look_cb(lv_timer_t*)
{
    s_long_tmr = NULL;   /* repeat 1: LVGL siler */
    const uint32_t uid = s_current_uid;
    if (!uid || power_service_get_state() == POWER_STATE_DISPLAY_OFF) return;
    ESP_LOGI(TAG, "uzun gorunum (dokun-tam kapali) uid=%lu", (unsigned long)uid);
    banner_remove();
    notification_store_mark_read(uid);
#if defined(NOTIF_SHEET) && NOTIF_SHEET
    notif_center_open(uid);
#else
    app_manager_launch(APP_ID_NOTIFY);
#endif
}

static void show_banner_for(uint32_t uid)
{
    const notification_entry_t* n = notification_store_get(uid);
    if (!n) return;

    /* v1.4.72 — title henüz dolmamışsa (stub state) banner gösterme.
     * Birazdan MODIFIED ile gerçek içerik geldiğinde tekrar tetiklenecek. */
    if (n->title[0] == '\0') {
        ESP_LOGD(TAG, "skip stub uid=%lu (title empty)", (unsigned long)uid);
        return;
    }
    /* 2026-12-05: yalnız yeni ve sessiz olmayan bildirim bant açar. Bağlanınca telefonun bildirim
     * merkezinden gelen eskiler (pre-existing) ve "sessiz teslim" edilenler yalnız listeye girer. */
    if (!n->alert) return;
    /* 2026-12-06: gelen arama bant değil tam ekran çağrı ekranında (call_screen.cpp) */
    if (n->category == NOTIF_CAT_INCOMING_CALL) return;
    /* 2026-12-07: Apple aç/kapa mantığı — bastırılırsa yalnız Bildirim Merkezi (okunmamış), ekran açılmaz */
    /* Ekran kapalıyken bastırılan bildirimin kuyruktaki çizim isteği sonraki uyanışta işlenir; o arada ayar değişmiş
     * olsa bile bayat bildirim için bant / titreşim çıkmaz. */
    if (n->received_us && esp_timer_get_time() - n->received_us > 60LL * 1000000) return;
    const np_delivery_t dv = notif_prefs_delivery(n);
    if (!dv.banner) {
        ESP_LOGI(TAG, "sessiz teslim uid=%lu app=%s (uygulama=%s, DND=%d)", (unsigned long)uid, n->app_id,
                 notif_prefs_mode_name(notif_prefs_app_mode(n->app_id)), notif_prefs_dnd_active());
        return;
    }
    if (dv.haptic) notif_haptic();
    /* Gizlilik: başlık yerine "Notification", metin yok (dokununca ayrıntı) */
    const char* shown_title = dv.privacy ? "Notification" : n->title;

    /* Varsa eski banner'ı değiştir (yeni gelene yer aç) */
    banner_remove();

    /* 2026-12-06 Apple HIG (notif_visual.h): ekran kapalıyken gelen bildirim tam ekran "kısa görünüm" (yuvarlak büyük
     * simge + uygulama adı + başlık), birkaç saniye sonra uzun görünüme (ayrıntı) geçer; ekran açıkken (kullanımda)
     * üstte kompakt bant: yuvarlak simge, uygulama adı + zaman, başlık (Headline), metnin ilk satırı (Body). */
    notif_vis_t vis; char vname[24]; notif_visual_get(n, &vis, vname, sizeof vname);
    char age[12]; notif_fmt_age(n, age, sizeof age);
    const bool short_look = power_service_get_state() == POWER_STATE_DISPLAY_OFF;
    lv_obj_t* top = lv_layer_top();
    s_banner = lv_obj_create(top);
    lv_obj_remove_style_all(s_banner);
    lv_obj_clear_flag(s_banner, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_banner, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_banner, banner_click_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)uid);

    if (short_look) {
        lv_obj_set_size(s_banner, 410, 502);
        lv_obj_set_pos(s_banner, 0, 0);
        lv_obj_set_style_bg_color(s_banner, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_banner, LV_OPA_COVER, 0);
        lv_obj_t* ic = notif_icon_create(s_banner, n, 136);
        lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, 86);
        lv_obj_t* an = lv_label_create(s_banner);
        lv_obj_set_style_text_font(an, notif_font(NF_FOOTNOTE), 0);
        lv_obj_set_style_text_color(an, lv_color_make(0xA0, 0xA0, 0xA5), 0);
        lv_label_set_text(an, vis.name);
        lv_obj_align(an, LV_ALIGN_TOP_MID, 0, 238);
        lv_obj_t* tt = lv_label_create(s_banner);
        lv_obj_set_style_text_font(tt, notif_font(NF_SHORT_TITLE), 0);
        lv_obj_set_style_text_color(tt, lv_color_white(), 0);
        lv_obj_set_style_text_align(tt, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(tt, 330);
        lv_label_set_long_mode(tt, LV_LABEL_LONG_DOT);
        lv_obj_set_height(tt, lv_font_get_line_height(lv_obj_get_style_text_font(tt, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
        lv_obj_set_height(tt, 2 * 48);
        lv_label_set_text(tt, shown_title[0] ? shown_title : vis.name);
        lv_obj_align(tt, LV_ALIGN_TOP_MID, 0, 282);
        s_current_uid = uid;
        if (!dv.tap_full) {   /* Apple: "Tap to Show Full Notification" kapalı → birkaç sn sonra ayrıntı */
            s_long_tmr = lv_timer_create(long_look_cb, SHORT_LOOK_MS, NULL);
            lv_timer_set_repeat_count(s_long_tmr, 1);
        }
        /* 2026-12-07 (kullanıcı: "bildirim gelince direkt bildirimlerimi açıyor"): uzun görünüme kendiliğinden geçilmez.
         * Apple'da uzun görünüm yalnız bilek kalkık kalıp bakılırsa gelir; bizde bakışı ayırt etmek için dokunuş
         * kullanılır (dokun → ayrıntı). Kısa görünüm ekran kapanınca (notification_banner_on_display_off) ya da en geç
         * SHORT_LOOK_HOLD_MS sonra kapanır; bildirim Bildirim Merkezi'nde okunmamış kalır. */
        s_dismiss_tmr = lv_timer_create(dismiss_timer_cb, SHORT_LOOK_HOLD_MS, NULL);
        lv_timer_set_repeat_count(s_dismiss_tmr, 1);
        power_service_user_activity(POWER_WAKE_SRC_NOTIF);
        ESP_LOGI(TAG, "kisa gorunum uid=%lu app=%s", (unsigned long)uid, n->app_id);
        return;
    }

#ifdef DISP_CORNER_R
    lv_obj_set_size(s_banner, 410 - 2 * 20, BANNER_HEIGHT);   /* köşe eğrisine girmesin */
    lv_obj_set_pos(s_banner, 20, -BANNER_HEIGHT);
#else
    lv_obj_set_size(s_banner, lv_pct(94), BANNER_HEIGHT);
    lv_obj_set_pos(s_banner, 12, -BANNER_HEIGHT);
#endif
    /* HIG: sistem bildirimleriyle uyumlu zemin = %18 beyaz (siyah üstünde ≈ #2E2E2E) */
    lv_obj_set_style_bg_color(s_banner, lv_color_make(0x2E, 0x2E, 0x2E), 0);
    lv_obj_set_style_bg_opa(s_banner, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_banner, 40, 0);
    lv_obj_set_style_border_width(s_banner, 0, 0);
    lv_obj_set_style_pad_all(s_banner, 0, 0);
    lv_obj_set_style_shadow_width(s_banner, 0, 0);
    lv_obj_set_ext_click_area(s_banner, 12);

    lv_obj_t* ic = notif_icon_create(s_banner, n, 76);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 16, 0);

    lv_obj_t* an = lv_label_create(s_banner);
    lv_obj_set_style_text_font(an, notif_font(NF_FOOTNOTE), 0);
    lv_obj_set_style_text_color(an, lv_color_make(0xA0, 0xA0, 0xA5), 0);
    lv_label_set_long_mode(an, LV_LABEL_LONG_DOT);
    lv_obj_set_height(an, lv_font_get_line_height(lv_obj_get_style_text_font(an, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
    lv_obj_set_width(an, BANNER_TEXT_W - 70);
    lv_label_set_text(an, vis.name);
    lv_obj_set_pos(an, 106, 14);

    lv_obj_t* tm = lv_label_create(s_banner);
    lv_obj_set_style_text_font(tm, notif_font(NF_FOOTNOTE), 0);
    lv_obj_set_style_text_color(tm, lv_color_make(0xA0, 0xA0, 0xA5), 0);
    lv_label_set_text(tm, age);
    lv_obj_align(tm, LV_ALIGN_TOP_RIGHT, -22, 14);

    lv_obj_t* title = lv_label_create(s_banner);
    lv_obj_set_style_text_font(title, notif_font(NF_HEADLINE), 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_label_set_text(title, shown_title[0] ? shown_title : vis.name);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_height(title, lv_font_get_line_height(lv_obj_get_style_text_font(title, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
    lv_obj_set_width(title, BANNER_TEXT_W);
    lv_obj_set_pos(title, 106, 46);

    if (n->message[0] && !dv.privacy) {
        lv_obj_t* prev = lv_label_create(s_banner);
        lv_obj_set_style_text_font(prev, notif_font(NF_BODY), 0);
        lv_obj_set_style_text_color(prev, lv_color_make(0xEB, 0xEB, 0xF0), 0);
        { char m80[96]; notif_short(n->message, m80, sizeof m80); lv_label_set_text(prev, m80); }   /* tek satır: tamamını ölçme */
        lv_label_set_long_mode(prev, LV_LABEL_LONG_DOT);
        lv_obj_set_height(prev, lv_font_get_line_height(lv_obj_get_style_text_font(prev, 0)));   /* LONG_DOT yalnız sabit yükseklikte keser; yoksa satır kayıp alttakine biner */
        lv_obj_set_width(prev, BANNER_TEXT_W);
        lv_obj_set_pos(prev, 106, 90);
    }

    /* 2026-12-07 (watchOS): üstten aşağı yaylı giriş (response 0,35 s, damping 0,72: hafif aşma), çizim kompozitörde */
#ifdef DISP_CORNER_R
    const int32_t y_son = 22;
#else
    const int32_t y_son = 10;
#endif
    s_exiting = false;
    bant_komp_baslat();
    perde_yay_baslat(&s_bant_yay, s_banner, bant_y, -BANNER_HEIGHT, y_son, 0.0f, PERDE_YAY_TEPKI_S, BANT_YAY_SONUM,
                     bant_giris_bitti);

    s_current_uid = uid;

    /* Auto-dismiss timer */
    s_dismiss_tmr = lv_timer_create(dismiss_timer_cb, BANNER_AUTO_MS, NULL);
    lv_timer_set_repeat_count(s_dismiss_tmr, 1);

    /* Ekran wake — kullanıcı kilitliyse yansa, dim'deyse açılsın */
    power_service_user_activity(POWER_WAKE_SRC_NOTIF);

    ESP_LOGI(TAG, "show uid=%lu app=%s title=\"%s\"",
             (unsigned long)uid, n->app_id, n->title);
}

/* ─── Async dispatch (from BLE task → UI thread) ──────────────────────────── */

static void async_show(void* arg)
{
    uint32_t uid = (uint32_t)(uintptr_t)arg;
    show_banner_for(uid);
}

static void store_listener(notif_event_type_t evt, uint32_t uid, void* /*ud*/)
{
    /* v1.4.72 — ADDED (NS event, title boş) ve MODIFIED (DS response, title
     * dolu) ikisine de tepki ver. ANCS akışı şöyle:
     *   1. NS event → stub eklenir (title="") → ADDED tetiklenir
     *   2. DS attributes response → title/message dolar → MODIFIED tetiklenir
     * Banner async_show içinde title boşsa skip eder → MODIFIED'da gerçek
     * içerikle çıkar. */
    if (evt != NOTIF_EVENT_ADDED && evt != NOTIF_EVENT_MODIFIED) return;
    lv_async_call(async_show, (void*)(uintptr_t)uid);
}

/* ─── Public API ───────────────────────────────────────────────────────────── */

bool notification_banner_should_kick(int evt, uint32_t uid)
{
    if (evt != NOTIF_EVENT_ADDED && evt != NOTIF_EVENT_MODIFIED) return true;   /* silme / temizleme: eski davranış */
    const notification_entry_t* n = notification_store_get(uid);
    if (!n || !n->alert || !n->title[0]) return false;   /* taslak / eski / sessiz: liste ekran açılınca güncellenir */
    if (n->category == NOTIF_CAT_INCOMING_CALL) return notif_prefs_call_allowed(n);
    return notif_prefs_delivery(n).wake;
}

esp_err_t notification_banner_init(void)
{
    notification_store_add_listener(store_listener, NULL);
    ESP_LOGI(TAG, "init OK — listening for new notifications");
    return ESP_OK;
}

bool notification_banner_is_showing(void)
{
    return s_banner != NULL;
}

void notification_banner_dismiss(void)
{
    /* UI thread'den çağrılabilir; lv_async_call kullanmaya gerek yok ama
     * defansif olarak yine de async at — caller power task da olabilir. */
    lv_async_call([](void* /*a*/) { banner_exit(); }, NULL);   /* 2026-12-07: yukarı kayarak çıkış */
}

/* 2026-12-05: hareket yöneticisi için — dokunuş bandın üstünde mi (ekran koordinatı) */
bool notification_banner_hit(int x, int y)
{
    if (!s_banner) return false;
    lv_area_t a; lv_obj_get_coords(s_banner, &a);
    return x >= a.x1 - 12 && x <= a.x2 + 12 && y >= a.y1 - 12 && y <= a.y2 + 12;
}

void notification_banner_on_display_off(void)
{
    if (s_banner) lv_obj_add_flag(s_banner, LV_OBJ_FLAG_HIDDEN);   /* uyanışta bir kare bile görünmesin */
    banner_remove();
#if defined(NOTIF_SHEET) && NOTIF_SHEET
    notif_center_close_now();
#endif
    control_center_close_now();   /* 2026-12-07: kontrol merkezi de bilek inince kapanır (bildirim perdesi gibi) */
}
