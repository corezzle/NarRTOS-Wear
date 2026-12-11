/**
 * @file fall_service.cpp
 * @brief Düşme algılama uyarısı (2026-12-04). Bkz. fall_service.h.
 */
#include "mqtt_service.h"
#include "fall_service.h"
#include "ble_cmd_service.h"
#include "power_service.h"
#include "evlog.h"
#include "../core/event_bus.h"
#include "../core/os_config.h"

#include "../drivers/imu/icm42670_driver.h"
#include "ui_service.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <math.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <lvgl.h>

static const char* TAG = "FallSvc";

/* APEX DMP 50 Hz çalışır: süre = ff_dur / 50 sn, yükseklik = 0,5 · g · t².
 * 10 örnek (0,2 sn ≈ 20 cm) altı kol hareketi sayılır, uyarı verilmez. */
#define FALL_DMP_HZ          50
#define FALL_MIN_SAMPLES     10
#define FALL_AUTO_CLOSE_MS   60000
/* Koşu / zıplama / spor ayrımı (2026-12-04): serbest düşüş tek başına düşme sayılmaz. Aday olaydan sonra
 * FALL_CONFIRM_MS boyunca beklenir; bu sürede adım atılırsa ya da yeni bir serbest düşüş gelirse (tekrarlı
 * sıçrama) kişi hareketini sürdürüyor demektir ve aday iptal edilir. Yalnız ardından hareketsizlik gelirse
 * uyarı verilir. Aday öncesi FALL_BUSY_MS içinde başka bir serbest düşüş varsa (ip atlama, koşu sıçraması)
 * doğrudan yok sayılır. */
#define FALL_CONFIRM_MS      8000
#define FALL_STEP_GRACE_MS   1200    /* çarpmanın kendisi adım sayılabilir: ilk 1,2 sn'deki adım yok sayılır */
#define FALL_BUSY_MS         6000
#define FALL_PIN_MOTOR       18      /* NAR şeması: titreşim motoru GPIO18 / Q1 */

static QueueHandle_t s_q       = NULL;
static QueueHandle_t s_q_step  = NULL;
static bool          s_pending = false;     /* doğrulanmayı bekleyen aday */
static uint32_t      s_pend_t0 = 0;         /* aday zamanı (ms) */
static uint32_t      s_pend_cm = 0;
static uint32_t      s_last_ff = 0;         /* son serbest düşüş zamanı (ms), 0 = hiç */
static uint32_t      s_rejected = 0;
/* 2026-12-05 (v2): algılama sensör görevinde (çekirdek 1) çalışır; eskiden LVGL zamanlayıcısındaydı ve ekran
 * kapalıyken (LVGL durur) düşme olayları ekran açılana kadar işlenmiyordu. Aday sırasında ivme 10 Hz okunur:
 * - hareket (eksen std) büyükse kişi kalkmış / spor yapıyor → iptal,
 * - düşme öncesi ile sonrası kol yönü farkı ve hareketsizlik loglanır (ayar için),
 * - uyarı açıkken 30 sn "I'm OK" basılmaz ve kişi hareketsizse SOS kancası çağrılır (telefon uygulaması gelince
 *   BLE ile gönderilecek; şimdilik log + titreşim). */
#define FALL_SETTLE_MS       1500    /* çarpma/sekme sonrası ölçüme başlamadan bekleme */
#define FALL_MOVE_STD_G      0.35f   /* aday penceresinde bu kadar hareket = kişi aktif → iptal */
#define FALL_STILL_STD_G     0.05f   /* hareketsiz sayılma sınırı */
#define FALL_SOS_MS          30000
#define FALL_SAMPLE_MS       100

typedef struct { float sx, sy, sz, qx, qy, qz; uint32_t n; } acc_stat_t;
static void  stat_reset(acc_stat_t* a) { *a = {}; }
static void  stat_add(acc_stat_t* a, const icm42670_data_t* d)
{
    a->sx += d->accel_x; a->sy += d->accel_y; a->sz += d->accel_z;
    a->qx += d->accel_x * d->accel_x; a->qy += d->accel_y * d->accel_y; a->qz += d->accel_z * d->accel_z;
    a->n++;
}
static float stat_maxstd(const acc_stat_t* a)
{
    if (a->n < 2) return 0.0f;
    float n = (float)a->n, m = 0.0f;
    float v[3] = { a->qx / n - (a->sx / n) * (a->sx / n), a->qy / n - (a->sy / n) * (a->sy / n),
                   a->qz / n - (a->sz / n) * (a->sz / n) };
    for (int i = 0; i < 3; i++) { float sd = v[i] > 0 ? sqrtf(v[i]) : 0.0f; if (sd > m) m = sd; }
    return m;
}

static int64_t       s_pre_t[4];            /* düşme öncesi kol yönü (1 sn'de bir) */
static float         s_pre[4][3];
static int           s_pre_i = 0;
static float         s_pre_cand[3];
static bool          s_pre_ok = false;
static acc_stat_t    s_win;                 /* aday penceresi */
static acc_stat_t    s_alert_win;           /* uyarı sırasında son 10 sn */
static int64_t       s_alert_win_t0 = 0;
static int64_t       s_last_sample = 0;
static volatile bool s_alert_open = false;  /* LVGL'de açılır/kapanır, sensör görevinde okunur */
static int64_t       s_alert_t0 = 0;
static bool          s_sos_done = false;
static uint32_t      s_sos_count = 0;

static lv_obj_t*     s_overlay = NULL;
static lv_timer_t*   s_close_t = NULL;
static lv_timer_t*   s_buzz_t  = NULL;
static int           s_buzz_step = 0;
static uint32_t      s_count   = 0;
static uint32_t      s_last_cm = 0;

uint32_t fall_service_count(void)   { return s_count; }
uint32_t fall_service_last_ff_ms(void) { return s_last_ff; }
static uint32_t s_last_alert_ms = 0;
uint32_t fall_service_last_alert_ms(void) { return s_last_alert_ms; }
uint32_t fall_service_last_cm(void) { return s_last_cm; }

static void motor(bool on)
{
#if FALL_PIN_MOTOR >= 0
    gpio_set_level((gpio_num_t)FALL_PIN_MOTOR, on ? 1 : 0);
#else
    (void)on;
#endif
}

static void buzz_cb(lv_timer_t* t)
{
    /* 3 darbe: 300 ms açık / 200 ms kapalı */
    s_buzz_step++;
    motor((s_buzz_step % 2) == 1);
    lv_timer_set_period(t, (s_buzz_step % 2) == 1 ? 300 : 200);
    if (s_buzz_step >= 6) { motor(false); lv_timer_delete(t); s_buzz_t = NULL; }
}

static void close_overlay(void)
{
    s_alert_open = false;
    if (s_close_t) { lv_timer_delete(s_close_t); s_close_t = NULL; }
    if (s_buzz_t)  { lv_timer_delete(s_buzz_t);  s_buzz_t  = NULL; }
    motor(false);
    if (s_overlay) { lv_obj_delete(s_overlay); s_overlay = NULL; }
}

static void close_timer_cb(lv_timer_t* t) { (void)t; s_close_t = NULL; close_overlay(); }
static void ok_clicked_cb(lv_event_t* e)  { (void)e; evlog_add(EV_FALL_OK, 0, 0); mqtt_service_publish_event("dusme_iptal", NULL); close_overlay(); }

static void show_alert(uint32_t cm)
{
    close_overlay();
    power_service_user_activity(POWER_WAKE_SRC_BTN_TOP);   /* ekran kapalıysa aç */

    s_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_size(s_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);      /* alttaki uygulamaya dokunuş geçmesin */
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* icon = lv_label_create(s_overlay);
    lv_label_set_text(icon, LV_SYMBOL_WARNING);
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(icon, lv_color_make(0xFF, 0x45, 0x3A), 0);
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 70);

    lv_obj_t* title = lv_label_create(s_overlay);
    lv_label_set_text(title, "Fall detected");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 150);

    lv_obj_t* sub = lv_label_create(s_overlay);
    lv_label_set_text_fmt(sub, "Free fall about %lu cm", (unsigned long)cm);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(sub, lv_color_make(0xB0, 0xB0, 0xB0), 0);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 205);

    lv_obj_t* btn = lv_button_create(s_overlay);
    lv_obj_set_size(btn, 260, 84);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -70);
    lv_obj_set_style_radius(btn, 42, 0);
    lv_obj_set_style_bg_color(btn, lv_color_make(0x30, 0xD1, 0x58), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, ok_clicked_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* bl = lv_label_create(btn);
    lv_label_set_text(bl, "I'm OK");
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(bl, lv_color_black(), 0);
    lv_obj_center(bl);

    s_close_t = lv_timer_create(close_timer_cb, FALL_AUTO_CLOSE_MS, NULL);
    lv_timer_set_repeat_count(s_close_t, 1);
    lv_timer_set_auto_delete(s_close_t, true);

    s_buzz_step = 0;
    s_buzz_t = lv_timer_create(buzz_cb, 10, NULL);
    s_alert_open = true;
}

static void show_alert_async(void* arg) { show_alert((uint32_t)(uintptr_t)arg); }
static void buzz_again_async(void*)
{
    if (!s_overlay || s_buzz_t) return;
    s_buzz_step = 0;
    s_buzz_t = lv_timer_create(buzz_cb, 10, NULL);
}

/* SOS kancası: telefon uygulaması (BLE) eklenince burada gönderilecek. */
static void fall_sos(uint32_t cm)
{
    evlog_add(EV_FALL_SOS, 0, (uint16_t)cm);
    (void)ble_cmd_push("@SOS fall");   /* 2026-12-06: telefon uygulaması (BLE) karşılar */
    { char x[48]; snprintf(x, sizeof x, "\"sebep\":\"dusme\",\"cm\":%lu", (unsigned long)cm); mqtt_service_publish_event("sos", x); }
    s_sos_count++;
    ESP_LOGW(TAG, "SOS: dusme sonrasi 30 sn yanit yok ve hareketsiz (~%lu cm) - telefon baglantisi henuz yok, "
                  "yalniz titresim", (unsigned long)cm);
    ui_service_lock(); lv_async_call(buzz_again_async, NULL); ui_service_unlock();   /* sensör görevinden */
}

bool fall_service_fast(void) { return s_pending || s_alert_open; }

bool fall_service_arm_down_within(uint32_t ms, float down_y, float away_z)
{
    const int64_t now = esp_timer_get_time();
    for (int k = 0; k < 4; k++) {
        if (!s_pre_t[k] || now - s_pre_t[k] > (int64_t)ms * 1000) continue;
        if (s_pre[k][1] >= down_y || s_pre[k][2] <= away_z) return true;
    }
    return false;
}

/* Sensör görevinden her turda çağrılır (ekran açıkken 50 ms, kapalıyken profil yoklaması; aday/uyarı sırasında
 * görev 100 ms'ye iner, bkz. fall_service_fast). */
void fall_service_tick(void)
{
    if (!s_q) return;
    const int64_t now_us = esp_timer_get_time();
    const uint32_t now = (uint32_t)(now_us / 1000);
    os_event_t ev;

    /* Düşme öncesi kol yönü: boştayken 1 sn'de bir okunur (ekran kapalıyken de ucuz: tek I2C okuması) */
    if (!s_pending && !s_alert_open && now_us - s_pre_t[s_pre_i] >= 1000000) {
        icm42670_data_t d;
        if (icm42670_read(&d) == ESP_OK) {
            s_pre_i = (s_pre_i + 1) % 4;
            s_pre_t[s_pre_i] = now_us; s_pre[s_pre_i][0] = d.accel_x; s_pre[s_pre_i][1] = d.accel_y; s_pre[s_pre_i][2] = d.accel_z;
        }
    }

    bool stepped = false;
    while (s_q_step && xQueueReceive(s_q_step, &ev, 0) == pdTRUE) stepped = true;
    if (stepped && s_pending && (now - s_pend_t0) > FALL_STEP_GRACE_MS) {
        s_pending = false; s_rejected++;
        ESP_LOGI(TAG, "aday iptal: adim suruyor (kosu/yuruyus) - toplam iptal %lu", (unsigned long)s_rejected);
        mqtt_service_publish_event("dusme_aday_iptal", "\"sebep\":\"adim\"");
    }

    while (xQueueReceive(s_q, &ev, 0) == pdTRUE) {
        uint32_t n = ev.data;
        uint32_t cm = (uint32_t)(0.5f * 981.0f * ((float)n / FALL_DMP_HZ) * ((float)n / FALL_DMP_HZ) + 0.5f);
        if (n < FALL_MIN_SAMPLES) {
            ESP_LOGI(TAG, "kisa serbest dusus yok sayildi (%lu ornek, ~%lu cm)", (unsigned long)n, (unsigned long)cm);
            continue;
        }
        const bool busy = (s_last_ff != 0) && ((now - s_last_ff) < FALL_BUSY_MS);
        s_last_ff = now ? now : 1;
        if (s_pending || busy) {
            if (s_pending) mqtt_service_publish_event("dusme_aday_iptal", "\"sebep\":\"tekrar\"");
            s_pending = false; s_rejected++;
            ESP_LOGI(TAG, "aday iptal: tekrarli serbest dusus (ziplama/spor) - toplam iptal %lu",
                     (unsigned long)s_rejected);
            continue;
        }
        if (s_alert_open) continue;
        s_pending = true; s_pend_t0 = now; s_pend_cm = cm;
        stat_reset(&s_win);
        /* en az 1,5 sn önceki kol yönü (serbest düşüşün kendisi değil) */
        s_pre_ok = false;
        for (int k = 0; k < 4; k++) {
            int i = (s_pre_i + 4 - k) % 4;
            if (s_pre_t[i] && now_us - s_pre_t[i] >= 1500000) {
                s_pre_cand[0] = s_pre[i][0]; s_pre_cand[1] = s_pre[i][1]; s_pre_cand[2] = s_pre[i][2];
                s_pre_ok = true; break;
            }
        }
        ESP_LOGI(TAG, "dusme adayi: %lu ornek, ~%lu cm; %d sn izleniyor", (unsigned long)n, (unsigned long)cm,
                 FALL_CONFIRM_MS / 1000);
        /* 2026-12-07: izleme ekranı adayı hemen görsün (turuncu "olası düşme"); doğrulanırsa "dusme", elenirse "dusme_aday_iptal" */
        { char x[48]; snprintf(x, sizeof x, "\"cm\":%lu,\"izleme_sn\":%d", (unsigned long)cm, FALL_CONFIRM_MS / 1000); mqtt_service_publish_event("dusme_aday", x); }
    }

    /* Aday / uyarı sırasında 10 Hz ivme örneği */
    if ((s_pending || s_alert_open) && now_us - s_last_sample >= FALL_SAMPLE_MS * 1000) {
        s_last_sample = now_us;
        icm42670_data_t d;
        if (icm42670_read(&d) == ESP_OK) {
            if (s_pending && (now - s_pend_t0) >= FALL_SETTLE_MS) stat_add(&s_win, &d);
            if (s_alert_open) {
                if (now_us - s_alert_win_t0 >= 10000000) { stat_reset(&s_alert_win); s_alert_win_t0 = now_us; }
                stat_add(&s_alert_win, &d);
            }
        }
    }

    if (s_pending && s_win.n >= 10 && stat_maxstd(&s_win) > FALL_MOVE_STD_G) {
        s_pending = false; s_rejected++;
        ESP_LOGI(TAG, "aday iptal: belirgin hareket (std %.2f g) - kisi aktif", (double)stat_maxstd(&s_win));
        mqtt_service_publish_event("dusme_aday_iptal", "\"sebep\":\"hareket\"");
    }

    if (s_pending && (now - s_pend_t0) >= FALL_CONFIRM_MS) {
        s_pending = false;
        float sd = stat_maxstd(&s_win), ang = -1.0f;
        if (s_pre_ok && s_win.n) {
            float n = (float)s_win.n, px = s_win.sx / n, py = s_win.sy / n, pz = s_win.sz / n;
            float a = sqrtf(px * px + py * py + pz * pz), b = sqrtf(s_pre_cand[0] * s_pre_cand[0] +
                      s_pre_cand[1] * s_pre_cand[1] + s_pre_cand[2] * s_pre_cand[2]);
            if (a > 0.3f && b > 0.3f) {
                float c = (px * s_pre_cand[0] + py * s_pre_cand[1] + pz * s_pre_cand[2]) / (a * b);
                c = c > 1 ? 1 : (c < -1 ? -1 : c);
                ang = acosf(c) * 57.2958f;
            }
        }
        s_count++; s_last_cm = s_pend_cm; s_last_alert_ms = now;
        evlog_add(EV_FALL_ALERT, 0, (uint16_t)s_pend_cm);
        { char x[32]; snprintf(x, sizeof x, "\"cm\":%lu", (unsigned long)s_pend_cm); mqtt_service_publish_event("dusme", x); }
        {   /* 2026-12-06: ayrıntı kalıcı günlüğe (yanlış / doğru uyarıları ayırmak için; eskiden yalnız seri log) */
            const float sdc = sd * 100.0f;
            evlog_add(EV_FALL_INFO, (uint8_t)(sdc > 255 ? 255 : (sdc < 0 ? 0 : sdc)), ang < 0 ? 0xFFFF : (uint16_t)ang);
        }
        ESP_LOGW(TAG, "DUSME dogrulandi: ~%lu cm, hareket std %.3f g (%s), kol yonu degisimi %.0f derece (toplam %lu)",
                 (unsigned long)s_pend_cm, (double)sd, sd < FALL_STILL_STD_G ? "hareketsiz" : "hafif hareket",
                 (double)ang, (unsigned long)s_count);
        s_alert_t0 = now_us; s_sos_done = false; s_alert_open = true;   /* görev hızlı yoklamada kalsın */
        stat_reset(&s_alert_win); s_alert_win_t0 = now_us;
        power_service_user_activity(POWER_WAKE_SRC_BTN_TOP);           /* ekran kapalıysa UI döngüsü uyansın */
        ui_service_lock(); lv_async_call(show_alert_async, (void*)(uintptr_t)s_pend_cm); ui_service_unlock();
    }

    /* SOS: 30 sn yanıt yok ve son pencere hareketsiz */
    if (s_alert_open && !s_sos_done && now_us - s_alert_t0 >= (int64_t)FALL_SOS_MS * 1000) {
        s_sos_done = true;
        float sd = stat_maxstd(&s_alert_win);
        if (s_alert_win.n >= 10 && sd < FALL_STILL_STD_G * 2) fall_sos(s_last_cm);
        else ESP_LOGI(TAG, "uyari 30 sn yanitsiz ama hareket var (std %.3f g) - SOS yok", (double)sd);
    }
}

void fall_service_init(void)
{
    if (s_q) return;
#if FALL_PIN_MOTOR >= 0
    gpio_reset_pin((gpio_num_t)FALL_PIN_MOTOR);
    gpio_set_direction((gpio_num_t)FALL_PIN_MOTOR, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)FALL_PIN_MOTOR, 0);
#endif
    s_q_step = event_bus_subscribe(EVENT_STEP_DETECT);
    s_q      = event_bus_subscribe(EVENT_IMU_FREEFALL);   /* son: tick s_q'ya bakarak hazır olduğunu anlar */
    ESP_LOGI(TAG, "dusme algilama hazir (APEX serbest dusus, esik %d ornek)", FALL_MIN_SAMPLES);
}

bool fall_service_alert_open(void) { return s_alert_open; }
