/**
 * @file evlog.cpp
 * @brief Kalıcı olay günlüğü. Bkz. evlog.h.
 */
#include "evlog.h"
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <time.h>

static const char* TAG = "EvLog";
#define SECTOR      4096
#define PER_SECTOR  (SECTOR / sizeof(ev_rec_t))   /* 512 */

static const esp_partition_t* s_part = NULL;
static SemaphoreHandle_t s_mx = NULL;
static uint32_t s_slots = 0, s_wr = 0, s_count = 0;

static bool rd(uint32_t i, ev_rec_t* e) { return esp_partition_read(s_part, i * sizeof *e, e, sizeof *e) == ESP_OK; }
static bool empty(const ev_rec_t* e) { return e->code == 0xFF && e->t == 0xFFFFFFFF; }

void evlog_init(void)
{
    if (s_part) return;
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x42, "evlog");
    if (!s_part) { ESP_LOGW(TAG, "evlog bolumu yok"); return; }
    s_mx = xSemaphoreCreateMutex();
    s_slots = s_part->size / sizeof(ev_rec_t);
    /* Yazma konumu: dolu bir yuvayı izleyen ilk boş yuva (sektör başlarından yazılı son sektör bulunur). */
    const uint32_t sectors = s_part->size / SECTOR;
    int32_t last = -1;
    for (uint32_t s = 0; s < sectors; s++) {
        ev_rec_t e; if (!rd(s * PER_SECTOR, &e)) continue;
        const bool used = !empty(&e);
        ev_rec_t n; const bool next_used = rd(((s + 1) % sectors) * PER_SECTOR, &n) && !empty(&n);
        if (used && !next_used) { last = (int32_t)s; break; }
        if (used) last = (int32_t)s;
    }
    s_wr = 0; s_count = 0;
    if (last >= 0) {
        uint32_t i = (uint32_t)last * PER_SECTOR, end = i + PER_SECTOR; ev_rec_t e;
        while (i < end && rd(i, &e) && !empty(&e)) i++;
        s_wr = i % s_slots;
        uint32_t used = 0;
        for (uint32_t s = 0; s < sectors; s++) { ev_rec_t f; if (rd(s * PER_SECTOR, &f) && !empty(&f)) used++; }
        s_count = (used - 1) * PER_SECTOR + (i - (uint32_t)last * PER_SECTOR);
    }
    ESP_LOGI(TAG, "hazir: %lu olay", (unsigned long)s_count);
}

static ev_rec_t make_rec(ev_code_t code, uint8_t a, uint16_t b)
{
    ev_rec_t e;
    time_t now = time(NULL);
    e.t = now > 1700000000 ? (uint32_t)now : (0x80000000u | (uint32_t)(esp_timer_get_time() / 1000000));
    e.code = (uint8_t)code; e.a = a; e.b = b;
    return e;
}

/* s_mx tutulurken çağrılır */
static void write_rec(const ev_rec_t* e)
{
    if (s_wr % PER_SECTOR == 0) {
        esp_partition_erase_range(s_part, s_wr * sizeof *e, SECTOR);
        if (s_count > s_slots - PER_SECTOR) s_count = s_slots - PER_SECTOR;
    }
    if (esp_partition_write(s_part, s_wr * sizeof *e, e, sizeof *e) == ESP_OK) {
        s_wr = (s_wr + 1) % s_slots;
        if (s_count < s_slots) s_count++;
    }
}

/* ── 2026-12-07: RAM kuyruğu (UI görevi flash'a dokunmasın). Ekleme yalnız kısa kritik bölüm alır (s_mx değil:
 * güç görevi flash silerken s_mx onlarca ms tutulabilir, UI beklemesin). ── */
#define Q_LEN 16
static ev_rec_t     s_q[Q_LEN];
static uint8_t      s_q_head = 0, s_q_n = 0;
static portMUX_TYPE s_q_mux = portMUX_INITIALIZER_UNLOCKED;

/* s_mx tutulurken çağrılır: kuyruktakileri sırayla yazar */
static void drain_locked(void)
{
    for (;;) {
        ev_rec_t e; bool have = false;
        portENTER_CRITICAL(&s_q_mux);
        if (s_q_n) { e = s_q[s_q_head]; s_q_head = (uint8_t)((s_q_head + 1) % Q_LEN); s_q_n--; have = true; }
        portEXIT_CRITICAL(&s_q_mux);
        if (!have) break;
        write_rec(&e);
    }
}

void evlog_add(ev_code_t code, uint8_t a, uint16_t b)
{
    if (!s_part || !s_mx) return;
    const ev_rec_t e = make_rec(code, a, b);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    drain_locked();   /* önce bekleyen (daha eski) kayıtlar: sıra korunur */
    write_rec(&e);
    xSemaphoreGive(s_mx);
}

void evlog_add_async(ev_code_t code, uint8_t a, uint16_t b)
{
    if (!s_part || !s_mx) return;
    const ev_rec_t e = make_rec(code, a, b);
    bool full = false;
    portENTER_CRITICAL(&s_q_mux);
    if (s_q_n < Q_LEN) { s_q[(s_q_head + s_q_n) % Q_LEN] = e; s_q_n++; }
    else full = true;
    portEXIT_CRITICAL(&s_q_mux);
    if (full) {   /* nadir: kayıt kaybolmasın, senkron yaz (önce kuyruk) */
        xSemaphoreTake(s_mx, portMAX_DELAY);
        drain_locked();
        write_rec(&e);
        xSemaphoreGive(s_mx);
    }
}

void evlog_flush(void)
{
    if (!s_part || !s_mx || !s_q_n) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    drain_locked();
    xSemaphoreGive(s_mx);
}

size_t evlog_count(void) { return s_count; }

bool evlog_get(size_t k, ev_rec_t* out)
{
    if (!s_part || k >= s_count) return false;
    const uint32_t i = (s_wr + s_slots - 1 - (uint32_t)k) % s_slots;
    return rd(i, out) && !empty(out);
}

const char* evlog_name(uint8_t c)
{
    static const char* const n[] = {"?", "ACILIS", "EKRAN-ACILDI", "EKRAN-KAPANDI", "BLE-BAGLANDI", "BLE-KOPTU",
        "CARPMA-ADAYI", "DUSME-UYARISI", "DUSME-SOS", "ISLEMCI-MESGUL", "PIL", "USB", "KAPATMA", "GUC-TUSU-KISA", "DUSME-IYIYIM",
        "OZET-UYKU-EKRAN", "OZET-BLE-I2C", "OZET-KARE-IMU", "AYAR", "DUSME-AYRINTI", "DOKUNMATIK-UYANMA", "BILEK-RED", "SURUS", "DADA", "ODA", "HASTANE-KOD", "GEZINME", "ESD"};
    return c < sizeof n / sizeof n[0] ? n[c] : "?";
}
