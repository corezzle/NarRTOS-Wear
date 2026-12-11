/**
 * @file race_app.cpp
 * @brief Race uygulama kabuğu (2026-12-05; 2026-12-06 game_kit piksel sanatına geçti). Oyun mantığı ve çizimi
 *        race_game.cpp'de; burada yaşam döngüsü, zamanlayıcı, dokunma / eğim girişi, titreşim, rekor kaydı,
 *        kaydırma kilidi ve kare süresi ölçümü var.
 *
 * Kontrol: bileği sağa/sola eğ (eğim sıfırı her yarış başında ve parmak bırakılınca alınır) ya da parmakla sürükle.
 * Dokun = başlat / tekrar / devam. Sol üstteki X = çıkış (yarışta yatay kaydırma kilitli olduğu için).
 *
 * Güç (docs/guc-kurallari.md §2): yalnız ekran açıkken LVGL zamanlayıcısıyla çalışır; on_pause'da zamanlayıcı
 * durur. Zamanlayıcı yarışta 33 ms, durağan ekranlarda 100 ms. IMU yalnız yarışta, karede en çok bir kez okunur.
 * Ekranı açık tutma (gk_keepalive) yalnız yarış sürerken. Yeni görev yok; tamponlar PSRAM'de.
 */
#include "race_app.h"
#include "race_game.h"
#include "../games/game_kit.h"
#include "../../core/app_manager.h"
#include "../../services/ui_service.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>

static const char* TAG = "Race";
volatile int g_race_stage = 0;   /* teşhis: donmada hangi adımda kalındı (race dbg) */

#define TICK_RUN_MS   33
#define TICK_IDLE_MS  100
#define STAT_US       5000000

static gk_fb_t     s_fb;
static gk_input_t  s_in;
static lv_timer_t* s_timer = NULL;
static bool        s_ok = false;
static bool        s_locked = false;
static int64_t     s_last_us = 0;
static uint32_t    s_period = 0;

/* kare süresi istatistiği (yalnız çizilen karelerde) */
static int64_t  s_stat_t0 = 0;
static uint64_t s_stat_sum = 0;
static uint32_t s_stat_max = 0, s_stat_n = 0;

static void set_lock(bool lock)
{
    if (lock == s_locked) return;
    s_locked = lock;
    ui_service_lock_swipe(lock);   /* yarışta yatay kaydırma uygulamadan çıkarmasın */
}

static void exit_async(void* p)
{
    (void)p;
    set_lock(false);
    app_manager_back();
}

static void tick_cb(lv_timer_t* t)
{
    const int64_t now = esp_timer_get_time();
    uint32_t dt = (uint32_t)((now - s_last_us) / 1000);
    s_last_us = now;
    /* Uzun boşluk = ekran kapanıp açıldı (LVGL durmuştu): yarışı kör sürdürme, duraklat */
    if (dt > 500 && rg_state() == RG_ST_RUN) rg_pause();
    if (rg_state() == RG_ST_RUN && gk_overlay_visible()) { rg_pause(); set_lock(false); }   /* üstte perde/bant: kilidi bırak */
    if (dt > 100) dt = 100;
    g_race_stage = 1;

    rg_input_t in = {};
    in.press   = gk_input_take_press(&s_in);
    in.p0      = s_in.p0;
    in.down    = s_in.down;
    in.x       = (int)s_in.p.x;
    in.tap     = gk_input_take_tap(&s_in);
    in.release = gk_input_take_release(&s_in);
    (void)gk_input_take_swipe(&s_in);
    g_race_stage = 2;
    if (rg_wants_tilt()) in.have_tilt = gk_tilt(&in.tilt_x, NULL);   /* karede en çok bir IMU okuması */
    g_race_stage = 3;

    const int64_t t0 = esp_timer_get_time();
    const uint32_t ev = rg_tick(&in, dt);
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    g_race_stage = 4;
    /* 2026-12-07: tam kare doğrudan panele (LVGL'in görüntüyü yeniden çizmesi atlanır); kaplama varsa LVGL yolu */
    if (ev & RG_EV_PRESENT) gk_present(&s_fb);

    if (ev & RG_EV_FRAME) {
        if (s_stat_n == 0) { s_stat_t0 = now; gk_present_stats_take(NULL); }
        s_stat_sum += us; s_stat_n++;
        if (us > s_stat_max) s_stat_max = us;
        if (now - s_stat_t0 >= STAT_US) {
            gk_present_stats_t ps; gk_present_stats_take(&ps);
            ESP_LOGI(TAG, "kare olusturma: ort %lu us, en cok %lu us, %lu kare / %lu ms | aktarim ort %lu us, en cok %lu us, "
                          "dogrudan %lu, LVGL %lu",
                     (unsigned long)(s_stat_sum / s_stat_n), (unsigned long)s_stat_max, (unsigned long)s_stat_n,
                     (unsigned long)((now - s_stat_t0) / 1000),
                     (unsigned long)(ps.direct ? ps.sum_us / ps.direct : 0), (unsigned long)ps.max_us,
                     (unsigned long)ps.direct, (unsigned long)ps.fallback);
            s_stat_sum = 0; s_stat_max = 0; s_stat_n = 0;
        }
    }
    if (ev & RG_EV_CRASH) gk_vibrate(60);
    if (ev & RG_EV_NEWBEST) {
        gk_best_save("race", rg_best());   /* oyun başına en çok bir NVS yazımı */
        ESP_LOGI(TAG, "yeni rekor %lu", (unsigned long)rg_best());
    }
    const rg_state_t st = rg_state();
    set_lock(st == RG_ST_RUN);
    if (st == RG_ST_RUN) gk_keepalive();   /* yalnız yarış sürerken ekran kararmasın */

    const uint32_t want = rg_animating() ? TICK_RUN_MS : TICK_IDLE_MS;
    if (s_period != want) { s_period = want; lv_timer_set_period(t, want); }
    if (ev & RG_EV_EXIT) lv_async_call(exit_async, NULL);   /* zamanlayıcı geri çağrısının dışında çık */
    g_race_stage = 5;
}

static void on_start(lv_obj_t* screen)
{
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    s_ok = gk_fb_create(&s_fb, screen);
    if (s_ok) {
        gk_input_attach(&s_in, s_fb.img);
        s_ok = rg_init(&s_fb, gk_best_load("race"));
    }
    if (!s_ok) {
        ESP_LOGE(TAG, "bellek yetersiz (PSRAM)");
        if (s_fb.img) lv_obj_add_flag(s_fb.img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_t* l = lv_label_create(screen);
        lv_label_set_text(l, "Not enough memory");
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_center(l);
        return;
    }
    s_last_us = esp_timer_get_time();
    s_stat_n = 0;
    s_period = TICK_IDLE_MS;
    s_timer = lv_timer_create(tick_cb, TICK_IDLE_MS, NULL);
    ESP_LOGI(TAG, "basladi (en iyi %lu)", (unsigned long)rg_best());
}

static void on_resume(void)
{
    s_last_us = esp_timer_get_time();
    s_stat_n = 0;
    if (s_timer) lv_timer_resume(s_timer);
}

static void on_pause(void)
{
    if (s_timer) lv_timer_pause(s_timer);
    if (s_ok) rg_pause();
    set_lock(false);
}

static void on_stop(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    if (s_ok) {
        rg_free();
        if (s_fb.img && lv_obj_is_valid(s_fb.img)) lv_image_set_src(s_fb.img, NULL);
        gk_fb_destroy(&s_fb);
    }
    s_ok = false;
    set_lock(false);
}

static bool on_event(const os_event_t* e) { (void)e; return false; }

static const app_interface_t s_iface = {
    .on_start = on_start, .on_resume = on_resume, .on_pause = on_pause,
    .on_stop = on_stop, .on_event = on_event, .name = "Race",
};

const app_interface_t* race_app_get_interface(void) { return &s_iface; }
