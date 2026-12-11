#pragma once
/**
 * @brief UI Service - LVGL initialization and render loop bridge.
 *
 * Owns the LVGL mutex. All lv_* calls from any task must go through
 * ui_service_lock() / ui_service_unlock() to be thread-safe.
 */

#include <lvgl.h>
#include <stdint.h>

/** Init LVGL, register display driver (co5300_lvgl_flush_cb). */
void ui_service_init(void);

/** Çizim tamponlarını (iç DMA RAM) açılışın başında ayırır; Wi-Fi/BLE başlamadan ÖNCE çağrılmalı. */
void ui_service_reserve_buffers(void);
/** Erken ayrılan ikinci tamponu bırakır (iç RAM yetmezse; ui_service_init'ten ÖNCE). */
void ui_service_release_spare_buffer(void);
/** Kısmi çizim alanı hizası (teşhis). */
void ui_service_set_round_align(int a);
int  ui_service_get_round_align(void);

/** Register FT3168 as LVGL input device. */
void ui_service_register_touch(void);

/**
 * Call in the UI task loop.
 * Acquires mutex, calls lv_timer_handler(), releases mutex.
 * @return ms until next lv_timer_handler() call is needed.
 */
uint32_t ui_service_tick(void);

/** Acquire LVGL mutex (for cross-task UI updates, e.g., from sensor task). */
void ui_service_lock(void);

/** Release LVGL mutex. */
void ui_service_unlock(void);

/**
 * Swipe yönü — touch_read_cb tarafından set edilir, okunduktan sonra sıfırlanmalı.
 *  0 = yok,  -1 = sol,  +1 = sağ,  -2 = yukarı,  +2 = aşağı
 */
extern volatile int8_t g_swipe_dir;

/**
 * Swipe tespitini geçici olarak kilitle/aç.
 * Slider gibi yatay sürükleme kullanan widgetlar basılıyken kilitleyin,
 * bırakılınca açın — sürüklemenin yanlışlıkla "geri" swipe sayılmasını engeller.
 */
void ui_service_lock_swipe(bool lock);

/** Mevcut swipe lock durumunu döner. app_manager swipe-driven nav'i bypass
 *  etmek için kullanır (slider drag sırasında release sonrası fake nav'ı önler). */
bool ui_service_is_swipe_locked(void);
/* 2026-12-07: bu jestte yatay kaydırma erken algılandı mı (parmak henüz kalkmamış olabilir). Dokunma örnekleri
 * toplu işlendiğinde kalkış, sayfa geçişinden önce kadrana ulaşabiliyor; tıklama işleyicileri bunu sorar. */
bool ui_service_swipe_in_gesture(void);

/**
 * Apple Watch tarzı uyandırma efekti.
 * Ekran karanlıktan açıldığında çağırılır: ekranın kenarında kısa süreliğine
 * mavi bir çerçeve belirir ve yumuşakça kaybolur.
 *
 * Thread-safe: kendi içinde ui_service_lock() alır.
 */
void ui_service_show_wake_glow(void);

/* Session 33: bu dokunuşta parmağın başlangıçtan en fazla kaç piksel
 * uzaklaştığı (HAM dokunmatik verisi). Kaydırılabilir listeler tıklamayı
 * yok saymak için kullanır — LVGL'nin kendi ölçümü, jitter yumuşatması
 * yüzünden gerçek hareketi olduğundan az görüyor. */
int32_t ui_service_touch_travel_px(void);

/* Kaydırılabilir kaplar LV_EVENT_SCROLL'da ui_service_note_scroll() çağırır;
 * tıklama işleyicileri ui_service_scroll_recent(ms) ile "az önce kaydırıldı mı"
 * diye bakar. Dokunuşun sürücü tarafında parçalanmasına karşı dayanıklıdır. */
void ui_service_note_scroll(void);
/** 2026-12-08: bırakınca süzülme (kesirli üstel yavaşlama, τ 400 ms). vx/vy px/ms, parmak yönünde. */
void ui_suzulme_baslat(lv_obj_t* obj, float vx, float vy);
void ui_suzulme_durdur(void);
/* 2026-12-08: kullanıcı ekranla etkileşimde mi (parmak ekranda ya da kompozitör kaydırma / geçiş çiziyor). Konum
 * taraması gibi işler bunu kısa süre bekleyebilir. Her görevden okunabilir. */
bool ui_service_ekran_mesgul(void);
bool ui_service_scroll_recent(uint32_t within_ms);

/** GEÇİCİ TEŞHİS (Session 13 akıcılık ölçümü): dokunmatik durum bayraklarını
 *  tek satır string'e yazar — [beat] loguna eklenir. */
void ui_service_debug_state(char* out, unsigned n);

/** 2026-12-07 teşhis ([beat] satırı; dokunma mantığını DEĞİŞTİRMEZ, yalnız okur). Son çağrıdan beri:
 *  rgap = ekran açıkken iki touch_read_cb arası en uzun süre (ms; > 2 sn olanlar ekran kapalı sayılıp alınmaz),
 *  dgap = dokunuş başındaki okuma arası (s_ts_down_gap_ms) en büyüğü, prs / clk / lng = LVGL indev PRESSED /
 *  CLICKED / LONG_PRESSED sayıları, wff = son uyanışta uyandırma çerçevesinden ilk karenin bitişine ms (-1 = yok),
 *  wslow = uyanıştan sonraki ilk 1 sn'de > 50 ms süren kare sayısı. Okuyunca sıfırlanır. */
typedef struct {
    int32_t  rgap_ms, dgap_ms;
    uint32_t prs, clk, lng;
    int32_t  wff_ms;
    uint32_t wslow;
} ui_diag_t;
void ui_service_take_diag(ui_diag_t* out);
/** [beat] satırına eklenen akıcılık teşhisi (ui_service_take_diag + olay yolu + kadran / CC zamanlayıcı süreleri).
 *  Biçim: "ev=d<isr>/<pub> q<en dolu> tch=rg<ms> dg<ms> tap=<clk>/<prs> lp<n> wk=ff<ms> s<n> mod=<us> cc=<us>".
 *  Sayaçları sıfırlar; UI görevinden çağrılır. */
void ui_service_diag_line(char* out, unsigned n);

/* ── Otonom test yardımcıları (komut servisi `tap`, `drag`, `ui dump`) ──────
 * inject_tap: touch_read_cb'ye sentetik PRESSED(x,y) hold_ms boyunca, sonra
 * RELEASED verir → LVGL gerçek tık gibi işler (CLICKED). Herhangi bir
 * task'tan çağrılabilir (volatile). */
void ui_service_inject_tap(int32_t x, int32_t y, uint32_t hold_ms);

/* inject_drag: (x0,y0)→(x1,y1) doğrusal sürükleme, dur_ms boyunca PRESSED
 * (ara noktalar enterpole edilir), sonra RELEASED. Scroll testi için. */
void ui_service_inject_drag(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                            uint32_t dur_ms);

/* dump_tree: aktif ekranın görünür LVGL nesnelerini (sınıf, koordinat,
 * etiket metni + piksel genişliği) satır satır `out`'a yazar. Kendi içinde
 * ui_service_lock() alır — LVGL task'ından ÇAĞIRMA. */
typedef void (*ui_dump_line_fn_t)(const char* line, void* ctx);
void ui_service_dump_tree(ui_dump_line_fn_t out, void* ctx);
/** Köşe eğrisi taraması: köşe dışına taşan görünür içerik (R = köşe yarıçapı px). */
void ui_service_corner_scan(int32_t R, ui_dump_line_fn_t out, void* ctx);
/** 2026-12-07 UI profilleyici (NAR_UI_PROF): açılıştan beri ekran (uygulama / kadran / geçiş) başına kare sayısı,
 * ortalama ve en uzun kare süresi. reset=true sonra birikmiş sayaçları sıfırlar. ui_service_lock() alır —
 * LVGL görevinden ÇAĞIRMA. Seri komut: `prof` / `prof sifirla`. */
void ui_service_prof_dump(ui_dump_line_fn_t out, void* ctx, bool reset);

/** Teshis: son ham dokunma orneklerini yazar ve sifirlar. */
void ui_service_touch_trace_dump(void (*emit)(const char*));

