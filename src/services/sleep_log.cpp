/**
 * @file sleep_log.cpp
 * @brief Uyku takibi adım 1: dilim kaydı. Bkz. sleep_log.h ve docs/saglik-uyku-plani.md.
 */
#include "sleep_log.h"
#if defined(NAR_SLEEP_LOG) && NAR_SLEEP_LOG
#include "sensor_service.h"
#include "power_service.h"
#include "../drivers/imu/icm42670_driver.h"
#include "fall_capture.h"
#include "workout_detect.h"

#include <driver/usb_serial_jtag.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <math.h>
#include <string.h>
#include <time.h>

static const char* TAG = "SleepLog";

#define ACC_LSB_PER_G    4096.0f
#define SAMPLE_HZ        25.0f       /* 2026-12-05: 12,5 → 25 Hz (düşme v2 ile ortak FIFO) */
#define BLOCK_SAMPLES    125         /* 125 / 25 Hz = 5 sn */
#define BLOCKS_PER_EPOCH 6           /* ≈ 30 sn */
#define FIFO_POLL_US     3000000     /* FIFO 1 KB ≈ 5,1 sn doluyor (25 Hz); 3 sn'de bir okunur */
#define STILL_DEG        5.0f        /* van Hees 2015: 5° */

#define SECTOR           4096
#define PER_SECTOR       (SECTOR / sizeof(sleep_epoch_t))   /* 341 */

static const esp_partition_t* s_part = NULL;
static uint32_t s_slots = 0;         /* toplam yuva */
static uint32_t s_wr = 0;            /* sıradaki yazma yuvası */
static uint32_t s_count = 0;         /* geçerli kayıt sayısı (≤ s_slots - PER_SECTOR) */

/* 5 sn blok ve 30 sn dilim biriktiricileri */
static float    s_bx, s_by, s_bz, s_benmo;
static int      s_bn = 0;
static float    s_prev_ang = NAN;
static int      s_blocks = 0;
static float    s_dmax = 0, s_enmo_sum = 0;
static int      s_still = 0, s_temp_sum = 0, s_temp_n = 0;
static uint8_t  s_flags = 0;
static uint32_t s_steps0 = 0;
static int64_t  s_last_poll = 0;
static time_t   s_epoch_t0 = 0;

/* 2026-12-07 dinlenme mandalı (sleep_log.h). Eşikler: hareketsiz dilim ve 5 dk koşu sleep_summary.cpp (uyku v1,
 * van Hees 2015 sadeleştirilmiş); 20 dk gündüz koşusu, 22-08 gece penceresi, 20 adım ve 2 sa süre BİZİM, ölçülecek. */
#define REST_RUN_DAY     40          /* 40 × 30 sn = 20 dk */
#define REST_RUN_NIGHT   10          /* 5 dk (uyku v1 MIN_RUN) */
#define REST_NIGHT_FROM  22
#define REST_NIGHT_TO    8
#define REST_CLEAR_STEPS 20
#define REST_HOLD_US     (2LL * 3600 * 1000000)
static uint16_t         s_rest_run = 0, s_rest_steps = 0;
static volatile bool    s_rest = false;
static volatile int64_t s_rest_still_us = 0;

static void rest_update(const sleep_epoch_t* e)
{
    const bool still = e->dang <= 10 && e->steps == 0 && !(e->still & (SLEEP_F_USB | SLEEP_F_SCREEN));
    if (still) {
        if (s_rest_run < 0xFFFF) s_rest_run++;
        s_rest_still_us = esp_timer_get_time();
        struct tm tm; const time_t t = (time_t)e->t; localtime_r(&t, &tm);
        const bool night = tm.tm_hour >= REST_NIGHT_FROM || tm.tm_hour < REST_NIGHT_TO;
        if (!s_rest && s_rest_run >= (night ? REST_RUN_NIGHT : REST_RUN_DAY)) { s_rest = true; s_rest_steps = 0; }
    } else {
        s_rest_run = 0;
    }
    if (s_rest && e->steps) {
        s_rest_steps = (uint16_t)(s_rest_steps + e->steps);
        if (s_rest_steps >= REST_CLEAR_STEPS) s_rest = false;
    }
}

bool sleep_log_resting(uint32_t* still_ago_s)
{
    const int64_t ago = s_rest_still_us ? esp_timer_get_time() - s_rest_still_us : -1;
    if (still_ago_s) *still_ago_s = ago < 0 ? 0xFFFFFFFFu : (uint32_t)(ago / 1000000);
    return s_rest && ago >= 0 && ago <= REST_HOLD_US;
}

static uint32_t slot_addr(uint32_t i) { return (i / PER_SECTOR) * SECTOR + (i % PER_SECTOR) * sizeof(sleep_epoch_t); }

static bool read_slot(uint32_t i, sleep_epoch_t* e)
{
    return esp_partition_read(s_part, slot_addr(i), e, sizeof *e) == ESP_OK;
}

void sleep_log_init(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "sleeplog");
    if (!s_part) { ESP_LOGW(TAG, "sleeplog bolumu yok, kayit kapali"); return; }
    s_slots = (s_part->size / SECTOR) * PER_SECTOR;
    /* Yazma konumu: en büyük zamanlı kaydın ardındaki boş yuva. Sektör başlarına bakıp en yeni sektörü bul,
     * sonra o sektörde ilk boş yuvayı ara. */
    uint32_t sectors = s_part->size / SECTOR, best_sec = 0, best_t = 0;
    bool any = false;
    for (uint32_t s = 0; s < sectors; s++) {
        sleep_epoch_t e;
        if (read_slot(s * PER_SECTOR, &e) && e.t != 0xFFFFFFFF && e.t >= best_t) { best_t = e.t; best_sec = s; any = true; }
    }
    s_wr = 0; s_count = 0;
    if (any) {
        uint32_t i = best_sec * PER_SECTOR, end = i + PER_SECTOR;
        sleep_epoch_t e;
        while (i < end && read_slot(i, &e) && e.t != 0xFFFFFFFF) i++;
        s_wr = i % s_slots;
        /* kayıt sayısı: dolu sektörler × PER_SECTOR + son sektördeki */
        uint32_t full = 0;
        for (uint32_t s = 0; s < sectors; s++) {
            if (s == best_sec) continue;
            if (read_slot(s * PER_SECTOR, &e) && e.t != 0xFFFFFFFF) full++;
        }
        s_count = full * PER_SECTOR + (i - best_sec * PER_SECTOR);
    }
    ESP_LOGI(TAG, "hazir: %u KB, %lu yuva, %lu kayit, yazma %lu", (unsigned)(s_part->size / 1024),
             (unsigned long)s_slots, (unsigned long)s_count, (unsigned long)s_wr);
}

static void write_epoch(const sleep_epoch_t* e)
{
    if (!s_part) return;
    if (s_wr % PER_SECTOR == 0) {   /* yeni sektöre girerken sil (en eski veri gider) */
        if (esp_partition_erase_range(s_part, (s_wr / PER_SECTOR) * SECTOR, SECTOR) != ESP_OK) return;
        if (s_count >= s_slots - PER_SECTOR) s_count -= PER_SECTOR;
    }
    if (esp_partition_write(s_part, slot_addr(s_wr), e, sizeof *e) != ESP_OK) return;
    s_wr = (s_wr + 1) % s_slots;
    if (s_count < s_slots) s_count++;
}

static void close_epoch(void)
{
    const time_t now = time(NULL);
    if (now > 1700000000 && s_epoch_t0) {
        sleep_epoch_t e = {};
        e.t = (uint32_t)s_epoch_t0;
        float d2 = s_dmax * 2.0f;
        e.dang = (uint8_t)(d2 > 255 ? 255 : (d2 < 0 ? 0 : d2 + 0.5f));
        float en = s_blocks ? s_enmo_sum / s_blocks : 0;
        e.enmo = (uint8_t)(en > 255 ? 255 : en + 0.5f);
        e.still = (uint8_t)((s_still & SLEEP_STILL_MASK) | s_flags | (s_blocks < BLOCKS_PER_EPOCH ? SLEEP_F_GAP : 0));
        uint32_t st = sensor_service_get_steps();
        uint32_t ds = st >= s_steps0 ? st - s_steps0 : 0;
        e.steps = (uint8_t)(ds > 255 ? 255 : ds);
        e.temp = (int8_t)(s_temp_n ? (s_temp_sum / s_temp_n) / 2 + 25 : 0);
        e.ver = 1;
        write_epoch(&e);
        rest_update(&e);
    }
    s_epoch_t0 = now; s_blocks = 0; s_dmax = 0; s_enmo_sum = 0; s_still = 0; s_temp_sum = 0; s_temp_n = 0;
    s_flags = 0; s_steps0 = sensor_service_get_steps();
}

static void close_block(void)
{
    const float n = (float)s_bn;
    const float mx = s_bx / n, my = s_by / n, mz = s_bz / n;
    /* van Hees 2015: z-açısı = atan(az / sqrt(ax² + ay²)) */
    const float ang = atanf(mz / (sqrtf(mx * mx + my * my) + 1e-6f)) * 57.29578f;
    float d = isnan(s_prev_ang) ? 0.0f : fabsf(ang - s_prev_ang);
    s_prev_ang = ang;
    if (d > s_dmax) s_dmax = d;
    if (d <= STILL_DEG) s_still++;
    s_enmo_sum += (s_benmo / n) * 1000.0f;   /* mg */
    s_bx = s_by = s_bz = s_benmo = 0; s_bn = 0;
    if (++s_blocks >= BLOCKS_PER_EPOCH) close_epoch();
}

void sleep_log_tick(void)
{
    if (!s_part) return;
    const int64_t now = esp_timer_get_time();
    if (now - s_last_poll < workout_dada_poll_us(FIFO_POLL_US)) return;   /* DADA patlamasında 1 sn (FIFO 50 Hz) */
    s_last_poll = now;
    if (!s_epoch_t0) { s_epoch_t0 = time(NULL); s_steps0 = sensor_service_get_steps(); }
    if (usb_serial_jtag_is_connected()) s_flags |= SLEEP_F_USB;
    if (power_service_get_state() != POWER_STATE_DISPLAY_OFF) s_flags |= SLEEP_F_SCREEN;

    static icm42670_fifo_sample_t smp[136];
    const int k = icm42670_fifo_read(smp, 136);
    if (k < 0) { workout_dada_step(); return; }   /* okuma hatası: açık patlama zaman aşımıyla kapanabilsin */
    if (k >= 126) s_flags |= SLEEP_F_GAP;     /* FIFO neredeyse doluydu: örnek kaçmış olabilir */
    /* 2026-12-07 DADA sürüş patlaması: patlamada FIFO 50 Hz; kanca 50 Hz örnekleri alır ve diziyi yerinde 25 Hz'e
     * indirir → aşağıdaki tüketiciler her zaman 25 Hz görür. Kapalıyken yalnız k > 0 denetimi + iki bayrak (~0). */
    const int k25 = workout_dada_fifo(smp, k);
    fall_capture_feed(smp, k25);              /* düşme v2 aday kaydı (aynı veri) */
    workout_detect_feed(smp, k25);            /* 2026-12-06: kürek algılama (deneysel; kapalıyken ~0) */
    for (int i = 0; i < k25; i++) {
        const float ax = smp[i].x / ACC_LSB_PER_G, ay = smp[i].y / ACC_LSB_PER_G, az = smp[i].z / ACC_LSB_PER_G;
        const float mag = sqrtf(ax * ax + ay * ay + az * az);
        s_bx += ax; s_by += ay; s_bz += az;
        s_benmo += mag > 1.0f ? mag - 1.0f : 0.0f;   /* ENMO = max(|a| - 1 g, 0) */
        s_temp_sum += smp[i].temp; s_temp_n++;
        if (++s_bn >= BLOCK_SAMPLES) close_block();
    }
    workout_dada_step();                      /* FIFO boşken: patlama başlat / bitir + karar (kapalıyken ~0) */
}

size_t sleep_log_count(void) { return s_count; }

void sleep_log_foreach(uint32_t hours, bool (*cb)(const sleep_epoch_t* e, void* ctx), void* ctx)
{
    if (!s_part || !cb || !s_count) return;
    const time_t from = time(NULL) - (time_t)hours * 3600;
    uint32_t i = (s_wr + s_slots - s_count) % s_slots;
    for (uint32_t k = 0; k < s_count; k++, i = (i + 1) % s_slots) {
        sleep_epoch_t e;
        if (!read_slot(i, &e) || e.t == 0xFFFFFFFF) continue;
        if ((time_t)e.t < from) continue;
        if (!cb(&e, ctx)) break;
    }
}

void sleep_log_status(char* out, size_t n)
{
    snprintf(out, n, "uyku kaydi: %s, %lu kayit (~%.1f saat), yazma %lu/%lu, blok %d/%d | dinlenme %d (kosu %u dilim, "
             "adim %u)", s_part ? "acik" : "YOK", (unsigned long)s_count, s_count / 120.0, (unsigned long)s_wr,
             (unsigned long)s_slots, s_blocks, BLOCKS_PER_EPOCH, sleep_log_resting(NULL), s_rest_run, s_rest_steps);
}

void sleep_log_erase(void)
{
    if (!s_part) return;
    esp_partition_erase_range(s_part, 0, s_part->size);
    s_wr = 0; s_count = 0;
    ESP_LOGW(TAG, "uyku kaydi silindi");
}
#else
bool sleep_log_resting(uint32_t* still_ago_s) { if (still_ago_s) *still_ago_s = 0xFFFFFFFFu; return false; }
#endif  /* NAR_SLEEP_LOG */
