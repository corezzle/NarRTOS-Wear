/**
 * @file app_manager.cpp
 * @brief Modüler app yaşam döngüsü yöneticisi.
 *
 * Geçiş akışı (A → B):
 *   1. A->on_pause()
 *   2. lv_screen_load_anim ile yeni LVGL screen animasyonlu yükle
 *   3. B->on_start(new_screen)
 *   4. Eski screen anim tamamlandıktan sonra silinir
 *
 * Event Dispatch:
 *   app_manager, event_bus'a abone olur ve tüm olayları her 50ms'de bir
 *   mevcut uygulamanın on_event'ine iletir (LVGL timer = Core 0 güvenli).
 *   Uygulama on_event'ten false dönerse app_manager varsayılan navigasyon
 *   davranışını uygular:
 *     TOP kısa  → app_manager_back()
 *     TOP uzun  → WatchFace'e dön (stack temizle)
 *
 *   BOTTOM kısa → GLOBAL shortcut: uygulamanın on_event'inden ÖNCE
 *   işlenir; uygulamadan saat kadranına, kadrandan Launcher'a (2026-12-05; eskiden her zaman Launcher'a döner) (control center açıksa kapatır,
 *   settings alt-görünümdeyse önce main'e geri iner, back stack'i sıfırlar).
 *
 * Back stack: Maksimum BACK_STACK_DEPTH derinlik.
 * Thread safety: Tüm çağrılar UI task'ından (Core 0) yapılmalı.
 */

#include "app_manager.h"
#include "button_handler.h"
#include "../services/evlog.h"
#include "../services/notif_center.h"
#include "event_bus.h"
#include "../services/ui_service.h"
#include "../services/control_center.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <driver/gpio.h>
#include <string.h>
#include "src/display/lv_display_private.h"   /* scr_to_load: geçiş animasyonu durumu (bkz. load_screen) */
#if NAR_KOMPOZITOR
#include "../services/kompozitor.h"
#endif

extern bool settings_app_handle_back(void);

static const char* TAG = "AppManager";

#define BACK_STACK_DEPTH    8
#define NUM_EVENT_TYPES     7
/* App-to-app slide süresi. Iterasyon (v1.2.1, 2026-05-18):
 *   80 ms (audit öncesi + final): kullanıcı fiziksel cihaz testi sonrası
 *     "hızlı geçsin" tercih etti. HIG'in 180-260 ms standardına göre kısa
 *     ama saat formfaktöründe sık yapılan watchface ↔ launcher gibi
 *     geçişlerde uzun süre "kuyruk hissi" veriyor.
 *   180 ms (audit Sprint 1, denendi): kullanıcı "yavaş" raporladı.
 *   120 ms (denendi): hâlâ yavaş.
 *   100 ms (denendi): hâlâ yavaş.
 *   80 ms: kullanıcı onayladı, final değer.
 *
 * Not: Selector mode (watchface_app MODE_SELECTOR) bu sabitten etkilenmez —
 * watchface içsel state, ayrı animation mekanizması. */
#define SCREEN_TRANSITION_MS 80
#define SCREEN_TRANSITION_DELAY_MS 0
/* Swipe block: transition süresi + 2-frame drain (~32 ms).
 * 120 + 32 = 152 ms — ardışık flick swipe'larda erken-bitme race'i
 * kapanır ama 200 ms altında, hissedilmez. */
#if NAR_KOMPOZITOR
/* 2026-12-07 kompozitör: geçiş süresi kompozitör devraldıysa NAR_KOMP_GECIS_MS, LVGL çiziyorsa SCREEN_TRANSITION_MS.
 * Kaydırma engeli o anki geçiş süresine göre (geçiş bitmeden ikinci kaydırma / geri sayılmasın: eski kural). */
static uint32_t s_trans_ms = SCREEN_TRANSITION_MS;
#define SWIPE_BLOCK_US ((int64_t)s_trans_ms * 1000 + 32000)
#else
#define SWIPE_BLOCK_US (SCREEN_TRANSITION_MS * 1000 + 32000)
#endif

// ─── State ────────────────────────────────────────────────────────────────────

typedef struct {
    const app_interface_t* iface;
    lv_obj_t*              screen;
    bool                   started;
} app_slot_t;

static app_slot_t s_apps[APP_ID_COUNT];

static app_id_t s_back_stack[BACK_STACK_DEPTH];
static int      s_back_top = -1;
static app_id_t s_current  = (app_id_t)(-1);
static int64_t  s_swipe_block_until_us = 0;

// Event dispatch
static const event_type_t s_event_types[NUM_EVENT_TYPES] = {
    EVENT_BATTERY_LEVEL,
    EVENT_CHARGING_STATE,
    EVENT_STEP_COUNT,
    EVENT_BTN_TOP,
    EVENT_BTN_BOTTOM,
    EVENT_APP_SWITCH,
    EVENT_WEATHER_UPDATE,
};
static QueueHandle_t s_event_queues[NUM_EVENT_TYPES];
static lv_timer_t*   s_dispatch_timer = NULL;

/* 2026-12-07 (akıcılık): tuşla uyanışta o tuşun bırakma olayı yutulur (bkz. app_manager_note_wake) */
#define WAKE_BTN_SWALLOW_US 800000
static event_type_t  s_wake_swallow_type     = (event_type_t)0;
static int64_t       s_wake_swallow_until_us = 0;

// ─── Back stack helpers ───────────────────────────────────────────────────────

static void back_stack_push(app_id_t id)
{
    if (s_back_top < BACK_STACK_DEPTH - 1) {
        s_back_stack[++s_back_top] = id;
    } else {
        memmove(s_back_stack, s_back_stack + 1,
                (BACK_STACK_DEPTH - 1) * sizeof(app_id_t));
        s_back_stack[BACK_STACK_DEPTH - 1] = id;
        ESP_LOGW(TAG, "Back stack overflow, oldest entry dropped");
    }
}

static app_id_t back_stack_pop(void)
{
    if (s_back_top < 0) return APP_ID_WATCHFACE;
    return s_back_stack[s_back_top--];
}

static bool back_stack_empty(void)
{
    return s_back_top < 0;
}

// ─── Swipe algılama (ui_service'teki touch_read_cb tarafından doldurulur) ────

static bool s_kart_soldan_iste = false;   /* sıradaki açılış soldan */
static bool s_kart_soldan      = false;   /* açık kartvizit soldan girdi: geri sola */
static void check_swipe(void)
{
    int64_t now_us = esp_timer_get_time();
    if (now_us < s_swipe_block_until_us) {
        g_swipe_dir = 0;
        return;
    }
    /* Backstop: bir slider/drag widget swipe lock aldıysa swipe nav'ı yutma.
     * Brightness bar drag boyunca lock_swipe(true) set ediliyor; release
     * sonrası bir tick içinde lock_swipe(false) yapılıyor ama touch_read_cb
     * release detection arada g_swipe_dir set edebiliyor. Lock TRUE iken
     * herhangi bir swipe yön değerini direkt yutmak en garantili yol. */
    if (ui_service_is_swipe_locked()) {
        g_swipe_dir = 0;
        return;
    }
    if (g_swipe_dir == 0) return;

    int8_t dir  = g_swipe_dir;
    g_swipe_dir = 0;   // okundu, sıfırla

#if defined(NOTIF_SHEET) && NOTIF_SHEET
    if (notif_center_is_open()) {          /* perde açıkken: yatay = geri (ayrıntı → liste → kapat) */
        if (dir == -1 || dir == +1) notif_center_back();
        return;
    }
#endif
    if (control_center_is_open()) {
        /* 2026-12-07: panel alttan girer → kapatan dikey yön AŞAĞI (+2); eskiden yukarı (-2) */
        if (dir == +2 || dir == -1 || dir == +1) {
            control_center_close();
        }
        return;
    }

    /* Hardware mapping: touch x-axis görsel x-axis'le ters → dir=-1 kullanıcı
     * algısıyla "sağa swipe", dir=+1 "sola swipe".
     *
     * Davranış:
     *   - WATCHFACE: sağa (dir=-1) → Launcher; sola (dir=+1) → kartvizit QR.
     *   - DİĞER EKRANLAR: her iki yön de "back" olarak çalışır
     *     (Apple Watch'ta back = right-swipe-from-edge ama bizde tek elle
     *     kullanım için iki yön de back hızlandırır). */
    /* 2026-12-09 kullanıcı: "menü sadece Apple gibi, yalnız tuşla menü ve kadrana dönüş olmalı" — kadran ↔ menü
     * geçişi kaydırmayla YOK (kolda istemeden menü açılıyordu, menüden kadrana kaydırma zordu). Kadranda sağa kaydırma
     * hiçbir şey yapmaz; menüde yatay kaydırma geri sayılmaz. Geçiş: üst tuş (kadran → menü, menü → kadran). */
    if (s_current == APP_ID_LAUNCHER && (dir == -1 || dir == +1)) return;
    switch (dir) {
        case -1:   // → kullanıcı algısı SAĞA: kadranda yok (2026-12-09), diğer ekranlarda back
            if (s_current == APP_ID_WATCHFACE) {
                /* yalnız tuşla (yukarıya bkz.) */
            } else {
                if (s_current == APP_ID_SETTINGS && settings_app_handle_back()) return;
                app_manager_back();
            }
            break;
        case +1:   // ← kullanıcı algısı SOLA: WatchFace'te kartvizit QR, diğer ekranlarda back
            if (s_current == APP_ID_WATCHFACE) {
                /* 2026-12-06 (kullanıcı): kadranda sola kaydırma → kartvizit QR (Apple'daki Wallet kısayolu gibi) */
                s_kart_soldan_iste = true;
                app_manager_launch(APP_ID_CARD);
                s_kart_soldan_iste = false;
            } else {
                if (s_current == APP_ID_SETTINGS && settings_app_handle_back()) return;
                app_manager_back();
            }
            break;
        case -2:   // ↑ yukarı: kadranda boş (2026-12-05 hareket düzeni: bildirimler üstten sağdan)
#if !(defined(NOTIF_SHEET) && NOTIF_SHEET)
            if (s_current == APP_ID_WATCHFACE) app_manager_launch(APP_ID_NOTIFY);
#endif
            break;
        case +2:   // ↓ aşağı: no-op. 2026-12-07 (watchOS 10+): kadranda üst kenardan aşağı = Bildirim Merkezi
                   // (ui_service.cpp); kontrol merkezi yan (üst) tuşla (event_dispatch_cb).
            break;
        default: break;
    }
}

// ─── Event dispatch timer (Core 0, her 50ms) ─────────────────────────────────

/* 2026-12-09 (tam test: oyunlardan çıkınca 1,85 MB PSRAM tutuluyordu, boş PSRAM 0,2 MB'a düşüyordu): ağır oyunlar
 * arka plana geçince tamamen kapatılır (on_stop + ekran silinir); geçiş animasyonu bittikten sonra, bu zamanlayıcıda.
 * Yeniden açılınca baştan kurulur (yarıda bırakılan oyun baştan başlar). */
static bool kapatilacak_mi(app_id_t id) { return id == APP_ID_RACE || id == APP_ID_PLATFORM || id == APP_ID_SNAKE; }
static void arka_plandakileri_kapat(void)
{
    lv_display_t* d = lv_display_get_default();
    if (!d || d->scr_to_load || d->prev_scr) return;            /* geçiş sürüyor: ekran hâlâ çiziliyor olabilir */
    for (int i = 0; i < APP_ID_COUNT; i++) {
        app_slot_t* a = &s_apps[i];
        if (i == (int)s_current || !a->started || !a->screen || !kapatilacak_mi((app_id_t)i)) continue;
        if (lv_screen_active() == a->screen) continue;
        ESP_LOGI(TAG, "arka plandaki %s kapatiliyor (bellek)", a->iface ? a->iface->name : "?");
        if (a->iface && a->iface->on_stop) a->iface->on_stop();
        lv_obj_delete(a->screen);
        a->screen = NULL;
        a->started = false;
    }
}

static void event_dispatch_cb(lv_timer_t* t)
{
    arka_plandakileri_kapat();
    (void)t;
    os_event_t ev;

    // Manuel swipe algılama (FT3168 gesture verisi göndermediğinden)
    check_swipe();

    for (int qi = 0; qi < NUM_EVENT_TYPES; qi++) {
        if (!s_event_queues[qi]) continue;

        while (event_bus_receive(s_event_queues[qi], &ev, 0)) {

            /* 2026-12-07: ekranı açan tuşun bırakma olayı (800 ms içinde, kuyruktan alındığı ana göre) yutulur */
            if (s_wake_swallow_type != (event_type_t)0 && ev.type == s_wake_swallow_type) {
                const bool in_window = esp_timer_get_time() < s_wake_swallow_until_us;
                s_wake_swallow_type = (event_type_t)0;
                if (in_window) {
                    ESP_LOGI(TAG, "uyandiran tus birakmasi yutuldu (olay %d, veri %lu)", (int)ev.type, (unsigned long)ev.data);
                    continue;
                }
            }

            // APP_SWITCH — doğrudan app_manager işler
            if (ev.type == EVENT_APP_SWITCH) {
                if ((app_id_t)ev.data < APP_ID_COUNT) {
                    app_manager_launch((app_id_t)ev.data);
                }
                return;  // geçiş başladı, geri kalanı sonraki tick'e bırak
            }

            /* 2026-12-08 kullanıcı: "Kontrol merkezini alttaki tuşa al, üstteki tuş geri gelmek için kullanılsın."
             * ALT tuş (kısa ya da uzun; insan basışı çoğu zaman uzun eşiği aşıyor, veri ayırt edilmez): kontrol
             * merkezini açar / kapatır; açık bildirim perdesini kapatır. Uygulamaya gitmez. */
            if (ev.type == EVENT_BTN_BOTTOM) {
                if (control_center_is_open()) { control_center_close(); return; }
                if (notif_center_is_open())   { notif_center_close();   return; }
                control_center_open();
                return;
            }

            /* ÜST tuş: geri. Perde açıksa yalnız perdeyi kapatır; sonra uygulamaya gider (alarm, oyunlar, antrenman,
             * konum, galeri kısa basışı kendi iç "geri"si için tüketir), tüketilmezse varsayılan geri (aşağıda). */
            if (ev.type == EVENT_BTN_TOP) {
                /* insan basışı sık sık 500 ms uzun eşiğini aşıyor: üst tuşta kısa/uzun ayrımı yok, hep "geri"
                 * (uygulamalar kısa basışı bekliyor; uzun basış onları atlayıp uygulamadan çıkarıyordu) */
                ev.data = 0;
                if (control_center_is_open()) { control_center_close(); return; }
                if (notif_center_is_open())   { notif_center_close();   return; }
            }

            // Mevcut uygulamaya ilet
            bool consumed = false;
            if ((int)s_current >= 0 && s_current < APP_ID_COUNT) {
                app_slot_t* cur = &s_apps[s_current];
                if (cur->iface && cur->iface->on_event) {
                    consumed = cur->iface->on_event(&ev);
                }
            }

            // Uygulama tüketmediyse varsayılan buton navigasyonu
            if (!consumed && ev.type == EVENT_BTN_TOP) {
                /* geri (Apple: uygulamadan saat kadranına, kadrandan menüye) */
                if (s_current == APP_ID_SETTINGS && settings_app_handle_back()) return;   /* alt sayfadan ana listeye */
                s_back_top = -1;
                if (s_current == APP_ID_WATCHFACE) { evlog_add_async(EV_NAV, 2, 0); app_manager_launch(APP_ID_LAUNCHER); }
                else app_manager_back();   /* yığın boş → kadrana GERİ animasyonuyla (sağa kayarak) */
                return;
            }
        }
    }
}

// ─── app_manager_note_wake (2026-12-07) ──────────────────────────────────────

void app_manager_note_wake(event_type_t btn, int64_t t_us)
{
    /* Ekran kapalıyken LVGL (dolayısıyla event_dispatch_cb) çalışmaz; bu sürede kuyruğa giren tuş olayları bayattır.
     * Uyanıştan sonra işlenirse kullanıcı yalnız ekranı açmak istediği hâlde "geri" / "menü" çalışıyordu. */
    bool drained_same = false;
    int  drained = 0;
    os_event_t ev;
    for (int qi = 0; qi < NUM_EVENT_TYPES; qi++) {
        if (!s_event_queues[qi]) continue;
        if (s_event_types[qi] != EVENT_BTN_TOP && s_event_types[qi] != EVENT_BTN_BOTTOM) continue;
        while (event_bus_receive(s_event_queues[qi], &ev, 0)) {
            drained++;
            if (ev.type == btn) drained_same = true;
        }
    }
    s_wake_swallow_type = (event_type_t)0;
    if (btn == EVENT_BTN_TOP || btn == EVENT_BTN_BOTTOM) {
        const gpio_num_t pin = (gpio_num_t)(btn == EVENT_BTN_TOP ? PIN_BTN_TOP : PIN_BTN_BOTTOM);
        const bool held = button_handler_is_held((int)pin);   /* 2026-12-09: ters tuşlu kart */
        /* tuş hâlâ basılıysa bırakma henüz gelmedi; basılı değil ve bırakma da atılmadıysa (ör. PMIC güç tuşu
         * yolu) gecikmeli gelebilir → yut. Atıldıysa iş bitti. */
        if (held || !drained_same) {
            s_wake_swallow_type     = btn;
            s_wake_swallow_until_us = t_us + WAKE_BTN_SWALLOW_US;
        }
    }
    if (drained || s_wake_swallow_type)
        ESP_LOGI(TAG, "uyanis: %d bayat tus olayi atildi, yutma=%d", drained, (int)s_wake_swallow_type);
}

// ─── app_manager_init ────────────────────────────────────────────────────────

void app_manager_init(void)
{
    memset(s_apps, 0, sizeof(s_apps));
    s_back_top = -1;
    s_current  = (app_id_t)(-1);

    // Uygulama modüllerini kaydet
    extern const app_interface_t* watchface_app_get_interface(void);
    extern const app_interface_t* step_counter_app_get_interface(void);
    extern const app_interface_t* settings_app_get_interface(void);
    extern const app_interface_t* launcher_app_get_interface(void);
    extern const app_interface_t* heartrate_app_get_interface(void);
    extern const app_interface_t* weather_app_get_interface(void);
    extern const app_interface_t* timer_app_get_interface(void);
    extern const app_interface_t* notifications_app_get_interface(void);   /* v1.2.8 — gerçek ANCS UI */
    extern const app_interface_t* gallery_app_get_interface(void);
    extern const app_interface_t* alarm_app_get_interface(void);
    extern const app_interface_t* store_app_get_interface(void);   /* v1.2.4 */
    extern const app_interface_t* race_app_get_interface(void);
    extern const app_interface_t* health_app_get_interface(void);
    extern const app_interface_t* card_app_get_interface(void);
    extern const app_interface_t* platform_app_get_interface(void);
    extern const app_interface_t* snake_app_get_interface(void);
    extern const app_interface_t* workout_app_get_interface(void);
    extern const app_interface_t* location_app_get_interface(void);
    extern const app_interface_t* memo_app_get_interface(void);

    app_manager_register(APP_ID_WATCHFACE,    watchface_app_get_interface());
    app_manager_register(APP_ID_STEP_COUNTER, step_counter_app_get_interface());
    app_manager_register(APP_ID_SETTINGS,     settings_app_get_interface());
    app_manager_register(APP_ID_LAUNCHER,     launcher_app_get_interface());
    app_manager_register(APP_ID_HEARTRATE,    heartrate_app_get_interface());
    app_manager_register(APP_ID_WEATHER,      weather_app_get_interface());
    app_manager_register(APP_ID_TIMER,        timer_app_get_interface());
    app_manager_register(APP_ID_NOTIFY,       notifications_app_get_interface());
    app_manager_register(APP_ID_GALLERY,      gallery_app_get_interface());
    app_manager_register(APP_ID_ALARM,        alarm_app_get_interface());
    app_manager_register(APP_ID_STORE,        store_app_get_interface());   /* v1.2.4 */
    app_manager_register(APP_ID_RACE,         race_app_get_interface());
    app_manager_register(APP_ID_HEALTH,       health_app_get_interface());
    app_manager_register(APP_ID_CARD,         card_app_get_interface());
    app_manager_register(APP_ID_PLATFORM,     platform_app_get_interface());
    app_manager_register(APP_ID_SNAKE,        snake_app_get_interface());
    app_manager_register(APP_ID_WORKOUT,      workout_app_get_interface());
    app_manager_register(APP_ID_LOCATION,     location_app_get_interface());
    app_manager_register(APP_ID_MEMO,         memo_app_get_interface());

    // Event bus abonelikleri (tüm event türleri tek yerden takip edilir)
    for (int i = 0; i < NUM_EVENT_TYPES; i++) {
        s_event_queues[i] = event_bus_subscribe(s_event_types[i]);
    }

    // LVGL timer → event dispatch (Core 0'da çalışır, LVGL thread-safe)
    s_dispatch_timer = lv_timer_create(event_dispatch_cb, 20, NULL);

    control_center_init();

    ESP_LOGI(TAG, "App manager initialized (%d apps registered)", APP_ID_COUNT);
}

// ─── app_manager_register ────────────────────────────────────────────────────

void app_manager_register(app_id_t id, const app_interface_t* app)
{
    if (id >= APP_ID_COUNT || !app) {
        ESP_LOGE(TAG, "register: invalid id=%d or null interface", id);
        return;
    }
    s_apps[id].iface   = app;
    s_apps[id].screen  = NULL;
    s_apps[id].started = false;
    ESP_LOGD(TAG, "Registered app[%d]: %s", id, app->name);
}

// ─── app_manager_launch ──────────────────────────────────────────────────────
//
// v1.2.4 (2026-05-20): launch_no_anim varyantı eklendi. Bazı kaynaklardan
// (örn Store detail "Open" butonu) slide animation görsel artefakt yaratıyor
// (display buffer chunk timing ile MOVE_LEFT transition uyuşmazlığı → ekranda
// "ikiye bölünmüş" frame). Bu durumlarda `lv_screen_load` (animasyon yok)
// direct switch kullanılır. Diğer launch çağrıları mevcut slide davranışını
// korur — Internal `do_launch(id, animate)` fonksiyonu iki public API'yi
// besler. Mevcut `app_manager_launch` davranışı değişmedi.


/* 2026-12-06 "saatte gariplik" kök nedeni: LVGL 9.2 lv_screen_load_anim(), bir geçiş animasyonu sürerken HÂLÂ aktif
 * olan (çıkmakta olan) ekrana dönülmek istenirse hiçbir şey yapmadan döner (act_scr == new_scr). Animasyon yeni ekranda
 * biter, s_current ise eski uygulamayı gösterir: `info` "gallery" derken ekranda launcher kalıyordu. Burada önce
 * bekleyen animasyon iptal edilir (ekran olduğu yerde kalır), sonra istenen yükleme yapılır. */
static void load_screen(lv_obj_t* scr, lv_screen_load_anim_t anim)
{
    lv_display_t* d = lv_obj_get_display(scr);
#if NAR_KOMPOZITOR
    /* Önceki geçiş / kaydırma kompozitördeyse LVGL çizimine dön; aşağıdaki yükleme mantığı aynen işler. */
    kompozitor_durdur();
#endif
    if (d && d->scr_to_load && d->scr_to_load != scr && d->act_scr == scr) {
        lv_obj_t* pending = d->scr_to_load;
        lv_anim_delete(pending, NULL);
        lv_anim_delete(scr, NULL);
        lv_obj_set_pos(pending, 0, 0);
        lv_obj_set_pos(scr, 0, 0);
        lv_obj_remove_local_style_prop(pending, LV_STYLE_OPA, 0);
        lv_obj_remove_local_style_prop(scr, LV_STYLE_OPA, 0);
        d->scr_to_load = NULL;
        d->prev_scr = NULL;
        d->draw_prev_over_act = false;
        lv_obj_invalidate(scr);
        ESP_LOGW(TAG, "gecis animasyonu iptal edildi (ekran-uygulama uyumu korundu)");
        return;
    }
#if NAR_KOMPOZITOR
    /* 2026-12-07: yatay kayan geçişte eski ve yeni ekran bir kez PSRAM'e çizilir (yüklemeden ÖNCE: animasyon süresi
     * çizimle kısalmasın); LVGL aynı yükleme animasyonunu çalıştırır ama çizmez, kareleri kompozitör gönderir.
     * "Eski" ekran, lv_screen_load_anim'in eski saydığı ekrandır (bekleyen yükleme varsa o hemen tamamlanır). */
    bool komp = false;
    uint32_t t_ms = SCREEN_TRANSITION_MS;
    if (d && (anim == LV_SCR_LOAD_ANIM_MOVE_LEFT || anim == LV_SCR_LOAD_ANIM_MOVE_RIGHT)) {
        lv_obj_t* eski = (d->scr_to_load && d->act_scr != d->scr_to_load) ? d->scr_to_load : d->act_scr;
        komp = kompozitor_gecis_hazirla(eski, scr, anim == LV_SCR_LOAD_ANIM_MOVE_LEFT ? 1 : -1);
        if (komp) t_ms = kompozitor_gecis_ms();   /* 2026-12-08: büyüyerek açılış 300 / küçülerek kapanış 250 ms */
    }
    s_trans_ms = t_ms;
    lv_screen_load_anim(scr, anim, anim == LV_SCR_LOAD_ANIM_NONE ? 0 : t_ms,
                        SCREEN_TRANSITION_DELAY_MS, false);
    if (komp) kompozitor_gecis_baslat(scr, t_ms);
#else
    lv_screen_load_anim(scr, anim, anim == LV_SCR_LOAD_ANIM_NONE ? 0 : SCREEN_TRANSITION_MS,
                        SCREEN_TRANSITION_DELAY_MS, false);
#endif
}

bool app_manager_screen_consistent(void)
{
    if ((int)s_current < 0 || s_current >= APP_ID_COUNT || !s_apps[s_current].screen) return false;
    lv_display_t* d = lv_obj_get_display(s_apps[s_current].screen);
    lv_obj_t* shown = (d && d->scr_to_load) ? d->scr_to_load : lv_screen_active();
    return shown == s_apps[s_current].screen;
}

/* Tek kaydırma iki kez "geri" sayılmasın: hem check_swipe hem uygulamanın LV_EVENT_GESTURE işleyicisi (launcher,
 * galeri, hava) back çağırabiliyor; ikincisi bir ekran daha geri götürüp animasyon çakışması yaratıyordu. */
static int64_t s_last_back_us = 0;

/* 2026-12-08 gece (kullanıcı: "kaydırınca QR ters taraftan geliyor"): kadranda parmak sağa giderken kartvizit
 * sağdan geliyordu (her açılış MOVE_LEFT). Kartvizit parmağı izler: soldan girer, kapanırken sola çıkar. */
static void do_launch(app_id_t id, bool animate)
{
    if (id >= APP_ID_COUNT) {
        ESP_LOGE(TAG, "launch: invalid id=%d", id);
        return;
    }

    app_slot_t* target = &s_apps[id];
    if (!target->iface) {
        ESP_LOGE(TAG, "launch: app[%d] not registered", id);
        return;
    }

#if defined(NOTIF_SHEET) && NOTIF_SHEET
    /* 2026-12-09 (tam test: bildirim perdesi açıkken başka uygulama açılınca perde üstte kalıyordu): uygulama açılırken
     * perdeler kapanır (bildirimler uygulaması perdenin kendisi: ona dokunulmaz) */
    if (id != APP_ID_NOTIFY && notif_center_is_open()) notif_center_close_now();
#endif
    if (control_center_is_open()) control_center_close();

    /* Session 13 (D): zaten önde olan app'i yeniden launch etmek (komut
     * servisi / EVENT_APP_SWITCH tekrarı / çift tık) gereksiz bir screen-load
     * animasyonu çalıştırıyor ve back-stack'e "kendi kendine" giriş itiyordu
     * → sonraki geri hareketi aynı ekranda kalıyormuş gibi görünüyor.
     * C6'da aynı kalıp ekranın iki kez kurulmasına ve LVGL havuzunun
     * tükenmesine yol açmıştı. Aynı app'e launch = no-op. */
    if (id == s_current && target->screen) {
        ESP_LOGD(TAG, "launch: %s already active — ignored", target->iface->name);
        g_swipe_dir = 0;
        return;
    }

    // Mevcut uygulamayı duraklat (screen'i koru)
    if ((int)s_current >= 0 && s_current < APP_ID_COUNT) {
        app_slot_t* cur = &s_apps[s_current];
        if (cur->iface && cur->iface->on_pause) {
            const int64_t p0 = esp_timer_get_time();
            cur->iface->on_pause();
            ESP_LOGI(TAG, "[sure] %s on_pause %lld ms", cur->iface->name, (long long)((esp_timer_get_time() - p0) / 1000));
        }
        back_stack_push(s_current);
        ESP_LOGI(TAG, "Paused: %s", cur->iface->name);
    }

    lv_obj_t* new_screen = target->screen;
    if (!new_screen) {
        // Yeni LVGL screen oluştur
        new_screen = lv_obj_create(NULL);
        lv_obj_set_size(new_screen, LV_PCT(100), LV_PCT(100));
        lv_obj_clear_flag(new_screen, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scrollbar_mode(new_screen, LV_SCROLLBAR_MODE_OFF);
        // Scrollbar'ı tüm yollarla gizle (yeşil şerit sorunu)
        lv_obj_set_style_width(new_screen,  0,           LV_PART_SCROLLBAR);
        lv_obj_set_style_height(new_screen, 0,           LV_PART_SCROLLBAR);
        lv_obj_set_style_opa(new_screen,    LV_OPA_TRANSP, LV_PART_SCROLLBAR);
        // Arka plan: solid siyah (her app kendi rengini override eder)
        lv_obj_set_style_bg_color(new_screen, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(new_screen, LV_OPA_COVER, 0);

        target->screen  = new_screen;
        target->started = true;
        int64_t t_start = esp_timer_get_time();   /* Session 13: on_start ölçümü */
        if (target->iface->on_start) {
            target->iface->on_start(new_screen);
        }
        ESP_LOGI(TAG, "Starting: %s (on_start %lld ms)", target->iface->name,
                 (long long)((esp_timer_get_time() - t_start) / 1000));
    } else {
        if (target->iface && target->iface->on_resume) {
            const int64_t r0 = esp_timer_get_time();
            target->iface->on_resume();
            ESP_LOGI(TAG, "[sure] %s on_resume %lld ms", target->iface->name, (long long)((esp_timer_get_time() - r0) / 1000));
        }
        target->started = true;
        ESP_LOGI(TAG, "Resuming: %s", target->iface->name);
    }

    const bool soldan = s_kart_soldan_iste && id == APP_ID_CARD;
    s_kart_soldan_iste = false;
    s_kart_soldan = soldan;
    load_screen(new_screen, !animate ? LV_SCR_LOAD_ANIM_NONE : (soldan ? LV_SCR_LOAD_ANIM_MOVE_RIGHT : LV_SCR_LOAD_ANIM_MOVE_LEFT));

    g_swipe_dir = 0;
    s_swipe_block_until_us = esp_timer_get_time() + SWIPE_BLOCK_US;
    s_current = id;
#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR
    /* 2026-12-07: menü (kendi kompozitörü) ve kadran (kendi çizimi) dışındaki ekranlarda listeler kompozitörden kayar */
    if (id != APP_ID_LAUNCHER && id != APP_ID_WATCHFACE) kompozitor_ekrana_bagla(new_screen);
#endif
    ESP_LOGI(TAG, "Active: %s%s", target->iface->name,
             animate ? "" : " (no-anim)");
}

void app_manager_launch(app_id_t id)
{
#if defined(NOTIF_SHEET) && NOTIF_SHEET
    if (id == APP_ID_NOTIFY) { notif_center_open(0); return; }   /* 2026-12-05: bildirimler hep perde olarak */
#endif
    do_launch(id, true);
}

/* v1.2.4: animasyonsuz launch — bkz. do_launch yorumu. */
void app_manager_launch_no_anim(app_id_t id)
{
    do_launch(id, false);
}

// ─── app_manager_back ────────────────────────────────────────────────────────

void app_manager_back(void)
{
    if (esp_timer_get_time() - s_last_back_us < SWIPE_BLOCK_US) {
        ESP_LOGW(TAG, "back: %lld ms once zaten geri gidildi, ikinci geri yok sayildi",
                 (long long)((esp_timer_get_time() - s_last_back_us) / 1000));
        return;
    }
    /* 2026-12-05: geri yığını boşsa (tuş kısayolu yığını sıfırlamış olabilir) kadrana dön; eskiden hiçbir şey
     * yapılmıyordu ve kullanıcı Ayarlar'da mahsur kalıyordu. */
    if (back_stack_empty()) {
        if (s_current == APP_ID_WATCHFACE) return;
        /* Kadranı yığına koyup normal geri yoluna devam: animasyon geri yönde (sağa) olur, ileri değil. */
        ESP_LOGI(TAG, "back: yigin bos, saat kadranina donuluyor");
        back_stack_push(APP_ID_WATCHFACE);
    }

    /* Session 13 (D): yığının tepesinde mevcut app'in KENDİSİ varsa (ardışık
     * tekrar) atla — aynı app'e "geri dönmek" ekranı yeniden yüklemek demek,
     * kullanıcıya hiçbir şey olmamış gibi görünür. */
    while (!back_stack_empty() && s_back_stack[s_back_top] == s_current) {
        (void)back_stack_pop();
        ESP_LOGW(TAG, "back: dropped duplicate self-entry");
    }
    if (back_stack_empty()) {
        g_swipe_dir = 0;
        if (s_current == APP_ID_WATCHFACE) return;
        ESP_LOGI(TAG, "back: yiginda yalniz kendisi vardi, saat kadranina donuluyor");
        back_stack_push(APP_ID_WATCHFACE);
    }

    // Mevcut uygulamayı duraklat (screen'i koru)
    if ((int)s_current >= 0 && s_current < APP_ID_COUNT) {
        app_slot_t* cur = &s_apps[s_current];
        if (cur->iface && cur->iface->on_pause) {
            const int64_t p0 = esp_timer_get_time();
            cur->iface->on_pause();
            ESP_LOGI(TAG, "[sure] %s on_pause %lld ms", cur->iface->name, (long long)((esp_timer_get_time() - p0) / 1000));
        }
    }

    app_id_t prev_id = back_stack_pop();
    app_slot_t* prev = &s_apps[prev_id];

    lv_obj_t* new_screen = prev->screen;
    if (!new_screen) {
        // Önceki uygulama için yeni screen oluştur
        new_screen = lv_obj_create(NULL);
        lv_obj_set_size(new_screen, LV_PCT(100), LV_PCT(100));
        lv_obj_clear_flag(new_screen, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scrollbar_mode(new_screen, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_width(new_screen,  0,           LV_PART_SCROLLBAR);
        lv_obj_set_style_height(new_screen, 0,           LV_PART_SCROLLBAR);
        lv_obj_set_style_opa(new_screen,    LV_OPA_TRANSP, LV_PART_SCROLLBAR);
        lv_obj_set_style_bg_color(new_screen, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(new_screen, LV_OPA_COVER, 0);
        prev->screen  = new_screen;
        prev->started = true;

        int64_t t_start = esp_timer_get_time();   /* Session 13: on_start ölçümü */
        if (prev->iface && prev->iface->on_start) {
            prev->iface->on_start(new_screen);
        }
        ESP_LOGI(TAG, "Back rebuild: %s (on_start %lld ms)",
                 prev->iface ? prev->iface->name : "?",
                 (long long)((esp_timer_get_time() - t_start) / 1000));
    } else {
        if (prev->iface && prev->iface->on_resume) {
            const int64_t r0 = esp_timer_get_time();
            prev->iface->on_resume();
            ESP_LOGI(TAG, "[sure] %s on_resume (geri) %lld ms", prev->iface->name, (long long)((esp_timer_get_time() - r0) / 1000));
        }
    }

    // Sağa kaydırma animasyonu (geri hareketi) - screen'i koru; soldan giren kartvizit sola çıkar
    const bool sola = s_kart_soldan;
    s_kart_soldan = false;
    load_screen(new_screen, sola ? LV_SCR_LOAD_ANIM_MOVE_LEFT : LV_SCR_LOAD_ANIM_MOVE_RIGHT);
    s_last_back_us = esp_timer_get_time();

    g_swipe_dir = 0;
    s_swipe_block_until_us = esp_timer_get_time() + SWIPE_BLOCK_US;
    ESP_LOGI(TAG, "Back to: %s", prev->iface ? prev->iface->name : "?");
    s_current = prev_id;
}

// ─── app_manager_current_id ──────────────────────────────────────────────────

app_id_t app_manager_current_id(void)
{
    return s_current;
}

/* 2026-12-07 (UI profilleyici): kare süresi uygulamaya göre ayrılır; ad, kayıtlı arayüzden. */
const char* app_manager_app_name(app_id_t id)
{
    if ((int)id < 0 || id >= APP_ID_COUNT || !s_apps[id].iface || !s_apps[id].iface->name) return "?";
    return s_apps[id].iface->name;
}

// ─── app_manager_enable_gestures ─────────────────────────────────────────────

static void bubble_recursive(lv_obj_t* obj)
{
    lv_obj_add_flag(obj, LV_OBJ_FLAG_GESTURE_BUBBLE);
    uint32_t cnt = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < cnt; i++) {
        bubble_recursive(lv_obj_get_child(obj, i));
    }
}

void app_manager_enable_gestures(lv_obj_t* screen)
{
    // Screen'in tüm child'larına GESTURE_BUBBLE ekle
    // (screen'in kendisine eklemeye gerek yok, zaten event hedefi o)
    uint32_t cnt = lv_obj_get_child_count(screen);
    for (uint32_t i = 0; i < cnt; i++) {
        bubble_recursive(lv_obj_get_child(screen, i));
    }
}
