/**
 * @file konum_demo.cpp
 * @brief Konum Planlayıcı saat çıktısı. Bkz. konum_demo.h.
 *
 * Yön (pusula yok): jiroskop yerçekimi yönüne izdüşürülür → dikey eksen etrafındaki dönüş hızı; bileğin nasıl
 * tutulduğundan bağımsız "yürüme yönü değişimi" verir. Yerçekimi yönü ivmenin alçak geçiren süzgecinden (α 0,1).
 * İşaret ve başlangıç yönü uygulamanın parçacık süzgecinde öğrenilir (TASARIM.md §14 "Yön başlangıcı").
 * Adım: ICM-42670 APEX pedometresi (yürüme algılayıcısı; elde sallamayı saymaz) → apex = basit = yurume.
 */
#include "konum_demo.h"
#include "mqtt_service.h"
#include "wifi_service.h"
#include "../drivers/imu/icm42670_driver.h"

#include <driver/usb_serial_jtag.h>
#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static const char* TAG = "KonumDemo";

#define KD_MAX_AP       32
#define KD_IMU_HZ       50
#define KD_IM_EVERY     10        /* 50 Hz / 10 = 5 Hz IM satırı */
#define KD_STEP_HOLD_MS 1500      /* son adımdan bu kadar süre "yürüyor" */
#define KD_MOVE_STD_G   0.03f     /* 200 ms pencerede ivme std > bu → hareket */

static volatile bool s_run = false;
static TaskHandle_t  s_scan_t = NULL, s_imu_t = NULL;
/* 2026-12-07 kablosuz takip: adım + yön (IM satırları) MQTT ile, USB'siz. Yalnız komutla açılır, kalıcı değil. */
static volatile bool s_har = false;
static char          s_har_buf[5 * 72 + 8];
static int           s_har_n = 0, s_har_p = 0;
static uint8_t       s_ch[14];
static volatile int  s_nch = 0;              /* 0 = hepsi */
static volatile uint32_t s_scans = 0;
static int64_t       s_t0 = 0;

static uint32_t ms(void) { return (uint32_t)((esp_timer_get_time() - s_t0) / 1000); }

static void scan_task(void*)
{
    wifi_ap_record_t* rec = (wifi_ap_record_t*)heap_caps_malloc(sizeof(wifi_ap_record_t) * KD_MAX_AP, MALLOC_CAP_SPIRAM);
    static char line[KD_MAX_AP * 22 + 64];
    if (!rec) { ESP_LOGE(TAG, "bellek yok"); s_run = false; }
    while (s_run) {
        /* 2026-12-06: uygulama seri portu açarken USB algısı ~1 sn düşüyor (olay günlüğü: USB 0/1 çiftleri); bu anlık
         * düşüşte kapanmak demoyu bitiriyordu. Yalnız 10 sn kesintisiz yoksa kapan (pil korunur). */
        static int64_t s_usb_lost_us = 0;
        if (!usb_serial_jtag_is_connected()) {
            const int64_t now = esp_timer_get_time();
            if (!s_usb_lost_us) s_usb_lost_us = now;
            if (now - s_usb_lost_us > 10000000) { ESP_LOGW(TAG, "USB 10 sn yok: konum demo kapatildi (pil korunur)"); s_usb_lost_us = 0; s_run = false; break; }
            vTaskDelay(pdMS_TO_TICKS(500)); continue;
        }
        s_usb_lost_us = 0;
        int p = 0, total = 0;
        const int nch = s_nch;
        uint8_t chs[14]; memcpy(chs, s_ch, sizeof chs);
        p += snprintf(line + p, sizeof line - p, "[demo] KT %lu - ", (unsigned long)ms());
        static char body[KD_MAX_AP * 22 + 8]; int q = 0; body[0] = 0;
        for (int i = 0; i < (nch ? nch : 1) && s_run; i++) {
            uint16_t n = KD_MAX_AP;
            const esp_err_t se = wifi_service_scan_records(rec, &n, nch ? chs[i] : 0);
            if (se == ESP_ERR_INVALID_STATE) {   /* Wi-Fi başlatılamadı (çoğunlukla iç bellek): 5 sn'de bir dene, uygulamaya söyle */
                printf("[demo] HM wifi baslatilamadi (ic bellek: bos %u, en buyuk blok %u) - 5 sn sonra yeniden\n",
                       (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                       (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
                for (int w = 0; w < 50 && s_run; w++) vTaskDelay(pdMS_TO_TICKS(100));
                n = 0;
            } else if (se != ESP_OK) { n = 0; vTaskDelay(pdMS_TO_TICKS(200)); }
            for (uint16_t k = 0; k < n && total < KD_MAX_AP; k++, total++) {
                const uint8_t* b = rec[k].bssid;
                q += snprintf(body + q, sizeof body - q, " %02x%02x%02x%02x%02x%02x:%d:%u", b[0], b[1], b[2], b[3], b[4],
                              b[5], rec[k].rssi, rec[k].primary);
            }
        }
        if (!s_run) break;
        snprintf(line + p, sizeof line - p, "%d%s", total, body);
        printf("%s\n", line);
        s_scans++;
    }
    if (rec) heap_caps_free(rec);
    s_scan_t = NULL;
    vTaskDelete(NULL);
}

static void imu_task(void*)
{
    icm42670_set_gyro_enable(true);
    float gx = 0, gy = 0, gz = 1;               /* yerçekimi yönü (birim) */
    double yaw = 0;                              /* derece */
    uint32_t last_steps = 0, last_step_ms = 0; bool have = false;
    float s1 = 0, s2 = 0; int ns = 0, k = 0;
    bool gyro_ok = false;
    TickType_t wake = xTaskGetTickCount();
    const float dt = 1.0f / KD_IMU_HZ;
    /* 2026-12-07 duruş kipi (yalnız MQTT hareket, USB demo kapalıyken): 30 sn adım / hareket yoksa jiroskop kapanır,
     * ivme 1 Hz'de yoklanır, IM satırı 1 Hz (yön değişmez). Kıpırdama (|ivme farkı| > 0,05 g) ya da adım → hemen 50 Hz.
     * Güç: 50 Hz + jiroskop yalnız hareketliyken (TAHMİN ~0,5-1 mA); dururken ~1 Hz okuma (ölçülecek). */
    bool idle = false; float am_prev = 0; uint32_t act_ms = 0, idle_steps = 0;
    while (s_run || s_har) {
        if (s_har && !mqtt_service_connected() && !s_run) { vTaskDelay(pdMS_TO_TICKS(500)); wake = xTaskGetTickCount(); continue; }
        if (idle) {
            vTaskDelay(pdMS_TO_TICKS(1000)); wake = xTaskGetTickCount();
            icm42670_data_t q; uint32_t st = 0; icm42670_get_steps(&st);
            const bool rd = icm42670_read(&q) == ESP_OK;
            const float a = rd ? sqrtf(q.accel_x * q.accel_x + q.accel_y * q.accel_y + q.accel_z * q.accel_z) : am_prev;
            const bool kip = (rd && fabsf(a - am_prev) > 0.05f) || st != idle_steps || s_run;
            am_prev = a;
            if (kip) { idle = false; act_ms = ms(); icm42670_set_gyro_enable(true); k = 0; s1 = s2 = 0; ns = 0; continue; }
            char im[72];
            snprintf(im, sizeof im, "[demo] IM %lu %lu %lu 0 %ld %d %lu 0", (unsigned long)ms(), (unsigned long)st,
                     (unsigned long)st, (long)lround(yaw * 10.0), gyro_ok ? 1 : 0, (unsigned long)st);
            if (s_har) {
                s_har_p += snprintf(s_har_buf + s_har_p, sizeof s_har_buf - s_har_p, "%s%s", s_har_n ? "\n" : "", im);
                if (++s_har_n >= 5) { mqtt_service_publish_motion(s_har_buf); s_har_n = 0; s_har_p = 0; s_har_buf[0] = 0; }
            }
            continue;
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(1000 / KD_IMU_HZ));
        icm42670_data_t d;
        if (icm42670_read(&d) != ESP_OK) continue;
        const float am = sqrtf(d.accel_x * d.accel_x + d.accel_y * d.accel_y + d.accel_z * d.accel_z);
        if (am > 0.2f) {
            gx += 0.1f * (d.accel_x / am - gx); gy += 0.1f * (d.accel_y / am - gy); gz += 0.1f * (d.accel_z / am - gz);
            const float gn = sqrtf(gx * gx + gy * gy + gz * gz); if (gn > 0) { gx /= gn; gy /= gn; gz /= gn; }
        }
        const float wv = d.gyro_x * gx + d.gyro_y * gy + d.gyro_z * gz;   /* dikey eksen etrafında °/sn */
        if (d.gyro_x != 0 || d.gyro_y != 0 || d.gyro_z != 0) gyro_ok = true;
        yaw += wv * dt;
        s1 += am; s2 += am * am; ns++;
        if (++k < KD_IM_EVERY) continue;
        k = 0;
        uint32_t steps = 0; icm42670_get_steps(&steps);
        const uint32_t now = ms();
        if (!have) { last_steps = steps; have = true; }
        if (steps != last_steps) { last_steps = steps; last_step_ms = now; }
        const bool walking = last_step_ms && (now - last_step_ms) < KD_STEP_HOLD_MS;
        const float mean = ns ? s1 / ns : 0, var = ns ? s2 / ns - mean * mean : 0;
        const bool moving = walking || (var > 0 && sqrtf(var) > KD_MOVE_STD_G);
        s1 = s2 = 0; ns = 0;
        if (moving || !act_ms) act_ms = now;
        if (!s_run && s_har && now - act_ms > 30000) {   /* duruş kipine geç */
            idle = true; idle_steps = steps; am_prev = mean; icm42670_set_gyro_enable(false);
        }
        char im[72];
        snprintf(im, sizeof im, "[demo] IM %lu %lu %lu %d %ld %d %lu %d", (unsigned long)now, (unsigned long)steps,
                 (unsigned long)steps, moving ? 1 : 0, (long)lround(yaw * 10.0), gyro_ok ? 1 : 0, (unsigned long)steps,
                 walking ? 1 : 0);
        if (s_run) printf("%s\n", im);
        if (s_har) {   /* 5 satır (1 sn) bir ileti: <önek>/saat/<cihaz>/hareket, satırlar \n ile */
            s_har_p += snprintf(s_har_buf + s_har_p, sizeof s_har_buf - s_har_p, "%s%s", s_har_n ? "\n" : "", im);
            if (++s_har_n >= 5) { mqtt_service_publish_motion(s_har_buf); s_har_n = 0; s_har_p = 0; s_har_buf[0] = 0; }
        }
    }
    icm42670_set_gyro_enable(false);
    s_imu_t = NULL;
    vTaskDelete(NULL);
}

bool konum_demo_running(void) { return s_run; }

bool konum_hareket_start(void)
{
    if (s_har) return true;
    s_har_n = 0; s_har_p = 0; s_har_buf[0] = 0;
    s_har = true;
    if (s_imu_t) return true;   /* USB demo zaten IMU görevini çalıştırıyor */
    if (!s_run) s_t0 = 0;       /* zaman açılıştan beri ms: konum taramalarının KT satırıyla aynı ölçek */
    static StaticTask_t* tcb = NULL; static StackType_t* stk = NULL;
    if (!tcb) tcb = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!stk) stk = (StackType_t*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_imu_t = (tcb && stk) ? xTaskCreateStaticPinnedToCore(imu_task, "konum_imu", 4096 / sizeof(StackType_t), NULL, 4, stk, tcb, UI_TASK_CORE ? 0 : 1) : NULL;
    if (!s_imu_t) { s_har = false; return false; }
    return true;
}
void konum_hareket_stop(void) { s_har = false; }
bool konum_hareket_running(void) { return s_har; }

/* 2026-12-06 teşhis: Wi-Fi init ESP_ERR_NO_MEM — hangi istek düşüyor (boyut, yetenek bayrakları, çağıran) */
static void alloc_fail_cb(size_t size, uint32_t caps, const char* fn)
{
    static int n = 0;
    if (n++ < 6) esp_rom_printf("[demo] HM bellek istegi basarisiz: %u B caps=0x%lx (%s) ic bos %u en buyuk %u\n", (unsigned)size,
                                (unsigned long)caps, fn ? fn : "?", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

bool konum_demo_start(void)
{
    static bool cb = false;
    if (!cb) { heap_caps_register_failed_alloc_callback(alloc_fail_cb); cb = true; }
    if (s_run) return true;
    /* USB algısı uygulama bağlanırken anlık düşebiliyor: komut zaten USB'den geldiyse başlat */
    s_t0 = esp_timer_get_time(); s_scans = 0; s_run = true;
    /* 2026-12-06: Wi-Fi'a iç RAM bırak — IMU görevinin yığını PSRAM'de (yalnız I2C, flaş işlemi yok), Wi-Fi görevi küçük */
    static StaticTask_t* s_imu_tcb = NULL; static StackType_t* s_imu_stk = NULL;
    if (!s_imu_tcb) s_imu_tcb = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_imu_stk) s_imu_stk = (StackType_t*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_imu_t = (s_imu_tcb && s_imu_stk) ? xTaskCreateStaticPinnedToCore(imu_task, "konum_imu", 4096 / sizeof(StackType_t), NULL, 4,
                                                                        s_imu_stk, s_imu_tcb, UI_TASK_CORE ? 0 : 1) : NULL;
    if (!s_imu_t || xTaskCreatePinnedToCore(scan_task, "konum_wifi", 4096, NULL, 3, &s_scan_t, 0) != pdPASS) {
        s_run = false; return false;
    }
    printf("[demo] HM NarRTOS konum demo acik (USB'de, kanal %s)\n", s_nch ? "liste" : "hepsi");
    return true;
}

void konum_demo_stop(void) { s_run = false; }

void konum_demo_set_channels(const uint8_t* ch, int n)
{
    if (n < 0) n = 0;
    if (n > 14) n = 14;
    for (int i = 0; i < n; i++) s_ch[i] = ch[i];
    s_nch = n;
}

void konum_demo_status(char* out, size_t n)
{
    int p = snprintf(out, n, "konum demo %s, kanal ", s_run ? "acik" : "kapali");
    if (!s_nch) snprintf(out + p, n - p, "hepsi");
    else for (int i = 0; i < s_nch && p < (int)n; i++) p += snprintf(out + p, n - p, "%u ", s_ch[i]);
    p = strlen(out); snprintf(out + p, n - p, ", tarama %lu", (unsigned long)s_scans);
}
