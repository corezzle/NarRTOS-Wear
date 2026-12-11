/**
 * @file ui_service.cpp
 * @brief LVGL başlatma ve render döngüsü köprüsü.
 *
 * Thread safety:
 *  LVGL 9.x varsayılan olarak thread-safe değildir.
 *  Tüm lv_* çağrıları ya UI task'ından (Core 0) yapılmalı ya da
 *  ui_service_lock() / ui_service_unlock() ile korunmalıdır.
 *
 *  ui_service_tick() her çağrısında mutex alır/bırakır — UI task'ı
 *  bu fonksiyonu çağırdığı sürece diğer tasklar unlock penceresinde
 *  güvenle lv_* çağırabilir.
 */

#include "ui_service.h"
#include "evlog.h"
#include <math.h>
#include "src/indev/lv_indev_private.h"
#include "src/core/lv_obj_scroll_private.h"   /* lv_obj_scroll_by_raw */   /* 2026-12-08: atılma vektörü */
#include "control_center.h"
#include "notif_center.h"
#include "notification_banner.h"
#include "../core/app_manager.h"
#include "../core/event_bus.h"
#include "../apps/watchface/face_modular.h"   /* 2026-12-07 teşhis: tick süresi */
#include "../apps/watchface/watchface_app.h"  /* 2026-12-07 UI profilleyici: kadran adı */
#include "src/display/lv_display_private.h"     /* 2026-12-07 UI profilleyici: geçiş animasyonu (scr_to_load) */
#include "power_service.h"
#include "../drivers/display/co5300_driver.h"
#if NAR_KOMPOZITOR
#include "kompozitor.h"
#endif
#include "../drivers/touch/ft3168_driver.h"
#include "../core/os_tick.h"
#include "../core/os_config.h"
#include "../../include/wear_motion.h"   /* v1.2.1: wake glow path için */

#include <lvgl.h>
#include <string.h>
#include <stdio.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_heap_caps.h>
#include <driver/gpio.h>

static const char* TAG = "UIService";

static SemaphoreHandle_t s_lvgl_mutex = NULL;
static lv_display_t*     s_disp      = NULL;
static lv_indev_t*       s_touch_dev = NULL;

// ─── Swipe tespiti (LVGL gesture sistemi FT3168 ile çalışmadığından) ─────────
// FT3168, her örnek arasında INT pinini kısa süre HIGH yapar.
// Bu yüzden parmak kalkmadan önce debounce süresi bekliyoruz.
//
// Erken tespit (early detection) mantığı:
//   Yatay swipe intent parmak basılıyken tespit edilir. Threshold aşılınca
//   LVGL'ye anında RELEASED gönderilir → item üzerindeki bekleyen CLICKED
//   iptal olur. Yön bilgisi saklanır, parmak kalkınca g_swipe_dir'e uygulanır.
//   Bu sayede menü item'ları üzerinden yapılan swipe gesture'ları tap olarak
//   yanlış algılanmaz.
#define SWIPE_THRESHOLD       24    // px — 2026-12-06: 10 px dokunuşta parmak kaymasını kaydırma sayıyordu (410 px ekran)
#define SWIPE_RATIO           1.2f  // yatay/dikey baskınlık oranı
#define TOP_EDGE_PX_LATE      160   // px — dokunuştan önce okuma 60 ms'den fazla kesildiyse (ilk örnekler kaçtı)
#define TOP_EDGE_PX           64    // px — üstten aşağı jest (CC / bildirim) başlangıç bandı. 2026-12-06: 40 elle tutmuyordu;
                                    // 100 üst göstergelere taştı (göstergeden aşağı kaydırma CC açıyordu). Göstergelerin üstü ~y 47.
                                    // Gerçek parmak ilk örneği `ust dokunus` logundan ayarlanacak.
#define TOUCH_DEBOUNCE_US     12000 // 12ms — INT HIGH'ı gerçek "kalktı" saymak için
#define CC_CLOSE_DRAG_PX       6    // control center açıkken kapatma sürüklemesi eşiği (2026-12-07: aşağı)
#define CC_TOUCH_DEBOUNCE_US  20000 // control center açıkken sahte release filtreleme
/* 2026-12-07 (watchOS 10+): perdeler (kontrol merkezi, bildirim merkezi) kapatma yönünde sürüklenince parmağı izler
 * (CC aşağı, bildirim yukarı; kadranda üstten aşağı çekiş bildirim perdesini açar, o da parmağı izler).
 * Sürükleme mevcut eşiklerde başlar (CC: CC_CLOSE_DRAG_PX, bildirim: 40 px, çekiş: 18 px); bırakınca karar: o yönde
 * SHEET_CLOSE_PX kadar çekildiyse ya da hızlı fiske (SHEET_FLICK_US içinde ≥ SHEET_FLICK_PX) kapanır / açılır,
 * değilse geri yaylanır.
 * Değerler ilk tahmin (Apple sayı vermiyor; ekranın ~%20'si); elle denemeyle ayarlanacak. */
#define SHEET_CLOSE_PX        100
#define SHEET_FLICK_PX         40
#define SHEET_FLICK_US     300000
/* 2026-12-07 (Apple hız kuralı): bırakma anındaki parmak hızı da karar verir ve yaya başlangıç hızı olarak aktarılır.
 * Kapatma (ya da çekerek açma) yönünde ≥ SHEET_FLICK_V px/sn ve en az SHEET_FLICK_PX yol → kapat / aç; ters yönde
 * ≥ SHEET_FLICK_V → yol eşiği geçilmiş olsa da geri yaylan (parmak geri dönmüş). Kontrol Merkezi 2026-12-07'den beri
 * alttan girer: kapatma yönü AŞAĞI. Bildirim Merkezi: kapatma YUKARI, kadranda üstten çekerek açma AŞAĞI. */
#define SHEET_FLICK_V         500

// Erken swipe penceresi: dokunuştan sonraki ilk N ms içinde threshold aşılırsa
// swipe sayılır. Sonrasında parmak "yerleşmiş" sayılır (long-press niyeti) ve
// kapasitif jitter swipe'ı yanlışlıkla tetiklemez. LVGL long-press 350 ms;
// swipe niyeti normalde ilk 200 ms içinde fiziksel olarak threshold'u aşar
// (tipik swipe hızı ≥200 px/sn → 200 ms'de 40 px).
#define SWIPE_EARLY_WINDOW_US 250000  // 250 ms

// ─── Jitter lock (koordinat smoothing) ────────────────────────────────────────
// Kapasitif touch sensörleri (FT3168 dahil) parmak sabit dururken bile sample
// başına 1–5 px tipik gürültü üretir. LVGL'nin iç scroll detection mekanizması
// (lv_indev.c: pointer.vect > scroll_limit ⇒ press_moved=1) bu gürültüyü gerçek
// hareket sanır ve şu sonuçları doğurur:
//   • CLICKED bastırılır → tap'lar bazen "kayboluyor"
//   • LONG_PRESSED tetiklenmez → basılı tutma 1. denemede çalışmaz
//
// Çözüm: parmak son raporlanan ("lock") noktanın JITTER_RADIUS yarıçapındaki
// dairede kaldığı sürece LVGL'ye lock noktasını GÖNDER (raw noktayı değil).
// Böylece pointer.vect = 0 olur ve LVGL parmağı gerçekten sabit görür.
// Sample radius dışına çıkarsa gerçek hareket başlamış demektir → lock yeni
// noktaya taşınır, normal scroll/drag işler.
//
// İç swipe takibi (s_ts_lx/ly) ham koordinatlarla devam eder; smoothing yalnızca
// LVGL'ye gönderilen veriyi etkiler — kendi swipe detection'ımız bozulmaz.
#define JITTER_RADIUS  4    // px — bu dairede lock noktası raporlanır

volatile int8_t g_swipe_dir   = 0;   // 0=yok -1=sol +1=sağ -2=yukarı +2=aşağı
static volatile bool s_swipe_locked = false;
/* 2026-12-05: petek menü açıkken yatay sürükleme her zaman menüye aittir (geri jesti değil). Kilit bayrağı başka
 * yerlerde (kontrol merkezi kapanışı vb.) açılabildiği için ayrı ve sahip uygulamadan okunur. */
extern "C" bool __attribute__((weak)) launcher_owns_hscroll(void) { return false; }


void ui_service_lock_swipe(bool lock) { s_swipe_locked = lock; }
bool ui_service_is_swipe_locked(void)  { return s_swipe_locked; }

static int16_t  s_ts_x0             = -1;   // swipe başlangıcı
/* 2026-12-06: petek menü yatay kaydırmayı kendisi kullanır; geri dönüş Apple'daki gibi yan tuşla
 * ya da KENARDAN (sol/sağ, dokunmatik x ekseni ters olabildiği için ikisi de) kaydırmayla (parmak ilk temasta x < HSWIPE_EDGE_PX). */
#define HSWIPE_EDGE_PX 60   /* 2026-12-08: 44 → 60 (kenardan geri bölgesi dardı, Kartvizit'te "donmuş" sanıldı) */
/* 2026-12-08 kullanıcı: "saat dokunmalara yanlış tepki veriyor, geri kadrana dönüyor" — kayıt: listede dokunurken
 * parmak ~25 px yana kayınca "SWIPE early" → kadrana dönüş / kartvizit. Apple Watch'ta uygulama içinde geri yalnız
 * KENARDAN başlayan kaydırmayla olur. Kadran dışında her ekranda yatay geri/menü hareketi kenardan (44 px) başlamalı;
 * kadranda (menü / kartvizit) her yerden. Geri için üst tuş da var. */
/* 2026-12-09 kullanıcı: "menüden kadrana geçmekte zorlanıyorum" — menüde (petek / liste) kenar şeridi 90 px; başka yerde 60 */
#define HSWIPE_EDGE_MENU_PX 90
static inline bool hswipe_kenardan(void)
{
    const int32_t e = app_manager_current_id() == APP_ID_LAUNCHER ? HSWIPE_EDGE_MENU_PX : HSWIPE_EDGE_PX;
    return s_ts_x0 >= 0 && (s_ts_x0 < e || s_ts_x0 > (int32_t)lv_display_get_horizontal_resolution(NULL) - e);
}
static inline bool hswipe_blocked(void)
{
    if (s_swipe_locked) return true;
    /* 2026-12-09: menüden kadrana yalnız tuşla — menüde yatay kaydırma tamamen menünün (kenar dahil) */
    if (app_manager_current_id() == APP_ID_LAUNCHER) return true;
    if (app_manager_current_id() == APP_ID_WATCHFACE) return false;
    return !hswipe_kenardan();
}
/* 2026-12-06: petekte kenardan "geri" kaydırması daha uzun olmalı (kenardaki simgeye hafif kayarak dokunmak geri
 * sayılıp kadrana dönüyordu). */
#define HSWIPE_EDGE_THRESHOLD 48
/* 2026-12-08 kullanıcı: kadranda dokunurken parmak 36 px kayınca kartvizit açıldı → kadranda menü/kartvizit için
 * bilinçli kaydırma (60 px) gerekir; kenardan geri hareketi 30 px. */
#define HSWIPE_KADRAN_THRESHOLD 60
static inline int hswipe_threshold(void)
{
    if (app_manager_current_id() == APP_ID_WATCHFACE) return HSWIPE_KADRAN_THRESHOLD;
    return launcher_owns_hscroll() ? HSWIPE_EDGE_THRESHOLD : SWIPE_THRESHOLD + 6;
}
static int16_t  s_ts_y0             = -1;
static int32_t  s_ts_down_gap_ms    = 0;    // dokunuş başında bir önceki okumadan geçen süre
static int64_t  s_prev_read_us      = 0;    // bir önceki touch_read_cb çağrısı
static inline int top_edge_px(void) { return s_ts_down_gap_ms > 60 ? TOP_EDGE_PX_LATE : TOP_EDGE_PX; }
static int16_t  s_ts_lx             = -1;   // son bilinen ham konum (swipe detection için)
static float    s_atil_vx = 0.0f, s_atil_vy = 0.0f;   /* 2026-12-08: son gerçek hareketin hızı (atılma) */
static int64_t  s_atil_us = 0;
static int64_t  s_atil_ornek_us = 0;
static int16_t  s_ts_ly             = -1;
static int16_t  s_lock_x            = -1;   // LVGL'ye gönderilen smoothed konum
static int16_t  s_lock_y            = -1;
static bool     s_ts_down           = false;
/* Session 33 (C6 Session 17 portu): bu dokunuşta parmağın başlangıç noktasından
 * en fazla ne kadar uzaklaştığı (HAM koordinat). LVGL'ye yumuşatılmış/kilitli
 * koordinat gönderdiğimiz için LVGL'nin kendi "press_moved" ölçümü gerçek
 * hareketi olduğundan az görüyor → kaydırırken tıklama sayılabiliyordu. */
static int16_t  s_ts_travel_max     = 0;
/* Son gerçek "parmak kalktı" anı. Kaydırırken dokunmatik kısa süre "parmak yok"
 * raporlayınca dokunuş PARÇALANIYOR; yeni parça sapmayı sıfırdan sayıp tıklama
 * gibi görünüyordu. 250 ms içinde gelen yeni dokunuş, öncekinin devamı sayılır. */
static int64_t  s_ts_up_us          = 0;
/* Kaydırılabilir kaplar LV_EVENT_SCROLL'da ui_service_note_scroll() çağırır;
 * tıklama işleyicileri "az önce kaydırıldı mı" diye bakar. */
static int64_t  s_last_scroll_us    = 0;
static int64_t  s_ts_last_us        = 0;    // son "pressed" zamanı (µs)
static int64_t  s_ts_down_us        = 0;    // touchdown anı (erken swipe penceresi için)
static bool     s_swipe_early       = false; // parmak basılıyken yatay swipe algılandı
static int8_t   s_swipe_early_dir   = 0;    // erken tespit edilen yön
static bool     s_cc_opened_in_gesture = false; // bu dokunuşta CC'yi açtık → aynı jestte kapatma
static bool     s_notif_in_gesture = false;     // bu dokunuşta bildirimleri açtık / CC'yi kapattık → parmak kalkana kadar yut
static int64_t  s_swallow_last_us  = 0;
static bool     s_owner_banner     = false;   /* dokunuş bildirim bandında başladı: kaydırma uygulamaya gitmez */
static int8_t   s_sheet_drag       = 0;       /* 2026-12-07: 1 = kontrol merkezi, 2 = bildirim perdesi parmakla sürükleniyor,
                                                 3 = bildirim perdesi kadranda üstten aşağı çekiliyor (açılış) */
static float    s_sheet_v          = 0.0f;    /* 2026-12-07: perde sürüklemesinde parmağın dikey hızı (px/sn, + aşağı) */
static int16_t  s_sheet_vy         = 0;
static int64_t  s_sheet_vt         = 0;

/* Perde sürüklemesi başlar: hız ölçümü sıfırlanır. */
static void sheet_drag_begin(int8_t kind, int16_t y, int64_t now_us)
{
    s_sheet_drag = kind;
    s_sheet_v = 0.0f; s_sheet_vy = y; s_sheet_vt = now_us;
}
/* Her örnekte: kısa pencereli hız (en az 4 ms arayla, yumuşatılmış). Parmak durursa hız 0'a iner. */
static void sheet_drag_sample(int16_t y, int64_t now_us)
{
    const int64_t dt = now_us - s_sheet_vt;
    if (dt < 4000) return;
    const float v = (float)(y - s_sheet_vy) * 1e6f / (float)dt;
    s_sheet_v = 0.5f * v + 0.5f * s_sheet_v;
    s_sheet_vy = y; s_sheet_vt = now_us;
}

/* 2026-12-07 teşhis ([beat]): yalnız ölçüm, dokunma kararlarına girmez (bkz. ui_service_take_diag) */
static int32_t  s_diag_rgap_ms = 0, s_diag_dgap_ms = 0;
static uint32_t s_diag_prs = 0, s_diag_clk = 0, s_diag_lng = 0;
static int64_t  s_diag_wake_us = 0;       /* uyandırma çerçevesi anı (ekran açıldı) */
static bool     s_diag_wake_first = false; /* uyanıştan sonraki ilk kare henüz bitmedi */
static int32_t  s_diag_wff_ms = -1;
static uint32_t s_diag_wslow = 0;

// ─── Touch input callback (FT3168 → LVGL) ────────────────────────────────────
//
// FT3168 davranışı:
//   - Parmak basılıyken INT LOW, her ~10ms'de kısa süre HIGH (sample arası)
//   - Parmak kalkınca INT kalıcı HIGH
//
// Kritik sorun: INT geçici HIGH olduğunda data->state = RELEASED göndermek
//   LVGL'nin scroll state'ini kırar. LVGL sürekli PRESSED görmeden scroll başlatamaz.
//
// Çözüm: s_ts_down true iken INT HIGH → debounce dolmamışsa PRESSED (son koordinat)
//          Yalnızca debounce süresi geçince gerçek RELEASED gönderilir.

/* ── Sentetik dokunuş (komut servisi `tap` / `drag`) ────────────────────────
 * C6'dan port (Session 9). touch_read_cb'nin EN BAŞINDA gerçek dokunmatik
 * yolunu tamamen baypas eder → otonom UI testi gerçek tık gibi işlenir. */
static volatile int32_t s_syn_x = 0, s_syn_y = 0;       /* başlangıç / tap noktası */
static volatile int32_t s_syn_x1 = 0, s_syn_y1 = 0;     /* drag bitiş noktası */
static volatile int64_t s_syn_start_us = 0;
static volatile int64_t s_syn_until_us = 0;             /* 0 = aktif sentetik yok */
static volatile bool    s_syn_is_drag  = false;

bool ui_service_swipe_in_gesture(void)
{
    return s_swipe_early || g_swipe_dir != 0;
}

void ui_service_inject_tap(int32_t x, int32_t y, uint32_t hold_ms)
{
    s_syn_x = x; s_syn_y = y; s_syn_x1 = x; s_syn_y1 = y;
    s_syn_is_drag  = false;
    s_syn_start_us = esp_timer_get_time();
    s_syn_until_us = s_syn_start_us + (int64_t)hold_ms * 1000;
}

void ui_service_inject_drag(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                            uint32_t dur_ms)
{
    s_syn_x = x0; s_syn_y = y0; s_syn_x1 = x1; s_syn_y1 = y1;
    s_syn_is_drag  = true;
    s_syn_start_us = esp_timer_get_time();
    s_syn_until_us = s_syn_start_us + (int64_t)dur_ms * 1000;
}

/* ── 2026-12-07 dokunma örnekleyici ─────────────────────────────────────────────
 * Sorun: dokunmatik yalnız lv_timer_handler içinde okunuyordu. Bir kare 70-130 ms sürünce (kadran seçici, geçiş)
 * iki okuma arasında başlayıp biten kısa dokunuş (80-120 ms, gerçek parmakta olağan) hiç görülmüyordu; dokunma
 * testinde seçici açık kaldı, 105 adım zincirleme düştü. Çözüm: ayrı görev ekran açıkken her 8 ms okur, örnekleri
 * sıraya koyar; touch_read_cb sırayı continue_reading ile tek turda boşaltır. Süzgeç / eşik mantığı değişmedi,
 * yalnız "şimdi" artık örneğin zamanı. Ekran kapalıyken görev bildirim bekler (periyodik uyanma yok, güç 0). */
#define TS_RING        64
#define TS_PERIOD_MS   8
#define TS_ONAY_N      3   /* 2026-12-10: hayalet dokunuş süzgeci (art arda örnek) */
#define TS_ONAY_USB    5   /* 2026-12-10: USB / şarj takılıyken (şarj gürültüsü) */
#define TS_SICRAMA_PX  80  /* 2026-12-10: USB'de örnekler arası azami konum sıçraması (|dx|+|dy|) */
typedef struct { int64_t t; int16_t x, y; bool p; } ts_sample_t;
static ts_sample_t       s_ts_ring[TS_RING];
static uint32_t          s_ts_wr = 0, s_ts_rd = 0;   /* s_ts_mux altında */
static portMUX_TYPE      s_ts_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t      s_ts_task = NULL;
static volatile bool     s_ts_sleeping = true;
static bool    s_cur_pressed = false;
static int32_t s_cur_x = 0, s_cur_y = 0;
static int64_t s_cur_t_us = 0;
static uint32_t          s_ts_dropped = 0;

static bool ts_read_now(ts_sample_t* s)
{
    s->t = esp_timer_get_time();
    if (s_syn_until_us) {
        int32_t px = s_syn_x, py = s_syn_y;
        if (s_syn_is_drag) {
            int64_t span = s_syn_until_us - s_syn_start_us, el = s->t - s_syn_start_us;
            if (el < 0) el = 0;
            if (el > span) el = span;
            if (span > 0) { px = s_syn_x + (int32_t)((s_syn_x1 - s_syn_x) * el / span);
                            py = s_syn_y + (int32_t)((s_syn_y1 - s_syn_y) * el / span); }
        }
        if (s->t < s_syn_until_us) { s->p = true; s->x = (int16_t)px; s->y = (int16_t)py; return true; }
        s_syn_until_us = 0;
    }
    ft3168_point_t pt;
    s->p = (ft3168_read(&pt) == ESP_OK) && pt.pressed;
    /* 2026-12-10 kullanıcı (27:8c): "statikten çok etkileniyor, dokunmadan hareket ettirebiliyorum". Ham iz (`ui iz`):
     * yaklaşan elde aynı noktada 8 ms'lik (2 örnek) kesik darbeler; gerçek parmak sürekli görünür. Dokunuş ancak art
     * arda TS_ONAY_N örnekte basılıysa kabul edilir (kullanıcı kararı: her zaman açık). Bedel: basışta ~16 ms gecikme.
     * Sürekli hayalet bölümleri (yonga basınç / alan vermiyor) bu süzgeç ayıramaz: kalıcı çözüm modül üreticisinin
     * CST820 eşiği (bkz. ESD notu). Bırakış gecikmez. */
    /* 2026-12-10 (kullanıcı: "USB takılıyken evet yapıyor, takılı değilken titreme / oynama olmuyor"): kök neden şarj
     * cihazının ortak mod gürültüsü. USB / şarj takılıyken daha sıkı: art arda TS_ONAY_USB örnek ve örnekler arası
     * TS_SICRAMA_PX'ten büyük konum sıçraması reddedilir (gürültü dokunuşları noktadan noktaya atlar; gerçek parmak 8 ms'de
     * hızlı atılmada bile ~40 px'i geçmez). Pilde yalnız TS_ONAY_N (değişmez). */
    static uint8_t s_onay = 0;
    static int16_t s_ox = -1, s_oy = -1;
    const bool usb = power_service_ext_power();
    const uint8_t gerek = usb ? TS_ONAY_USB : TS_ONAY_N;
    if (s->p) {
        if (usb && s_ox >= 0 && (LV_ABS((int)pt.x - s_ox) + LV_ABS((int)pt.y - s_oy)) > TS_SICRAMA_PX) s_onay = 0;
        s_ox = (int16_t)pt.x; s_oy = (int16_t)pt.y;
        if (s_onay < 255) s_onay++;
        if (s_onay < gerek) s->p = false;
    } else { s_onay = 0; s_ox = s_oy = -1; }
    s->x = s->p ? (int16_t)pt.x : 0; s->y = s->p ? (int16_t)pt.y : 0;
    return true;
}

static void ts_push(const ts_sample_t* s)
{
    taskENTER_CRITICAL(&s_ts_mux);
    if (s_ts_wr - s_ts_rd >= TS_RING) { s_ts_rd++; s_ts_dropped++; }   /* dolu: en eskiyi at */
    s_ts_ring[s_ts_wr % TS_RING] = *s; s_ts_wr++;
    taskEXIT_CRITICAL(&s_ts_mux);
}

static bool ts_pop(ts_sample_t* s)
{
    bool ok = false;
    taskENTER_CRITICAL(&s_ts_mux);
    if (s_ts_rd != s_ts_wr) { *s = s_ts_ring[s_ts_rd % TS_RING]; s_ts_rd++; ok = true; }
    taskEXIT_CRITICAL(&s_ts_mux);
    return ok;
}

/* ─── USB hayalet dokunuş sınıflandırıcı (2026-12-10) ──────────────────────────────────────────────────────────
 * Kullanıcı: hayalet dokunuş yalnız USB / şarj takılıyken. 27:8c canlı dinleme (44 dokunuş, `ui iz`): iki imza —
 * (1) x ≈ 329-330'da sabit kalıp yalnız y'de ilerleyen "sütun" dokunuşları (şarj gürültüsü tek sütun elektrotuna
 * biniyor), (2) sağ altta (364-365, 465-468) aynı noktada tekrar eden hareketsiz dokunuşlar. Gerçek parmak düz
 * kaydırmada bile x'te oynar (kayıtlı gerçek kaydırma: 196 px y'de 22 px x).
 * USB'deyken her dokunuş en çok HY_BEKLE_N örnek (~200 ms) bekletilip sınıflandırılır:
 *  - x ilk noktadan > HY_X_PX oynarsa → gerçek: bekleyenler hemen LVGL'e (gecikme yalnız ilk birkaç örnek).
 *  - x kilitli (≤ HY_X_PX) ve y'de ≥ HY_Y_PX ilerlerse → sütun gürültüsü: atılır (LVGL hiç basış görmez → hayalet tık yok).
 *  - hareketsiz bırakılırsa → tık: iletilir; ama son HY_SICAK_US'de aynı noktada (±HY_X_PX) HY_SICAK_N kez olduysa
 *    sıcak nokta: atılır.
 *  - süre dolup hâlâ hareketsizse (basılı tutma) → sıcak noktada değilse iletilir.
 * Pilde hiç çalışmaz. Eşikler BİZİM, yalnız 27:8c kaydından; sayaçlar `ui iz` başlığında. */
/* 2026-12-10 (aynı gün) GERİ ALINDI: kullanıcı şarjdayken saati kullanınca 25 dk'da 50 gerçek dokunuş atıldı (sütun 31,
 * nokta 19): aynı düğmeye 3. dokunuş "sıcak nokta", düz dikey kaydırmanın başı "sütun" sayıldı → Wi-Fi kapatılamadı,
 * Konum > Mode'a girilemedi. Gerçek kullanımda ayırt edilemiyor; sınıflandırıcı kapalı (HY_ETKIN 0). USB'de yalnız
 * 5 örnek + sıçrama süzgeci kalır. Kalıcı çözüm donanım (VBUS ortak mod süzgeci / topraklama). */
#define HY_ETKIN     0
#define HY_BEKLE_N   25
#define HY_X_PX      3
#define HY_Y_PX      15
#define HY_SICAK_N   2          /* önceki hareketsiz dokunuş sayısı (bu = 3.) */
#define HY_SICAK_US  (30LL * 1000000)
static ts_sample_t s_hy_bek[HY_BEKLE_N];
static int         s_hy_n = 0, s_hy_dur = 0;   /* 0 boşta, 1 bekliyor, 2 geçir, 3 at */
static int16_t     s_hy_x0 = 0, s_hy_y0 = 0, s_hy_ymax = 0;
static struct { int16_t x, y; int64_t t; } s_hy_sicak[16];
static int         s_hy_si = 0;
static uint32_t    s_hy_sutun = 0, s_hy_nokta = 0, s_hy_gecen = 0;
static bool hy_sicak_mi(int16_t x, int16_t y, int64_t now)
{
    int n = 0;
    for (auto& h : s_hy_sicak)
        if (h.t && now - h.t < HY_SICAK_US && LV_ABS(h.x - x) <= HY_X_PX && LV_ABS(h.y - y) <= HY_X_PX) n++;
    return n >= HY_SICAK_N;
}
/* 2026-12-10 (2. tur, aynı kayıt): x ≈ 330'da farklı y'lerde kısa hareketsiz hayaletler. Aynı sütunda (±2 px) son
 * HY_SICAK_US içinde ≥ HY_SICAK_N hareketsiz dokunuş → sütun sıcak; o sütundaki hareketsiz kısa dokunuşlar atılır. */
static bool hy_sutun_sicak_mi(int16_t x, int64_t now)
{
    int n = 0;
    for (auto& h : s_hy_sicak)
        if (h.t && now - h.t < HY_SICAK_US && LV_ABS(h.x - x) <= 2) n++;
    return n >= HY_SICAK_N;
}
static void hy_sicak_ekle(int16_t x, int16_t y, int64_t now)
{
    s_hy_sicak[s_hy_si] = { x, y, now }; s_hy_si = (s_hy_si + 1) % 16;
}
static void hy_bosalt(void) { for (int i = 0; i < s_hy_n; i++) ts_push(&s_hy_bek[i]); s_hy_n = 0; }
/* örneği süzgeçten geçir; LVGL'e gidecekleri ts_push ile sıraya koyar */
static void hy_isle(const ts_sample_t* s)
{
    static bool last_p = false;
    const bool usb = HY_ETKIN && power_service_ext_power();
    if (!usb && s_hy_dur == 0) {                        /* pil (ya da sınıflandırıcı kapalı): eski yol */
        if (s->p || last_p) ts_push(s);
        last_p = s->p;
        return;
    }
    if (s->p) {
        if (s_hy_dur == 0) {
            s_hy_dur = 1; s_hy_n = 0; s_hy_x0 = s->x; s_hy_y0 = s->y; s_hy_ymax = 0;
            /* 2026-12-10 (2. tur): gürültü noktasından (365,466) başlayıp elin konumuna kayan hayaletler. Gerçek parmak
             * sıcak noktadan başlamaz: böyle başlayan dokunuş baştan sona atılır. */
            if (hy_sicak_mi(s->x, s->y, s->t)) { s_hy_dur = 3; s_hy_nokta++; }
        }
        if (s_hy_dur == 1) {
            if (s_hy_n < HY_BEKLE_N) s_hy_bek[s_hy_n++] = *s;
            const int dx = LV_ABS(s->x - s_hy_x0), dy = LV_ABS(s->y - s_hy_y0);
            if (dy > s_hy_ymax) s_hy_ymax = (int16_t)dy;
            if (dx > HY_X_PX) { s_hy_dur = 2; s_hy_gecen++; hy_bosalt(); }
            else if (s_hy_ymax >= HY_Y_PX) { s_hy_dur = 3; s_hy_sutun++; s_hy_n = 0; }
            else if (s_hy_n >= HY_BEKLE_N) {
                if (hy_sicak_mi(s_hy_x0, s_hy_y0, s->t) || hy_sutun_sicak_mi(s_hy_x0, s->t)) { s_hy_dur = 3; s_hy_nokta++; s_hy_n = 0; }
                else { s_hy_dur = 2; s_hy_gecen++; hy_bosalt(); }
            }
        } else if (s_hy_dur == 2) ts_push(s);
        last_p = true;
        return;
    }
    /* bırakış */
    if (s_hy_dur == 1) {                                 /* hareketsiz kısa dokunuş: tık mı sıcak nokta mı */
        const bool sicak = hy_sicak_mi(s_hy_x0, s_hy_y0, s->t) || hy_sutun_sicak_mi(s_hy_x0, s->t);
        hy_sicak_ekle(s_hy_x0, s_hy_y0, s->t);
        if (sicak) { s_hy_nokta++; s_hy_n = 0; }
        else { s_hy_gecen++; hy_bosalt(); ts_push(s); }
    } else if (s_hy_dur == 2) ts_push(s);
    else if (last_p && s_hy_dur == 0) ts_push(s);
    s_hy_dur = 0; s_hy_n = 0;
    last_p = false;
}

static void ts_task(void*)
{
    for (;;) {
        if (power_service_get_state() == POWER_STATE_DISPLAY_OFF) {
            s_ts_sleeping = true;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* touch_read_cb ekran açıkken uyandırır */
            s_ts_sleeping = false;
            continue;
        }
        ts_sample_t s;
        if (ts_read_now(&s)) hy_isle(&s);   /* yalnız durum değişimi ya da basılıyken sıraya (USB'de hayalet süzgeci) */
        vTaskDelay(pdMS_TO_TICKS(TS_PERIOD_MS));
    }
}

static void touch_process(lv_indev_t* indev, lv_indev_data_t* data);

/* ─── süzülme (2026-12-08) ─────────────────────────────────────────────────────
 * Bırakınca içerik hız v0 (px/ms) ile kayar, hız üstel azalır: konum(t) = v0·τ·(1 − e^(−t/τ)), τ = 400 ms. Kenara
 * değince durur. lv_anim olarak çalışır (değer = geçen ms): nesnede animasyon var → kompozitör "kaydırma sürüyor"
 * görür. Yeni dokunuş durdurur. */
#define SUZ_TAU_MS   400.0f
#define SUZ_MIN_V    0.05f    /* px/ms: altında süzülme yok */
static lv_obj_t* s_suz_obj = NULL;
static float     s_suz_vx = 0, s_suz_vy = 0;
static int32_t   s_suz_x = 0, s_suz_y = 0;    /* uygulanan toplam */
static void suz_exec(void* var, int32_t ms)
{
    lv_obj_t* o = (lv_obj_t*)var;
    const float k = SUZ_TAU_MS * (1.0f - expf(-(float)ms / SUZ_TAU_MS));
    const int32_t hx = (int32_t)(s_suz_vx * k), hy = (int32_t)(s_suz_vy * k);
    const int32_t dx = hx - s_suz_x, dy = hy - s_suz_y;
    if (!dx && !dy) return;
    /* sınır: içerik aşağı/sağa kayarken üst/sol payı, yukarı/sola kayarken alt/sağ payı kadar (ham kaydırma:
     * SCROLL_BEGIN/END göndermez — lv_obj_scroll_by her adımda yolluyor, kompozitör her karede kapanıyordu) */
    int32_t mx = dx, my = dy;
    const int32_t st = lv_obj_get_scroll_top(o), sb = lv_obj_get_scroll_bottom(o);
    const int32_t sl = lv_obj_get_scroll_left(o), sr = lv_obj_get_scroll_right(o);
    if (my > 0 && my > st) my = st > 0 ? st : 0;
    if (my < 0 && -my > sb) my = sb > 0 ? -sb : 0;
    if (mx > 0 && mx > sl) mx = sl > 0 ? sl : 0;
    if (mx < 0 && -mx > sr) mx = sr > 0 ? -sr : 0;
    if (mx || my) lv_obj_scroll_by_raw(o, mx, my);
    s_suz_x = hx; s_suz_y = hy;
    if (mx != dx || my != dy) {
        ESP_LOGD(TAG, "suzulme kenarda durdu: %ld ms, toplam (%ld,%ld)", (long)ms, (long)hx, (long)hy);
        s_suz_vx = s_suz_vy = 0;
        lv_anim_delete(o, suz_exec);
    }
}
static void suz_bitti(lv_anim_t* a)
{
    lv_obj_t* o = (lv_obj_t*)a->var;
    ESP_LOGD(TAG, "suzulme bitti: toplam (%ld,%ld)", (long)s_suz_x, (long)s_suz_y);
    if (o == s_suz_obj) s_suz_obj = NULL;
    lv_obj_send_event(o, LV_EVENT_SCROLL_END, NULL);
}
#if NAR_SADECE_SURUKLE
/* 2026-12-11 kullanıcı: "yay olayını iptal et". LVGL her nesneyi SCROLL_ELASTIC ile yaratır (kenarda yarı hızla esner,
 * bırakınca geri yaylanır). Dokunuşta parmağın altındaki nesne ve tüm ataları (kaydırıcı her zaman bunlardan biri)
 * esnemesiz yapılır: içerik kenarda durur. Üst katman (Kontrol Merkezi, bildirim) önce aranır. */
static void elastik_kaldir(int32_t x, int32_t y)
{
    lv_point_t p = { x, y };
    lv_obj_t* hit = lv_indev_search_obj(lv_layer_top(), &p);
    if (!hit) hit = lv_indev_search_obj(lv_screen_active(), &p);
    for (lv_obj_t* o = hit; o; o = lv_obj_get_parent(o))
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_SCROLL_ELASTIC)) lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLL_ELASTIC);
}
#endif
void ui_suzulme_durdur(void)
{
    if (s_suz_obj) { lv_obj_t* o = s_suz_obj; s_suz_obj = NULL; lv_anim_delete(o, suz_exec); }
}
void ui_suzulme_baslat(lv_obj_t* obj, float vx, float vy)
{
    ui_suzulme_durdur();
    const float v = sqrtf(vx * vx + vy * vy);
    if (!obj || v < SUZ_MIN_V) return;
    if (v > 4.0f) { vx = vx * 4.0f / v; vy = vy * 4.0f / v; }   /* üst sınır 4 px/ms (6'da karede ~100 px sıçrıyordu) */
    s_suz_obj = obj; s_suz_vx = vx; s_suz_vy = vy; s_suz_x = s_suz_y = 0;
    /* hız 0,02 px/ms'ye inene dek */
    const float vv = v > 4.0f ? 4.0f : v;
    int32_t sure = (int32_t)(SUZ_TAU_MS * logf(vv / 0.02f));
    if (sure < 100) sure = 100;
    if (sure > 4000) sure = 4000;
    lv_anim_t a; lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, suz_exec);
    lv_anim_set_values(&a, 0, sure);
    lv_anim_set_duration(&a, (uint32_t)sure);
    lv_anim_set_path_cb(&a, lv_anim_path_linear);
    lv_anim_set_completed_cb(&a, suz_bitti);
    lv_anim_start(&a);
    ESP_LOGD(TAG, "suzulme: v=(%.2f,%.2f) px/ms sure=%ld ms", (double)vx, (double)vy, (long)sure);
}

/* 2026-12-10 teshis (25:74, liste parmak kalkinca geri kaciyor): son 256 ham dokunma ornegi. Davranisi degistirmez. */
typedef struct { uint32_t t_ms; int16_t x, y; uint8_t p; } tiz_t;
static tiz_t    s_tiz[256];
static uint16_t s_tiz_n = 0;
void ui_service_touch_trace_dump(void (*emit)(const char*))
{
    char l[96];
    const uint16_t n = s_tiz_n, adet = n < 256 ? n : 256;
    snprintf(l, sizeof l, "[iz] %u ornek (son %u) | usb hayalet: sutun %lu, nokta %lu atildi, %lu gecti", (unsigned)n, (unsigned)adet,
             (unsigned long)s_hy_sutun, (unsigned long)s_hy_nokta, (unsigned long)s_hy_gecen); emit(l);
    uint32_t t0 = 0;
    for (uint16_t k = 0; k < adet; k++) {
        const tiz_t& e = s_tiz[(uint16_t)(n - adet + k) & 255];
        if (!k) t0 = e.t_ms;
        snprintf(l, sizeof l, "[iz] +%5lu ms p=%u x=%d y=%d", (unsigned long)(e.t_ms - t0), e.p, e.x, e.y); emit(l);
    }
    s_tiz_n = 0;
}

static void touch_read_cb(lv_indev_t* indev, lv_indev_data_t* data)
{
    ts_sample_t s;
    const bool display_off = power_service_get_state() == POWER_STATE_DISPLAY_OFF;
    if (display_off || !s_ts_task || s_ts_sleeping) {
        /* ekran kapalı (uyandırma yolu) ya da örnekleyici henüz uyanmadı: eski doğrudan okuma */
        taskENTER_CRITICAL(&s_ts_mux); s_ts_rd = s_ts_wr; taskEXIT_CRITICAL(&s_ts_mux);
        ts_read_now(&s);
        if (!display_off && s_ts_task) xTaskNotifyGive(s_ts_task);
    } else if (!ts_pop(&s)) {
        /* sıra boş: parmak durumu değişmedi; son durumu şimdiki zamanla tekrarla */
        s.t = esp_timer_get_time(); s.p = s_cur_pressed; s.x = (int16_t)s_cur_x; s.y = (int16_t)s_cur_y;
    }
    s_cur_pressed = s.p; s_cur_x = s.x; s_cur_y = s.y; s_cur_t_us = s.t;
    {   /* teshis izi: yalniz durum degisince ya da basiliyken kaydet */
        static bool onceki = false;
        if (s.p || onceki) { tiz_t& e = s_tiz[s_tiz_n & 255]; e.t_ms = (uint32_t)(s.t / 1000); e.x = s.x; e.y = s.y; e.p = s.p; s_tiz_n++; }
        onceki = s.p;
    }
    touch_process(indev, data);
    taskENTER_CRITICAL(&s_ts_mux);
    data->continue_reading = (s_ts_rd != s_ts_wr);
    taskEXIT_CRITICAL(&s_ts_mux);
}

static void touch_process(lv_indev_t* indev, lv_indev_data_t* data)
{
    /* 2026-12-07: örnek artık touch_sampler'dan gelir (s_cur_*); sentetik dokunuş da örnekleyicide okunur. */
    const bool    syn_live = false;
    const int32_t syn_px = 0, syn_py = 0;
    (void)syn_px; (void)syn_py;
    bool int_active = s_cur_pressed;
    int64_t now_us  = s_cur_t_us;
    const int64_t prev_read_us = s_prev_read_us; s_prev_read_us = now_us;   /* 2026-12-06: okuma arası (üst bant) */
    if (prev_read_us) {   /* 2026-12-07 teşhis: yalnız ölçüm */
        const int32_t g = (int32_t)((now_us - prev_read_us) / 1000);
        if (g < 2000 && g > s_diag_rgap_ms) s_diag_rgap_ms = g;
    }
    power_state_t pwr_state = power_service_get_state();

    // ── Display KAPALI iken (SLPIN) ilk dokunuş = sadece uyandır ─────────────
    // Display SLPIN'deyken FT3168'in I2C'den geçerli koordinat dönmesi ilk
    // örnekleme döngüsünden sonra olur; o nedenle ilk tap'ta pt.pressed=false
    // gelebilir → wake hiç tetiklenmez ve kullanıcı iki kez dokunmak zorunda
    // kalır. Çözüm: DISPLAY_OFF iken sadece INT pininin LOW olması wake
    // sinyali olarak kabul edilir, koordinat okuma beklenmez. O tap LVGL'ye
    // iletilmez (Apple Watch davranışı: kapalı ekrandan ilk tap sadece uyandırır).
    //
    // NOT: Daha önce 30 ms continuous-LOW hold-time guard eklenmişti, ama
    // FT3168 gerçek dokunuş sırasında INT'i her ~10 ms'de kısa süre HIGH
    // yapar (sample arası — bkz comment block aşağıda). Bu davranış 30 ms
    // continuous-LOW şartını imkansız kılıyordu → gerçek tap'ler ekrana
    // ulaşmıyordu. Spurious wake'in asıl kaynağı deep sleep EXT1'di
    // (GPIO 10 donanım sorunu, axp2101_driver.cpp'de mask'tan çıkarıldı);
    // bu guard'ın artık bir görevi yok. Tek INT-LOW örneği wake için yeterli.
    if (pwr_state == POWER_STATE_DISPLAY_OFF) {
        /* 2026-05-12: DISPLAY_OFF'tan touch ile uyanmada FT3168'in
         * touch_count register'ını oku → gerçekten parmak var mı doğrula.
         * Eski davranış: tek INT LOW okuması yetiyordu → USB kablosundan
         * capacitive coupling phantom INT'leri (kullanıcı raporu 2026-05-12
         * "ekran her ~60sn'de kendi kendine açılıyor") saati uyandırıyordu.
         * Yeni: INT fire etse bile FT3168 "parmak yok" diyorsa ignore. */
        if (int_active) {
            ft3168_point_t p;
            if (ft3168_read(&p) == ESP_OK && p.pressed) {
                /* Gerçek parmak teması — uyan. */
                power_service_user_activity(POWER_WAKE_SRC_TOUCH_OFF);
                s_ts_down              = false;
                s_swipe_early          = false;
                s_swipe_early_dir      = 0;
                s_cc_opened_in_gesture = false;
                s_sheet_drag           = 0;
                s_ts_x0 = s_ts_y0 = -1;
                s_lock_x = s_lock_y    = -1;
            }
            /* p.pressed=false → spurious INT, ignore et, ekran kapalı kalsın */
        }
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    // ── DIM iken ekran GÖRÜNÜR (sadece parlaklık %15) ────────────────────────
    // FT3168 normal çalışır, koordinatlar geçerli → tap'ı YUTMA, parlaklığı
    // geri yükle ama dokunuşu LVGL'ye iletmeye DEVAM ET. Önceki davranış
    // (state != ACTIVE iken hep yut) kullanıcıya "bazen ilk dokunuşu algılamıyor"
    // hissi veriyordu — 8 sn idle'dan sonra ekrana bakıp tap atınca tap kayboluyordu.
    // Apple Watch'da da dim ekrandan doğrudan widget'a basabilirsin.
    if (int_active && pwr_state == POWER_STATE_DIM) {
        power_service_user_activity(POWER_WAKE_SRC_TOUCH_DIM);   // brightness 40 → 255, state → ACTIVE
        // RETURN ETME — touch akışı aşağıda normal işlesin.
    }

    // ── Parmak YOK veya debounce bölgesi ─────────────────────────────────────
    if (!int_active && s_sheet_drag) {
        /* 2026-12-07: perde sürüklemesi bitti (parmak gerçekten kalkınca): kapat ya da geri yayla */
        if ((now_us - s_ts_last_us) >= (int64_t)TOUCH_DEBOUNCE_US) {
            const int dy = (s_ts_y0 >= 0) ? (int)s_ts_ly - s_ts_y0 : 0;
            /* yön: CC (1) ve çekerek açma (3) aşağı, bildirim kapatma (2) yukarı; d ve v o yönde pozitif */
            const int   yon = (s_sheet_drag == 2) ? -1 : 1;
            const int   d   = dy * yon;
            const float vy  = (s_ts_last_us - s_sheet_vt) > 80000 ? 0.0f : s_sheet_v;   /* son örnek eskiyse durmuş */
            const float v   = vy * (float)yon;
            const bool flick = d >= SHEET_FLICK_PX &&
                               ((s_ts_last_us - s_ts_down_us) <= SHEET_FLICK_US || v >= (float)SHEET_FLICK_V);
            const bool close = (d >= SHEET_CLOSE_PX || flick) && v > -(float)SHEET_FLICK_V;
            static const char* const ad[] = { "?", "CC", "bildirim", "bildirim-cekis" };
            ESP_LOGI(TAG, "perde birakildi: %s dy=%d v=%d %s", ad[s_sheet_drag & 3], dy, (int)vy,
                     close ? (s_sheet_drag == 3 ? "ac" : "kapat") : "geri");
            if (s_sheet_drag == 1) control_center_drag_end(close, (int)vy);
#if defined(NOTIF_SHEET) && NOTIF_SHEET
            else if (s_sheet_drag == 2) notif_center_drag_end(close, (int)vy);
            else if (s_sheet_drag == 3) notif_center_pull_end(close, (int)vy);
#endif
            s_sheet_drag = 0;
            s_ts_down = false; s_swipe_early = false; s_swipe_early_dir = 0;
            s_cc_opened_in_gesture = false; s_notif_in_gesture = false; s_owner_banner = false;
            s_ts_up_us = now_us;
            s_ts_x0 = s_ts_y0 = -1; s_lock_x = s_lock_y = -1;
            g_swipe_dir = 0;
        }
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    if (!int_active && s_notif_in_gesture) {
        /* yutulan jest: parmak gerçekten kalkınca (debounce) serbest bırak, hiçbir kaydırma üretme */
        if ((now_us - s_swallow_last_us) >= (int64_t)TOUCH_DEBOUNCE_US) {
            s_notif_in_gesture = false;
            s_ts_down = false; s_swipe_early = false; s_swipe_early_dir = 0;
            s_ts_x0 = s_ts_y0 = -1; s_lock_x = s_lock_y = -1;
            g_swipe_dir = 0;
        }
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    if (!int_active) {
        if (s_ts_down) {
            // Güvenlik: 3 saniye boyunca INT hiç LOW olmadıysa state'i sıfırla
            if ((now_us - s_ts_last_us) >= 3000000) {
                s_ts_down              = false;
                s_swipe_early          = false;
                s_swipe_early_dir      = 0;
                s_cc_opened_in_gesture = false;
                s_sheet_drag           = 0;
                s_ts_x0 = s_ts_y0 = -1;
                s_lock_x = s_lock_y    = -1;
                ESP_LOGW(TAG, "Touch state reset (stuck)");
                data->state = LV_INDEV_STATE_RELEASED;
                return;
            }

            uint32_t debounce_us = control_center_is_open() ? CC_TOUCH_DEBOUNCE_US : TOUCH_DEBOUNCE_US;
            bool debounced = (now_us - s_ts_last_us) >= (int64_t)debounce_us;

            if (!debounced) {
                // FT3168'in geçici HIGH'ı — parmak hâlâ ekranda.
                // LVGL'ye smoothed (lock) koordinatla PRESSED gönder → scroll sürekliliği
                // korunur ve LVGL bu örnekte 0-vect görür (jitter yok).
                if (s_lock_x >= 0) {
                    data->state   = LV_INDEV_STATE_PRESSED;
                    data->point.x = s_lock_x;
                    data->point.y = s_lock_y;
                } else if (s_ts_lx >= 0) {
                    data->state   = LV_INDEV_STATE_PRESSED;
                    data->point.x = s_ts_lx;
                    data->point.y = s_ts_ly;
                } else {
                    data->state = LV_INDEV_STATE_RELEASED;
                }
                return;
            }

            // Debounce geçti → parmak gerçekten kalktı
            /* 2026-12-08 kullanıcı: "diğer menülerde de aynı mantık" (bırakınca süzülsün). Parmak kalkarken dokunmatik
             * debounce süresince aynı (kilitli) noktayı verir; LVGL atılma vektörü her okumada yarıya iner, sönüyordu.
             * Son gerçek hareketin hızı (100 ms içindeyse) atılma vektörü olarak geri konur; bırakma bu okumada işlenir. */
            /* 2026-12-08 kullanıcı: "parmakla kaydırınca menü kendiliğinden devam etmiyor" — LVGL atılması tam sayı
             * (her adım ×0,96, aşağı yuvarlama): küçük hızlarda her okumada 1 px düşüp ~130 px'te duruyordu. Atılma
             * bizde, kesirli üstel yavaşlamayla (Apple: hız ×e^(-t/τ), τ ≈ 400 ms); LVGL'inki sıfırlanır. */
            ESP_LOGD(TAG, "birakma: v=(%.2f,%.2f) %lld ms once nesne=%d", (double)s_atil_vx, (double)s_atil_vy,
                     (long long)((now_us - s_atil_us) / 1000), s_touch_dev && s_touch_dev->pointer.scroll_obj ? 1 : 0);
            /* 2026-12-10 kullanıcı: "Health kısmı geçişi stabil değil" (sayfa iki sayfanın arasında kalıyor). Sayfaya oturan
             * kaydırıcıda (snap / SCROLL_ONE) özel süzülme LVGL'in oturtmasıyla çakışıyordu: orada süzülme yok, LVGL oturtur. */
            lv_obj_t* so0 = s_touch_dev ? s_touch_dev->pointer.scroll_obj : NULL;
            const bool oturan = so0 && (lv_obj_has_flag(so0, LV_OBJ_FLAG_SCROLL_ONE) ||
                                        lv_obj_get_scroll_snap_y(so0) != LV_SCROLL_SNAP_NONE ||
                                        lv_obj_get_scroll_snap_x(so0) != LV_SCROLL_SNAP_NONE);
            /* 2026-12-10: sayfaya oturan dikey kaydırıcıda (Health, SCROLL_ONE) hızlı fiske sayfa değiştirir (Apple): yarım
             * sayfa sürüklemeden de bir sonraki / önceki sayfaya geçilir. Yavaş bırakışta LVGL en yakın sayfaya oturtur. */
            if (so0 && oturan && lv_obj_has_flag(so0, LV_OBJ_FLAG_SCROLL_ONE) &&
                (lv_dir_t)s_touch_dev->pointer.scroll_dir == LV_DIR_VER &&
                now_us - s_atil_us < 100000 + (int64_t)debounce_us && fabsf(s_atil_vy) > 0.3f) {
                const int32_t h = lv_obj_get_height(so0);
                const int32_t sy = lv_obj_get_scroll_y(so0);
                const int32_t son = h > 0 ? (sy + lv_obj_get_scroll_bottom(so0)) / h : 0;   /* son sayfa dizini */
                int32_t hedef = s_atil_vy < 0 ? sy / h + 1 : (sy + h - 1) / h - 1;          /* parmak yukarı: sonraki */
                if (hedef < 0) hedef = 0;
                if (hedef > son) hedef = son;
                s_touch_dev->pointer.scroll_throw_vect.x = s_touch_dev->pointer.scroll_throw_vect.y = 0;
                s_touch_dev->pointer.scroll_throw_vect_ori = s_touch_dev->pointer.scroll_throw_vect;
                /* LVGL bırakışı bu okumadan sonra işleyip en yakın sayfaya oturtur (kaydırmamızı ezer): hedef bir sonraki
                 * LVGL turunda uygulanır */
                static lv_obj_t* s_sayfa_obj = NULL; static int32_t s_sayfa_y = 0;
                s_sayfa_obj = so0; s_sayfa_y = hedef * h;
                lv_async_call([](void*) {
                    if (s_sayfa_obj && lv_obj_is_valid(s_sayfa_obj)) lv_obj_scroll_to_y(s_sayfa_obj, s_sayfa_y, LV_ANIM_ON);
                    s_sayfa_obj = NULL;
                }, NULL);
            }
#if NAR_SADECE_SURUKLE
            if (so0 && !oturan) {   /* 2026-12-11: bırakınca durur (süzülme yok) */
                s_touch_dev->pointer.scroll_throw_vect.x = s_touch_dev->pointer.scroll_throw_vect.y = 0;
                s_touch_dev->pointer.scroll_throw_vect_ori = s_touch_dev->pointer.scroll_throw_vect;
            }
            if (0) {
#else
            if (so0 && !oturan && now_us - s_atil_us < 100000 + (int64_t)debounce_us) {
#endif
                lv_obj_t* so = s_touch_dev->pointer.scroll_obj;
                const lv_dir_t eksen = (lv_dir_t)s_touch_dev->pointer.scroll_dir;
                const float vx = (eksen == LV_DIR_HOR) ? s_atil_vx : 0.0f;
                const float vy = (eksen == LV_DIR_HOR) ? 0.0f : s_atil_vy;
                s_touch_dev->pointer.scroll_throw_vect.x = s_touch_dev->pointer.scroll_throw_vect.y = 0;
                s_touch_dev->pointer.scroll_throw_vect_ori = s_touch_dev->pointer.scroll_throw_vect;
                ui_suzulme_baslat(so, vx, vy);
            }
            const int8_t swipe_onceki = g_swipe_dir;
            if (!hswipe_blocked() && !s_owner_banner) {
                if (s_swipe_early && s_swipe_early_dir != 0) {
                    g_swipe_dir = s_swipe_early_dir;
                    ESP_LOGI(TAG, "SWIPE (early): %s", s_swipe_early_dir < 0 ? "LEFT" : "RIGHT");
                } else if (s_ts_x0 >= 0) {
                    int dx  = s_ts_lx - s_ts_x0;
                    int dy  = s_ts_ly - s_ts_y0;
                    int adx = dx < 0 ? -dx : dx;
                    int ady = dy < 0 ? -dy : dy;
                    if (adx >= hswipe_threshold() && adx > (int)(ady * SWIPE_RATIO)) {
                        g_swipe_dir = (dx < 0) ? -1 : +1;
                        ESP_LOGI(TAG, "SWIPE: %s (dx=%d)", dx < 0 ? "LEFT" : "RIGHT", dx);
                    } else if (ady >= SWIPE_THRESHOLD && ady > (int)(adx * SWIPE_RATIO)) {
                        g_swipe_dir = (dy < 0) ? -2 : +2;
                        ESP_LOGI(TAG, "SWIPE: %s (dy=%d)", dy < 0 ? "UP" : "DOWN", dy);
                    }
                }
            }
            /* 2026-12-09 teşhis (EV_NAV): kadran ↔ menü geçişlerini olay kaydına yaz; davranış değişmez */
            {
                const app_id_t cur = app_manager_current_id();
                if ((cur == APP_ID_WATCHFACE || cur == APP_ID_LAUNCHER) && s_ts_x0 >= 0) {
                    const int dx = s_ts_lx - s_ts_x0, dy = s_ts_ly - s_ts_y0;
                    const int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
                    const uint16_t b = (uint16_t)(((s_ts_x0 / 2) & 0xFF) << 8) | (uint16_t)(adx > 255 ? 255 : adx);
                    const int W = (int)lv_display_get_horizontal_resolution(NULL);
                    if (g_swipe_dir != swipe_onceki && (g_swipe_dir == -1 || g_swipe_dir == 1)) {
                        evlog_add_async(EV_NAV, cur == APP_ID_WATCHFACE ? (g_swipe_dir == -1 ? 1 : 6) : 3, b);
                    } else if (cur == APP_ID_LAUNCHER && adx >= 40 && adx > (int)(ady * SWIPE_RATIO) &&
                               (s_ts_x0 < 140 || s_ts_x0 > W - 140) && !hswipe_kenardan()) {
                        evlog_add_async(EV_NAV, 4, b);
                    }
                }
            }
            /* 2026-12-08 kullanıcı: "Ayarlar'dan geri çıkarken kaydırdığımda uygulamaya dokunmuş sanıyor" — kaydırma
             * (geri / menü / kartvizit) bu kalkışta tanındıysa LVGL bu kalkışı dokunuş saymasın: bekleyen bırakma
             * PRESS_LOST olur, CLICKED gitmez (lv_indev_wait_release, bu okumanın işlenmesinden önce). */
            if (g_swipe_dir != 0 && g_swipe_dir != swipe_onceki && s_touch_dev) lv_indev_wait_release(s_touch_dev);
            s_ts_down              = false;
            s_ts_up_us             = now_us;   /* Session 33: parçalanma penceresi */
            s_swipe_early          = false;
            s_swipe_early_dir      = 0;
            s_cc_opened_in_gesture = false;  // parmak kalktı → yeni jestte CC kapatılabilir
            s_notif_in_gesture     = false;
            s_owner_banner         = false;
            s_ts_x0 = s_ts_y0 = -1;
            s_lock_x = s_lock_y    = -1;
        }

        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    // ── Parmak VAR ────────────────────────────────────────────────────────────
    ft3168_point_t pt;
    bool have_pt = syn_live;
    if (syn_live) {
        pt.x = (uint16_t)syn_px; pt.y = (uint16_t)syn_py; pt.pressed = true;
    } else {
        have_pt = s_cur_pressed;
        if (have_pt) { pt.x = s_cur_x; pt.y = s_cur_y; pt.pressed = true; }
    }
    if (!have_pt) {
        // INT aktif ama okuma başarısız — son lock noktasıyla PRESSED tut
        if (s_ts_down && s_lock_x >= 0) {
            data->state   = LV_INDEV_STATE_PRESSED;
            data->point.x = s_lock_x;
            data->point.y = s_lock_y;
        } else if (s_ts_down && s_ts_lx >= 0) {
            data->state   = LV_INDEV_STATE_PRESSED;
            data->point.x = s_ts_lx;
            data->point.y = s_ts_ly;
        } else {
            data->state = LV_INDEV_STATE_RELEASED;
        }
        return;
    }

    s_ts_last_us = now_us;

    if (!s_ts_down) {
        /* 2026-12-06: dokunuştan hemen önce okuma arası uzunsa (kadran çizimi LVGL'yi ~100-200 ms tutabiliyor, özellikle
         * uyanışta) parmağın ilk örnekleri kaçmıştır: üst bant bu jest için genişletilir (bkz. TOP_EDGE_PX). */
        s_ts_down_gap_ms  = prev_read_us ? (int32_t)((now_us - prev_read_us) / 1000) : 0;
        if (s_ts_down_gap_ms > s_diag_dgap_ms) s_diag_dgap_ms = s_ts_down_gap_ms;   /* 2026-12-07 teşhis */
        s_ts_x0           = (int16_t)pt.x;
        s_ts_y0           = (int16_t)pt.y;
        s_ts_down         = true;
        ui_suzulme_durdur();   /* 2026-12-08: yeni dokunuş süzülmeyi durdurur (Apple) */
#if NAR_SADECE_SURUKLE
        elastik_kaldir((int32_t)pt.x, (int32_t)pt.y);   /* 2026-12-11: kenarda esneme yok */
#endif
        s_ts_down_us      = now_us;
#if defined(NOTIF_SHEET) && NOTIF_SHEET
        s_owner_banner    = notification_banner_is_showing() && notification_banner_hit(pt.x, pt.y);
#endif
        /* Yeni dokunuş sapmayı sıfırlar — AMA 250 ms içinde gelen dokunuş,
         * parçalanmış bir kaydırmanın devamı kabul edilir (sapma korunur). */
        if (s_ts_up_us == 0 || (now_us - s_ts_up_us) > 250000) s_ts_travel_max = 0;
        s_swipe_early     = false;
        s_swipe_early_dir = 0;
        // Lock noktasını touchdown örneğine sabitle. LVGL bu noktayı pressed olarak
        // görür; jitter dairesinden çıkana kadar HER tick'te aynı noktayı raporlarız.
        s_lock_x          = (int16_t)pt.x;
        s_lock_y          = (int16_t)pt.y;
        if (pt.y < 200) ESP_LOGI(TAG, "ust dokunus: ilk ornek x=%u y=%u, okuma araligi %ld ms (bant %d)", pt.x, pt.y,
                                 (long)s_ts_down_gap_ms, top_edge_px());
        // Yeni dokunma → power state machine'e aktivite bildir.
        // (Buton ve WOM zaten event_bus üzerinden bildiriliyor; touch için
        //  ayrı event yok, doğrudan API ile sayaç sıfırlanır.)
        power_service_user_activity(POWER_WAKE_SRC_TOUCH);
    } else {
        // Jitter filter: ham örnek lock dairesinin dışına çıkmadıysa lock değişmez
        // (LVGL aynı noktayı görür → vect=0 → press_moved tetiklenmez).
        // Daire dışına çıkınca gerçek hareket var demektir; lock yeni noktaya zıplar.
        int dlx = (int)pt.x - (int)s_lock_x;
        int dly = (int)pt.y - (int)s_lock_y;
        int adlx = dlx < 0 ? -dlx : dlx;
        int adly = dly < 0 ? -dly : dly;
        if (adlx > JITTER_RADIUS || adly > JITTER_RADIUS) {
            s_lock_x = (int16_t)pt.x;
            s_lock_y = (int16_t)pt.y;
        }
    }
    /* 2026-12-08 atılma hızı: ham örneklerden (okuma başına px); bırakırken kilitli/aynı okumalar sıfırlamasın */
    if (s_ts_lx >= 0 && s_ts_down) {
        const float dx = (float)((int)pt.x - (int)s_ts_lx), dy = (float)((int)pt.y - (int)s_ts_ly);
        float dt = (float)(now_us - s_atil_ornek_us) / 1000.0f;   /* ms; px/ms hız (örnek aralığından bağımsız) */
        if (dt < 4.0f) dt = 4.0f;
        if (dt > 40.0f) dt = 40.0f;
        if (dx != 0.0f || dy != 0.0f) {
            s_atil_vx = 0.4f * s_atil_vx + 0.6f * (dx / dt);
            s_atil_vy = 0.4f * s_atil_vy + 0.6f * (dy / dt);
            s_atil_us = now_us;
        }
    } else { s_atil_vx = s_atil_vy = 0.0f; }
    s_atil_ornek_us = now_us;
    s_ts_lx = (int16_t)pt.x;
    s_ts_ly = (int16_t)pt.y;

    /* Ham sapmayı izle (kaydırma-tıklama ayrımı) */
    if (s_ts_x0 >= 0) {
        int adx = (int)pt.x - (int)s_ts_x0; if (adx < 0) adx = -adx;
        int ady = (int)pt.y - (int)s_ts_y0; if (ady < 0) ady = -ady;
        int mx  = adx > ady ? adx : ady;
        if (mx > s_ts_travel_max) s_ts_travel_max = (int16_t)mx;
    }

    if (s_sheet_drag && s_ts_y0 >= 0) {   /* 2026-12-07: perde parmağı izler; LVGL'e dokunuş gitmez */
        const int dy = (int)s_ts_ly - s_ts_y0;
        sheet_drag_sample(s_ts_ly, now_us);
        if (s_sheet_drag == 1) control_center_drag_to(dy);
#if defined(NOTIF_SHEET) && NOTIF_SHEET
        else if (s_sheet_drag == 2) notif_center_drag_to(dy);
        else if (s_sheet_drag == 3) notif_center_pull_to(dy);
#endif
        g_swipe_dir = 0;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    if (s_notif_in_gesture) {   /* bildirimler bu jestte açıldı / CC kapatıldı: aynı sürükleme başka işe yaramasın */
        s_swallow_last_us = now_us;
        g_swipe_dir = 0;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

#if defined(NOTIF_SHEET) && NOTIF_SHEET
    /* ── 2026-12-05 hareket yöneticisi: katman sırası bant > perde (CC / bildirim) > uygulama ── */
    if (s_owner_banner && s_ts_x0 >= 0) {
        int dy = (int)s_ts_ly - s_ts_y0, dx = (int)s_ts_lx - s_ts_x0;
        int adx = dx < 0 ? -dx : dx;
        if (dy <= -25 && -dy > adx) {              /* bandı yukarı it → kapat, bildirim listede kalır */
            notification_banner_dismiss();
            s_notif_in_gesture = true; s_swallow_last_us = now_us;
            g_swipe_dir = 0; data->state = LV_INDEV_STATE_RELEASED;
            return;
        }
        /* dokunma bandın kendi tıklamasına gider; kaydırma uygulamaya geçmez */
        data->state = LV_INDEV_STATE_PRESSED; data->point.x = s_lock_x; data->point.y = s_lock_y;
        return;
    }
    if (notif_center_is_open() && s_ts_x0 >= 0) {
        int dy = (int)s_ts_ly - s_ts_y0, dx = (int)s_ts_lx - s_ts_x0;
        int adx = dx < 0 ? -dx : dx;
        if (dy <= -40 && -dy > (int)(adx * SWIPE_RATIO) && notif_center_can_close_by_swipe(s_ts_y0)) {
            /* 2026-12-07 (watchOS 10+): anında kapatma yerine parmağı izle; bırakınca kapat / geri yayla */
            sheet_drag_begin(2, s_ts_ly, now_us);
            lv_indev_reset(indev, NULL);   /* liste satırına tıklama / kaydırma geçmesin */
            notif_center_drag_to(dy);
            g_swipe_dir = 0; data->state = LV_INDEV_STATE_RELEASED;
            return;
        }
        /* aksi hâlde LVGL'e normal akış (liste kaydırma, satıra dokunma); yatay geri app_manager'da */
    }
#endif

    // Control Center KAPALI iken — ekranın üstünden (y0 ≤ 40) aşağı sürükle → anında aç.
    // Parmak kalkmadan CC açılır ("tek hareketle"). CC açıldıktan sonra parmak kalkana
    // kadar kapatma mantığı devre dışı — aksi hâlde aynı jest içinde hemen kapanıyor.
    /* 2026-12-06: üst bant 40 → TOP_EDGE_PX. Gerçek parmak çerçeveden kayarak girer; dokunmatiğin ilk örneği çoğu
     * zaman y 40'ın altına düşüyordu → kontrol merkezi / bildirim perdesi elle açılmıyordu (sentetik testte y=12
     * başladığı için geçiyordu). İlk örnek ve sonucu loglanır (eşik ayarı için). */
    /* 2026-12-07 (watchOS 10+): üstten aşağı YALNIZ kadranda ve TÜM GENİŞLİKTE Bildirim Merkezi'ni açar (eski: sol yarı
     * kontrol merkezi / sağ yarı bildirim, TOP_SPLIT_NOTIF; her uygulamada). Kontrol merkezi artık yan (üst) tuşla
     * (app_manager). Uygulamalarda üst kenar jesti yok → liste kaydırmayla çakışmaz. */
    if (app_manager_current_id() == APP_ID_WATCHFACE &&
        !control_center_is_open() && !notif_center_is_open() && !s_swipe_early && s_ts_y0 >= 0 && s_ts_y0 <= top_edge_px()) {
        int dy  = (int)s_ts_ly - s_ts_y0;
        int dxc = (int)s_ts_lx - s_ts_x0;
        int adx = dxc < 0 ? -dxc : dxc;
        /* Session 39: yalnız "aşağı 18 px" yetmiyordu — üst banttan (y≤40)
         * başlayan YATAY bir swipe 18 px aşağı sapınca, erken yatay tespit
         * henüz eşiğe varmadan CC açılıyordu (kullanıcı: "sağa sola kaydırınca
         * control center açılıyor"). Dikey hareket yatayı SWIPE_RATIO kadar
         * aşmalı — swipe tespitiyle aynı baskınlık kuralı. */
        if (dy >= 18 && dy > (int)(adx * SWIPE_RATIO)) {
#if defined(NOTIF_SHEET) && NOTIF_SHEET
            /* 2026-12-07 (watchOS 10+): perde parmağı birebir izler (perde zaten dy kadar inmiş başlar); bırakınca
             * eşik / hız geçildiyse yaylı açılır, değilse yukarı geri yaylanıp kapanır. Perde bir sonraki LVGL
             * turunda oluşturulur (async, eskisi gibi); o ana kadarki dy pull_arm/pull_to ile tutulur. */
            sheet_drag_begin(3, s_ts_ly, now_us);
            lv_indev_reset(indev, NULL);   /* 2026-12-06: altındaki göstergeye tıklama geçmesin */
            notif_center_pull_arm(dy);
            lv_async_call([](void*) { notif_center_pull_begin(); }, NULL);
#else
            if (!s_notif_in_gesture) {
                s_notif_in_gesture = true;
                s_swallow_last_us  = now_us;
                lv_indev_reset(indev, NULL);   /* 2026-12-06: altındaki göstergeye tıklama geçmesin */
                lv_async_call([](void*) { app_manager_launch(APP_ID_NOTIFY); }, NULL);
            }
#endif
            g_swipe_dir = 0;
            data->state = LV_INDEV_STATE_RELEASED;
            return;
        }
    }

    // Control Center açıkken drag'i taptan ayır:
    // - küçük hareketten sonra click üretme
    // - aşağı hareket perdeyi parmakla sürükler (2026-12-07; panel alttan girer), bırakınca kapat / geri yayla
    // - AMA: eğer CC bu jest içinde açıldıysa, parmak kalkana kadar kapatma yapma
    if (control_center_is_open() && s_ts_y0 >= 0) {
        if (s_cc_opened_in_gesture) {
            data->state = LV_INDEV_STATE_RELEASED;
            return;
        }

        int dx = (int)s_ts_lx - s_ts_x0;
        int dy = (int)s_ts_ly - s_ts_y0;
        int adx = dx < 0 ? -dx : dx;
        int ady = dy < 0 ? -dy : dy;

        // Drag intent başladıysa LVGL'ye PRESSED vermeyi kes (tile click olmasın)
        if (adx >= 6 || ady >= 6) {
            data->state = LV_INDEV_STATE_RELEASED;
        }

        if (dy >= CC_CLOSE_DRAG_PX && dy > (int)(adx * SWIPE_RATIO)) {
            /* 2026-12-07 (watchOS 10+): panel alttan girer → AŞAĞI sürükleme parmağı izler; bırakınca kapat / geri */
            sheet_drag_begin(1, s_ts_ly, now_us);
            lv_indev_reset(indev, NULL);   /* kutu tıklaması / parlaklık sürüklemesi geçmesin */
            control_center_drag_to(dy);
            g_swipe_dir = 0;
            data->state = LV_INDEV_STATE_RELEASED;
            return;
        }
    }

    // ── Erken yatay swipe tespiti ─────────────────────────────────────────────
    // Yatay baskın hareket threshold'u aşınca LVGL'ye tek seferlik RELEASED gönder
    // → item üzerindeki CLICKED/LONG_PRESS iptal olur, swipe yönü kaydedilir.
    //
    // ZAMAN PENCERESİ: Yalnızca touchdown'dan sonraki ilk SWIPE_EARLY_WINDOW_US
    // (250 ms) içinde fire edilir. Sonrasında parmak yerleşmiş sayılır →
    // long-press (350 ms) sırasında biriken kapasitif jitter (10 px) swipe
    // tetiklemez. Geç swipe'lar (yavaş hareket) parmak kalkınca FINAL detection'da
    // (line ~135) hâlâ yakalanır.
    int64_t since_down_us = (s_ts_down_us > 0) ? (now_us - s_ts_down_us) : 0;
    if (!s_swipe_early && !hswipe_blocked() && s_ts_x0 >= 0 &&
        since_down_us < SWIPE_EARLY_WINDOW_US) {
        int dx  = (int)s_ts_lx - s_ts_x0;
        int dy  = (int)s_ts_ly - s_ts_y0;
        int adx = dx < 0 ? -dx : dx;
        int ady = dy < 0 ? -dy : dy;
        if (adx >= hswipe_threshold() && adx > (int)(ady * SWIPE_RATIO)) {
            s_swipe_early     = true;
            s_swipe_early_dir = (dx < 0) ? -1 : +1;
            ESP_LOGI(TAG, "SWIPE early: %s (dx=%d)", dx < 0 ? "LEFT" : "RIGHT", dx);
            // Güncel noktayı da gönder ki LVGL tarafındaki tap/swipe ayrımı
            // (ör. settings nav_list_cb) gerçek dx/dy üzerinden çalışsın.
            // Aksi halde RELEASED, eşik altındaki son PRESSED noktasıyla
            // gelir ve "tap" gibi görünür → swipe sırasında menüye giriliyor.
            data->point.x = pt.x;
            data->point.y = pt.y;
            data->state = LV_INDEV_STATE_RELEASED;   // LVGL'ye iptal sinyali
            return;
        }
    }

    // Erken yatay swipe modunda LVGL'yi sustur (geçiş animasyonu sırasında)
    if (s_swipe_early) {
        data->point.x = pt.x;
        data->point.y = pt.y;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    // Normal dokunuş → LVGL scroll/click mekanizması devralır.
    // Smoothed (lock) koordinatı raporla: parmak sabitse aynı nokta tekrar tekrar
    // gönderilir → LVGL'nin pointer.vect=0 → press_moved=0 → CLICKED ve LONG_PRESSED
    // güvenilir tetiklenir. Gerçek hareket varsa lock yukarıda yeni noktaya alınmıştır,
    // LVGL gerçek bir vect görür ve scroll/drag normal işler.
    data->state   = LV_INDEV_STATE_PRESSED;
    data->point.x = (s_lock_x >= 0) ? s_lock_x : pt.x;
    data->point.y = (s_lock_y >= 0) ? s_lock_y : pt.y;
}

// ─── ui_service_init ─────────────────────────────────────────────────────────

/* 2026-12-04 (performans): çizim tamponları açılışın EN BAŞINDA ayrılır. Önceden ui_service_init'te
 * ayrılıyordu; o ana kadar Wi-Fi iç RAM'in ~150 KB'ını almış oluyor, tampon 20 satır tek tampona düşüyordu
 * (hedef 80 x2) ve tam ekran 25 parçada çiziliyordu. */
static void*  s_early_buf1  = NULL;
static void*  s_early_buf2  = NULL;
static size_t s_early_lines = 0;

void ui_service_reserve_buffers(void)
{
    if (s_early_buf1) return;
#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
    /* 2026-12-07 şeritli çizim: LVGL iç RAM'deki 2 küçük DMA şeridine çizer (PSRAM'e çizimden hızlı); sürücü
     * şeritleri PSRAM'deki tek ayna kareye toplar ve kare bitince kirli alanı tek seferde gönderir (dalgalanma
     * yok). PSRAM'de 2 x 411 KB yerine 1 x 411 KB; iç RAM'de 2 x NAR_STRIP_LINES satır.
     * Satır sayısı yuvarlayıcı hizasının (8) katı olmalı. */
    {
        co5300_strip_init();
        static const uint16_t k_strip[] = { NAR_STRIP_LINES, 24, 16, 8 };
        for (size_t i = 0; i < sizeof(k_strip) / sizeof(k_strip[0]); i++) {
            const size_t sz = (size_t)k_strip[i] * CO5300_H_RES * CO5300_COLOR_SIZE;
            void* a = heap_caps_aligned_alloc(64, sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
            void* b = a ? heap_caps_aligned_alloc(64, sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) : NULL;
            if (a && b) { s_early_buf1 = a; s_early_buf2 = b; s_early_lines = k_strip[i]; break; }
            if (a) heap_caps_free(a);
        }
        ESP_LOGI(TAG, "[perf] serit cizim: %u satir x2 ic RAM (%u B), ic RAM bos=%u B",
                 (unsigned)s_early_lines, (unsigned)(2 * s_early_lines * CO5300_H_RES * CO5300_COLOR_SIZE),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        if (s_early_buf1) return;
        ESP_LOGW(TAG, "serit tamponlari ayrilamadi, eski yola donuluyor");
    }
#endif
#if defined(NAR_PSRAM_FB) && NAR_PSRAM_FB
    /* 2026-12-05: tam kare çizim tamponları PSRAM'de (2 x 411 KB). Kare önce tamamen çizilir, sonra tek DMA
     * aktarımıyla gönderilir: 20 satırlık şeritler ekranda sırayla güncellenirken oluşan "dalgalanma"
     * (kadran seçici, menü geçişleri) kalkar. İç RAM'de çizim tamponu tutulmaz. */
    {
        const size_t sz = (size_t)CO5300_H_RES * CO5300_V_RES * CO5300_COLOR_SIZE;
        s_early_buf1 = heap_caps_aligned_alloc(64, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_early_buf2 = heap_caps_aligned_alloc(64, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_early_buf1 && s_early_buf2) {
            s_early_lines = CO5300_V_RES;
            ESP_LOGI(TAG, "[perf] tam kare tamponu PSRAM'de: 2 x %u B", (unsigned)sz);
            return;
        }
        if (s_early_buf1) heap_caps_free(s_early_buf1);
        if (s_early_buf2) heap_caps_free(s_early_buf2);
        s_early_buf1 = s_early_buf2 = NULL;
        ESP_LOGW(TAG, "PSRAM tam kare tamponu ayrilamadi, ic RAM seritlerine donuluyor");
    }
#endif
    /* 2026-12-07: 64 bayt hiza (LV_DRAW_BUF_ALIGN=16, NAR_LV_SIMD): hizasız tampon lv_display_set_buffers'ta
     * LV_ASSERT'e takılır. Önceki iki yol zaten 64 bayt hizalı ayırıyor. */
    static const uint16_t k_try[] = { DISPLAY_BUF_LINES, 60, 50, 40 };
    for (size_t i = 0; i < sizeof(k_try) / sizeof(k_try[0]); i++) {
        size_t sz = (size_t)k_try[i] * CO5300_H_RES * CO5300_COLOR_SIZE;
        void* a = heap_caps_aligned_alloc(64, sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        void* b = a ? heap_caps_aligned_alloc(64, sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) : NULL;
        if (a && b) { s_early_buf1 = a; s_early_buf2 = b; s_early_lines = k_try[i]; break; }
        if (a) heap_caps_free(a);
    }
    ESP_LOGI(TAG, "[perf] cizim tamponu erken ayrildi: %u satir x2 (ic RAM bos=%u B)",
             (unsigned)s_early_lines, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

/* 2026-12-04 (performans ölçümü): kare süresi (yenileme başı → sonu) ve ekran aktarım payı, 5 sn'de bir. */
static int64_t  s_refr_t0 = 0;
static uint32_t s_refr_n = 0, s_refr_sum_us = 0, s_refr_max_us = 0;

static int s_round_align = 8;   /* 2026-12-05: 2 px hizada saniye ibresi kayıyordu, 8 px düzeltti (gözle). disp hiza <2|4|8|16> */
void ui_service_set_round_align(int a) { if (a == 2 || a == 4 || a == 8 || a == 16) s_round_align = a; }
int  ui_service_get_round_align(void)  { return s_round_align; }

static void even_rounder_cb(lv_event_t* e)
{
    lv_area_t* a = (lv_area_t*)lv_event_get_param(e);
    if (!a) return;
    const int32_t m = s_round_align - 1;
    a->x1 &= ~m; a->x2 |= m;
    a->y1 &= ~m; a->y2 |= m;
    if (a->x2 > CO5300_H_RES - 1) a->x2 = CO5300_H_RES - 1;
    /* 2026-12-05: alt kenarda yükseklik hiza katı kalmalı. Ekran 502 satır (8'in katı değil); y2 kırpılınca
     * 496..501 gibi 6 satırlık alan oluşuyor, LVGL get_max_row() bu alanı yuvarlayıcıyla sığdıramayıp 0 satır
     * döndürüyor ve boş flush döngüsüne girip arayüzü donduruyordu (yarış oyunu). Alan yukarı uzatılır. */
    if (a->y2 > CO5300_V_RES - 1) {
        a->y2 = CO5300_V_RES - 1;
        if (a->y1 > CO5300_V_RES - s_round_align) a->y1 = CO5300_V_RES - s_round_align;
    }
}

/* 2026-12-07 UI profilleyici (NAR_UI_PROF): kare süresi (REFR_START → REFR_READY, aktarım beklemesi dahil) ekran
 * başına ayrılır. Anahtar = etkin uygulama (+ kadranda etkin kadran adı); ekran geçiş animasyonu sürerken kareler
 * "gecis" kovasına yazılır (iki ekran birlikte çizilir). Maliyet: kare başına bir doğrusal arama (≤ 24 kova) ve
 * birkaç toplama (< 2 µs), bellek ~1 KB. Çıktı: 5 sn'lik [perf] raporuna "[perf] ekran ..." satırı (pencere) ve
 * seri `prof` komutu (açılıştan beri birikmiş; `prof sifirla` sıfırlar). Ölçüm yöntemi LVGL 9.2 belgesindeki
 * "Profiler / performance monitor" yaklaşımıyla aynı: display olayları LV_EVENT_REFR_START / LV_EVENT_REFR_READY. */
#ifndef NAR_UI_PROF
#define NAR_UI_PROF 1
#endif
#if NAR_UI_PROF
#define PROF_BUCKETS 24
typedef struct {
    int16_t     app;        /* app_id_t; -1 = yok, APP_ID_COUNT = geçiş */
    const char* sub;        /* kadran adı (sabit dizge) ya da NULL */
    uint32_t    w_n, w_sum_us, w_max_us;   /* 5 sn penceresi */
    uint32_t    t_n, t_max_us;             /* açılıştan beri */
    uint64_t    t_sum_us;
} prof_bucket_t;
static prof_bucket_t s_prof[PROF_BUCKETS];
static int           s_prof_n = 0;

static prof_bucket_t* prof_bucket(int16_t app, const char* sub)
{
    for (int i = 0; i < s_prof_n; i++) if (s_prof[i].app == app && s_prof[i].sub == sub) return &s_prof[i];
    if (s_prof_n >= PROF_BUCKETS) return &s_prof[PROF_BUCKETS - 1];   /* taşma: son kovaya yığılır */
    prof_bucket_t* b = &s_prof[s_prof_n++];
    memset(b, 0, sizeof(*b));
    b->app = app; b->sub = sub;
    return b;
}

static void prof_add(uint32_t d)
{
    lv_display_t* disp = s_disp;
    int16_t app;
    const char* sub = NULL;
    if (disp && disp->scr_to_load) app = (int16_t)APP_ID_COUNT;              /* ekran geçişi sürüyor */
    else {
        app = (int16_t)app_manager_current_id();
        if (app == (int16_t)APP_ID_WATCHFACE) sub = watchface_app_prof_face();
    }
    prof_bucket_t* b = prof_bucket(app, sub);
    b->w_n++; b->w_sum_us += d; if (d > b->w_max_us) b->w_max_us = d;
    b->t_n++; b->t_sum_us += d; if (d > b->t_max_us) b->t_max_us = d;
}

static void prof_name(const prof_bucket_t* b, char* out, size_t n)
{
    const char* a = b->app == (int16_t)APP_ID_COUNT ? "gecis"
                  : (b->app < 0 ? "yok" : app_manager_app_name((app_id_t)b->app));
    if (b->sub) snprintf(out, n, "%s:%s", a, b->sub);
    else        snprintf(out, n, "%s", a);
}

/* 5 sn raporu: penceredeki her kova (çoğunlukla 1-2) tek satırda; pencere sayaçları sıfırlanır. */
static void prof_report_window(void)
{
    char line[200]; size_t o = 0;
    for (int i = 0; i < s_prof_n && o < sizeof(line) - 48; i++) {
        prof_bucket_t* b = &s_prof[i];
        if (!b->w_n) continue;
        char nm[40]; prof_name(b, nm, sizeof nm);
        o += (size_t)snprintf(line + o, sizeof(line) - o, " %s=%lu/%lu/%lu", nm, (unsigned long)b->w_n,
                              (unsigned long)(b->w_sum_us / b->w_n / 1000), (unsigned long)(b->w_max_us / 1000));
        b->w_n = 0; b->w_sum_us = 0; b->w_max_us = 0;
    }
    if (o) ESP_LOGI(TAG, "[perf] ekran (kare/ort ms/en uzun ms):%s", line);
}

void ui_service_prof_dump(ui_dump_line_fn_t out, void* ctx, bool reset)
{
    if (!out) return;
    /* LVGL görevi sayaçlara yazarken tutarlı kopya: kilit altında kopyala, kilitsiz yaz */
    static prof_bucket_t cp[PROF_BUCKETS];
    int n;
    ui_service_lock();
    n = s_prof_n;
    memcpy(cp, s_prof, sizeof(prof_bucket_t) * (size_t)n);
    if (reset) {
        for (int i = 0; i < s_prof_n; i++) { s_prof[i].t_n = 0; s_prof[i].t_sum_us = 0; s_prof[i].t_max_us = 0; }
    }
    ui_service_unlock();
    char line[96];
    out("[prof] ekran                     kare   ort ms  en uzun ms", ctx);
    for (int i = 0; i < n; i++) {
        if (!cp[i].t_n) continue;
        char nm[40]; prof_name(&cp[i], nm, sizeof nm);
        const uint32_t avg10 = (uint32_t)(cp[i].t_sum_us / cp[i].t_n / 100);   /* 0,1 ms çözünürlük */
        snprintf(line, sizeof line, "[prof] %-24s %6lu %5lu.%lu %8lu", nm, (unsigned long)cp[i].t_n,
                 (unsigned long)(avg10 / 10), (unsigned long)(avg10 % 10), (unsigned long)(cp[i].t_max_us / 1000));
        out(line, ctx);
    }
    if (reset) out("[prof] sayaclar sifirlandi", ctx);
}
#else
void ui_service_prof_dump(ui_dump_line_fn_t out, void* ctx, bool reset)
{
    (void)reset;
    if (out) out("[prof] NAR_UI_PROF=0 ile derlendi", ctx);
}
#endif

static void perf_refr_cb(lv_event_t* e)
{
    if (lv_event_get_code(e) == LV_EVENT_REFR_START) { s_refr_t0 = esp_timer_get_time(); return; }
    if (!s_refr_t0) return;
    const int64_t t_end = esp_timer_get_time();
    uint32_t d = (uint32_t)(t_end - s_refr_t0);
    s_refr_n++; s_refr_sum_us += d; if (d > s_refr_max_us) s_refr_max_us = d;
#if NAR_UI_PROF
    prof_add(d);
#endif
    /* 2026-12-07 teşhis: uyanış → ilk kare ve uyanıştan sonraki ilk 1 sn'deki yavaş (> 50 ms) kareler */
    if (s_diag_wake_us) {
        if (s_diag_wake_first) { s_diag_wake_first = false; s_diag_wff_ms = (int32_t)((t_end - s_diag_wake_us) / 1000); }
        if (t_end - s_diag_wake_us <= 1000000) { if (d > 50000) s_diag_wslow++; }
        else s_diag_wake_us = 0;
    }
}

void ui_service_take_diag(ui_diag_t* o)
{
    if (!o) return;
    o->rgap_ms = s_diag_rgap_ms; o->dgap_ms = s_diag_dgap_ms;
    o->prs = s_diag_prs; o->clk = s_diag_clk; o->lng = s_diag_lng;
    o->wff_ms = s_diag_wff_ms; o->wslow = s_diag_wslow;
    s_diag_rgap_ms = 0; s_diag_dgap_ms = 0; s_diag_prs = 0; s_diag_clk = 0; s_diag_lng = 0;
    s_diag_wff_ms = -1;
    if (!s_diag_wake_us) s_diag_wslow = 0;   /* 1 sn penceresi sürüyorsa sayım bir sonraki satıra kalır */
}

void ui_service_diag_line(char* out, unsigned n)
{
    ui_diag_t d; ui_service_take_diag(&d);
    uint32_t isr_drop = 0, pub_drop = 0;
    event_bus_get_drop_stats(&isr_drop, &pub_drop);
    snprintf(out, n, "ev=d%lu/%lu q%lu tch=rg%ld dg%ld tap=%lu/%lu lp%lu wk=ff%ld s%lu mod=%luus cc=%luus",
             (unsigned long)isr_drop, (unsigned long)pub_drop, (unsigned long)event_bus_take_max_fill(),
             (long)d.rgap_ms, (long)d.dgap_ms, (unsigned long)d.clk, (unsigned long)d.prs, (unsigned long)d.lng,
             (long)d.wff_ms, (unsigned long)d.wslow,
             (unsigned long)face_modular_take_tick_max_us(), (unsigned long)control_center_take_live_max_us());
}

/* 2026-12-07 teşhis: LVGL indev olayları (yalnız sayım; tıklama kaybı oranı = clk / prs) */
static void diag_indev_cb(lv_event_t* e)
{
    switch (lv_event_get_code(e)) {
        case LV_EVENT_PRESSED:      s_diag_prs++; break;
        case LV_EVENT_CLICKED:      s_diag_clk++; break;
        case LV_EVENT_LONG_PRESSED: s_diag_lng++; break;
        default: break;
    }
}

/* 2026-12-10 ekran ESD bekçisi (co5300_esd_kontrol): ekran ≥ 1,5 sn'dir açıkken 2 sn'de bir. Panel yeniden kurulduysa
 * kompozitör bırakılır ve tam ekran çizilir; olay günlüğüne yazılır. */
static void esd_tmr_cb(lv_timer_t*)
{
    static int64_t acik_us = 0;
    if (power_service_get_state() == POWER_STATE_DISPLAY_OFF) { acik_us = 0; return; }
    const int64_t now = esp_timer_get_time();
    if (!acik_us) { acik_us = now; return; }
    if (now - acik_us < 1500000) return;
    if (co5300_esd_kontrol()) {
        kompozitor_durdur_tam();
        lv_obj_invalidate(lv_screen_active());
        if (lv_layer_top()) lv_obj_invalidate(lv_layer_top());
        evlog_add(EV_ESD, 1, (uint16_t)co5300_esd_kurtarma_sayisi());
    }
}

static void perf_report_cb(lv_timer_t* t)
{
    (void)t;
    co5300_perf_t p; co5300_perf_take(&p);
    if (s_refr_n)
        ESP_LOGI(TAG, "[perf] kare=%lu ort=%lu ms en uzun=%lu ms | flush=%lu piksel=%luk aktarim=%lu ms bekleme=%lu ms",
                 (unsigned long)s_refr_n, (unsigned long)(s_refr_sum_us / s_refr_n / 1000),
                 (unsigned long)(s_refr_max_us / 1000), (unsigned long)p.flushes,
                 (unsigned long)(p.pixels / 1000), (unsigned long)(p.tx_us / 1000), (unsigned long)(p.block_us / 1000));
#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
    /* 2026-12-07 şeritli çizim dökümü: kare başına çizim / aynaya kopya / panele gönderim (ms, ortalama).
     * cizim = kare - flush_cb içinde geçen süre (kopya + gönderim + bekleme); bayt çevirme (LV_COLOR_16_SWAP)
     * çizime dahildir. */
    if (s_refr_n) {
        const uint32_t n = s_refr_n;
        const uint32_t frame_us = s_refr_sum_us / n, blk_us = p.block_us / n;
        ESP_LOGI(TAG, "[perf] serit: cizim~%lu kopya=%lu gonderim=%lu ms/kare | serit=%lu gdma=%lu tek=%lu eski=%lu ayna_px=%luk",
                 (unsigned long)((frame_us > blk_us ? frame_us - blk_us : 0) / 1000),
                 (unsigned long)(p.copy_us / n / 1000), (unsigned long)(p.send_us / n / 1000),
                 (unsigned long)p.strips, (unsigned long)p.async_n, (unsigned long)p.direct_strip,
                 (unsigned long)p.legacy_frames, (unsigned long)(p.mirror_px / 1000));
    }
#endif
    /* 2026-12-07: oyun doğrudan aktarımı (LVGL'i atlar; LVGL karesi sayılmaz) */
    if (p.direct)
        ESP_LOGI(TAG, "[perf] dogrudan=%lu piksel=%luk aktarim=%lu ms (ort %lu us)",
                 (unsigned long)p.direct, (unsigned long)(p.direct_px / 1000), (unsigned long)(p.direct_us / 1000),
                 (unsigned long)(p.direct_us / p.direct));
#if NAR_UI_PROF
    prof_report_window();
#endif
#if NAR_KOMPOZITOR
    kompozitor_perf_yaz();   /* 2026-12-07: kompozitör kareleri LVGL karesi sayılmaz (REFR olayı yok) */
#endif
    s_refr_n = 0; s_refr_sum_us = 0; s_refr_max_us = 0;
}

void ui_service_release_spare_buffer(void)
{
    if (s_early_buf2) { heap_caps_free(s_early_buf2); s_early_buf2 = NULL; }
}

void ui_service_init(void)
{
    ESP_LOGI(TAG, "Initializing LVGL...");

    // Recursive mutex: aynı task LVGL kilidini birden fazla seferden alabilsin.
    // Touch callback (UI task içinde, tick mutex'i tutuyor) ekrana dokunulduğunda
    // power_service_user_activity → ui_service_show_wake_glow çağrısı yapıyor;
    // wake_glow da kendi içinde lock alır → recursive olmazsa deadlock.
    s_lvgl_mutex = xSemaphoreCreateRecursiveMutex();
    configASSERT(s_lvgl_mutex);

    lv_init();

    // Display oluştur
    s_disp = lv_display_create(CO5300_H_RES, CO5300_V_RES);

    // Default temayı dark modda başlat — başlatılmazsa LVGL scrollbar rengini
    // rastgele/yeşil kullanabiliyor. Dark modda scrollbar gri/saydam olur.
    lv_theme_t* th = lv_theme_default_init(s_disp,
        lv_palette_main(LV_PALETTE_BLUE),
        lv_palette_main(LV_PALETTE_GREY),  // CYAN yeşil bileşeni nedeniyle scrollbar'ı yeşil gösterebilir
        true,                               // dark mode
        &lv_font_montserrat_14);
    lv_display_set_theme(s_disp, th);

    // ─── Display buffer allocation — smart ladder (v1.4.54, audit #6 fix) ──
    //
    // Boot heap fragmentation'a karşı dayanıklılık: önce DISPLAY_BUF_LINES
    // (target=80), başarısızsa graceful linear fallback (-20 step) ile
    // büyük adımlardan kaçın. Mevcut log seviyesinde "achieved vs target"
    // farkı + DMA-RAM contiguous miktar ile boot zamanı debug info.
    //
    // Ladder: 80 → 60 → 40 → 20 → 10 → 8 (regression dar penceresi).
    static const uint16_t k_lines_ladder[] = {
        DISPLAY_BUF_LINES,  // target (os_config.h: 80)
        60, 40, 20, 10, 8
    };

    size_t lines     = 0;
    void*  buf1      = NULL;
    void*  buf2      = NULL;
    size_t part_size = 0;
    bool   single_buf = false;

    /* Boot anındaki DMA-RAM contiguous max — fragmentation göstergesi */
    size_t dma_free_max = heap_caps_get_largest_free_block(
                              MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    ESP_LOGI(TAG, "DMA-RAM contiguous max at boot: %u B (~%u KB)",
             (unsigned)dma_free_max, (unsigned)(dma_free_max / 1024));
    ESP_LOGI(TAG, "[perf] ic RAM: bos=%u B, en buyuk blok=%u B, en dusuk=%u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));

    if (s_early_buf1) {
        buf1 = s_early_buf1; buf2 = s_early_buf2; lines = s_early_lines;
        part_size = lines * CO5300_H_RES * CO5300_COLOR_SIZE;
        single_buf = (buf2 == NULL);
    }
    for (size_t i = 0; !buf1 && i < sizeof(k_lines_ladder) / sizeof(k_lines_ladder[0]); i++) {
        lines = k_lines_ladder[i];
        part_size = (size_t)lines * CO5300_H_RES * CO5300_COLOR_SIZE;

        /* Try double-buffer */
        buf1 = heap_caps_aligned_alloc(64, part_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        buf2 = heap_caps_aligned_alloc(64, part_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        if (buf1 && buf2) {
            single_buf = false;
            break;
        }
        if (buf1) { heap_caps_free(buf1); buf1 = NULL; }
        if (buf2) { heap_caps_free(buf2); buf2 = NULL; }

        /* Try single-buffer at this size */
        buf1 = heap_caps_aligned_alloc(64, part_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        if (buf1) {
            single_buf = true;
            break;
        }
    }

    configASSERT(buf1);

#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
    const size_t target_lines = (size_t)NAR_STRIP_LINES;
#else
    const size_t target_lines = (size_t)DISPLAY_BUF_LINES;
#endif
    if (single_buf) {
        ESP_LOGW(TAG, "LVGL buffer: PARTIAL single (%u B, lines=%u) "
                      "FALLBACK from target=%u (DMA-RAM short — render perf degraded)",
                 (unsigned)part_size, (unsigned)lines, (unsigned)target_lines);
        lv_display_set_buffers(s_disp, buf1, NULL, part_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
    } else if (lines == target_lines) {
        ESP_LOGI(TAG, "LVGL buffer: PARTIAL (%u B x2, lines=%u) target HIT",
                 (unsigned)part_size, (unsigned)lines);
        lv_display_set_buffers(s_disp, buf1, buf2, part_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
    } else {
        ESP_LOGW(TAG, "LVGL buffer: PARTIAL (%u B x2, lines=%u) "
                      "FALLBACK from target=%u (DMA-RAM fragmentation)",
                 (unsigned)part_size, (unsigned)lines, (unsigned)target_lines);
        lv_display_set_buffers(s_disp, buf1, buf2, part_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
    }
    lv_display_set_flush_cb(s_disp, co5300_lvgl_flush_cb);
#if NAR_FB_DOUBLE
    /* 2026-12-07: gönderim ekran_tx görevinde; LVGL iki tampon arasında beklerken meşgul döngü yerine bloklanır.
     * Kip PARTIAL + 2 tam kare PSRAM tamponu: her alan tamponun başına bitişik çizilir ve flush'tan sonra tampon
     * değişir; alan her seferinde baştan çizildiği için tamponlar arası kirli alan eşitlemesi gerekmez (DIRECT
     * kipteki refr_sync_areas kopyası yok). */
    lv_display_set_flush_wait_cb(s_disp, co5300_lvgl_flush_wait_cb);
#endif
    /* 2026-12-04: CO5300 sütun/satır penceresi çift başlangıç + çift genişlik ister. Kısmi geçersiz kılma
     * (saniye ibresi) tek koordinat üretince görüntü kayıyordu: alanlar çift sınıra yuvarlanır. */
    lv_display_add_event_cb(s_disp, even_rounder_cb, LV_EVENT_INVALIDATE_AREA, NULL);
    lv_display_add_event_cb(s_disp, perf_refr_cb, LV_EVENT_REFR_START, NULL);
    lv_display_add_event_cb(s_disp, perf_refr_cb, LV_EVENT_REFR_READY, NULL);
    lv_timer_create(perf_report_cb, 5000, NULL);
    lv_timer_create(esd_tmr_cb, 2000, NULL);   /* 2026-12-10: ekran ESD bekçisi */

    ESP_LOGI(TAG, "LVGL init OK");
}

// ─── ui_service_register_touch ───────────────────────────────────────────────

void ui_service_register_touch(void)
{
    s_touch_dev = lv_indev_create();
    lv_indev_set_type(s_touch_dev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_touch_dev, touch_read_cb);
    if (!s_ts_task) xTaskCreatePinnedToCore(ts_task, "dokunma", 3072, NULL, configMAX_PRIORITIES - 3, &s_ts_task, 0);
    /* v1.2.6 (2026-05-22): 350 → 200 ms. Önceki değer çok uzundu — kullanıcı
     * Launcher edit mode için long-press yaparken 350 ms beklemeden parmağını
     * kaldırıyor → CLICKED tetikleniyor → app launch oluyor. 200 ms hala
     * normal tap'ten net ayırt edilebilir ama hissedilir kısa. */
    /* 2026-12-06: 200 → 400 ms (LVGL varsayılanı). LVGL süreyi kendi saatiyle ölçer; arayüz bir kare ~200 ms
     * takıldığında kısa dokunuş da LONG_PRESSED alıp tıklama kayboluyordu (seçici, menü). */
    lv_indev_set_long_press_time(s_touch_dev, 400);

    /* TOUCH RESPONSIVENESS — Apple Watch level "first tap = action".
     * ─────────────────────────────────────────────────────────────────
     * LVGL default scroll_limit=10 px FT3168 jitter envelope'u (sample
     * başına 1-5 px) için fazla dar:
     *   - 2-3 sample boyunca biriken jitter 10 px'i aşar →
     *     LVGL press_moved=1 → CLICKED suppressed → kullanıcı 2-3 kez
     *     dokunmak zorunda.
     *
     * scroll_limit=20: jitter dairemizden (4 px lock + tolerance) büyük;
     * gerçek scroll niyetini yine yakalar ama jitter CLICKED suppress
     * etmez. (LVGL 9.2'de set_gesture_limit API'si yok — gesture eşiği
     * default 50 px kalır, jitter pratik olarak bunu aşmadığı için
     * sorun değil.) */
    lv_indev_set_scroll_limit(s_touch_dev, 20);
    /* 2026-12-08: bırakınca uzun süzülme her listede (LVGL varsayılanı %10/okuma → %4; menüdeki gibi) */
    lv_indev_set_scroll_throw(s_touch_dev, 4);
    lv_indev_add_event_cb(s_touch_dev, diag_indev_cb, LV_EVENT_ALL, NULL);   /* 2026-12-07 teşhis: yalnız sayım */

    ESP_LOGI(TAG, "Touch input registered (scroll_limit=20)");
}

// ─── ui_service_tick ─────────────────────────────────────────────────────────

uint32_t ui_service_tick(void)
{
    xSemaphoreTakeRecursive(s_lvgl_mutex, portMAX_DELAY);
    uint32_t next = lv_timer_handler();
    xSemaphoreGiveRecursive(s_lvgl_mutex);
    return next;
}

// ─── ui_service_lock / unlock ────────────────────────────────────────────────

void ui_service_lock(void)
{
    /* NULL-safe: sync wake modunda task_ui spawn edilmediği için
     * ui_service_init çağrılmamış olabilir → s_lvgl_mutex NULL kalır.
     * Eskiden bu durumda xSemaphoreTakeRecursive(NULL, ...) PANIC ediyordu
     * → saat 60 sn'de cycle reboot oluyordu (kullanıcı raporu 2026-05-12).
     * UI yoksa kilit gereksiz → no-op. */
    if (!s_lvgl_mutex) return;
    xSemaphoreTakeRecursive(s_lvgl_mutex, portMAX_DELAY);
}

void ui_service_unlock(void)
{
    if (!s_lvgl_mutex) return;
    xSemaphoreGiveRecursive(s_lvgl_mutex);
}

// ─── Wake glow (Apple Watch tarzı uyandırma çerçevesi) ───────────────────────
//
// Ekran DISPLAY_OFF'tan açılınca üst katmanda (lv_layer_top) mavi, köşeleri
// yuvarlatılmış bir çerçeve gösterilir ve opaklığı LV_OPA_COVER'dan 0'a
// animasyonla düşürülür → animasyon biter bitmez silinir.
//
// 2026-12-07 (akıcılık): eskiden çerçeve TAM EKRAN tek nesneydi; opaklık her
// adımda değişince LVGL bütün ekranı (410×502) yeniden çiziyordu → uyanıştan
// sonraki ~440 ms boyunca her kare tam ekran, kısa dokunuşlar kaçıyordu.
// Artık çerçeve dört ince kenar şeridinden (üst / alt / sol / sağ) oluşur: her
// şerit, aynı tam ekran yuvarlak çerçeveyi çocuk olarak taşır ve kendi alanına
// kırpar (LVGL çocukları ebeveyn alanına kırpar). Görünüm aynı kalır, yalnız
// kenar şeritleri geçersiz kılınır (~%30 alan).

#define WAKE_GLOW_RADIUS  70   /* köşe yarıçapı (eskisiyle aynı) */
#define WAKE_GLOW_BORDER   6   /* çerçeve kalınlığı (eskisiyle aynı) */
#define WAKE_GLOW_STRIPS   4

static lv_obj_t* s_wake_glow[WAKE_GLOW_STRIPS] = {NULL, NULL, NULL, NULL};

static void wake_glow_opa_cb(void* var, int32_t v)
{
    (void)var;
    // style_opa (cascade) — çocuktaki border dahil tüm boyamayı oranlar.
    for (int i = 0; i < WAKE_GLOW_STRIPS; i++)
        if (s_wake_glow[i]) lv_obj_set_style_opa(s_wake_glow[i], (lv_opa_t)v, 0);
}

static void wake_glow_clear(void)
{
    if (s_wake_glow[0]) lv_anim_delete(s_wake_glow[0], NULL);
    for (int i = 0; i < WAKE_GLOW_STRIPS; i++) {
        if (s_wake_glow[i]) { lv_obj_delete(s_wake_glow[i]); s_wake_glow[i] = NULL; }
    }
}

static void wake_glow_done_cb(lv_anim_t* a)
{
    (void)a;
    for (int i = 0; i < WAKE_GLOW_STRIPS; i++) {
        if (s_wake_glow[i]) { lv_obj_delete(s_wake_glow[i]); s_wake_glow[i] = NULL; }
    }
}

/* Kırpan şerit + içinde tam ekran yuvarlak çerçeve (şeride göre kaydırılmış). */
static lv_obj_t* wake_glow_strip(lv_obj_t* top, int32_t x, int32_t y, int32_t w, int32_t h)
{
    lv_obj_t* st = lv_obj_create(top);
    lv_obj_remove_style_all(st);
    lv_obj_set_pos(st, x, y);
    lv_obj_set_size(st, w, h);
    lv_obj_set_style_bg_opa(st, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(st, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(st, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_opa(st, LV_OPA_COVER, 0);   // Başlangıçta tam görünür → ease-out ile saydamlaş.

    // Mavi parlayan çerçeve — Apple Watch tarzı squircle (yuvarlatılmış-dikdörtgen).
    // Tek katman border, outline yok. (Outline farklı opacity'de fade ediyor ve
    // border söndükçe içte ikinci bir çizgi gibi gözüküyordu — "tekrar çiziliyor"
    // izlenimi.)
    lv_obj_t* fr = lv_obj_create(st);
    lv_obj_remove_style_all(fr);
    lv_obj_set_size(fr, CO5300_H_RES, CO5300_V_RES);
    lv_obj_set_pos(fr, -x, -y);
    lv_obj_set_style_bg_opa(fr, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(fr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(fr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(fr, WAKE_GLOW_RADIUS, 0);
    lv_obj_set_style_border_width(fr, WAKE_GLOW_BORDER, 0);
    lv_obj_set_style_border_side(fr, LV_BORDER_SIDE_FULL, 0);
    lv_obj_set_style_border_color(fr, lv_color_make(0x0A, 0x84, 0xFF), 0);  // iOS systemBlue
    lv_obj_set_style_border_opa(fr, LV_OPA_COVER, 0);
    return st;
}

void ui_service_show_wake_glow(void)
{
    /* NULL-safe: ui_service_init çağrılmamışsa (sync wake mode) LVGL yok →
     * wake glow çağrılamaz, panic'i önle. */
    if (!s_lvgl_mutex) return;
    ui_service_lock();

    // Önceki overlay hâlâ varsa temizle (üst üste binme korumalı tetikleme)
    wake_glow_clear();
    /* 2026-12-07 teşhis: uyanış anı (SLPOUT sonrası; ilk kare ve yavaş kare sayımı perf_refr_cb'de) */
    s_diag_wake_us = esp_timer_get_time(); s_diag_wake_first = true; s_diag_wslow = 0;

    lv_obj_t* top = lv_layer_top();
    const int32_t W = CO5300_H_RES, H = CO5300_V_RES, R = WAKE_GLOW_RADIUS, B = WAKE_GLOW_BORDER;
    /* üst / alt şerit köşe kavislerini içerir (R yükseklik); sol / sağ şerit aradaki düz kenar */
    s_wake_glow[0] = wake_glow_strip(top, 0,     0,     W, R);
    s_wake_glow[1] = wake_glow_strip(top, 0,     H - R, W, R);
    s_wake_glow[2] = wake_glow_strip(top, 0,     R,     B, H - 2 * R);
    s_wake_glow[3] = wake_glow_strip(top, W - B, R,     B, H - 2 * R);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_wake_glow[0]);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
    /* v1.2.1 (2026-05-18): 500 ms linear → 380 ms quintic ease-out.
     * Wake glow "modal sheet present/dismiss" kategorisinde (HIG ~350-400 ms);
     * 500 ms biraz uzun, linear "mekanik" his veriyordu. Quint son frame'lerde
     * yumuşak söner, wear_motion karakteriyle eşleşir. */
    lv_anim_set_time(&a, WEAR_ANIM_SLOW);   /* 380 ms */
    lv_anim_set_delay(&a, 60);              // ekran tam açılınca beliriyor gibi
    lv_anim_set_path_cb(&a, wear_anim_path_ease_out_quint);
    lv_anim_set_exec_cb(&a, wake_glow_opa_cb);
    lv_anim_set_completed_cb(&a, wake_glow_done_cb);
    lv_anim_start(&a);

    ui_service_unlock();
}


// ─── Kaydırma-tıklama ayrımı (C6 Session 17 portu) ───────────────────────────

int32_t ui_service_touch_travel_px(void)
{
    return s_ts_travel_max;
}

void ui_service_note_scroll(void)
{
    s_last_scroll_us = esp_timer_get_time();
}

bool ui_service_scroll_recent(uint32_t within_ms)
{
    if (s_last_scroll_us == 0) return false;
    return (esp_timer_get_time() - s_last_scroll_us) < (int64_t)within_ms * 1000;
}

// ─── Teşhis: dokunmatik durum satırı ([beat] logu) ───────────────────────────

void ui_service_debug_state(char* out, unsigned n)
{
    snprintf(out, n, "down=%d early=%d(dir%d) lock=%d gdir=%d cc=%d trv=%d scr=%d",
             (int)s_ts_down, (int)s_swipe_early, (int)s_swipe_early_dir,
             (int)s_swipe_locked, (int)g_swipe_dir,
             (int)control_center_is_open(),
             (int)s_ts_travel_max, (int)ui_service_scroll_recent(300));
}

// ─── LVGL ağaç dökümü (komut servisi `ui dump`) ──────────────────────────────

static void dump_obj_rec(lv_obj_t* obj, int depth, ui_dump_line_fn_t out, void* ctx,
                         int* budget)
{
    if (!obj || *budget <= 0) return;
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return;
    lv_area_t a; lv_obj_get_coords(obj, &a);
    const lv_obj_class_t* cls = lv_obj_get_class(obj);
    const char* cname = "obj";
    if (cls == &lv_label_class)         cname = "label";
    else if (cls == &lv_image_class)    cname = "img";
    else if (cls == &lv_button_class)   cname = "btn";
    else if (cls == &lv_arc_class)      cname = "arc";
    else if (cls == &lv_slider_class)   cname = "slider";
    else if (cls == &lv_textarea_class) cname = "textarea";
    char line[160];
    int n = snprintf(line, sizeof(line), "%*s%s %p [%d,%d %dx%d]%s",
                     depth * 2, "", cname, (void*)obj,
                     (int)a.x1, (int)a.y1,
                     (int)(a.x2 - a.x1 + 1), (int)(a.y2 - a.y1 + 1),
                     lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE) ? " C" : "");
    if (cls == &lv_label_class && n > 0 && n < (int)sizeof(line)) {
        const char* t = lv_label_get_text(obj);
        /* tw = metnin gerçek piksel genişliği (tek satır varsayımı) */
        const lv_font_t* f = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
        int32_t tw = t ? lv_text_get_width(t, (uint32_t)strlen(t), f,
                                           lv_obj_get_style_text_letter_space(obj, LV_PART_MAIN)) : 0;
        snprintf(line + n, sizeof(line) - n, " tw=%d \"%.40s\"", (int)tw, t ? t : "");
    }
    out(line, ctx);
    (*budget)--;
    uint32_t cnt = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < cnt && *budget > 0; i++)
        dump_obj_rec(lv_obj_get_child(obj, i), depth + 1, out, ctx, budget);
}

void ui_service_dump_tree(ui_dump_line_fn_t out, void* ctx)
{
    if (!out) return;
    ui_service_lock();
    int budget = 400;   /* satır üst sınırı — seri kanalı boğmasın */
    lv_obj_t* scr = lv_screen_active();
    if (scr) dump_obj_rec(scr, 0, out, ctx, &budget);
    lv_obj_t* top = lv_layer_top();
    if (top && lv_obj_get_child_count(top) > 0) {
        out("-- top layer --", ctx);
        dump_obj_rec(top, 0, out, ctx, &budget);
    }
    ui_service_unlock();
    if (budget <= 0) out("-- (truncated) --", ctx);
}


/* 2026-12-05: köşe eğrisi taraması — görünür içerik (yazı, resim, düğme, dolu kutu) yuvarlak ekran köşesinin
 * dışında kalan bir noktaya taşıyor mu. Tam ekran arka planlar sayılmaz. `ui kose` komutu kullanır. */
static bool corner_out(int32_t x, int32_t y, int32_t R)
{
    const int32_t W = CO5300_H_RES, H = CO5300_V_RES;
    int32_t cx = -1, cy = -1;
    if (x < R && y < R)                 { cx = R;         cy = R; }
    else if (x >= W - R && y < R)       { cx = W - 1 - R; cy = R; }
    else if (x < R && y >= H - R)       { cx = R;         cy = H - 1 - R; }
    else if (x >= W - R && y >= H - R)  { cx = W - 1 - R; cy = H - 1 - R; }
    else return false;
    int32_t dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy > R * R;
}

static void corner_rec(lv_obj_t* o, int32_t R, ui_dump_line_fn_t out, void* ctx, int* budget)
{
    if (!o || *budget <= 0 || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    lv_area_t a; lv_obj_get_coords(o, &a);
    const int32_t w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    const bool is_lbl = lv_obj_check_type(o, &lv_label_class);
    const bool is_img = lv_obj_check_type(o, &lv_image_class);
    const bool filled = lv_obj_get_style_bg_opa(o, LV_PART_MAIN) > LV_OPA_10;
    const bool full   = w >= CO5300_H_RES - 4 && h >= 200;
    if ((is_lbl || is_img || filled) && !full) {
        /* kutunun köşeleri yerine kenar boyunca birkaç nokta (yuvarlatılmış kutular için 6 px içeriden) */
        const int32_t in = filled ? 6 : 0;
        const int32_t pts[4][2] = { {a.x1 + in, a.y1 + in}, {a.x2 - in, a.y1 + in}, {a.x1 + in, a.y2 - in}, {a.x2 - in, a.y2 - in} };
        for (int i = 0; i < 4; i++) {
            if (a.y2 < 0 || a.y1 >= CO5300_V_RES) break;   /* kaydırılıp ekran dışında */
            if (corner_out(pts[i][0], pts[i][1], R)) {
                char line[160];
                snprintf(line, sizeof line, "%s %ld,%ld %ldx%ld '%.30s'", is_lbl ? "yazi" : is_img ? "resim" : "kutu",
                         (long)a.x1, (long)a.y1, (long)w, (long)h, is_lbl ? lv_label_get_text(o) : "");
                out(line, ctx); (*budget)--;
                break;
            }
        }
    }
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) corner_rec(lv_obj_get_child(o, i), R, out, ctx, budget);
}

void ui_service_corner_scan(int32_t R, ui_dump_line_fn_t out, void* ctx)
{
    if (!out) return;
    ui_service_lock();
    int budget = 60;
    corner_rec(lv_screen_active(), R, out, ctx, &budget);
    corner_rec(lv_layer_top(), R, out, ctx, &budget);
    ui_service_unlock();
}

bool ui_service_ekran_mesgul(void)
{
    return s_ts_down || kompozitor_aktif();
}
