/**
 * @file launcher_app.cpp
 * @brief Ana ekran — Apple Watch tarzı BAL PETEĞİ (honeycomb) launcher
 *
 * Session 33: Kare-ızgara (3 sütun, ikon + altında isim) düzeni bırakıldı;
 * yerine Apple Watch'un "grid view" bal peteği geldi. Düzen kardeş proje
 * narRtos-wear-c6'dan (Session 23) portlandı; board sabitleri bu depodaki
 * üç varyanta göre ayarlandı (240 yuvarlak / 368x448 / 410x502).
 *
 *   • Daire ikonlar altıgen kafeste — satırlar sırayla 3 / 2 / 3 / 2 …
 *     kapasiteli, her satır kendi içinde ortalanır → komşu satırlar yarım
 *     adım kaymış olur (petek görünümü).
 *   • BALIK GÖZÜ (fisheye) ölçekleme: ekran merkezine yakın ikon büyük,
 *     kenara gidildikçe küçülür. s = R² / (R² + k·d²) — karekök yok,
 *     C6'da (FPU'suz RISC-V) tamsayı aritmetiğiyle çalışır.
 *   • Dikey kaydırma: uygulama sayısı arttıkça petek yukarı/aşağı kayar,
 *     ikonlar kaydıkça yeniden ölçeklenir. YATAY kaydırma YOK — yatay
 *     swipe global "geri" jesti olarak kalmalı (app_manager check_swipe).
 *   • İsim etiketi yok (Apple Watch'ta da yok); ikona basılı tutulunca
 *     ikonun yanında beyaz bir "pill" içinde uygulama adı belirir.
 *
 * Korunanlar: watch/wifi/batarya üst şeridi, uzun-bas → düzenleme modu,
 * (-) rozeti + kaldırma onayı, batarya event'i, geri jesti.
 */

#include "../games/game_icons.h"
#include <sdkconfig.h>
#include "launcher_app.h"
#include "../../core/app_manager.h"
#include "../../core/os_config.h"
#include "../../core/event_bus.h"
#include "../../services/ui_service.h"
#include "../../services/ui_prescale.h"
#include <math.h>
#include "../../services/kompozitor.h"   /* 2026-12-07: menü kaydırma kompozitörü (NAR_MENU_KOMP) */
#include "src/core/lv_obj_scroll_private.h"   /* 2026-12-08: lv_obj_scroll_by_raw (360° kaydırma) */
#include "src/core/lv_obj_draw_private.h"  /* lv_obj_get_ext_draw_size (lv_snapshot ile aynı alan) */
#include "src/misc/lv_area_private.h"    /* lv_area_intersect */
#include "../../services/power_service.h"
#include <esp_heap_caps.h>   /* 2026-12-07: tam boy simgeler önceden ölçeklenir */
#include "../../services/wifi_service.h"
#include "../../drivers/power/axp2101_driver.h"
#include "../../assets/partly_cloud_icon.h"
#include "../../assets/app_icons.h"   /* 2026-12-05: Material Symbols Rounded, Apple tarzı dolu simgeler */
#include "../../assets/location_icon.h"
#include "../../assets/memo_icons.h"   /* 2026-12-09 Voice Memos */   /* 2026-12-07: tools/pin_ikon_uret.py */
#include "../../apps/store/store_state.h"   /* v1.2.6: downloadable tile runtime */
#include "../../../include/wear_motion.h"
#include <esp_timer.h>   /* v1.2.6: manuel long-press timing */
#include <nvs.h>
#include <lvgl.h>
#include <esp_log.h>
#include <time.h>

static const char* TAG = "Home";

/* ╔═══════════════════════════════════════════════════════════════════════╗
 * ║ GEÇİCİ TEST (Session 43): petek dikey kaydırmasını görmek için sahte  ║
 * ║ ikonlar. Tıklanınca hiçbir şey açmaz (id=APP_ID_COUNT → launch reddi).║
 * ║ Test bitince 0 yapın / bloğu silin.                                   ║
 * ╚═══════════════════════════════════════════════════════════════════════╝ */
#define LAUNCHER_DEMO_ICONS 0

/* Saat label'ı tek parça olduğunda Montserrat (proportional) fontunda
 * "1" ve "0" gibi rakamların glyph genişlikleri farklı olduğu için
 * dakika değiştikçe rakamlar yan yana kayıp bulanık görünüyordu.
 * Watchface'deki gibi her digit kendi sabit-konum label'ına alındı. */
static lv_obj_t*   s_t_h0      = NULL;  /* saat onlar  */
static lv_obj_t*   s_t_h1      = NULL;  /* saat birler */
static lv_obj_t*   s_t_m0      = NULL;  /* dakika onlar  */
static lv_obj_t*   s_t_m1      = NULL;  /* dakika birler */
static lv_obj_t*   s_lbl_bat   = NULL;
static lv_obj_t*   s_lbl_wifi  = NULL;
static lv_timer_t* s_clk_timer = NULL;
static lv_obj_t*   s_scroll    = NULL;   /* dikey kaydırılan görüş penceresi */
static lv_obj_t*   s_canvas    = NULL;   /* sabit boyutlu petek tuvali */
static lv_obj_t*   s_pill      = NULL;   /* basılı tutunca çıkan isim balonu */
static lv_obj_t*   s_pill_lbl  = NULL;

/* ─── Batarya ikon güncelleme yardımcısı ──────────────────────────────────────
 *
 * Üst-sağ köşedeki batarya etiketini gerçek PMIC durumuna göre günceller.
 * Event geldiğinde event içeriğini kullanmak yerine doğrudan AXP2101'i
 * sorguluyoruz — bu sayede:
 *   1) Pil takılı değilse (USB-only)            → LV_SYMBOL_USB    (cyan)
 *   2) Şarj olurken                              → LV_SYMBOL_CHARGE (yeşil)
 *   3) Yüzdeye göre 5 kademeli batarya simgesi  → EMPTY/1/2/3/FULL
 *
 * I2C maliyeti: bir kaç register read; power_service zaten saniyede bir kez
 * tetikliyor (event), launcher tarafı bu kadar taze veri işlemekle yükümlü.
 */
static void apply_battery_visual(void)
{
    if (!s_lbl_bat) return;

    axp2101_bat_status_t bat = {};
    if (axp2101_get_bat_status(&bat) != ESP_OK) {
        lv_obj_set_style_text_color(s_lbl_bat, lv_color_make(0x77, 0x77, 0x77), 0);
        lv_label_set_text(s_lbl_bat, LV_SYMBOL_BATTERY_FULL);
        return;
    }

    lv_color_t  col;
    const char* sym;

    if (!bat.bat_present) {
        // Pil takılı değil; sadece USB'den besleniyor
        col = lv_color_make(0x4A, 0xC0, 0xFF);   // cyan
        sym = LV_SYMBOL_USB;
    } else if (bat.charge_state == AXP_CHARGE_CHARGING) {
        col = lv_color_make(0x4F, 0xE0, 0x9D);
        sym = LV_SYMBOL_CHARGE;
    } else if (bat.percent < 10) {
        col = lv_color_make(0xFF, 0x44, 0x44);
        sym = LV_SYMBOL_BATTERY_EMPTY;
    } else if (bat.percent < 30) {
        col = lv_color_make(0xFF, 0x88, 0x44);
        sym = LV_SYMBOL_BATTERY_1;
    } else if (bat.percent < 60) {
        col = lv_color_make(0xFF, 0xCC, 0x00);
        sym = LV_SYMBOL_BATTERY_2;
    } else if (bat.percent < 85) {
        col = lv_color_make(0xCC, 0xCC, 0xCC);
        sym = LV_SYMBOL_BATTERY_3;
    } else {
        col = lv_color_make(0xCC, 0xCC, 0xCC);
        sym = LV_SYMBOL_BATTERY_FULL;
    }

    lv_obj_set_style_text_color(s_lbl_bat, col, 0);
    lv_label_set_text(s_lbl_bat, sym);
}

// ─── Gesture (sola kaydır → saat kadranına dön) ───────────────────────────────

static void gesture_cb(lv_event_t* e)
{
    (void)e;
    lv_indev_t* indev = lv_indev_get_act();
    if (!indev) return;
    if (lv_indev_get_gesture_dir(indev) == LV_DIR_LEFT) {
        app_manager_back();
    }
}

// ─── Tile tıklama ─────────────────────────────────────────────────────────────

/* v1.2.6 (2026-05-22): Apple iOS Home Screen "edit mode" pattern.
 * Downloadable installed tile'a long-press → edit mode aktif. Tüm
 * downloadable tile'ların üzerinde kırmızı (-) badge çıkar. Badge tap →
 * uninstall confirm modal. Edit mode'da herhangi bir tile'a normal tap →
 * edit mode kapanır (launch yok). System tile'lar (Settings, Gallery,
 * Weather, Alarms, Store) long-press'i ignore eder. */
static bool      s_edit_mode        = false;
static lv_obj_t* s_uninstall_modal  = NULL;
static app_id_t  s_uninstall_target = (app_id_t)0;

/* v1.2.6 (2026-05-22): Manuel long-press timing.
 *
 * LVGL'in LONG_PRESSED event'i hassas — kullanıcı 150-250 ms arası tutarsız
 * süre basıyor, threshold'un altında kalan basışlar CLICKED olarak geliyordu.
 * Daha güvenilir: tile_press_cb'de timestamp kaydet, tile_click_cb'de geçen
 * süreyi kontrol et. >= LONG_PRESS_MS ise long-press olarak yorumla. */
static int64_t s_press_start_us = 0;
/* v1.2.6: 250 → 220 ms. Kullanıcı 240 ms civarı basıp kalktığında 250 eşiği
 * geçilmiyor, normal tap olarak yorumlanıp launch oluyordu. 220 ms daha geniş
 * margin verir — long-press tetikleme daha güvenilir. Normal tap (100-150 ms)
 * hala net ayırt edilebilir. */
#define LONG_PRESS_MS 500   /* 2026-12-08: 220 ms normal dokunuşu (+ dokunmatik kalkış doğrulaması) uzun basış sayıp yutuyordu */

/* ─── Board-varyant petek sabitleri (Session 23) ──────────────────────────────
 *
 * HC_TOP       : watch/wifi/batarya şeridinin kapladığı üst bant
 * HC_ICON_D    : merkezdeki (tam ölçek) daire çapı
 * HC_PITCH_X   : aynı satırdaki iki ikon merkezi arası
 * HC_PITCH_Y   : satır aralığı ≈ HC_PITCH_X · √3/2 (düzgün altıgen kafes)
 * HC_FISHEYE_R : balık gözü yarıçapı — merkeze bu kadar uzaklıkta ölçek
 *                ~1/(1+k) olur. Küçültmek küçülmeyi keskinleştirir.
 * HC_MIN_S     : 8.8 sabit-nokta alt sınır (256 = 1.00×)
 *
 * Satır genişliği kontrolü: (n-1)·PITCH_X + ICON_D ≤ SCR_W olmalı.
 *   LCD128 : 2·72 + 62 = 206 ≤ 240 ✓
 *   1.8"   : 2·110 + 92 = 312 ≤ 368 ✓
 *   AMOLED : 2·122 + 102 = 346 ≤ 410 ✓
 */
#define HC_SCR_W        410
#define HC_SCR_H        502
#define HC_TOP          50
#define HC_ICON_D       102
#define HC_PITCH_X      122
#define HC_PITCH_Y      106
#define HC_FISHEYE_R    225
#define HC_WEATHER_SCALE 520          /* 40px asset → ~81px (0.80 × 102) */
#define HC_PAD_TOP      30
#define HC_BADGE_D      26
#define L_MODAL_W       320
#define L_MODAL_H       230
#define L_MODAL_TXT_W   280
#define L_MODAL_DESC_Y  80

/* Balık gözü sertliği: s = R² / (R² + k·d²), k = HC_FISHEYE_K/256 */
#define HC_FISHEYE_K    230           /* ≈ 0.90 */
#define HC_MIN_S        110           /* 0.43× — en kenardaki ikon bundan küçülmez */
#define HC_VIEW_H       (HC_SCR_H - HC_TOP)
/* 2026-12-05: saat (köşeli AMOLED) derlemesinde Apple Watch tarzı petek: ortadan dışa halkalar, her yöne kaydırma,
 * 2 boyutlu balık gözü. Yatay kaydırma menüyü kaydırır (geri jesti değil); kadrana dönüş yan tuşla. */
#if defined(DISP_CORNER_R)
#define HC_HEX2D        1
/* Apple Watch oranı: satırda ~4 ikon (çap ≈ genişliğin %20'si), sık petek. Simge görüntüleri 102 px daireye göre
 * üretildi (HC_IMG_REF); ölçek buna göre hesaplanır. */
#undef  HC_ICON_D
#undef  HC_PITCH_X
#undef  HC_PITCH_Y
#define HC_ICON_D       84
#define HC_PITCH_X      94
#define HC_PITCH_Y      82
#define HC_IMG_REF      102
#define HC_EDGE_M       78      /* kenara bu kadar yaklaşınca küçülmeye başlar (px) */
#define HC_EDGE_MIN     40      /* en küçük ölçek 40/256 ≈ %16: kenarda nokta */
#else
#define HC_HEX2D        0
#define HC_IMG_REF      HC_ICON_D
#endif
/* Balık gözü odağı: ekranın tam ortası değil, biraz yukarısı (2/5). İçerik
 * üste yaslandığı için odak ortada kalsaydı en büyük ikonlar grubun en altına
 * düşer, petek alt-ağır görünürdü. */
#define HC_FOCUS_Y      (HC_VIEW_H * 3 / 8)
#define HC_MAX_ICONS    17   /* 2026-12-07: +Location (indirilen uygulamalara 4 yer kalsın) */
#define HC_ROW_CAP(r)   (((r) & 1) ? 2 : 3)   /* 3 / 2 / 3 / 2 … */

/* ─── Petek ikon kaydı ─────────────────────────────────────────────────────── */
typedef struct {
    lv_obj_t*   obj;        /* daire */
    lv_obj_t*   sym;        /* glyph label (Weather'da NULL) */
    lv_obj_t*   img;        /* görüntü ikon (Material Symbols / raster) */
    lv_obj_t*   img2;       /* ikinci katman (Weather: bulut) */
    int8_t      ox1, oy1, ox2, oy2;   /* katman ofsetleri (tam ölçekte) */
    bool        img_full;   /* görüntü tam ölçekte 256 (yeni ikonlar); false = eski hava rasterı */
    const lv_image_dsc_t* src1;   /* 2026-12-07: özgün kaynaklar (img / img2) */
    const lv_image_dsc_t* src2;
    const lv_image_dsc_t* pre1;   /* 2026-12-07: tam boyda önceden ölçeklenmiş kopya (yoksa NULL) */
    const lv_image_dsc_t* pre2;
    bool        on_pre1, on_pre2; /* şu an önceden ölçeklenmiş kopya mı gösteriliyor */
    lv_obj_t*   badge;      /* edit mode (-) rozeti, yoksa NULL */
    lv_obj_t*   lbl;        /* 2026-12-06 liste görünümü: uygulama adı */
    const char* name;
    app_id_t    id;
    int16_t     cx, cy;     /* tuval içindeki merkez */
    int16_t     pdx, pdy;   /* kenarda içe çekme (Apple), piksel */
    int16_t     cur_d;      /* uygulanmış çap (gereksiz invalidate'i önler) */
    int8_t      cur_font;   /* uygulanmış font kovası */
    lv_image_dsc_t* bake;   /* 2026-12-07: tam boy simgenin hazır görüntüsü (daire + renk geçişi + simge), PSRAM */
    bool        baked_on;   /* şu an hazır görüntüyle mi çiziliyor */
} hc_icon_t;

static hc_icon_t s_icons[HC_MAX_ICONS];
static int s_bake_i = 0;   /* hazır görüntü üretim sırası (hc_warm_cb) */
/* 2026-12-07: hazır görüntüler simgeler yeniden kurulmadan / ekran kapanmadan önce serbest */
static void hc_free_bakes(void)
{
    for (int i = 0; i < HC_MAX_ICONS; i++) {
        if (s_icons[i].bake) { heap_caps_free((void*)s_icons[i].bake->data); heap_caps_free(s_icons[i].bake); s_icons[i].bake = NULL; }
        s_icons[i].baked_on = false;
    }
}
static int       s_icon_count = 0;
/* 2026-12-07 menü kaydırma kompozitörü (aşağıda "Menü kaydırma kompozitörü") */
#if HC_HEX2D && NAR_KOMPOZITOR && NAR_MENU_KOMP
#define MK 1
#else
#define MK 0
#endif
static bool      s_mk_on = false;         /* kaydırma şu an kompozitörde (LVGL çizmiyor, hc_relayout bekliyor) */
static void      mk_durdur(void);
static bool      s_active = false;        /* menü önde: yatay sürükleme menüye ait */
static int32_t   s_zoom = 256;            /* 2026-12-05: 256 = normal, 150 = uzak (boş alana çift dokunma) */
/* 2026-12-06: Apple "App View": 0 = Petek (Grid), 1 = Liste (List). Ayarlar > App View yazar (NVS "launcher"/"mode"). */
static int       s_mode = 0;
#define LIST_MODE    (HC_HEX2D && s_mode == 1)
#define LIST_ROW_H   100
#define LIST_ICON_X  76        /* ikon merkezi */
#define LIST_TOP_PAD 24
extern "C" bool launcher_owns_hscroll(void) { return HC_HEX2D && s_active && s_mode == 0; }
static int launcher_mode_load(void)
{
    nvs_handle_t h; uint8_t v = 0;
    if (nvs_open("launcher", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "mode", &v); nvs_close(h); }
    return v == 1 ? 1 : 0;
}

static void hc_build(void);               /* forward */
static void enter_edit_mode(void);
static void exit_edit_mode(void);
static void show_launcher_uninstall_confirm(app_id_t id);
static void hc_pill_hide(void);

/* v1.2.6: tile_press_cb manuel timing için zaman damgası alır + swipe lock. */
static bool is_downloadable_installed(app_id_t id)
{
    const size_t cn = store_catalog_count();
    for (size_t i = 0; i < cn; i++) {
        const store_app_entry_t* e = store_catalog_at(i);
        if (e && e->id == id) {
            return !e->is_system && store_is_installed(id);
        }
    }
    return false;
}

static void tile_click_cb(lv_event_t* e)
{
    /* Session 23: petek artık dikey kaydırılıyor — kaydırma sırasında parmak
     * bir ikonun üstünden kalkarsa LVGL bunu CLICKED sayabiliyor. Ham dokunuş
     * sapması ve "az önce kaydırıldı mı" bilgisiyle bu tıklamayı yut
     * (galeri/ayarlar listelerindeki kalıbın aynısı). */
    /* 2026-12-06 (kullanıcı: "Ayarlar'a girmek için akla karayı seçtim"): 10 px parmak kayması dokunuşu yutuyordu;
     * LVGL kaydırma eşiği (scroll_limit) zaten 20 px → aynı sınır. */
    if (ui_service_touch_travel_px() > 20 || ui_service_scroll_recent(300)) {
        ESP_LOGI(TAG, "dokunus yutuldu: yol=%d kaydirma_yakin=%d", (int)ui_service_touch_travel_px(), (int)ui_service_scroll_recent(300));
        hc_pill_hide();
        return;
    }

    /* v1.2.6: Manuel long-press timing — LVGL LONG_PRESSED hassas, manuel
     * süre kontrolü daha güvenilir. PRESSED'de timestamp alındı; geçen
     * süre LONG_PRESS_MS eşiğini aşıyorsa long-press olarak yorumla. */
    int64_t duration_ms = 0;
    if (s_press_start_us > 0) {
        duration_ms = (esp_timer_get_time() - s_press_start_us) / 1000;
    }

    app_id_t id = (app_id_t)(uintptr_t)lv_event_get_user_data(e);
    ESP_LOGI(TAG, "simge dokunusu: id=%d sure=%lld ms duzenleme=%d", (int)id, (long long)duration_ms, (int)s_edit_mode);

    /* uzun basışın anlamı yalnız silinebilir uygulamada (düzenleme); sistem uygulaması her basışta açılır */
    if (duration_ms >= LONG_PRESS_MS && is_downloadable_installed(id)) {
        /* Long press — downloadable installed tile ise edit mode toggle.
         * Sistem app long-press = no-op (silinemez). */
        if (is_downloadable_installed(id)) {
            if (s_edit_mode) exit_edit_mode();   /* zaten açıksa kapat */
            else             enter_edit_mode();
        }
        /* Long press launch yapmaz — system tile long-press de sessizce yutulur */
        return;
    }

    /* Normal kısa tap */
    if (s_edit_mode) {
        /* v1.4.64 (2026-06-08): Edit mode'da downloadable installed tile'a
         * tap = uninstall confirm. Önceden sadece sol-üst kırmızı (-)
         * badge'ine tıklamak gerekiyordu — kullanıcı raporu: "küçük silme
         * butonuna zor tıklanıyor". Apple iOS'un "tap-anywhere-on-icon"
         * davranışından bile daha cömert: tile'ın HER YERİ delete'i tetikler.
         * System app'ler (badge yok) → exit edit mode (eski davranış). */
        if (is_downloadable_installed(id)) {
            show_launcher_uninstall_confirm(id);
            return;
        }
        /* System tile (silinemez) → edit mode'dan çık (Apple "Done" eşdeğeri) */
        exit_edit_mode();
        return;
    }
#if NAR_KOMPOZITOR
    {   /* 2026-12-08: uygulama dokunulan simgenin yerinden büyüyerek açılır */
        lv_area_t a; lv_obj_get_coords(lv_event_get_current_target_obj(e), &a);
        kompozitor_gecis_kaynak(&a);
    }
#endif
    app_manager_launch(id);
}

/* (-) badge tap → uninstall confirm modal. user_data app_id taşır. */
static void minus_badge_click_cb(lv_event_t* e)
{
    lv_obj_t* badge = (lv_obj_t*)lv_event_get_current_target(e);
    app_id_t id = (app_id_t)(uintptr_t)lv_obj_get_user_data(badge);
    show_launcher_uninstall_confirm(id);
}

// ─── İsim balonu (basılı tutunca) ────────────────────────────────────────────
//
// Petek görünümünde ikonların altında isim yok (Apple Watch'ta da yok).
// Referans tasarımdaki gibi: parmak bir ikonun üstündeyken o ikonun yanında
// beyaz bir "pill" içinde uygulama adı belirir, parmak kalkınca kaybolur.

static void hc_pill_hide(void)
{
    if (s_pill) lv_obj_add_flag(s_pill, LV_OBJ_FLAG_HIDDEN);
}

static void hc_pill_show(const hc_icon_t* ic)
{
    if (!s_pill || !s_pill_lbl || !ic || !ic->name) return;
    if (s_edit_mode) return;   /* silme modunda balon gürültü yapmasın */
    if (LIST_MODE) return;     /* listede ad zaten yazılı */

    lv_label_set_text(s_pill_lbl, ic->name);
    lv_obj_clear_flag(s_pill, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(s_pill);

    const int32_t sy = s_scroll ? lv_obj_get_scroll_y(s_scroll) : 0;
    const int32_t sx = s_scroll ? lv_obj_get_scroll_x(s_scroll) : 0;
    const int pw = lv_obj_get_width(s_pill);
    const int ph = lv_obj_get_height(s_pill);
    const int d  = ic->cur_d > 0 ? ic->cur_d : HC_ICON_D;

    /* İkonun EKRAN koordinatındaki merkezi (pill screen'in child'ı) */
    const int scx = ic->cx - (int)sx;
    const int scy = HC_TOP + ic->cy - (int)sy;

    int px = scx - pw / 2;
    if (px < 6)                px = 6;
    if (px > HC_SCR_W - pw - 6) px = HC_SCR_W - pw - 6;

    /* Tercihen ikonun üstünde; üstte yer yoksa altında */
    int py = scy - d / 2 - ph - 8;
    if (py < HC_TOP + 2) py = scy + d / 2 + 8;
    if (py > HC_SCR_H - ph - 4) py = HC_SCR_H - ph - 4;

    lv_obj_set_pos(s_pill, px, py);
    lv_obj_move_foreground(s_pill);
}

static void tile_press_cb(lv_event_t* e)
{
    s_press_start_us = esp_timer_get_time();   /* v1.2.6: long-press timing */

    /* Session 23: swipe kilidi ARTIK ALINMIYOR. Petek yalnız dikey kayıyor;
     * yatay swipe global "geri" jesti ve ui_service zaten yatay-baskın
     * harekette LVGL'ye RELEASED gönderip tıklamayı iptal ediyor. Basışta
     * kilitlemek, ikondan başlayan geri swipe'ını yutuyordu. */
    lv_obj_t* obj = (lv_obj_t*)lv_event_get_current_target(e);
    for (int i = 0; i < s_icon_count; i++) {
        if (s_icons[i].obj == obj) { hc_pill_show(&s_icons[i]); break; }
    }
}

static void tile_release_cb(lv_event_t* e)
{
    (void)e;
    hc_pill_hide();
}

// ─── Edit mode helper'ları ───────────────────────────────────────────────────

static void enter_edit_mode(void)
{
    if (s_edit_mode) return;
    s_edit_mode = true;
    ESP_LOGI(TAG, "Edit mode: ON");
    hc_pill_hide();
    hc_build();
}

static void exit_edit_mode(void)
{
    if (!s_edit_mode) return;
    s_edit_mode = false;
    ESP_LOGI(TAG, "Edit mode: OFF");
    hc_build();
}

/* Dairenin sol-üst yayına kırmızı (-) rozeti. CLICKABLE → tap'lenince
 * minus_badge_click_cb tetiklenir, uninstall confirm modal açılır.
 * Konum ölçekle birlikte hc_apply_scale() içinde güncellenir. */
static lv_obj_t* add_minus_badge(lv_obj_t* circle, app_id_t id)
{
    if (!circle) return NULL;
    lv_obj_t* badge = lv_obj_create(circle);
    lv_obj_remove_style_all(badge);
    lv_obj_set_size(badge, HC_BADGE_D, HC_BADGE_D);
    lv_obj_set_style_bg_color(badge, lv_color_make(0xFF, 0x3B, 0x30), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(badge, 2, 0);
    lv_obj_set_style_border_color(badge, lv_color_white(), 0);
    lv_obj_set_style_border_opa(badge, LV_OPA_COVER, 0);
    lv_obj_add_flag(badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
    /* v1.4.64: rozetin görsel boyutu zor tıklanıyordu — Apple HIG min 44×44.
     * ext_click_area 24 → isabet alanı rozet merkezinden her yöne +24 px.
     * Tile-tap fallback (tile_click_cb) zaten devreye giriyor ama bu
     * defansif olarak doğrudan rozet tıklamasını da kolaylaştırır. */
    lv_obj_set_ext_click_area(badge, 24);
    lv_obj_set_user_data(badge, (void*)(uintptr_t)id);
    lv_obj_add_event_cb(badge, minus_badge_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_move_foreground(badge);   /* sembolün üzerinde kalsın */

    /* (-) işareti — beyaz ince yatay çubuk, rozet merkezinde */
    lv_obj_t* line = lv_obj_create(badge);
    lv_obj_remove_style_all(line);
    lv_obj_set_size(line, HC_BADGE_D / 2, 3);
    lv_obj_center(line);
    lv_obj_set_style_bg_color(line, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(line, 1, 0);
    lv_obj_clear_flag(line, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return badge;
}

// ─── Uninstall confirm modal ─────────────────────────────────────────────────

static void uninstall_confirm_cancel_cb(lv_event_t* /*e*/)
{
    if (s_uninstall_modal) {
        lv_obj_delete_async(s_uninstall_modal);
        s_uninstall_modal = NULL;
    }
    s_uninstall_target = (app_id_t)0;
}

static void uninstall_confirm_delete_cb(lv_event_t* /*e*/)
{
    app_id_t id = s_uninstall_target;
    ESP_LOGI(TAG, "Uninstall from launcher: id=%d", (int)id);
    store_set_installed(id, false);

    if (s_uninstall_modal) {
        lv_obj_delete_async(s_uninstall_modal);
        s_uninstall_modal = NULL;
    }
    s_uninstall_target = (app_id_t)0;

    /* Peteği yeniden kur — silinen ikon kalkacak, kafes yeniden dengelenecek.
     * Edit mode'dan çıkmıyoruz; kullanıcı diğer downloadable'ları da silebilir. */
    hc_build();
}

static void show_launcher_uninstall_confirm(app_id_t id)
{
    if (s_uninstall_modal) return;   /* zaten açık */
    s_uninstall_target = id;

    /* Catalog'tan app adı al */
    const char* name = "this app";
    const size_t cn = store_catalog_count();
    for (size_t i = 0; i < cn; i++) {
        const store_app_entry_t* e = store_catalog_at(i);
        if (e && e->id == id) { name = e->name; break; }
    }

    lv_obj_t* overlay = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, HC_SCR_W, HC_SCR_H);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_70, 0);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    s_uninstall_modal = overlay;

    lv_obj_t* card = lv_obj_create(overlay);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, L_MODAL_W, L_MODAL_H);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_make(0x1C, 0x1C, 0x1E), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_pad_all(card, 20, 0);
    lv_obj_clear_flag(card, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    /* Başlık — "Delete <name>?" */
    char title_buf[80];
    snprintf(title_buf, sizeof(title_buf), "Delete \"%s\"?", name);
    lv_obj_t* title = lv_label_create(card);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_22, 0);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(title, L_MODAL_TXT_W);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(title, title_buf);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_clear_flag(title, LV_OBJ_FLAG_CLICKABLE);

    /* Açıklama */
    lv_obj_t* desc = lv_label_create(card);
    lv_obj_set_style_text_color(desc, lv_color_make(0xC7, 0xC7, 0xCC), 0);
    lv_obj_set_style_text_font(desc, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_line_space(desc, 4, 0);
    lv_label_set_long_mode(desc, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(desc, L_MODAL_TXT_W);
    lv_obj_set_style_text_align(desc, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(desc, "You can reinstall it later from the Store.");
    lv_obj_align(desc, LV_ALIGN_TOP_MID, 0, L_MODAL_DESC_Y);
    lv_obj_clear_flag(desc, LV_OBJ_FLAG_CLICKABLE);

    /* Cancel — sol alt, mavi text link */
    lv_obj_t* cancel = lv_label_create(card);
    lv_obj_set_style_text_color(cancel, lv_color_make(0x0A, 0x84, 0xFF), 0);
    lv_obj_set_style_text_font(cancel, &lv_font_montserrat_22, 0);
    lv_label_set_text(cancel, "Cancel");
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_LEFT, 24, -10);
    lv_obj_add_flag(cancel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(cancel, 28);
    lv_obj_add_event_cb(cancel, uninstall_confirm_cancel_cb, LV_EVENT_CLICKED, NULL);

    /* Delete — sağ alt, kırmızı text link */
    lv_obj_t* del = lv_label_create(card);
    lv_obj_set_style_text_color(del, lv_color_make(0xFF, 0x3B, 0x30), 0);
    lv_obj_set_style_text_font(del, &lv_font_montserrat_22, 0);
    lv_label_set_text(del, "Delete");
    lv_obj_align(del, LV_ALIGN_BOTTOM_RIGHT, -24, -10);
    lv_obj_add_flag(del, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(del, 28);
    lv_obj_add_event_cb(del, uninstall_confirm_delete_cb, LV_EVENT_CLICKED, NULL);
}

// ─── Saat güncelleme ──────────────────────────────────────────────────────────

static void clock_timer_cb(lv_timer_t* t)
{
    (void)t;
    time_t now; struct tm ti;
    time(&now); localtime_r(&now, &ti);
    char d[2] = { '0', '\0' };
    if (s_t_h0) { d[0] = '0' + (ti.tm_hour / 10) % 10; lv_label_set_text(s_t_h0, d); }
    if (s_t_h1) { d[0] = '0' + (ti.tm_hour % 10);      lv_label_set_text(s_t_h1, d); }
    if (s_t_m0) { d[0] = '0' + (ti.tm_min / 10) % 10;  lv_label_set_text(s_t_m0, d); }
    if (s_t_m1) { d[0] = '0' + (ti.tm_min % 10);       lv_label_set_text(s_t_m1, d); }

    /* WiFi simgesi: bağlı değilken hiç gösterme. wifi_service_is_connected()
     * sadece bir EventGroup biti okur — saniyede bir polling maliyetsiz. */
    if (s_lbl_wifi) {
        bool connected = wifi_service_is_connected();
        if (connected) lv_obj_clear_flag(s_lbl_wifi, LV_OBJ_FLAG_HIDDEN);
        else           lv_obj_add_flag  (s_lbl_wifi, LV_OBJ_FLAG_HIDDEN);
    }
}

// ─── Balık gözü ölçekleme ────────────────────────────────────────────────────

/* Çapa göre sembol fontu. Glyph yüksekliği çapın ~%45'i olsun diye seçildi.
 * Sürekli ölçekleme yerine kova kullanmak, LVGL'de font değişiminin pahalı
 * olmasından değil, her scroll tick'inde gereksiz invalidate etmemek için. */
static const lv_font_t* hc_font_for(int d, int8_t* bucket_out)
{
    int8_t b;
    const lv_font_t* f;
    if      (d >= 88) { b = 6; f = &lv_font_montserrat_44; }
    else if (d >= 76) { b = 5; f = &lv_font_montserrat_38; }
    else if (d >= 64) { b = 4; f = &lv_font_montserrat_32; }
    else if (d >= 54) { b = 3; f = &lv_font_montserrat_28; }
    else if (d >= 44) { b = 2; f = &lv_font_montserrat_22; }
    else if (d >= 36) { b = 1; f = &lv_font_montserrat_16; }
    else              { b = 0; f = &lv_font_montserrat_12; }
    if (bucket_out) *bucket_out = b;
    return f;
}

/* 2026-12-07 (akıcılık): petek / listede tam boy ikon çapı 84 px, simge kaynakları 102 px'lik daireye göre çizildi
 * (HC_IMG_REF) → ortadaki HER ikon her karede lv_image_set_scale(210) ile DÖNÜŞTÜRÜLEREK çiziliyordu (LVGL 9.2
 * yazılım çiziminde dönüşüm: piksel başına çift doğrusal örnekleme + geçici tampon; 68x68 → 56x56, ikon başına
 * ~0,5-1 ms). Tam boy (ölçek = HC_PRE_SCALE) için simge bir kez LVGL'in kendi dönüşümüyle önceden ölçeklenir
 * (ui_prescaled_image) ve ölçeksiz çizilir; kenarda küçülen ikonlar eskisi gibi canlı dönüştürülür. A8 simgede
 * yalnız alfa saklanır, renk yine image_recolor'dan → piksel çıktısı aynı. Bellek: PSRAM'de bir kez ~130 KB. */
#define HC_PRE_SCALE ((int32_t)HC_ICON_D * 256 / HC_IMG_REF)
static const lv_image_dsc_t* hc_prescaled(const lv_image_dsc_t* src)
{
    return HC_PRE_SCALE == 256 ? NULL : ui_prescaled_image(src, HC_PRE_SCALE);
}

/* Ölçek tam boysa önceden ölçeklenmiş kopyayı ölçeksiz, değilse özgün kaynağı dönüşümle çizer. */
/* 2026-12-07 akıcılık: kenarda küçülen simgeler de canlı dönüşüm yerine önceden ölçeklenmiş kopyadan çizilir.
 * Ölçek HC_SC_STEP adımına yuvarlanır (ara boyutlar: daire boyu yine tam d; simge ±%1,5). Önbellek menü açılınca
 * arka planda doldurulur (hc_warm_cb); henüz yoksa eski canlı dönüşüm. */
#define HC_SC_STEP 8
static inline int32_t hc_sc_q(int32_t sc) { int32_t q = ((sc + HC_SC_STEP / 2) / HC_SC_STEP) * HC_SC_STEP; return q < 40 ? 40 : q; }
static void hc_img_set_scale(lv_obj_t* img, const lv_image_dsc_t* src, const lv_image_dsc_t* pre, bool* on_pre,
                             int32_t sc)
{
    const lv_image_dsc_t* want = NULL;
    if (src) want = (pre && sc == HC_PRE_SCALE) ? pre : ui_prescaled_cached(src, hc_sc_q(sc));
    if (want) {
        if (lv_image_get_src(img) != (const void*)want) lv_image_set_src(img, want);
        if (lv_image_get_scale(img) != 256) lv_image_set_scale(img, 256);
        *on_pre = true;
    } else {
        if (lv_image_get_src(img) != (const void*)src) lv_image_set_src(img, src);
        lv_image_set_scale(img, (uint32_t)sc);
        *on_pre = false;
    }
}

static void hc_set_baked(hc_icon_t* ic, bool on)
{
    if (on == ic->baked_on) return;
    ic->baked_on = on;
    lv_obj_t* kids[3] = { ic->sym, ic->img, ic->img2 };
    for (int k = 0; k < 3; k++) if (kids[k]) { if (on) lv_obj_add_flag(kids[k], LV_OBJ_FLAG_HIDDEN); else lv_obj_clear_flag(kids[k], LV_OBJ_FLAG_HIDDEN); }
    if (on) {
        lv_obj_set_style_bg_opa(ic->obj, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_image_src(ic->obj, ic->bake, 0);
    } else {
        lv_obj_set_style_bg_image_src(ic->obj, NULL, 0);
        lv_obj_set_style_bg_opa(ic->obj, LV_OPA_COVER, 0);
    }
}

/* Liste görünümünde adın saydamlığı (ölçekle solar). Menü kompozitörü de aynı formülü kullanır. */
static inline lv_opa_t hc_lbl_opa(int32_t s256)
{
    return (lv_opa_t)(s256 >= 256 ? 255 : (s256 < 60 ? 0 : (s256 - 60) * 255 / 196));
}

static void hc_apply_scale(hc_icon_t* ic, int d, int32_t s256)
{
    if (d == ic->cur_d) return;
    ic->cur_d = (int16_t)d;
    /* 2026-12-07 akıcılık: tam boyda daire + renk geçişi + simge her karede maskeyle çizilmez, hazır görüntü kopyalanır */
    const bool bake = ic->bake && d == HC_ICON_D && !ic->badge;
    hc_set_baked(ic, bake);
    if (bake) {
        lv_obj_set_size(ic->obj, d, d);
        lv_obj_set_pos(ic->obj, ic->cx + ic->pdx - d / 2, ic->cy + ic->pdy - d / 2);
        /* 2026-12-07 cihaz: erken dönüş liste adını güncellemiyordu (ad simgenin altında, soluk kalıyordu) */
        if (ic->lbl) {
            lv_obj_set_pos(ic->lbl, ic->cx + ic->pdx + d / 2 + 22, ic->cy + ic->pdy - lv_obj_get_height(ic->lbl) / 2);
            lv_obj_set_style_text_opa(ic->lbl, (lv_opa_t)(s256 >= 256 ? 255 : (s256 < 60 ? 0 : (s256 - 60) * 255 / 196)), 0);
        }
        return;
    }

    lv_obj_set_size(ic->obj, d, d);
    lv_obj_set_pos(ic->obj, ic->cx + ic->pdx - d / 2, ic->cy + ic->pdy - d / 2);

    if (ic->sym) {
        int8_t b = 0;
        const lv_font_t* f = hc_font_for(d, &b);
        if (b != ic->cur_font) {
            ic->cur_font = b;
            lv_obj_set_style_text_font(ic->sym, f, 0);
        }
    }
    if (ic->img) {
        int32_t sc = ic->img_full ? d * 256 / HC_IMG_REF : (int32_t)HC_WEATHER_SCALE * s256 / 256;
        if (sc < 40) sc = 40;
        hc_img_set_scale(ic->img, ic->src1, ic->pre1, &ic->on_pre1, sc);
        lv_obj_align(ic->img, LV_ALIGN_CENTER, ic->ox1 * d / HC_IMG_REF, ic->oy1 * d / HC_IMG_REF);
    }
    if (ic->img2) {
        int32_t sc = d * 256 / HC_IMG_REF; if (sc < 40) sc = 40;
        hc_img_set_scale(ic->img2, ic->src2, ic->pre2, &ic->on_pre2, sc);
        lv_obj_align(ic->img2, LV_ALIGN_CENTER, ic->ox2 * d / HC_IMG_REF, ic->oy2 * d / HC_IMG_REF);
    }
    if (ic->lbl) {   /* liste: ad ikonun sağında, ölçekle birlikte solar */
        lv_obj_set_pos(ic->lbl, ic->cx + ic->pdx + d / 2 + 22, ic->cy + ic->pdy - lv_obj_get_height(ic->lbl) / 2);
        /* 2026-12-07: style_opa < 255 LVGL 9'da ara katman (tam alanı ayrı çizip karıştırır); yazı saydamlığı yeter */
        lv_obj_set_style_text_opa(ic->lbl, hc_lbl_opa(s256), 0);
    }
    if (ic->badge) {
        /* Rozeti dairenin sol-üst yayına (225°) otur: merkezden 0.35·d */
        const int off = (d * 35) / 100;
        lv_obj_align(ic->badge, LV_ALIGN_CENTER, -off, -off);
    }
}

#if HC_HEX2D
/* 2026-12-07: hc_relayout'un konum/çap hesabı, LVGL nesnelerine yazmadan (menü kompozitörü aynı fonksiyonu kullanır:
 * kaydırma sırasında kompozitörün çizdiği kare ile bitişte LVGL'in çizdiği kare birebir aynı yerleşimde olsun).
 * sx, sy: kaydırma ofseti. Çıktı: çap d (çift), içe çekme pdx/pdy (liste görünümünde 0). */
static void hc_hesapla(const hc_icon_t* ic, int32_t sx, int32_t sy, int* d_out, int16_t* pdx_out, int16_t* pdy_out)
{
    if (LIST_MODE) {
        /* Apple liste görünümü: yalnız üst/alt kenara yaklaşınca küçülür ve solar; içe çekme yok */
        const int32_t y = ic->cy - sy;
        int32_t m = y < HC_VIEW_H - y ? y : HC_VIEW_H - y;
        int32_t s = 256;
        const int32_t M = 120;   /* Apple: kenara yaklaşınca belirgin küçülme */
        if (m < M) {
            if (m < -HC_ICON_D / 2) m = -HC_ICON_D / 2;
            const int32_t t = ((M - m) * 256) / (M + HC_ICON_D / 2);
            s = 256 - (int32_t)(((int64_t)(256 - 90) * t * (512 - t)) / (256 * 256));
            if (s < 90) s = 90;
        }
        int d = (HC_ICON_D * s) / 256;
        d &= ~1;
        *d_out = d; *pdx_out = 0; *pdy_out = 0;
        return;
    }
    /* Apple Watch kuralı: ölçek ekran kenarına uzaklıktan. Ortadaki bölgede tam boy; kenara M px kala küçülmeye
     * başlar, kenarda HC_EDGE_MIN'e iner ve ikon merkeze doğru çekilir (kümeler kenarda sıkışır). */
    const int32_t x = ic->cx - sx, y = ic->cy - sy;            /* görüş penceresi koordinatı */
    int32_t mx = x < HC_SCR_W - x ? x : HC_SCR_W - x;
    int32_t my = y < HC_VIEW_H - y ? y : HC_VIEW_H - y;
    int32_t m = mx < my ? mx : my;                              /* en yakın kenara uzaklık */
    int32_t s = 256;
    if (m < HC_EDGE_M) {
        if (m < -HC_ICON_D) m = -HC_ICON_D;
        /* m: M → 0 → -D arası; yumuşak (karesel) düşüş */
        const int32_t t = ((HC_EDGE_M - m) * 256) / (HC_EDGE_M + HC_ICON_D);   /* 0..256 */
        s = 256 - (int32_t)(((int64_t)(256 - HC_EDGE_MIN) * t * (512 - t)) / (256 * 256));
        if (s < HC_EDGE_MIN) s = HC_EDGE_MIN;
    }
    s = s * s_zoom / 256;
    int d = (HC_ICON_D * s) / 256;
    d &= ~1;
    if (d < 8) d = 8;
    /* içe çekme: küçüldükçe merkeze (görüş merkezi) doğru, en çok yarım adım */
    const int32_t k = 256 - s * 256 / (s_zoom ? s_zoom : 256);
    *d_out   = d;
    *pdx_out = (int16_t)(((HC_SCR_W / 2 - x) * k) / (256 * 5));
    *pdy_out = (int16_t)(((HC_VIEW_H / 2 - y) * k) / (256 * 5));
}
#endif

/* Görüş penceresinin merkezine olan uzaklığa göre tüm ikonları ölçekler.
 * Karekök yok: s = R² / (R² + k·d²)  (8.8 sabit nokta). */
static void hc_relayout(void)
{
    if (!s_scroll) return;
    const int32_t sy  = lv_obj_get_scroll_y(s_scroll);
#if HC_HEX2D
    const int32_t sx  = lv_obj_get_scroll_x(s_scroll);
    for (int i = 0; i < s_icon_count; i++) {
        hc_icon_t* ic = &s_icons[i];
        if (!ic->obj) continue;
        int d; int16_t pdx, pdy;
        hc_hesapla(ic, sx, sy, &d, &pdx, &pdy);
        if (pdx != ic->pdx || pdy != ic->pdy) { ic->pdx = pdx; ic->pdy = pdy; ic->cur_d = -1; }
        hc_apply_scale(ic, d, d * 256 / HC_ICON_D);
    }
    return;
#else
    const int32_t sx  = 0;
    const int     ccy = HC_FOCUS_Y;
    const int     ccx = HC_SCR_W / 2;
    const int32_t r2  = (int32_t)HC_FISHEYE_R * HC_FISHEYE_R;
    for (int i = 0; i < s_icon_count; i++) {
        hc_icon_t* ic = &s_icons[i];
        if (!ic->obj) continue;
        const int32_t dx = (ic->cx - sx) - ccx;
        const int32_t dy = (ic->cy - sy) - ccy;
        const int32_t d2 = dx * dx + dy * dy;

        int32_t s = (int32_t)(((int64_t)256 * r2) /
                              (r2 + ((int64_t)d2 * HC_FISHEYE_K) / 256));
        if (s > 256)      s = 256;
        if (s < HC_MIN_S) s = HC_MIN_S;

#if HC_HEX2D
        s = s * s_zoom / 256;
#endif
        int d = (HC_ICON_D * s) / 256;
        d &= ~1;                       /* çift sayı → merkez tam ortada kalır */
#if HC_HEX2D
        s = d * 256 / HC_ICON_D;       /* simge ölçeği daireyle aynı adımda: titreme olmasın */
#endif
        hc_apply_scale(ic, d, s);
    }
#endif
}

static void hc_place_icons(void);   /* aşağıda */
#if HC_HEX2D
/* Boş alana çift dokunma: yakınlaştır/uzaklaştır (dokunmatik tek parmak; Apple'da Digital Crown). Görüş merkezindeki
 * nokta sabit kalacak şekilde kaydırma ölçeklenir. */
static void hc_zoom_set(int32_t z)
{
    if (!s_scroll || z == s_zoom) return;
    const int32_t vx = lv_obj_get_scroll_x(s_scroll) + HC_SCR_W / 2, vy = lv_obj_get_scroll_y(s_scroll) + HC_VIEW_H / 2;
    const int32_t ox = s_icon_count ? s_icons[0].cx : vx, oy = s_icon_count ? s_icons[0].cy : vy;
    const int32_t rx = (vx - ox) * z / s_zoom, ry = (vy - oy) * z / s_zoom;
    s_zoom = z;
    hc_place_icons();
    lv_obj_update_layout(s_scroll);
    const int32_t nx = (s_icon_count ? s_icons[0].cx : 0) + rx - HC_SCR_W / 2;
    const int32_t ny = (s_icon_count ? s_icons[0].cy : 0) + ry - HC_VIEW_H / 2;
    lv_obj_scroll_to(s_scroll, nx, ny, LV_ANIM_OFF);
    hc_relayout();
}
static void hc_bg_click_cb(lv_event_t* e)
{
    (void)e;
    static int64_t last = 0;
    const int64_t now = esp_timer_get_time();
    if (ui_service_touch_travel_px() > 10 || s_mode == 1) { last = 0; return; }
    if (last && now - last < 400000) { hc_zoom_set(s_zoom == 256 ? 150 : 256); last = 0; return; }
    last = now;
}
#endif

static void hc_scroll_cb(lv_event_t* e)
{
    (void)e;
    ui_service_note_scroll();   /* Session 17 kalıbı: kaydırma-tıklama ayrımı */
    hc_pill_hide();
    if (!s_mk_on) hc_relayout();   /* 2026-12-07: kompozitördeyken konumlar karede hesaplanır, bitişte uygulanır */
}

// ─── Petek ikon üretimi ──────────────────────────────────────────────────────

/* Ortak daire gövdesi. Konum/boyut hc_relayout() tarafından verilir; burada
 * yalnız tam ölçekli hâli kurulur. */
static hc_icon_t* hc_new_icon(lv_color_t c_top, lv_color_t c_bot,
                              const char* name, app_id_t id, bool removable)
{
    if (s_icon_count >= HC_MAX_ICONS || !s_canvas) return NULL;
    hc_icon_t* ic = &s_icons[s_icon_count];
    *ic = hc_icon_t{};
    ic->name = name;
    ic->id   = id;

    lv_obj_t* c = lv_obj_create(s_canvas);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, HC_ICON_D, HC_ICON_D);
    lv_obj_set_style_radius(c, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_bg_color(c, c_top, 0);
    lv_obj_set_style_bg_grad_color(c, c_bot, 0);
    lv_obj_set_style_bg_grad_dir(c, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(c, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(c, tile_click_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)id);
    lv_obj_add_event_cb(c, tile_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(c, tile_release_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(c, tile_release_cb, LV_EVENT_PRESS_LOST, NULL);
    /* Apple Watch tap tactility: basınca kısa opaklık dip'i, bırakınca spring. */
    wear_press_feedback_attach(c);

    ic->obj      = c;
    ic->cur_d    = HC_ICON_D;
    ic->cur_font = -1;   /* ilk hc_relayout() fontu mutlaka yazsın */

    if (removable && s_edit_mode) ic->badge = add_minus_badge(c, id);

    s_icon_count++;
    return ic;
}

static void hc_add_glyph_icon(lv_color_t c_top, lv_color_t c_bot,
                              const char* symbol, const char* name,
                              app_id_t id, bool removable)
{
    hc_icon_t* ic = hc_new_icon(c_top, c_bot, name, id, removable);
    if (!ic) return;

    lv_obj_t* sym = lv_label_create(ic->obj);
    lv_obj_set_style_text_color(sym, lv_color_white(), 0);
    lv_obj_align(sym, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text(sym, symbol);
    lv_obj_add_flag(sym, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_clear_flag(sym, LV_OBJ_FLAG_CLICKABLE);
    ic->sym = sym;
    if (ic->badge) lv_obj_move_foreground(ic->badge);
}

/* Hava Durumu — font glyph yerine gerçek raster ikon (partly_cloud_icon,
 * 40×40 ARGB8888). LVGL primitive'leriyle çizilen vektör versiyon küçük
 * boyutlarda kötü görünüyordu. */
static void hc_add_weather_icon(app_id_t id)
{
    hc_icon_t* ic = hc_new_icon(lv_color_make(0x4A, 0x9D, 0xF5),
                                lv_color_make(0x1F, 0x5B, 0xB8),
                                "Weather", id, false);
    if (!ic) return;

    lv_obj_t* img = lv_image_create(ic->obj);
    lv_image_set_src(img, &partly_cloud_icon);
    lv_image_set_pivot(img, 20, 20);            /* asset merkezinde pivot */
    lv_image_set_scale(img, HC_WEATHER_SCALE);
    lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);
    /* Tıklamalar parent (daire) handler'ına ulaşsın diye bubble + non-clickable */
    lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(img, LV_OBJ_FLAG_EVENT_BUBBLE);
    ic->img = img;
    if (ic->badge) lv_obj_move_foreground(ic->badge);
}

/* 2026-12-05: Material Symbols görüntü ikonu (A8 → recolor; ARGB → olduğu gibi). Daire tam ölçekte 102 px,
 * simge em kutusu 68 px (görünür kısım ≈ %58). */
static lv_obj_t* hc_image_layer(hc_icon_t* ic, const lv_image_dsc_t* src, bool recolor, lv_color_t col)
{
    lv_obj_t* img = lv_image_create(ic->obj);
    lv_image_set_src(img, src);
    lv_image_set_pivot(img, src->header.w / 2, src->header.h / 2);
    lv_image_set_antialias(img, true);
    if (recolor) {
        lv_obj_set_style_image_recolor(img, col, 0);
        lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
    }
    lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(img, LV_OBJ_FLAG_EVENT_BUBBLE);
    return img;
}

static void hc_add_img_icon(lv_color_t c_top, lv_color_t c_bot, const lv_image_dsc_t* src,
                            const char* name, app_id_t id, bool removable)
{
    hc_icon_t* ic = hc_new_icon(c_top, c_bot, name, id, removable);
    if (!ic) return;
    const bool a8 = src->header.cf == LV_COLOR_FORMAT_A8;
    ic->img = hc_image_layer(ic, src, a8, lv_color_white());
    ic->img_full = true;
    ic->src1 = src; ic->pre1 = hc_prescaled(src);
    if (ic->badge) lv_obj_move_foreground(ic->badge);
}

/* Hava: mavi gökyüzü + sarı güneş + beyaz bulut (iki katman) */
static void hc_add_weather2_icon(app_id_t id)
{
    hc_icon_t* ic = hc_new_icon(lv_color_make(0x5A, 0xB0, 0xFF), lv_color_make(0x1F, 0x6F, 0xD6), "Weather", id, false);
    if (!ic) return;
    ic->img  = hc_image_layer(ic, &app_icon_sun, true, lv_color_make(0xFF, 0xD2, 0x3F));
    ic->img2 = hc_image_layer(ic, &app_icon_cloud, true, lv_color_white());
    ic->ox1 = -12; ic->oy1 = -12; ic->ox2 = 5; ic->oy2 = 8;
    ic->img_full = true;
    ic->src1 = &app_icon_sun;   ic->pre1 = hc_prescaled(&app_icon_sun);
    ic->src2 = &app_icon_cloud; ic->pre2 = hc_prescaled(&app_icon_cloud);
}

// ─── Petek kafesi ────────────────────────────────────────────────────────────

/* Satır kapasiteleri 3/2/3/2… ve her satır kendi içinde ortalandığı için
 * komşu satırlar doğal olarak yarım adım kayar. Son satır eksik kalırsa
 * (ör. 7 uygulama → 3,2,2) beklenen tekil/çift sayı bozulur ve iki satır
 * üst üste hizalanırdı; bu durumda satırı yarım adım ötelenir → petek korunur. */
#if HC_HEX2D
/* Eksenel petek koordinatları, halka halka (0: merkez, 1: 6 komşu, 2: 12 …). Piksel: x = P·(q + r/2), y = Py·r */
static void hc_place_list(void)
{
    const int n = s_icon_count;
    lv_obj_set_size(s_canvas, HC_SCR_W, LIST_TOP_PAD * 2 + n * LIST_ROW_H + HC_VIEW_H / 3);
    lv_obj_set_pos(s_canvas, 0, 0);
    for (int i = 0; i < n; i++) {
        hc_icon_t* ic = &s_icons[i];
        ic->cx = LIST_ICON_X;
        ic->cy = (int16_t)(LIST_TOP_PAD + LIST_ROW_H / 2 + i * LIST_ROW_H);
        ic->pdx = ic->pdy = 0;
        ic->cur_d = -1;
        if (!ic->lbl && ic->name) {
            lv_obj_t* l = lv_label_create(s_canvas);
            lv_label_set_text(l, ic->name);
            lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
            lv_obj_set_style_text_color(l, lv_color_white(), 0);
            /* satırın tamamı dokunulabilir: ada basmak da uygulamayı açar */
            lv_obj_add_flag(l, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_ext_click_area(l, 24);
            lv_obj_add_event_cb(l, tile_click_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)ic->id);
            lv_obj_add_event_cb(l, tile_press_cb, LV_EVENT_PRESSED, NULL);
            lv_obj_add_flag(l, LV_OBJ_FLAG_GESTURE_BUBBLE);
            lv_obj_update_layout(l);
            ic->lbl = l;
        }
    }
}

static void hc_place_icons(void)
{
    const int n = s_icon_count;
    if (n <= 0) return;
    if (LIST_MODE) { hc_place_list(); return; }
    static const int8_t DQ[6] = { 1, 1, 0, -1, -1, 0 }, DR[6] = { 0, -1, -1, 0, 1, 1 };
    int16_t qx[HC_MAX_ICONS], ry[HC_MAX_ICONS];
    int k = 0;
    qx[k] = 0; ry[k] = 0; k++;
    for (int ring = 1; k < n; ring++) {
        int q = -ring, r = ring;               /* yön 4 × halka */
        for (int side = 0; side < 6 && k < n; side++)
            for (int j = 0; j < ring && k < n; j++) { qx[k] = (int16_t)q; ry[k] = (int16_t)r; k++; q += DQ[side]; r += DR[side]; }
    }
    int minx = 0, maxx = 0, miny = 0, maxy = 0, px[HC_MAX_ICONS], py[HC_MAX_ICONS];
    const int pxs = HC_PITCH_X * s_zoom / 256, pys = HC_PITCH_Y * s_zoom / 256;
    for (int i = 0; i < n; i++) {
        px[i] = (pxs * (2 * qx[i] + ry[i])) / 2;
        py[i] = pys * ry[i];
        if (px[i] < minx) minx = px[i];
        if (px[i] > maxx) maxx = px[i];
        if (py[i] < miny) miny = py[i];
        if (py[i] > maxy) maxy = py[i];
    }
    /* Tuval: her ikon görüş merkezine kaydırılabilsin diye içerik + bir görüş penceresi */
    const int cw = (maxx - minx) + HC_SCR_W, ch = (maxy - miny) + HC_VIEW_H;
    lv_obj_set_size(s_canvas, cw, ch);
    lv_obj_set_pos(s_canvas, 0, 0);
    for (int i = 0; i < n; i++) {
        s_icons[i].cx = (int16_t)(HC_SCR_W / 2 + px[i] - minx);
        s_icons[i].cy = (int16_t)(HC_VIEW_H / 2 + py[i] - miny);
        s_icons[i].cur_d = -1;
    }
}
#else
static void hc_place_icons(void)
{
    const int n = s_icon_count;
    if (n <= 0) return;

    /* Satır dağılımı */
    int rows = 0, counts[HC_MAX_ICONS];
    for (int placed = 0; placed < n; rows++) {
        int cap = HC_ROW_CAP(rows);
        int k   = (n - placed < cap) ? (n - placed) : cap;
        counts[rows] = k;
        placed += k;
    }

    /* Session 23b: içerik ARTIK dikey ortalanmıyor, üste yaslanıyor.
     * 5 uygulamada petek ekranın ortasından başlıyordu; kullanıcı ileride
     * uygulama ekleyeceği için büyüme yönü (aşağı) boş kalmalı. */
    const int content_h = (rows - 1) * HC_PITCH_Y + HC_ICON_D;
    const int needed    = content_h + 2 * HC_PAD_TOP;
    const int canvas_h  = (needed > HC_VIEW_H) ? needed : HC_VIEW_H;
    const int y_base    = HC_PAD_TOP;

    lv_obj_set_size(s_canvas, HC_SCR_W, canvas_h);
    lv_obj_set_pos(s_canvas, 0, 0);

    int idx = 0;
    for (int r = 0; r < rows; r++) {
        const int k = counts[r];
        /* Beklenen sayı tek mi çift mi (3/2/3/2…)? Sapma varsa yarım adım öteler. */
        const int half = ((k & 1) != (HC_ROW_CAP(r) & 1)) ? (HC_PITCH_X / 2) : 0;
        const int cy   = y_base + HC_ICON_D / 2 + r * HC_PITCH_Y;

        for (int i = 0; i < k; i++, idx++) {
            /* (i - (k-1)/2) yarım adım çözünürlükte: 2·i - (k-1) */
            const int x = ((2 * i - (k - 1)) * HC_PITCH_X) / 2 + half;
            s_icons[idx].cx = (int16_t)(HC_SCR_W / 2 + x);
            s_icons[idx].cy = (int16_t)cy;
            s_icons[idx].cur_d = -1;   /* hc_relayout() mutlaka uygulasın */
        }
    }
}
#endif

/* 2026-12-09: kurulu (indirilebilir) uygulamaların imzası; menüye dönüşte liste değişmediyse hc_build atlanır
 * (her dönüşte ~30 ms + hazır görüntülerin baştan üretimi, kullanıcı: "menüye girerken duraksıyor") */
static uint32_t kurulu_imza(void)
{
    uint32_t h = 2166136261u;
    const size_t count = store_catalog_count();
    for (size_t i = 0; i < count; i++) {
        const store_app_entry_t* e = store_catalog_at(i);
        if (!e || e->is_system || !store_is_installed(e->id)) continue;
        h = (h ^ (uint32_t)e->id) * 16777619u;
    }
    return h;
}
static uint32_t s_kurulu_imza = 0;
static bool     s_kurulu_imza_var = false;
static int64_t  s_build_us = 0;           /* son hc_build (hava simgesi vb. bayatlamasın: 10 dk'da bir yine kurulur) */
static bool     s_gorunum_degisti = false;

static void hc_build(void)
{
    if (!s_canvas) return;

    mk_durdur();   /* 2026-12-07: nesneler silinmeden kompozitör sahnesi bitsin */
    const int32_t keep_sy = s_scroll ? lv_obj_get_scroll_y(s_scroll) : 0;

    hc_pill_hide();
    lv_obj_clean(s_canvas);
    hc_free_bakes(); s_bake_i = 0; s_icon_count = 0;

    /* ─── Sistem ikonları (2026-12-05: Material Symbols Rounded, Apple tarzı gradyan daire) ───────────
     * Sıra = petek halkası: ilk ikon merkez, sonraki 6'sı ilk halka. */
    /* 2026-12-05: Steps kaldırıldı (adım Sağlık > Bugün'de); merkezde Sağlık */
    hc_add_img_icon(lv_color_make(0xFF, 0x6B, 0x81), lv_color_make(0xD2, 0x1F, 0x3C), &app_icon_health,
                    "Health", APP_ID_HEALTH, false);
    hc_add_img_icon(lv_color_make(0xFF, 0x62, 0x59), lv_color_make(0xC8, 0x23, 0x1B), &app_icon_bell,
                    "Alerts", APP_ID_NOTIFY, false);
    hc_add_img_icon(lv_color_make(0xC6, 0xF5, 0x4A), lv_color_make(0x6C, 0xC2, 0x0E), &app_icon_run,
                    "Workout", APP_ID_WORKOUT, false);   /* 2026-12-06 */
    hc_add_weather2_icon(APP_ID_WEATHER);
    hc_add_img_icon(lv_color_make(0xFF, 0xB3, 0x40), lv_color_make(0xE4, 0x72, 0x0C), &app_icon_alarm,
                    "Alarms", APP_ID_ALARM, false);
    hc_add_img_icon(lv_color_make(0xA1, 0xA1, 0xA6), lv_color_make(0x54, 0x54, 0x58), &app_icon_settings,
                    "Settings", APP_ID_SETTINGS, false);
    hc_add_img_icon(lv_color_white(), lv_color_make(0xEC, 0xEC, 0xEC), &app_icon_gallery,
                    "Gallery", APP_ID_GALLERY, false);
    hc_add_img_icon(lv_color_make(0x3E, 0xE0, 0xC8), lv_color_make(0x0B, 0x7A, 0x8F), &game_icon_race,
                    "Race", APP_ID_RACE, false);
    /* 2026-12-06 oyunlar: simgeler oyun dosyalarında (tam renkli piksel sanatı, ARGB8888) */
    hc_add_img_icon(lv_color_make(0x6C, 0xC8, 0xFF), lv_color_make(0x2A, 0x7B, 0xE0), &game_icon_platform,
                    "Nar Quest", APP_ID_PLATFORM, false);
    hc_add_img_icon(lv_color_make(0xB4, 0xD8, 0x6A), lv_color_make(0x5E, 0x8A, 0x2E), &game_icon_snake,
                    "Snake", APP_ID_SNAKE, false);
    hc_add_img_icon(lv_color_make(0x4F, 0xC3, 0xF7), lv_color_make(0x0A, 0x64, 0xD8), &app_icon_apps,
                    "Store", APP_ID_STORE, false);
    hc_add_img_icon(lv_color_make(0x8E, 0x8C, 0xFF), lv_color_make(0x4B, 0x3F, 0xD6), &app_icon_card,
                    "Card", APP_ID_CARD, false);   /* 2026-12-06 kartvizit QR */
    hc_add_img_icon(lv_color_make(0x5A, 0xC8, 0xFA), lv_color_make(0x0A, 0x6E, 0xD1), &app_icon_location,
                    "Location", APP_ID_LOCATION, false);   /* 2026-12-07 Wi-Fi oda bulma */
    hc_add_img_icon(lv_color_make(0xFF, 0x5E, 0x7A), lv_color_make(0xD7, 0x1A, 0x3C), &app_icon_mic,
                    "Voice Memos", APP_ID_MEMO, false);   /* 2026-12-09 sesli not */

    /* ─── Downloadable installed app'ler ────────────────────────────────── */
    const size_t count = store_catalog_count();
    for (size_t i = 0; i < count; i++) {
        const store_app_entry_t* e = store_catalog_at(i);
        if (!e || e->is_system) continue;
        if (!store_is_installed(e->id)) continue;

        /* Gradyan: ana renk + %70 koyu varyantı (basit shade) */
        uint8_t r2 = (uint8_t)(e->cr * 0.7f);
        uint8_t g2 = (uint8_t)(e->cg * 0.7f);
        uint8_t b2 = (uint8_t)(e->cb * 0.7f);
        hc_add_glyph_icon(lv_color_make(e->cr, e->cg, e->cb),
                          lv_color_make(r2, g2, b2),
                          e->icon_symbol, e->name, e->id, /*removable=*/true);
    }

#if LAUNCHER_DEMO_ICONS > 0
    {
        static const char* demo_sym[] = { LV_SYMBOL_AUDIO, LV_SYMBOL_CALL, LV_SYMBOL_CHARGE,
                                          LV_SYMBOL_KEYBOARD, LV_SYMBOL_SD_CARD, LV_SYMBOL_USB };
        static const char* demo_name[] = { "Demo 1", "Demo 2", "Demo 3", "Demo 4", "Demo 5", "Demo 6" };
        static const uint8_t demo_rgb[][3] = { {0xAF,0x52,0xDE}, {0x30,0xD1,0x58}, {0xFF,0x2D,0x55},
                                               {0x5A,0xC8,0xFA}, {0xFF,0xD6,0x0A}, {0x8E,0x8E,0x93} };
        for (int i = 0; i < LAUNCHER_DEMO_ICONS && i < 6; i++) {
            lv_color_t c = lv_color_make(demo_rgb[i][0], demo_rgb[i][1], demo_rgb[i][2]);
            lv_color_t d = lv_color_make(demo_rgb[i][0] * 7 / 10, demo_rgb[i][1] * 7 / 10, demo_rgb[i][2] * 7 / 10);
            hc_add_glyph_icon(c, d, demo_sym[i], demo_name[i], APP_ID_COUNT, false);
        }
    }
#endif

    s_kurulu_imza = kurulu_imza(); s_kurulu_imza_var = true; s_build_us = esp_timer_get_time();
    hc_place_icons();

    /* Kaydırma konumunu koru (edit mode / uninstall sonrası zıplamasın) */
#if HC_HEX2D
    if (s_scroll) {
        static bool s_centered = false;
        lv_obj_update_layout(s_scroll);
        if (LIST_MODE) {
            lv_obj_scroll_to(s_scroll, 0, 0, LV_ANIM_OFF);
            s_centered = false;
        } else if (!s_centered || !keep_sy) {
            /* merkez ikon görüş penceresinin ortasında */
            const int32_t tx = s_icon_count ? s_icons[0].cx - HC_SCR_W / 2 : 0;
            const int32_t ty = s_icon_count ? s_icons[0].cy - HC_VIEW_H / 2 : 0;
            lv_obj_scroll_to(s_scroll, tx, ty, LV_ANIM_OFF);
            s_centered = true;
        }
    }
    if (false) {
#else
    if (s_scroll) {
#endif
        lv_obj_update_layout(s_scroll);
        int32_t max_sy = lv_obj_get_scroll_bottom(s_scroll) + lv_obj_get_scroll_y(s_scroll);
        int32_t sy = keep_sy;
        if (sy > max_sy) sy = max_sy;
        if (sy < 0)      sy = 0;
        lv_obj_scroll_to_y(s_scroll, sy, LV_ANIM_OFF);
    }
    hc_relayout();

    /* Yeni ikonlara da gesture bubble ver — screen'e ulaşan geri jesti için. */
    if (s_canvas) app_manager_enable_gestures(lv_obj_get_screen(s_canvas));
}

// ─── App lifecycle ─────────────────────────────────────────────────────────────

/* 2026-12-07: ölçek adımlarının önceden ölçeklenmiş kopyalarını menü açıkken arka planda üretir (tik başına birkaç;
 * önbellek kalıcı, ikinci açılışta iş yok). Kaydırma sürerken bekler. */
static lv_timer_t* s_warm_timer = NULL;
static void hc_relayout(void);
/* Tam boy simgenin görüntüsünü bir kez üretir (lv_snapshot_take → PSRAM ARGB8888). */
static bool hc_bake_one(hc_icon_t* ic)
{
    if (ic->bake || !ic->obj || ic->badge) return false;
    hc_set_baked(ic, false);
    ic->cur_d = -1;
    hc_apply_scale(ic, HC_ICON_D, 256);
    hc_set_baked(ic, false);   /* hc_apply_scale bake yoksa zaten kapalı */
    /* 2026-12-07: basılı simge karartması (style_opa animasyonu) hazır görüntüye girmesin */
    const lv_opa_t opa0 = lv_obj_get_style_opa(ic->obj, LV_PART_MAIN);
    if (opa0 != LV_OPA_COVER) lv_obj_set_style_opa(ic->obj, LV_OPA_COVER, 0);
    lv_obj_update_layout(ic->obj);
    lv_draw_buf_t* db = lv_snapshot_take(ic->obj, LV_COLOR_FORMAT_ARGB8888);
    if (opa0 != LV_OPA_COVER) lv_obj_set_style_opa(ic->obj, opa0, 0);
    ic->cur_d = -1;
    if (!db) return true;
    const int32_t W = (int32_t)db->header.w, H = (int32_t)db->header.h, st = (int32_t)db->header.stride;
    lv_image_dsc_t* d = (lv_image_dsc_t*)heap_caps_calloc(1, sizeof(lv_image_dsc_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t* buf = (uint8_t*)heap_caps_aligned_alloc(64, (size_t)W * H * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (d && buf) {
        /* 2026-12-07 (ui-hiz §3): menü zemini siyah → simge siyaha önceden karıştırılıp OPAK RGB565 saklanır;
         * çizimde ARGB karıştırma (C yolu) yerine düz RGB565 kopya (SIMD yolu). Köşe yumuşatması siyaha karışmış olur. */
        uint16_t* o = (uint16_t*)buf;
        for (int32_t y = 0; y < H; y++) {
            const uint8_t* r = db->data + (size_t)y * st;
            for (int32_t x = 0; x < W; x++) {
                const uint32_t b = r[x * 4], g = r[x * 4 + 1], rr = r[x * 4 + 2], a = r[x * 4 + 3];
                const uint32_t R = rr * a / 255, G = g * a / 255, B = b * a / 255;
                o[(size_t)y * W + x] = (uint16_t)(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3));
            }
        }
        d->header.magic = LV_IMAGE_HEADER_MAGIC; d->header.cf = LV_COLOR_FORMAT_RGB565;
        d->header.w = (uint32_t)W; d->header.h = (uint32_t)H; d->header.stride = (uint32_t)(W * 2);
        d->data_size = (uint32_t)(W * H * 2); d->data = buf;
        ic->bake = d;
    } else { if (d) heap_caps_free(d); if (buf) heap_caps_free(buf); }
    lv_draw_buf_destroy(db);
    return true;
}

// ─── Menü kaydırma kompozitörü (2026-12-07) ──────────────────────────────────
/* Kaydırma (sürükleme + atalet + esneme) süresince LVGL çizmez; her karede kompozitör (services/kompozitor.cpp,
 * "sahne") ekranı doğrudan bantlara yazar: üst saat/pil şeridi (kaydırma başında bir kez yakalanır) + siyah zemin +
 * görünür her simgenin o anki çapa (d, 2 px adım) ait HAZIR opak RGB565 görüntüsü + liste görünümünde ad görüntüleri.
 * Konum/çap hc_relayout ile aynı fonksiyondan (hc_hesapla); kaydırma ofseti LVGL'in kendi kaydırma durumundan okunur,
 * giriş/ivme/esneme mantığı LVGL'de kalır. Bitişte hc_relayout normal çalışır, LVGL tam ekranı bir kez çizer.
 *
 * Görüntüler: simge nesnesi o çapa getirilip (hc_apply_scale) lv_snapshot_take ile ARGB8888 çizilir, siyaha karıştırılıp
 * RGB565 saklanır; satır başına görünür aralık (alfa > 0) tutulur → daire köşeleri saydam kalır (komşu simgeyi ezmez).
 * Önbellek uygulama kimliği x çap anahtarlı, PSRAM'de, menü yeniden kurulsa da kalır (görünüm kimliğe bağlı). Menü
 * boştayken arka planda doldurulur (hc_warm_cb, tik başına 2); eksikse kare içinde üretilir.
 * Basılı simge karartması (style_opa animasyonu) ve liste adının solması kopyada renk ölçeğiyle uygulanır.
 * Devreye girmez: düzenleme kipi, yakınlaştırma (s_zoom != 256), silme onayı açık, üst katmanda görünür nesne,
 * yinelenen / tanımsız uygulama kimliği, bellek bütçesi doldu. NAR_MENU_KOMP=0 → eski yol birebir. */
#if MK
#define MK_D_MIN   8
#define MK_D_N     ((HC_ICON_D - MK_D_MIN) / 2 + 1)
#define MK_D_YARIM (((HC_ICON_D / 2) + 1) & ~1)   /* 2026-12-08: küçük boyların ölçek kaynağı (kalite) */
#ifndef NAR_MENU_KOMP_BUTCE
#define NAR_MENU_KOMP_BUTCE   (1024u * 1024u)   /* görüntü önbelleği üst sınırı (2026-12-08: 5 → 3 MB; gece 1 MB: PSRAM dengesi, kaydırma alanı 1,26 MB +
                                                * seçici ~2,2 MB ile toplam 6,7 MB boşa ancak sığıyor; dolunca en yakın boy kullanılır) */
#endif
#ifndef NAR_MENU_KOMP_PSRAM_PAY
#define NAR_MENU_KOMP_PSRAM_PAY (1u * 1024u * 1024u) /* 2026-12-08 gece: 1 MB. 2 MB iken kadran seçici önbelleği + kompozitör tamponlarıyla
                                                       * boş PSRAM ~2,1 MB kalıyordu, menü önbelleği hiç kurulamadı ("bütçe doldu", menü LVGL yolunda ~50 ms/kare).
                                                       * Seçici artık yalnız en yakın 5 kadranı kalıcı tutar. Eski not: 2 MB (kadran seçici görüntüleri ve cam zeminine yer); sınırda
                                                       * menü kompozitörü kapanmaz, en yakın boy kullanılır (mk_yakin) */
#endif
#ifndef NAR_MENU_KOMP_BASILI
#define NAR_MENU_KOMP_BASILI 1   /* 1: basılı simge karartması kompozitörde (renk ölçeği); 0: karartma varken eski yol */
#endif

typedef struct {
    uint16_t w, h;
    int16_t  ox, oy;        /* görüntünün sol üstü, nesnenin sol üstüne göre (-ext_draw_size) */
    bool     bakeli;        /* tam boy simge, hazır görüntüyle (ic->bake) çizilmiş hâlinden üretildi */
    uint16_t* px;
    uint16_t* sp;           /* satır başına [x0, x1) */
} mk_spr_t;

typedef struct {
    mk_spr_t* ikon[APP_ID_COUNT][MK_D_N];
    mk_spr_t* ad[APP_ID_COUNT];
    size_t    bayt;
} mk_onbellek_t;

static mk_onbellek_t* s_mk = NULL;          /* PSRAM */
static bool s_mk_hata = false;              /* bütçe / bellek doldu: menü kompozitörü kapalı */
static bool s_mk_siliniyor = false;
static int  s_mk_wi = 0, s_mk_wd = 0;       /* arka plan üretim imleci */

static bool mk_onbellek_hazir(void)
{
    if (s_mk) return true;
    if (s_mk_hata) return false;
    s_mk = (mk_onbellek_t*)heap_caps_calloc(1, sizeof(mk_onbellek_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_mk) s_mk_hata = true;
    return s_mk != NULL;
}

/* 2026-12-08: görünüm (Petek / Liste) değişince eski görünümün görüntüleri boşuna PSRAM tutuyordu (Liste adları
 * ~0,35 MB) ve bütçe dolunca s_mk_hata kalıcıydı. Önbellek boşaltılır, hata bayrağı iner; görüntüler arka planda
 * (hc_warm_cb) yeniden üretilir. Kompozitör sahnesi bu sırada açık olmamalı (on_resume: menü yeni görünür). */
static void mk_onbellek_bosalt(void)
{
    s_mk_hata = false;
    s_mk_wi = 0; s_mk_wd = 0;
    if (!s_mk) return;
    for (int i = 0; i < APP_ID_COUNT; i++) {
        for (int j = 0; j < MK_D_N; j++) if (s_mk->ikon[i][j]) { heap_caps_free(s_mk->ikon[i][j]); s_mk->ikon[i][j] = NULL; }
        if (s_mk->ad[i]) { heap_caps_free(s_mk->ad[i]); s_mk->ad[i] = NULL; }
    }
    s_mk->bayt = 0;
}

/* ARGB8888 anlık görüntü → opak RGB565 (siyaha karışık) + satır aralıkları, tek PSRAM bloğunda. */
static bool s_mk_zorunlu = false;   /* 2026-12-08: liste adları bütçeden bağımsız (yoksa sahne kurulamaz) */
static mk_spr_t* mk_cevir(lv_draw_buf_t* db, int32_t ext)
{
    const int32_t W = (int32_t)db->header.w, H = (int32_t)db->header.h, st = (int32_t)db->header.stride;
    const size_t bas = (sizeof(mk_spr_t) + 3) & ~(size_t)3;
    const size_t boy = bas + (size_t)W * H * 2 + (size_t)H * 4;
    if (!s_mk_zorunlu && (s_mk->bayt + boy > NAR_MENU_KOMP_BUTCE ||
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < boy + NAR_MENU_KOMP_PSRAM_PAY)) {
        s_mk_hata = true;
        ESP_LOGW(TAG, "[perf] menu kompozitor: goruntu butcesi doldu (%u B), LVGL yolu", (unsigned)s_mk->bayt);
        return NULL;
    }
    uint8_t* blok = (uint8_t*)heap_caps_aligned_alloc(4, boy, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!blok) { s_mk_hata = true; return NULL; }
    mk_spr_t* g = (mk_spr_t*)blok;
    *g = mk_spr_t{};
    g->w = (uint16_t)W; g->h = (uint16_t)H;
    g->ox = (int16_t)-ext; g->oy = (int16_t)-ext;
    g->px = (uint16_t*)(blok + bas);
    g->sp = g->px + (size_t)W * H;
    for (int32_t y = 0; y < H; y++) {
        const uint8_t* r = db->data + (size_t)y * st;
        uint16_t* o = g->px + (size_t)y * W;
        int32_t x0 = W, x1 = 0;
        for (int32_t x = 0; x < W; x++) {
            const uint32_t b = r[x * 4], gg = r[x * 4 + 1], rr = r[x * 4 + 2], a = r[x * 4 + 3];
            const uint32_t R = rr * a / 255, G = gg * a / 255, B = b * a / 255;
            o[x] = (uint16_t)(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3));
            if (a) { if (x < x0) x0 = x; x1 = x + 1; }
        }
        if (x1 <= x0) x0 = x1 = 0;
        g->sp[2 * y] = (uint16_t)x0; g->sp[2 * y + 1] = (uint16_t)x1;
    }
    s_mk->bayt += boy;
    return g;
}

/* Simgenin d çapındaki görüntüsü: nesne o boya getirilir (LVGL'in kaydırmada çizeceği hâlin aynısı: önceden ölçekli
 * simge kopyası dahil), çizilir, önceki hâline döndürülür. Geçersiz kılma bu süre kapalı: ekranda iz bırakmaz. */
static mk_spr_t* mk_ikon_uret(hc_icon_t* ic, int d)
{
    lv_display_t* disp = lv_obj_get_display(ic->obj);
    lv_display_enable_invalidation(disp, false);
    const int16_t  eski_d   = ic->cur_d;
    const lv_opa_t eski_opa = lv_obj_get_style_opa(ic->obj, LV_PART_MAIN);
    if (eski_opa != LV_OPA_COVER) lv_obj_set_style_opa(ic->obj, LV_OPA_COVER, 0);   /* basılı karartma görüntüye girmesin */
    /* kenar boylarında LVGL'in kullanacağı önceden ölçekli kopya hazır olsun (hc_warm_cb'nin ürettiğinin aynısı) */
    if (ic->img_full) {
        int32_t sc = d * 256 / HC_IMG_REF; if (sc < 40) sc = 40;
        if (ic->src1 && !(ic->pre1 && sc == HC_PRE_SCALE)) ui_prescaled_image(ic->src1, hc_sc_q(sc));
        if (ic->src2 && !(ic->pre2 && sc == HC_PRE_SCALE)) ui_prescaled_image(ic->src2, hc_sc_q(sc));
    }
    ic->cur_d = -1;
    hc_apply_scale(ic, d, d * 256 / HC_ICON_D);
    const bool bakeli = ic->baked_on;
    lv_obj_update_layout(ic->obj);
    const int32_t ext = lv_obj_get_ext_draw_size(ic->obj);
    lv_draw_buf_t* db = lv_snapshot_take(ic->obj, LV_COLOR_FORMAT_ARGB8888);
    mk_spr_t* g = db ? mk_cevir(db, ext) : NULL;
    if (db) lv_draw_buf_destroy(db);
    if (g) g->bakeli = bakeli;
    if (eski_opa != LV_OPA_COVER) lv_obj_set_style_opa(ic->obj, eski_opa, 0);
    ic->cur_d = -1;
    if (eski_d > 0) hc_apply_scale(ic, eski_d, eski_d * 256 / HC_ICON_D);   /* aynı pdx/pdy ile önceki hâl */
    lv_display_enable_invalidation(disp, true);
    return g;
}

static const mk_spr_t* mk_ikon(hc_icon_t* ic, int d)
{
    if (!s_mk || !ic->obj || (unsigned)ic->id >= (unsigned)APP_ID_COUNT) return NULL;
    if (d < MK_D_MIN || d > HC_ICON_D || (d & 1)) return NULL;
    mk_spr_t** yer = &s_mk->ikon[ic->id][(d - MK_D_MIN) / 2];
    /* tam boy: hazır görüntü (ic->bake) sonradan oluştuysa LVGL artık onu çiziyor → görüntüyü yenile */
    if (*yer && d == HC_ICON_D && ic->bake && !(*yer)->bakeli) {
        s_mk->bayt -= ((sizeof(mk_spr_t) + 3) & ~(size_t)3) + (size_t)(*yer)->w * (*yer)->h * 2 + (size_t)(*yer)->h * 4;
        heap_caps_free(*yer);
        *yer = NULL;
    }
    if (*yer) return *yer;
    if (!s_mk_hata) *yer = mk_ikon_uret(ic, d);
    if (*yer) return *yer;
    /* 2026-12-08: bütçe / bellek sınırı: önbellekteki en yakın boy (birkaç px fark; sahne kapanmasın) */
    for (int k = 1; k < MK_D_N; k++) {
        const int a = (d - MK_D_MIN) / 2 - k, b = (d - MK_D_MIN) / 2 + k;
        if (a >= 0 && s_mk->ikon[ic->id][a]) return s_mk->ikon[ic->id][a];
        if (b < MK_D_N && s_mk->ikon[ic->id][b]) return s_mk->ikon[ic->id][b];
    }
    return NULL;
}

/* Liste görünümü ad etiketi: tam saydamlıkta bir kez (beyaz yazı, siyah zemin); solma kopyada renk ölçeğiyle. */
static const mk_spr_t* mk_ad(hc_icon_t* ic)
{
    if (!s_mk || !ic->lbl || (unsigned)ic->id >= (unsigned)APP_ID_COUNT) return NULL;
    mk_spr_t** yer = &s_mk->ad[ic->id];
    if (*yer) return *yer;
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < 512 * 1024) return NULL;
    s_mk_zorunlu = true;   /* ad zorunlu: bütçe doluysa da üretilir (17 x ~20 KB) */
    lv_display_t* disp = lv_obj_get_display(ic->lbl);
    lv_display_enable_invalidation(disp, false);
    const lv_opa_t eski = lv_obj_get_style_text_opa(ic->lbl, LV_PART_MAIN);
    if (eski != LV_OPA_COVER) lv_obj_set_style_text_opa(ic->lbl, LV_OPA_COVER, 0);
    lv_obj_update_layout(ic->lbl);
    const int32_t ext = lv_obj_get_ext_draw_size(ic->lbl);
    lv_draw_buf_t* db = lv_snapshot_take(ic->lbl, LV_COLOR_FORMAT_ARGB8888);
    *yer = db ? mk_cevir(db, ext) : NULL;
    if (db) lv_draw_buf_destroy(db);
    if (eski != LV_OPA_COVER) lv_obj_set_style_text_opa(ic->lbl, eski, 0);
    lv_display_enable_invalidation(disp, true);
    s_mk_zorunlu = false;
    return *yer;
}

/* Kompozitör karesi (UI görevi): görünür simgelerin (ve adların) görüntü listesi. LVGL nesnelerine yazmaz (eksik
 * görüntü üretimi hariç; o da nesneyi önceki hâline döndürür). */
static void pan_tik(lv_timer_t* tm);
static bool pan_suzuluyor(void);
static int mk_kare(void* ctx, kompozitor_sprite_t* L, int azami, lv_area_t* kirp)
{
    (void)ctx;
#if HC_HEX2D
    if (pan_suzuluyor()) pan_tik(NULL);   /* süzülme adımı bu karenin zamanında */
#endif
    if (!s_scroll || !s_canvas || !s_mk) return -1;   /* 2026-12-08: s_mk_hata yalnız üretimi durdurur */
    const int32_t sx = lv_obj_get_scroll_x(s_scroll), sy = lv_obj_get_scroll_y(s_scroll);
    lv_area_t ka, ca, k;
    lv_obj_get_coords(s_scroll, &ka);       /* kutu kendi alanına kırpar */
    lv_obj_get_coords(s_canvas, &ca);       /* tuval de çocuklarını kırpar; konumlar tuvale göre */
    if (!lv_area_intersect(&k, &ka, &ca)) { *kirp = ka; return 0; }
    *kirp = k;
    int dd[HC_MAX_ICONS];
    int16_t px[HC_MAX_ICONS], py[HC_MAX_ICONS];
    for (int i = 0; i < s_icon_count; i++) hc_hesapla(&s_icons[i], sx, sy, &dd[i], &px[i], &py[i]);
    int n = 0;
    for (int i = 0; i < s_icon_count; i++) {             /* önce simgeler (tuvalde önce oluşturuldular) */
        hc_icon_t* ic = &s_icons[i];
        if (!ic->obj || lv_obj_has_flag(ic->obj, LV_OBJ_FLAG_HIDDEN)) continue;
        const lv_opa_t opa = lv_obj_get_style_opa(ic->obj, LV_PART_MAIN);
        if (opa <= LV_OPA_MIN) continue;
        const int d = dd[i];
        const int x = ca.x1 + ic->cx + px[i] - d / 2, y = ca.y1 + ic->cy + py[i] - d / 2;
        if (x + d + 8 <= k.x1 || x - 8 > k.x2 || y + d + 8 <= k.y1 || y - 8 > k.y2) continue;   /* görünmüyor */
        /* 2026-12-08 gece (kullanıcı: "ikonlar kalıp kalıp küçülüyor"): eskiden 4 px adımlı boy önbelleği + bütçe
         * dolunca en yakın boy. Apple'daki gibi akıcı: iki ana boydan (tam / yarım) kompozitörde tam d boyuna çift
         * doğrusal ölçek. Görüntü (ext payı dahil) simge merkezine göre ölçeklenir. */
        if (d < 2) continue;
        const int ds = (d > MK_D_YARIM) ? HC_ICON_D : MK_D_YARIM;
        const mk_spr_t* g = mk_ikon(ic, ds);
        if (!g || n >= azami) return -1;
        kompozitor_sprite_t* o = &L[n++];
        *o = kompozitor_sprite_t{};
        o->px = g->px; o->sp = g->sp; o->opa = opa;
        if (d == ds) {
            o->w = g->w; o->h = g->h;
            o->x = (int16_t)(x + g->ox); o->y = (int16_t)(y + g->oy);
        } else {
            o->kip = KOMP_SPR_OLCEK;
            o->kw = g->w; o->kh = g->h;
            o->w = (uint16_t)((g->w * d + ds / 2) / ds); o->h = (uint16_t)((g->h * d + ds / 2) / ds);
            const int cxs = x + d / 2, cys = y + d / 2;         /* simge merkezi (ekran) */
            o->x = (int16_t)(cxs - o->w / 2); o->y = (int16_t)(cys - o->h / 2);
        }
    }
    if (LIST_MODE) {
        for (int i = 0; i < s_icon_count; i++) {         /* sonra adlar (hc_place_list'te sonra oluşturuldular) */
            hc_icon_t* ic = &s_icons[i];
            if (!ic->lbl || lv_obj_has_flag(ic->lbl, LV_OBJ_FLAG_HIDDEN)) continue;
            const int d = dd[i];
            const lv_opa_t opa = hc_lbl_opa(d * 256 / HC_ICON_D);
            if (opa <= LV_OPA_MIN) continue;
            const int lh = lv_obj_get_height(ic->lbl);
            const int x = ca.x1 + ic->cx + px[i] + d / 2 + 22, y = ca.y1 + ic->cy + py[i] - lh / 2;
            if (y + lh + 8 <= k.y1 || y - 8 > k.y2 || x - 8 > k.x2) continue;
            const mk_spr_t* g = mk_ad(ic);
            if (!g || n >= azami) return -1;
            kompozitor_sprite_t* o = &L[n++];
            *o = kompozitor_sprite_t{};
            o->px = g->px; o->sp = g->sp; o->w = g->w; o->h = g->h;
            o->x = (int16_t)(x + g->ox); o->y = (int16_t)(y + g->oy);
            o->opa = opa;
        }
    }
    return n;
}

/* Sahne bitti (SCROLL_END, ekran kapandı, geçiş...): LVGL çizimi açılmadan önce nesneler gerçek konum/çapa. */
static void mk_bitti(void* ctx)
{
    (void)ctx;
    s_mk_on = false;
    if (s_mk_siliniyor || !s_scroll) return;
    for (int i = 0; i < s_icon_count; i++) s_icons[i].cur_d = -1;
    hc_relayout();
}

static void mk_durdur(void)
{
    if (s_mk_on) kompozitor_durdur();
}

/* Sahneye uygun mu: düzenleme / yakınlaştırma / silme onayı yok, tuvalde yalnız simgeler ve adlar, kimlikler tekil. */
static bool mk_uygun(void)
{
    if (!s_active || s_edit_mode || s_zoom != 256 || s_uninstall_modal) return false;
    if (!s_scroll || !s_canvas || lv_obj_get_child_count(s_scroll) != 1) return false;
    if (!mk_onbellek_hazir()) return false;
    uint32_t cocuk = 0;
    for (int i = 0; i < s_icon_count; i++) {
        const hc_icon_t* ic = &s_icons[i];
        if (!ic->obj || ic->badge || (unsigned)ic->id >= (unsigned)APP_ID_COUNT) return false;
        cocuk += 1 + (ic->lbl ? 1 : 0);
        if (ic->lbl && !LIST_MODE) return false;
        for (int j = 0; j < i; j++) if (s_icons[j].id == ic->id) return false;
#if !NAR_MENU_KOMP_BASILI
        if (lv_obj_get_style_opa(ic->obj, LV_PART_MAIN) != LV_OPA_COVER) return false;
#endif
    }
    return cocuk == lv_obj_get_child_count(s_canvas);
}

#if HC_HEX2D
/* ─── 360° kaydırma (2026-12-08) ──────────────────────────────────────────────
 * Kullanıcı: "Apple'daki gibi parmakla joystick gibi her yöne kaysın; bizimki tek yönde hareket ediyor". LVGL her
 * sürüklemenin başında tek eksen seçip ona kilitlenir (lv_indev_scroll.c). Petek görünümünde LVGL kaydırması kapalı;
 * parmak 10 ms'de bir okunur, hareket iki eksende birden uygulanır; bırakınca iki eksende atılma (yavaşlama %4 / 10 ms)
 * ve kenarda esneyip yaylanarak dönüş. Menü kompozitör sahnesi aynı (SCROLL_BEGIN / suruyor). */
static lv_timer_t* s_pan_tmr = NULL;
static bool        s_pan_bas = false;     /* parmak menüde basılı */
static bool        s_pan_akti = false;    /* kaydırma başladı (eşik aşıldı) ya da atılma / yaylanma sürüyor */
static lv_point_t  s_pan_ilk, s_pan_son;
static float       s_pan_vx = 0, s_pan_vy = 0;
static float       s_pan_kx = 0, s_pan_ky = 0;   /* alt piksel birikimi */
static float       s_pan_hx = 0, s_pan_hy = 0;   /* son gerçek hareketin hızı (bırakmadaki hareketsiz okumalar hariç) */
static int64_t     s_pan_h_us = 0;
#define PAN_ESIK      20      /* px: bu kadar kayınca kaydırma (altında dokunuş); 8 px titremede dokunuşu yutuyordu */
#define PAN_SONUM     0.96f   /* 10 ms başına hız çarpanı (menu_atilma ile aynı his) */
#define PAN_YAY       0.22f   /* kenar dışı kısmın 10 ms'de geri alınan oranı */

static lv_indev_t* pan_indev(void)
{
    for (lv_indev_t* i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if (lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER) return i;
    return NULL;
}
static bool pan_izinli(void) { return s_scroll && s_active && !LIST_MODE && !s_uninstall_modal; }
/* kenar dışı miktar: + = sol/üst sınırın dışında (içerik fazla sağa/aşağı), - = sağ/alt */
static int32_t pan_dis_x(void)
{
    const int32_t l = lv_obj_get_scroll_left(s_scroll), r = lv_obj_get_scroll_right(s_scroll);
    if (l < 0) return -l;
    if (r < 0) return r;
    return 0;
}
static int32_t pan_dis_y(void)
{
    const int32_t tp = lv_obj_get_scroll_top(s_scroll), b = lv_obj_get_scroll_bottom(s_scroll);
    if (tp < 0) return -tp;
    if (b < 0) return b;
    return 0;
}
/* 2026-12-10 kullanıcı: yay (kenarda esneme + geri yaylanma) yerine yalnız itme / atalet. Hareket kenarda kırpılır;
 * kenara değen eksende hız ve alt piksel birikimi sıfırlanır (süzülme kenarda seker değil, durur). */
static void pan_kaydir(float dx, float dy)
{
    s_pan_kx += dx; s_pan_ky += dy;
    int32_t ix = (int32_t)s_pan_kx, iy = (int32_t)s_pan_ky;
    s_pan_kx -= (float)ix; s_pan_ky -= (float)iy;
    const int32_t l = LV_MAX(lv_obj_get_scroll_left(s_scroll), 0), r = LV_MAX(lv_obj_get_scroll_right(s_scroll), 0);
    const int32_t t = LV_MAX(lv_obj_get_scroll_top(s_scroll), 0),  b = LV_MAX(lv_obj_get_scroll_bottom(s_scroll), 0);
    if (ix > l)  { ix = l;  s_pan_vx = 0; s_pan_kx = 0; }      /* içerik sağa: sol kenar */
    if (ix < -r) { ix = -r; s_pan_vx = 0; s_pan_kx = 0; }
    if (iy > t)  { iy = t;  s_pan_vy = 0; s_pan_ky = 0; }      /* içerik aşağı: üst kenar */
    if (iy < -b) { iy = -b; s_pan_vy = 0; s_pan_ky = 0; }
    if (ix || iy) lv_obj_scroll_by_raw(s_scroll, ix, iy);
}
static void pan_bitir(void)
{
    if (!s_pan_akti) return;
    s_pan_akti = false;
    s_pan_vx = s_pan_vy = 0;
    ESP_LOGD(TAG, "pan bitti");
    lv_obj_send_event(s_scroll, LV_EVENT_SCROLL_END, NULL);
}
static int64_t s_pan_tik_us = 0;
static void pan_tik(lv_timer_t* tm)
{
    /* süzülme sırasında (parmak yok) adımı kompozitör karesi atar (mk_kare → pan_tik(NULL)): konum kare zamanında,
     * adımlar eşit (2026-12-08 "akış gibi değil"); zamanlayıcı yalnız parmak / sahne yokken */
    if (tm && s_pan_akti && !s_pan_bas && s_mk_on) return;
    /* 2026-12-08: zamana bağlı hız (px/ms) ve üstel yavaşlama (τ 400 ms, listelerle aynı his); eskiden 10 ms'lik
     * tik başına ×0,96 — UI meşgulken tikler seyrekleşince süzülme kısalıyordu */
    const int64_t simdi = esp_timer_get_time();
    float dt = s_pan_tik_us ? (float)(simdi - s_pan_tik_us) / 1000.0f : 10.0f;
    s_pan_tik_us = simdi;
    if (dt < 1.0f) dt = 1.0f;
    if (dt > 50.0f) dt = 50.0f;
    if (!pan_izinli()) { s_pan_bas = false; pan_bitir(); return; }
    lv_indev_t* in = pan_indev();
    if (!in) return;
    lv_point_t p; lv_indev_get_point(in, &p);
    const bool basili = lv_indev_get_state(in) == LV_INDEV_STATE_PRESSED;
    if (basili && !s_pan_bas) {                       /* yeni dokunuş: atılmayı durdur */
        ESP_LOGD(TAG, "pan dokunus (%d,%d) akti=%d", (int)p.x, (int)p.y, (int)s_pan_akti);
        if (p.y < HC_TOP) return;
        s_pan_bas = true; s_pan_ilk = s_pan_son = p;
        s_pan_vx = s_pan_vy = 0; s_pan_kx = s_pan_ky = 0;
        return;
    }
    if (basili) {
        const float dx = (float)(p.x - s_pan_son.x), dy = (float)(p.y - s_pan_son.y);
        s_pan_son = p;
        if (!s_pan_akti) {
            const int yol = LV_ABS(p.x - s_pan_ilk.x) + LV_ABS(p.y - s_pan_ilk.y);
            if (yol < PAN_ESIK) return;
            s_pan_akti = true;
            ESP_LOGD(TAG, "pan basladi (%d,%d) mk=%d komp=%d", (int)p.x, (int)p.y, (int)s_mk_on, (int)kompozitor_aktif());
            lv_obj_t* act = lv_indev_get_active_obj();
            if (act) lv_obj_remove_state(act, LV_STATE_PRESSED);   /* basılı simge karartması kalksın */
            lv_obj_send_event(s_scroll, LV_EVENT_SCROLL_BEGIN, NULL);
        }
        pan_kaydir(dx, dy);                              /* kenarda kırpılır (esneme yok) */
        s_pan_vx = 0.4f * s_pan_vx + 0.6f * (dx / dt);   /* px/ms */
        s_pan_vy = 0.4f * s_pan_vy + 0.6f * (dy / dt);
        /* 2026-12-08 kullanıcı: "yukarı itip bırakınca kendisi devam etmiyor" — parmak kalkarken dokunmatik birkaç
         * okuma aynı (kilitli) konumu verir, hız sıfıra iniyordu: son gerçek hareketin hızı saklanır */
        if (dx != 0.0f || dy != 0.0f) { s_pan_hx = s_pan_vx; s_pan_hy = s_pan_vy; s_pan_h_us = esp_timer_get_time(); }
        return;
    }
    if (s_pan_bas) {                                    /* bırakıldı: atılma */
        s_pan_bas = false;
        if (!s_pan_akti) return;
#if NAR_SADECE_SURUKLE
        pan_bitir();   /* 2026-12-11 kullanıcı: yalnız sürükleme; bırakınca menü olduğu yerde durur */
        return;
#endif
        if (esp_timer_get_time() - s_pan_h_us < 120000) { s_pan_vx = s_pan_hx; s_pan_vy = s_pan_hy; }
    }
    if (!s_pan_akti) return;
    const int32_t ox = pan_dis_x(), oy = pan_dis_y();
    float mx = s_pan_vx * dt, my = s_pan_vy * dt;
    if (ox) { mx = -(float)ox * PAN_YAY; s_pan_vx *= 0.5f; if (LV_ABS(ox) <= 1) mx = (float)-ox; }
    if (oy) { my = -(float)oy * PAN_YAY; s_pan_vy *= 0.5f; if (LV_ABS(oy) <= 1) my = (float)-oy; }
    pan_kaydir(mx, my);
    const float sonum = expf(-dt / 400.0f);
    s_pan_vx *= sonum; s_pan_vy *= sonum;
    if (fabsf(s_pan_vx) < 0.02f && fabsf(s_pan_vy) < 0.02f && !pan_dis_x() && !pan_dis_y()) pan_bitir();
}
static bool pan_suruyor(void* ctx) { (void)ctx; return s_pan_bas || s_pan_akti; }
static bool pan_suzuluyor(void) { return s_pan_akti && !s_pan_bas; }
static void pan_etkin(bool acik)
{
    if (acik && !s_pan_tmr) s_pan_tmr = lv_timer_create(pan_tik, 10, NULL);
    if (s_pan_tmr) { if (acik) lv_timer_resume(s_pan_tmr); else lv_timer_pause(s_pan_tmr); }
    if (!acik) { s_pan_bas = false; s_pan_akti = false; s_pan_vx = s_pan_vy = 0; }
    /* petekte LVGL'in tek eksenli kaydırması kapalı (kaydırma bizde); listede LVGL dikey kaydırır */
    if (s_scroll) {
        if (!LIST_MODE) lv_obj_remove_flag(s_scroll, LV_OBJ_FLAG_SCROLLABLE);
        else            lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_SCROLLABLE);
    }
}
#else
static bool pan_suzuluyor(void) { return false; }
static void pan_tik(lv_timer_t* tm) { (void)tm; }
static bool pan_suruyor(void* ctx) { (void)ctx; return false; }
static void pan_etkin(bool acik) { (void)acik; }
#endif

static void mk_olay_cb(lv_event_t* e)
{
    if (lv_event_get_target_obj(e) != s_scroll) return;   /* iç içe kaydırıcıdan kabarcıklanan olay */
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_SCROLL_BEGIN) {
        if (s_mk_on || kompozitor_aktif()) return;
        /* yalnız parmak (indev) ya da animasyonlu kaydırma; anında (LV_ANIM_OFF) kaydırma BEGIN+END'i aynı anda yollar */
        bool ok = lv_event_get_param(e) != NULL;
#if HC_HEX2D
        const bool pan = s_pan_akti;                      /* 2026-12-08: 360° kaydırma (LVGL değil) */
        ok = ok || pan;
#else
        const bool pan = false;
#endif
        for (lv_indev_t* i = lv_indev_get_next(NULL); i && !ok; i = lv_indev_get_next(i))
            if (lv_indev_get_scroll_obj(i) == s_scroll) ok = true;
        if (!ok || !mk_uygun()) {
            if (pan) ESP_LOGI(TAG, "[perf] menu kompozitor: 360 kaydirma red (uygun=%d hata=%d)", (int)mk_uygun(), (int)s_mk_hata);
            return;
        }
        hc_pill_hide();
        kompozitor_sahne_t sh = {};
        sh.kaydirma = s_scroll;
        sh.ust      = HC_TOP;
        sh.kare     = mk_kare;
        sh.bitti    = mk_bitti;
        if (pan) sh.suruyor = pan_suruyor;
        if (kompozitor_sahne_baslat(&sh)) s_mk_on = true;
        else if (pan) ESP_LOGI(TAG, "[perf] menu kompozitor: 360 kaydirma sahne_baslat red");
    } else if (code == LV_EVENT_SCROLL_END) {
        if (!s_mk_on) return;
        /* atalet bitti ama kenardan esneyerek geri dönüş animasyonu sürüyorsa devam (biten animasyon END'i kendi
         * silinmeden yollar; o durumda kompozitör kaydırma durunca 3 kare içinde kendisi bitirir) */
        /* 2026-12-08: hemen kapatılmaz — kompozitör kısa bekler (yön değiştirince sahne sürsün) */
        return;
    } else if (code == LV_EVENT_DELETE) {
        s_mk_siliniyor = true;
        mk_durdur();
        s_mk_siliniyor = false;
    }
}

/* Arka plan: eksik görüntüleri üret (tik başına 2). Ulaşılabilir boylar: petek d ≥ HC_EDGE_MIN ölçeği, liste ≥ 90/256.
 * true: iş sürüyor. */
static bool mk_isit_adim(void)
{
    /* ekran kapalıyken iş yok: ısıtma biter (zamanlayıcı silinir), eksikler sonraki açılışta / karede üretilir */
    if (power_service_get_state() == POWER_STATE_DISPLAY_OFF || !mk_uygun()) return false;
    /* 2026-12-08 gece: ara boylar artık kompozitörde ölçeklenir; yalnız iki ana boy üretilir (tam, yarım) */
    for (int n = 0; n < 2; ) {
        if (s_mk_wi >= s_icon_count) { s_mk_wi = 0; s_mk_wd = 0; return false; }
        hc_icon_t* ic = &s_icons[s_mk_wi];
        if (s_mk_wd == 0) {                                  /* ad (liste) */
            s_mk_wd = 1;
            if (LIST_MODE && ic->lbl && !s_mk->ad[ic->id]) { if (!mk_ad(ic)) return false; n++; }
            continue;
        }
        const int d = s_mk_wd == 1 ? HC_ICON_D : MK_D_YARIM;
        if (++s_mk_wd > 2) { s_mk_wd = 0; s_mk_wi++; }
        if (!s_mk->ikon[ic->id][(d - MK_D_MIN) / 2]) { if (!mk_ikon(ic, d)) return false; n++; }
    }
    return true;
}
#else
static void mk_durdur(void) {}
#endif

static void hc_warm_cb(lv_timer_t* t)
{
    static int wi = 0, wk = 0; static int32_t wq = 40;
    if (s_mk_on || ui_service_scroll_recent(300)) return;
    {   /* önce tam boy görüntüler (tik başına 2) */
        int& bi = s_bake_i; int n = 0;
        while (bi < s_icon_count && n < 2) { if (hc_bake_one(&s_icons[bi])) n++; bi++; }
        if (n) { hc_relayout(); return; }
        if (bi >= s_icon_count) bi = s_icon_count + 1;   /* bitti; on_stop sıfırlar */
    }
    for (int n = 0; n < 3; ) {
        if (wi >= s_icon_count) {
#if MK
            if (mk_isit_adim()) return;   /* 2026-12-07: menü kompozitörünün boy görüntüleri */
#endif
            lv_timer_delete(t); s_warm_timer = NULL; wi = 0; wk = 0; wq = 40; return;
        }
        hc_icon_t* ic = &s_icons[wi];
        const lv_image_dsc_t* src = (ic->img_full && ic->obj) ? (wk == 0 ? ic->src1 : ic->src2) : NULL;
        if (src && wq < HC_PRE_SCALE) {
            if (!ui_prescaled_cached(src, wq)) { ui_prescaled_image(src, wq); n++; }
            wq += HC_SC_STEP;
            continue;
        }
        wq = 40;
        if (wk == 0) wk = 1; else { wk = 0; wi++; }
    }
}

/* 2026-12-08 kullanıcı: "Apple'da menüyü yukarı kaydırınca kendisi çok hızlı kaymaya devam ediyor, bizde öyle
 * olmuyor". LVGL atılma yavaşlaması her okumada (10 ms) %10 → kayma ~0,1 sn'de sönüyordu. Yalnız menü öndeyken
 * %4 (yarılanma ~170 ms, Apple'a yakın uzun atılma); menüden çıkınca varsayılan (diğer ekranlar değişmez). */
#ifndef NAR_MENU_ATILMA
#define NAR_MENU_ATILMA 4
#endif
static void menu_atilma(bool menu)
{
    for (lv_indev_t* i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if (lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER)
            lv_indev_set_scroll_throw(i, menu ? NAR_MENU_ATILMA : 4 /* 2026-12-08: listelerde de 4 (ui_service) */);
}

static void on_start(lv_obj_t* screen)
{
    ESP_LOGI(TAG, "Home screen starting (honeycomb)");
    ui_service_lock_swipe(false);
    menu_atilma(true);

    /* Session 23b: eski 0x040418 hafif mavi tonluydu ve altındaki "glow"
     * diskiyle birlikte ikonların arkasında koyu mavi bir alan gibi
     * okunuyordu (kullanıcı fotoğrafı 2026-08-31). AMOLED'de saf siyah =
     * piksel kapalı → ikonlar cihazın kendi zemininde duruyor gibi. */
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_scrollbar_mode(screen, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    /* AMOLED'in üst-sağ köşesi yuvarlak (r≈120 px). y=26 → sağ inset
     * büyük ofsetler (icons -50, -82) ile yuvarlak köşe maskesi
     * dışında kalıyor.
     *
     * Saat: 4 ayrı digit + sabit ":" label. Her digit kendi
     * 10 px sabit container'ında center-text → glyph genişlik farkı
     * artık konumu etkilemiyor. */
    auto mk_digit = [&](lv_obj_t** out, int x, int w) {
        lv_obj_t* l = lv_label_create(screen);
        lv_obj_remove_style_all(l);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_set_width(l, w);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(l, x, 26);
        lv_label_set_text(l, "0");
        *out = l;
    };
    mk_digit(&s_t_h0, HC_SCR_W / 2 - 23, 10);
    mk_digit(&s_t_h1, HC_SCR_W / 2 - 13, 10);
    /* ":" sabit label */
    lv_obj_t* colon = lv_label_create(screen);
    lv_obj_remove_style_all(colon);
    lv_obj_set_style_text_color(colon, lv_color_white(), 0);
    lv_obj_set_style_text_font(colon, &lv_font_montserrat_14, 0);
    lv_obj_set_width(colon, 6);
    lv_obj_set_style_text_align(colon, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(colon, HC_SCR_W / 2 - 3, 26);
    lv_label_set_text(colon, ":");
    mk_digit(&s_t_m0, HC_SCR_W / 2 + 3,  10);
    mk_digit(&s_t_m1, HC_SCR_W / 2 + 13, 10);

    s_lbl_wifi = lv_label_create(screen);
    lv_obj_set_style_text_color(s_lbl_wifi, lv_color_make(0xCC, 0xCC, 0xCC), 0);
    lv_obj_set_style_text_font(s_lbl_wifi, &lv_font_montserrat_14, 0);
    lv_obj_align(s_lbl_wifi, LV_ALIGN_TOP_RIGHT, -82, 26);
    lv_label_set_text(s_lbl_wifi, LV_SYMBOL_WIFI);
    /* Başlangıç durumu — clock timer 1 sn sonra zaten teyit eder */
    if (!wifi_service_is_connected()) {
        lv_obj_add_flag(s_lbl_wifi, LV_OBJ_FLAG_HIDDEN);
    }

    s_lbl_bat = lv_label_create(screen);
    lv_obj_set_style_text_color(s_lbl_bat, lv_color_make(0xCC, 0xCC, 0xCC), 0);
    lv_obj_set_style_text_font(s_lbl_bat, &lv_font_montserrat_14, 0);
    lv_obj_align(s_lbl_bat, LV_ALIGN_TOP_RIGHT, -50, 26);
    lv_label_set_text(s_lbl_bat, LV_SYMBOL_BATTERY_FULL);

    /* Anlık batarya durumunu uygula — power_service ilk EVENT_BATTERY_LEVEL'i
     * launcher henüz current değilken yayınladıysa kaçırmayalım. */
    apply_battery_visual();

    /* ─── Petek: dikey kaydırılan görüş penceresi + sabit tuval ─────────────
     * Kaydırma yönü YALNIZ dikey; yatay swipe global geri jesti olarak kalır.
     * Tuval sabit boyutlu olduğu için ikonlar küçülüp büyürken kaydırma
     * sınırları oynamaz (aksi hâlde balık gözü kaydırmayı titretirdi). */
    s_scroll = lv_obj_create(screen);
    lv_obj_remove_style_all(s_scroll);
    lv_obj_set_size(s_scroll, HC_SCR_W, HC_VIEW_H);
    lv_obj_set_pos(s_scroll, 0, HC_TOP);
    lv_obj_set_style_pad_all(s_scroll, 0, 0);
    lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_scroll, LV_OBJ_FLAG_CLICKABLE);
#if HC_HEX2D
    s_mode = launcher_mode_load();
    lv_obj_set_scroll_dir(s_scroll, s_mode == 1 ? LV_DIR_VER : LV_DIR_ALL);
    lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    /* 2026-12-10 kullanıcı: "menüdeki yay mantığını kullanma, itme (atalet) kaydırmasını kullan". Kenarda esneme /
     * yaylanma yok: içerik kenarda durur (liste görünümü LVGL kaydırması dahil). */
    lv_obj_remove_flag(s_scroll, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_CLICKABLE);        /* boş alana çift dokunma = yakınlaştır */
    lv_obj_add_event_cb(s_scroll, hc_bg_click_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_set_scroll_snap_x(s_scroll, LV_SCROLL_SNAP_NONE);
#else
    lv_obj_set_scroll_dir(s_scroll, LV_DIR_VER);
#endif
    lv_obj_set_scroll_snap_y(s_scroll, LV_SCROLL_SNAP_NONE);
    lv_obj_set_scrollbar_mode(s_scroll, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_scroll, hc_scroll_cb, LV_EVENT_SCROLL, NULL);
#if MK
    lv_obj_add_event_cb(s_scroll, mk_olay_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(s_scroll, mk_olay_cb, LV_EVENT_SCROLL_END, NULL);
    lv_obj_add_event_cb(s_scroll, mk_olay_cb, LV_EVENT_DELETE, NULL);
#endif

    s_canvas = lv_obj_create(s_scroll);
    lv_obj_remove_style_all(s_canvas);
    lv_obj_set_size(s_canvas, HC_SCR_W, HC_VIEW_H);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_clear_flag(s_canvas, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE |
                                                 LV_OBJ_FLAG_SCROLLABLE));

    /* İsim balonu — screen'in child'ı (scroller kırpmasın), başta gizli */
    s_pill = lv_obj_create(screen);
    lv_obj_remove_style_all(s_pill);
    lv_obj_set_style_bg_color(s_pill, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(s_pill, 12, 0);
    lv_obj_set_style_pad_ver(s_pill, 5, 0);
    lv_obj_set_size(s_pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_clear_flag(s_pill, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE |
                                               LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_add_flag(s_pill, LV_OBJ_FLAG_HIDDEN);

    s_pill_lbl = lv_label_create(s_pill);
    lv_obj_set_style_text_color(s_pill_lbl, lv_color_make(0x0A, 0x0A, 0x14), 0);
    lv_obj_set_style_text_font(s_pill_lbl, &lv_font_montserrat_16, 0);
    lv_label_set_text(s_pill_lbl, "");
    lv_obj_center(s_pill_lbl);

    hc_build();

    app_manager_enable_gestures(screen);
#if HC_HEX2D
    s_active = true;               /* yatay sürükleme menüyü kaydırır; geri = yan tuş */
#else
    lv_obj_add_event_cb(screen, gesture_cb, LV_EVENT_GESTURE, NULL);
#endif

    s_clk_timer = lv_timer_create(clock_timer_cb, 1000, NULL);
    if (!s_warm_timer) s_warm_timer = lv_timer_create(hc_warm_cb, 20, NULL);
    pan_etkin(true);
    clock_timer_cb(NULL);
}

static void on_resume(void)
{
    menu_atilma(true);
    if (s_clk_timer) lv_timer_resume(s_clk_timer);
#if HC_HEX2D
    s_active = true;
#if MK
    s_mk_hata = false;   /* 2026-12-08: bellek o arada boşalmış olabilir; bütçe denetimi her üretimde yeniden yapılır */
#endif
    {   /* Ayarlar > App View değiştiyse görünümü yenile */
        const int m = launcher_mode_load();
        if (m != s_mode && s_scroll) {
            s_gorunum_degisti = true;
#if MK
            if (kompozitor_aktif()) kompozitor_durdur();
            mk_onbellek_bosalt();
#endif
            s_mode = m;
            s_zoom = 256;
            lv_obj_set_scroll_dir(s_scroll, s_mode == 1 ? LV_DIR_VER : LV_DIR_ALL);
            lv_obj_scroll_to(s_scroll, 0, 0, LV_ANIM_OFF);
        }
    }
    /* 2026-12-09 (kullanıcı: "kadrandan menüye geçtikten sonra petek hareket etmiyor"): on_pause kaydırmayı kapatıyor
     * (pan_etkin(false)); dönüşte yalnız görünüm değiştiyse açılıyordu. Her dönüşte, görünüm belirlendikten sonra. */
    pan_etkin(true);
#endif
    apply_battery_visual();   /* 2026-12-05: arka planda kaçan şarj durumu değişimi */
    /* 2026-12-07: hc_build hazır görüntüleri yeniden üretir (s_bake_i = 0); ısıtma zamanlayıcısı bittiyse yeniden kur
     * (menü kompozitörünün eksik boy görüntüleri de burada tamamlanır) */
    if (!s_warm_timer) s_warm_timer = lv_timer_create(hc_warm_cb, 20, NULL);

    /* v1.2.6 (2026-05-22): Store'dan install/uninstall sonrası launcher'a
     * dönüldüğünde ikon listesi güncel olsun. 2026-12-09: yalnız liste değiştiyse (ölçüm: her dönüşte ~30 ms). */
    if (s_gorunum_degisti || !s_kurulu_imza_var || kurulu_imza() != s_kurulu_imza ||
        esp_timer_get_time() - s_build_us > 600000000LL) hc_build();
    s_gorunum_degisti = false;
}

static void on_pause(void)
{
    menu_atilma(false);
    pan_etkin(false);
    mk_durdur();
    /* 2026-12-08 gece: menüden her çıkışta önbelleği bırakmak her girişte 130-190 ms takılma yaptı (kullanıcı: "donma
     * her yerde başladı"). Önbellek kalıcı; yalnız kadran seçici açılırken bellek darsa bırakılır
     * (launcher_menu_onbellek_birak). */
    if (s_clk_timer) lv_timer_pause(s_clk_timer);
    hc_pill_hide();
#if HC_HEX2D
    s_active = false;
#endif
}

static void on_stop(void)
{
    menu_atilma(false);
    pan_etkin(false);
    mk_durdur();
    if (s_clk_timer) { lv_timer_delete(s_clk_timer); s_clk_timer = NULL; }
    if (s_warm_timer) { lv_timer_delete(s_warm_timer); s_warm_timer = NULL; }
#if HC_HEX2D
    s_active = false;
#endif
    s_t_h0 = s_t_h1 = s_t_m0 = s_t_m1 = s_lbl_bat = s_lbl_wifi = NULL;
    /* Screen ile beraber silindiler — pointer'ları NULL'la */
    s_scroll = s_canvas = s_pill = s_pill_lbl = NULL;
    hc_free_bakes(); s_bake_i = 0; s_icon_count = 0;
    /* v1.2.6: edit mode state — screen kapanırsa edit mode da reset */
    s_edit_mode = false;
    s_uninstall_modal = NULL;
    s_uninstall_target = (app_id_t)0;
    s_press_start_us = 0;
}

static bool on_event(const os_event_t* event)
{
    if (event->type == EVENT_BATTERY_LEVEL ||
        event->type == EVENT_CHARGING_STATE) {
        // Event içeriğini kullanmıyoruz — taze durumu doğrudan PMIC'ten oku.
        apply_battery_visual();
        return true;
    }
    return false;
}

// ─── Interface export ─────────────────────────────────────────────────────────

static const app_interface_t s_iface = {
    .on_start  = on_start,
    .on_resume = on_resume,
    .on_pause  = on_pause,
    .on_stop   = on_stop,
    .on_event  = on_event,
    .name      = "Home",
};

const app_interface_t* launcher_app_get_interface(void) { return &s_iface; }

/* 2026-12-08 gece: kadran seçici açılırken PSRAM darsa çağrılır; menü arka plandayken önbelleğini bırakır, sonraki menü
 * açılışında ısıtma zamanlayıcısı yeniden üretir. */
void launcher_menu_onbellek_birak(void)
{
#if HC_HEX2D && MK
    if (s_active) return;
    mk_onbellek_bosalt();
#endif
}
