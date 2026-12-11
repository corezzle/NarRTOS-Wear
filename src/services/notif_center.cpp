/**
 * @file notif_center.cpp
 * @brief Bildirim merkezi perdesi. Bkz. notif_center.h.
 *
 * 2026-12-07 (watchOS 10+ hareketleri): bütün giriş / çıkışlar yay eğrisiyle (perde_yay.h; response 0,35 s,
 * damping 0,85, bırakma hızı yaya aktarılır). Kadranda üstten aşağı çekerken perde parmağı birebir izler (pull_*),
 * alttan yukarı kapatma sürüklemesi de (drag_*). Hareket boyunca çizim kompozitörde (kompozitor_perde_*: arka plan +
 * perde görüntüsü y ofsetiyle, arka plan açıklıkla orantılı en çok %40 kararır); kompozitör reddederse LVGL çizer.
 */
#include "notif_center.h"
#include "kompozitor.h"
#include "perde_yay.h"
#include "../apps/notifications/notifications_app.h"
#include "../drivers/display/co5300_driver.h"
#include <esp_attr.h>
#include <esp_log.h>
#include <lvgl.h>

static const char* TAG = "NotifCtr";

#define NC_Y_ACIK      0
#define NC_Y_KAPALI    (-(int32_t)CO5300_V_RES)
#define NC_KARARTMA    102          /* kompozitörde tam açıkken arka plan %40 kararır (Apple: kadran koyulaşır) */

static lv_obj_t*   s_cont = NULL;
static bool        s_open = false;
static bool        s_closing = false;
static bool        s_drag = false;       /* alttan yukarı kapatma sürüklemesi sürüyor */
static bool        s_pulling = false;    /* üstten aşağı açma çekişi sürüyor (perde parmakta) */
static int         s_pull_dy = 0;        /* çekişin son dy'si (perde oluşturulmadan önce de tutulur) */
static int8_t      s_pull_karar = 0;     /* perde oluşmadan bırakıldıysa: 1 aç, 2 vazgeç */
EXT_RAM_BSS_ATTR static perde_yay_t s_yay;   /* PSRAM: iç RAM eklenmesin */

/* Tam ekran perde: yayın aşması açık uçta kırpılır (üstte kadran şeridi görünmesin) */
static void anim_y(void* o, int32_t v) { lv_obj_set_y((lv_obj_t*)o, v > NC_Y_ACIK ? NC_Y_ACIK : v); }

static void komp_baslat(void)
{
    if (!s_cont) return;
    kompozitor_perde_t p = {};
    p.obj      = s_cont;
    p.y_acik   = NC_Y_ACIK;
    p.y_kapali = (int16_t)NC_Y_KAPALI;
    p.karartma = NC_KARARTMA;
    p.cam      = true;   /* 2026-12-08 kullanıcı: "Apple'ın o cam görüntüsü" — zemin, arkadaki ekranın buğusu */
    (void)kompozitor_perde_baslat(&p);
}

static void open_done(lv_anim_t* a)
{
    (void)a;
    kompozitor_perde_bitir(s_cont);
    (void)kompozitor_cam_zemin(s_cont);   /* açık dururken LVGL de buğulu zemini çizer */
}

static void close_done(lv_anim_t* a)
{
    (void)a;
    kompozitor_perde_bitir(s_cont);      /* perde silinmeden önce LVGL çizimine dön */
    kompozitor_cam_birak(s_cont);
    const app_interface_t* ifc = notifications_app_get_interface();
    if (ifc && ifc->on_stop) ifc->on_stop();
    if (s_cont) { lv_obj_delete(s_cont); s_cont = NULL; }
    s_open = false; s_closing = false; s_drag = false; s_pulling = false;
    ESP_LOGI(TAG, "kapandi");   /* 2026-12-07: dokunma testi ("NotifCtr: kapandi") */
}

/* Perdeyi ekranın üstünde (kapalı konumda) oluştur. */
static void cont_create(uint32_t uid)
{
    s_cont = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_cont);
    lv_obj_set_size(s_cont, CO5300_H_RES, CO5300_V_RES);
    lv_obj_set_pos(s_cont, 0, NC_Y_KAPALI);
    lv_obj_set_style_bg_color(s_cont, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_cont, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_cont, LV_OBJ_FLAG_CLICKABLE);      /* dokunuş alttaki uygulamaya geçmesin */
    lv_obj_remove_flag(s_cont, LV_OBJ_FLAG_SCROLLABLE);
    const app_interface_t* ifc = notifications_app_get_interface();
    if (ifc && ifc->on_start) ifc->on_start(s_cont);
    if (uid) notifications_app_open_detail(uid);
    s_open = true; s_closing = false; s_drag = false;
}

/* Açık konuma yayla (v: bırakma hızı px/sn, + aşağı). */
static void yay_ac(float v)
{
    komp_baslat();
    perde_yay_baslat(&s_yay, s_cont, anim_y, lv_obj_get_y(s_cont), NC_Y_ACIK, v, PERDE_YAY_TEPKI_S, PERDE_YAY_SONUM,
                     open_done);
}

/* Kapalı konuma yayla, bitince perde silinir. */
static void yay_kapat(float v)
{
    s_closing = true;
    komp_baslat();
    perde_yay_baslat(&s_yay, s_cont, anim_y, lv_obj_get_y(s_cont), NC_Y_KAPALI, v, PERDE_YAY_TEPKI_S,
                     PERDE_YAY_SONUM, close_done);
}

void notif_center_open(uint32_t uid)
{
    if (s_open && !s_closing && !s_pulling) { if (uid) notifications_app_open_detail(uid); return; }
    if (s_open && s_cont) {
        /* kapanırken / çekilirken açma isteği: aynı perde bulunduğu yerden açık konuma döner */
        s_closing = false; s_pulling = false; s_drag = false; s_pull_karar = 0;
        lv_anim_delete(s_cont, anim_y);
        if (uid) notifications_app_open_detail(uid);
        yay_ac(0.0f);
        ESP_LOGI(TAG, "acildi (uid %lu)", (unsigned long)uid);
        return;
    }
    cont_create(uid);
    yay_ac(0.0f);
    ESP_LOGI(TAG, "acildi (uid %lu)", (unsigned long)uid);
}

void notif_center_close_now(void)
{
    if (!s_cont) return;
    lv_anim_delete(s_cont, anim_y);
    close_done(NULL);   /* "kapandi" yazar */
}

void notif_center_close(void)
{
    if (!s_open || s_closing || !s_cont) return;
    s_drag = false; s_pulling = false;
    lv_anim_delete(s_cont, anim_y);
    yay_kapat(0.0f);
    ESP_LOGI(TAG, "kapaniyor");
}

bool notif_center_is_open(void) { return s_open; }

bool notif_center_can_close_by_swipe(int y0)
{
    /* Liste kaydırılabiliyorsa yukarı kaydırma listeyi kaydırır; kapatma yalnız alt kenardan başlayınca.
     * Liste kısa (kaymıyorsa) her yerden yukarı kaydırma kapatır. Ayrıntı açıkken kapatmaz. */
    if (!s_open || s_closing || s_pulling || notifications_app_detail_open()) return false;
    return (y0 >= CO5300_V_RES - 110) || !notifications_app_list_can_scroll();
}
void notif_center_back(void)
{
    if (s_pulling) return;
    if (notifications_app_detail_open()) notifications_app_close_detail();
    else notif_center_close();
}

void notif_center_drag_to(int dy)
{
    if (!s_open || s_closing || s_pulling || !s_cont) return;
    if (dy > 0) dy = 0;
    lv_anim_delete(s_cont, anim_y);
    if (!s_drag) { s_drag = true; komp_baslat(); }   /* sürükleme başı: perde + arka plan bir kez görüntüye */
    lv_obj_set_y(s_cont, NC_Y_ACIK + dy);
}

void notif_center_drag_end(bool close, int v_px_s)
{
    if (!s_open || s_closing || s_pulling || !s_cont) return;
    s_drag = false;
    lv_anim_delete(s_cont, anim_y);
    if (close) { yay_kapat((float)v_px_s); ESP_LOGI(TAG, "kapaniyor"); }
    else       yay_ac((float)v_px_s);      /* geri yaylan */
}

/* ─── üstten aşağı çekerek açma (kadranda) ─────────────────────────────────── */

void notif_center_pull_arm(int dy)
{
    s_pull_dy = dy;
    s_pull_karar = 0;
}

void notif_center_pull_begin(void)
{
    if (s_open) { s_pull_karar = 0; return; }      /* zaten açık (ör. bant dokunuşu araya girdi) */
    cont_create(0);
    s_pulling = true;
    int32_t y = NC_Y_KAPALI + s_pull_dy;
    if (y > NC_Y_ACIK) y = NC_Y_ACIK;
    if (y < NC_Y_KAPALI) y = NC_Y_KAPALI;
    komp_baslat();                                  /* perde henüz ekran dışında: arka plan panelin aynasından */
    lv_obj_set_y(s_cont, y);
    ESP_LOGI(TAG, "cekiliyor");
    if (s_pull_karar) {                             /* parmak perde oluşmadan kalktı */
        const bool ac = s_pull_karar == 1;
        s_pull_karar = 0;
        notif_center_pull_end(ac, 0);
    }
}

void notif_center_pull_to(int dy)
{
    s_pull_dy = dy;
    if (!s_pulling || !s_cont) return;
    int32_t y = NC_Y_KAPALI + dy;
    if (y > NC_Y_ACIK) y = NC_Y_ACIK;
    if (y < NC_Y_KAPALI) y = NC_Y_KAPALI;
    lv_anim_delete(s_cont, anim_y);
    lv_obj_set_y(s_cont, y);
}

void notif_center_pull_end(bool open, int v_px_s)
{
    if (!s_pulling || !s_cont) {                    /* begin henüz çalışmadı (async sırada) */
        if (!s_open) s_pull_karar = open ? 1 : 2;
        return;
    }
    s_pulling = false;
    lv_anim_delete(s_cont, anim_y);
    if (open) { yay_ac((float)v_px_s); ESP_LOGI(TAG, "acildi (cekis)"); }
    else      yay_kapat((float)v_px_s);  /* geri: yukarı yaylanıp kapanır ("kapandi") */
}
