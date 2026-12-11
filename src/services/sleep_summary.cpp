/** @file sleep_summary.cpp — bkz. sleep_summary.h */
#include "sleep_summary.h"
#include <string.h>

#if defined(NAR_SLEEP_LOG) && NAR_SLEEP_LOG
#include "sleep_log.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

static const char* TAG = "SleepSum";

#define HOURS_BACK     36
#define MAX_EP         (HOURS_BACK * 120 + 16)
#define STILL_DANG     10          /* 0,5° birim → 5° */
#define MIN_RUN        10          /* 10 × 30 sn = 5 dk */
#define MERGE_GAP_S    3600
#define MIN_BLOCK_S    3600
#define CACHE_US       (5LL * 60 * 1000000)

typedef struct { uint32_t t; uint8_t dang, steps, flags, sleep; } ep_t;

static ep_t*         s_ep = NULL;
static int           s_n = 0;
static int64_t       s_load_us = -CACHE_US;
static sleep_night_t s_night;
static uint16_t      s_steps_bins[96];
static uint32_t      s_steps_total = 0;
static uint8_t       s_move_hours = 0;

static bool collect_cb(const sleep_epoch_t* e, void* ctx)
{
    (void)ctx;
    if (s_n >= MAX_EP) return false;
    ep_t* d = &s_ep[s_n++];
    d->t = e->t; d->dang = e->dang; d->steps = e->steps; d->flags = e->still; d->sleep = 0;
    return true;
}

static time_t local_midnight(time_t now)
{
    struct tm tm; localtime_r(&now, &tm);
    tm.tm_hour = 0; tm.tm_min = 0; tm.tm_sec = 0;
    return mktime(&tm);
}

static void compute(void)
{
    const time_t now = time(NULL);
    memset(&s_night, 0, sizeof s_night);
    memset(s_steps_bins, 0, sizeof s_steps_bins);
    s_steps_total = 0; s_move_hours = 0;
    if (now < 1700000000) return;
    if (!s_ep) s_ep = (ep_t*)heap_caps_malloc(sizeof(ep_t) * MAX_EP, MALLOC_CAP_SPIRAM);
    if (!s_ep) return;
    s_n = 0;
    sleep_log_foreach(HOURS_BACK, collect_cb, NULL);

    /* 1) bugünün adımları ve hareketli saatler */
    const time_t mid = local_midnight(now);
    uint16_t hour_steps[24] = {};
    for (int i = 0; i < s_n; i++) {
        if ((time_t)s_ep[i].t < mid) continue;
        const int b = (int)(((time_t)s_ep[i].t - mid) / 900);
        if (b < 0 || b >= 96) continue;
        s_steps_bins[b] += s_ep[i].steps;
        s_steps_total += s_ep[i].steps;
        hour_steps[b / 4] += s_ep[i].steps;
    }
    for (int h = 0; h < 24; h++) if (hour_steps[h] >= 60) s_move_hours++;

    /* 2) hareketsizlik koşuları → uyku dilimleri */
    int run = 0;
    for (int i = 0; i <= s_n; i++) {
        bool still = false;
        if (i < s_n) {
            const ep_t* e = &s_ep[i];
            const bool contiguous = (i == 0) || (e->t - s_ep[i - 1].t) <= 45;
            if (!contiguous) {   /* veri boşluğu koşuyu keser */
                if (run >= MIN_RUN) for (int k = i - run; k < i; k++) s_ep[k].sleep = 1;
                run = 0;
            }
            still = e->dang <= STILL_DANG && e->steps == 0 && !(e->flags & (SLEEP_F_USB | SLEEP_F_SCREEN));
        }
        if (still) { run++; continue; }
        if (run >= MIN_RUN) for (int k = i - run; k < i; k++) s_ep[k].sleep = 1;
        run = 0;
    }

    /* 3) dün 18:00 – bugün 14:00 penceresinde birleşik en uzun blok */
    time_t w0 = mid - 6 * 3600, w1 = mid + 14 * 3600;
    if (now < mid + 14 * 3600) w1 = now;
    time_t best_s = 0, best_e = 0, cur_s = 0, cur_e = 0;
    for (int i = 0; i < s_n; i++) {
        const ep_t* e = &s_ep[i];
        if ((time_t)e->t < w0 || (time_t)e->t > w1 || !e->sleep) continue;
        if (cur_s && (time_t)e->t - cur_e <= MERGE_GAP_S) cur_e = e->t + 30;
        else {
            if (cur_s && cur_e - cur_s > best_e - best_s) { best_s = cur_s; best_e = cur_e; }
            cur_s = e->t; cur_e = e->t + 30;
        }
    }
    if (cur_s && cur_e - cur_s > best_e - best_s) { best_s = cur_s; best_e = cur_e; }
    if (!best_s || best_e - best_s < MIN_BLOCK_S) return;

    int asleep = 0, awake = 0, moves = 0;
    int bin_sleep[SLEEP_SUM_BINS] = {}, bin_n[SLEEP_SUM_BINS] = {};
    const double span = (double)(best_e - best_s);
    for (int i = 0; i < s_n; i++) {
        const ep_t* e = &s_ep[i];
        if ((time_t)e->t < best_s || (time_t)e->t >= best_e) continue;
        if (e->sleep) asleep++; else awake++;
        if (e->dang > STILL_DANG) moves++;
        int b = (int)(((time_t)e->t - best_s) / span * SLEEP_SUM_BINS);
        if (b >= SLEEP_SUM_BINS) b = SLEEP_SUM_BINS - 1;
        bin_n[b]++; bin_sleep[b] += e->sleep;
    }
    const double hrs = span / 3600.0;
    if (hrs >= 3.0 && moves < hrs * 0.5) {   /* hiç kıpırdamayan "uyku" = masada duran saat */
        ESP_LOGI(TAG, "blok %.1f sa, hareket %d: takili degil sayildi", hrs, moves);
        return;
    }
    s_night.valid = true;
    s_night.start = best_s; s_night.end = best_e;
    s_night.asleep_min = (uint16_t)(asleep / 2);
    s_night.awake_min = (uint16_t)(awake / 2);
    for (int b = 0; b < SLEEP_SUM_BINS; b++)
        s_night.bins[b] = bin_n[b] == 0 ? 0 : (bin_sleep[b] * 2 >= bin_n[b] ? 2 : 1);
}

static void refresh(void)
{
    const int64_t t = esp_timer_get_time();
    if (t - s_load_us < CACHE_US) return;
    s_load_us = t;
    compute();
}

/* Geliştirme: arayüz düzenini görmek için kaydedilmeyen örnek gece ("uyku ornek on|off"). Gerçek veriye dokunmaz. */
static bool s_demo = false;
void sleep_summary_demo(bool on) { s_demo = on; }

bool sleep_summary_last_night(sleep_night_t* out)
{
    if (s_demo) {
        sleep_night_t d; memset(&d, 0, sizeof d);
        const time_t now = time(NULL);
        struct tm t; localtime_r(&now, &t); t.tm_hour = 23; t.tm_min = 14; t.tm_sec = 0; t.tm_mday -= 1;
        d.start = mktime(&t); d.end = d.start + (7 * 60 + 48) * 60;
        for (int i = 0; i < SLEEP_SUM_BINS; i++) d.bins[i] = 2;
        const int aw[] = {0, 1, 14, 15, 33, 41, 42, 58, 70, 71};   /* uyanık kutular */
        for (unsigned k = 0; k < sizeof aw / sizeof aw[0]; k++) d.bins[aw[k]] = 1;
        d.awake_min = 65; d.asleep_min = 7 * 60 + 48 - 65; d.valid = true;
        if (out) *out = d;
        return true;
    }
    refresh();
    if (out) *out = s_night;
    return s_night.valid;
}

uint32_t sleep_summary_steps_today(uint16_t bins[96])
{
    refresh();
    if (bins) memcpy(bins, s_steps_bins, sizeof s_steps_bins);
    return s_steps_total;
}

uint8_t sleep_summary_move_hours_today(void)
{
    refresh();
    return s_move_hours;
}

#else
void sleep_summary_demo(bool on) { (void)on; }
bool sleep_summary_last_night(sleep_night_t* out) { if (out) memset(out, 0, sizeof *out); return false; }
uint32_t sleep_summary_steps_today(uint16_t bins[96]) { if (bins) memset(bins, 0, 96 * sizeof(uint16_t)); return 0; }
uint8_t sleep_summary_move_hours_today(void) { return 0; }
#endif
