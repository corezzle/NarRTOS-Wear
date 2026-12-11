/**
 * @file fall_capture.cpp
 * @brief Çarpma adaylarının ham kaydı. Bkz. fall_capture.h.
 */
#include "fall_capture.h"
#if defined(NAR_SLEEP_LOG) && NAR_SLEEP_LOG
#include "fall_service.h"
#include "evlog.h"

#include <esp_log.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <string.h>
#include <time.h>

static const char* TAG = "FallCap";

#define REC_SIZE      2048
#define RING          (8 * FALLCAP_HZ)                 /* 200 örnek ≈ 8 sn */
#define THR_G         2.5f
#define THR_SQ        ((int64_t)(THR_G * 4096) * (int64_t)(THR_G * 4096))
#define MAGIC         0xFA11CA01u

static const esp_partition_t* s_part = NULL;
static uint32_t s_slots = 0, s_wr = 0, s_count = 0;

static int16_t  s_ring[RING][3];
static uint32_t s_ri = 0;                 /* toplam beslenen örnek */
static bool     s_cap = false;            /* olay toplanıyor */
static int16_t  s_ev[FALLCAP_N][3];
static uint32_t s_ev_n = 0;
static fallcap_hdr_t s_hdr;
static int64_t  s_ev_up_us = 0;

void fall_capture_init(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x41, "falllog");
    if (!s_part) { ESP_LOGW(TAG, "falllog bolumu yok, aday kaydi kapali"); return; }
    s_slots = s_part->size / REC_SIZE;
    /* en yeni kaydı bul (up_ms değil t'ye göre), ardındaki yuva yazma konumu */
    uint32_t best = 0, best_t = 0; bool any = false; s_count = 0;
    for (uint32_t i = 0; i < s_slots; i++) {
        fallcap_hdr_t h;
        if (esp_partition_read(s_part, i * REC_SIZE, &h, sizeof h) != ESP_OK || h.magic != MAGIC) continue;
        s_count++;
        if (!any || h.t >= best_t) { best_t = h.t; best = i; any = true; }
    }
    s_wr = any ? (best + 1) % s_slots : 0;
    ESP_LOGI(TAG, "hazir: %lu yuva, %lu aday kaydi", (unsigned long)s_slots, (unsigned long)s_count);
}

static void write_event(void)
{
    if (!s_part) return;
    const uint32_t addr = s_wr * REC_SIZE;
    if (addr % 4096 == 0 && esp_partition_erase_range(s_part, addr, 4096) != ESP_OK) return;   /* sektörde 2 olay */
    if (addr % 4096 == 0 && s_count >= s_slots - 1) s_count = s_count >= 2 ? s_count - 2 : 0;
    esp_partition_write(s_part, addr, &s_hdr, sizeof s_hdr);
    esp_partition_write(s_part, addr + sizeof s_hdr, s_ev, s_hdr.n * 6);
    s_wr = (s_wr + 1) % s_slots;
    if (s_count < s_slots) s_count++;
}

static void finish_event(void)
{
    const uint32_t ff_ms = fall_service_last_ff_ms(), al_ms = fall_service_last_alert_ms();
    const uint32_t imp = s_hdr.up_ms;
    s_hdr.ff = (ff_ms && (ff_ms + 3000 >= imp) && (ff_ms <= imp + 3000)) ? 1 : 0;
    s_hdr.v1_alert = (al_ms && al_ms >= imp && al_ms <= imp + 12000) ? 1 : 0;
    s_hdr.n = (uint16_t)s_ev_n;
    write_event();
    evlog_add(EV_FALL_CAND, s_hdr.ff | (s_hdr.v1_alert << 1), s_hdr.peak_mg);
    ESP_LOGW(TAG, "aday kaydedildi: tepe %u mg, serbest dusus %u, v1 uyari %u (toplam %lu)", s_hdr.peak_mg, s_hdr.ff,
             s_hdr.v1_alert, (unsigned long)s_count);
    s_cap = false;
}

void fall_capture_feed(const icm42670_fifo_sample_t* s, int k)
{
    if (!s_part || k <= 0) return;
    const int64_t now_us = esp_timer_get_time();
    /* bu partinin son örneği "şimdi"; örnek i'nin zamanı ≈ now - (k-1-i)/25 sn */
    for (int i = 0; i < k; i++) {
        const int16_t x = s[i].x, y = s[i].y, z = s[i].z;
        s_ring[s_ri % RING][0] = x; s_ring[s_ri % RING][1] = y; s_ring[s_ri % RING][2] = z;
        s_ri++;
        const int64_t sq = (int64_t)x * x + (int64_t)y * y + (int64_t)z * z;
        if (s_cap) {
            if (s_ev_n < FALLCAP_N) { s_ev[s_ev_n][0] = x; s_ev[s_ev_n][1] = y; s_ev[s_ev_n][2] = z; s_ev_n++; }
            uint32_t mg = 0;
            { int64_t v = sq; int64_t r = 0; for (int64_t b = (int64_t)1 << 30; b; b >>= 2) { if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1; } mg = (uint32_t)(r * 1000 / 4096); }
            if (s_ev_n <= FALLCAP_PRE + 25 && mg > s_hdr.peak_mg) s_hdr.peak_mg = (uint16_t)(mg > 65535 ? 65535 : mg);
            if (s_ev_n >= FALLCAP_N) finish_event();
            continue;
        }
        if (sq >= THR_SQ && s_ri > FALLCAP_PRE) {
            /* aday: önceki 3 sn halkadan (bu örnek dahil), sonra 10 sn toplanır */
            memset(&s_hdr, 0, sizeof s_hdr);
            s_hdr.magic = MAGIC; s_hdr.ver = 1; s_hdr.hz = FALLCAP_HZ;
            s_hdr.t = (uint32_t)time(NULL);
            s_ev_up_us = now_us - (int64_t)(k - 1 - i) * 1000000 / FALLCAP_HZ;
            s_hdr.up_ms = (uint32_t)(s_ev_up_us / 1000);
            s_ev_n = 0;
            for (uint32_t j = s_ri - FALLCAP_PRE; j < s_ri; j++) {
                s_ev[s_ev_n][0] = s_ring[j % RING][0]; s_ev[s_ev_n][1] = s_ring[j % RING][1]; s_ev[s_ev_n][2] = s_ring[j % RING][2];
                s_ev_n++;
            }
            int64_t v = sq, r = 0; for (int64_t b = (int64_t)1 << 30; b; b >>= 2) { if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1; }
            s_hdr.peak_mg = (uint16_t)(r * 1000 / 4096);
            s_cap = true;
            ESP_LOGI(TAG, "carpma adayi: %u mg", s_hdr.peak_mg);
        }
    }
}

size_t fall_capture_count(void) { return s_count; }

bool fall_capture_get(size_t i, fallcap_hdr_t* hdr, int16_t (*samples)[3], size_t max)
{
    if (!s_part || i >= s_count) return false;
    const uint32_t slot = (s_wr + s_slots - s_count + i) % s_slots;
    if (esp_partition_read(s_part, slot * REC_SIZE, hdr, sizeof *hdr) != ESP_OK || hdr->magic != MAGIC) return false;
    if (samples) {
        size_t n = hdr->n < max ? hdr->n : max;
        if (esp_partition_read(s_part, slot * REC_SIZE + sizeof *hdr, samples, n * 6) != ESP_OK) return false;
    }
    return true;
}

void fall_capture_erase(void)
{
    if (!s_part) return;
    esp_partition_erase_range(s_part, 0, s_part->size);
    s_wr = 0; s_count = 0;
}
#endif  /* NAR_SLEEP_LOG */
