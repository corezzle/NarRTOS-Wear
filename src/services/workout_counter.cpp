/**
 * @file workout_counter.cpp
 * @brief Antrenmanda tekrar ve kürekte çekiş sayımı (2026-12-06). docs/spor-modu-plani.md §9.
 *
 * Yöntem: RecoFit sayacı (Morris, Saponas, Guillory, Kelner 2014, CHI, doi:10.1145/2556288.2557116, "Counting"):
 *  1) yalnız ivme (makalede jiroskop katkı sağlamadı), 50 Hz;
 *  2) 0,15-11 Hz bant geçiren, ortalama çıkarılır, birinci ana bileşene (PC1) izdüşürülür;
 *  3) yerel tepeler genlik sırasıyla kabul edilir, kabul edilmiş tepeye minPeriod'dan yakın olan atılır;
 *  4) periyot P = [minPeriod, maxPeriod] aralığında özilişki tepesinin gecikmesi; komşusuna 0,75·P'den yakın tepe atılır;
 *  5) genliği %40'lık tepe genliğinin yarısından küçük tepe atılır.
 * Bizim uyarlamalarımız (makalede değil, doğrulanacak): eliptik süzgeç yerine 1. dereceden IIR yüksek + alçak geçiren;
 * P tepe başına değil pencere başına (10 sn) hesaplanır; egzersiz bölümleme SVM'i yerine özilişki ≥ 0,3 eşiği
 * ("ölçülecek"). Kürekte periyot sınırı 1,2-4,3 sn (Watts ve ark. 2022 süzgeç aralığı 14-50 çekiş/dk; birleşim bizim).
 * Kuvvette 0,75-4 sn (RecoFit mekik örneği).
 * Güç: yalnız kürek / antrenman oturumu sürerken 50 Hz okuma (oturum dışı sıfır).
 */
#include "workout_service.h"
#include "../drivers/imu/icm42670_driver.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>

static const char* TAG = "WoCount";

#define FS        50
#define WIN       (10 * FS)            /* 10 sn pencere */
#define MAXPK     64

static volatile bool s_run = false;
static TaskHandle_t  s_task = NULL;
static float         s_min_p = 0.75f, s_max_p = 4.0f;
static volatile uint32_t s_count = 0;
static volatile uint16_t s_rate = 0;    /* tekrar / dk */

static float* s_x = NULL;              /* WIN × 3 süzülmüş ivme (halka) */
static uint32_t s_n = 0;               /* toplam örnek */

static int cmpf(const void* a, const void* b) { const float x = *(const float*)a, y = *(const float*)b; return x < y ? -1 : x > y; }

static void process(uint32_t* last_counted)
{
    if (s_n < WIN) return;
    static float s[WIN];
    /* pencereyi sırala (halkadan) ve PC1: kovaryans + kuvvet yinelemesi */
    double c[3][3] = {}; float m[3] = {};
    const uint32_t base = s_n - WIN;
    for (int i = 0; i < WIN; i++) { const float* v = &s_x[((base + i) % WIN) * 3]; m[0] += v[0]; m[1] += v[1]; m[2] += v[2]; }
    for (int k = 0; k < 3; k++) m[k] /= WIN;
    for (int i = 0; i < WIN; i++) {
        const float* v = &s_x[((base + i) % WIN) * 3];
        const float d[3] = { v[0] - m[0], v[1] - m[1], v[2] - m[2] };
        for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) c[a][b] += d[a] * d[b];
    }
    double u[3] = {1, 1, 1};
    for (int it = 0; it < 12; it++) {
        double w[3] = {0, 0, 0};
        for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) w[a] += c[a][b] * u[b];
        const double nn = sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]); if (nn < 1e-12) return;
        for (int a = 0; a < 3; a++) u[a] = w[a] / nn;
    }
    double e0 = 0;
    for (int i = 0; i < WIN; i++) {
        const float* v = &s_x[((base + i) % WIN) * 3];
        s[i] = (float)((v[0] - m[0]) * u[0] + (v[1] - m[1]) * u[1] + (v[2] - m[2]) * u[2]);
        e0 += (double)s[i] * s[i];
    }
    if (e0 < 1e-6) { s_rate = 0; return; }
    /* özilişki → periyot P */
    const int lo = (int)(s_min_p * FS), hi = (int)(s_max_p * FS);
    double best = 0; int bestlag = 0;
    for (int L = lo; L <= hi && L < WIN / 2; L++) {
        double r = 0; for (int i = 0; i + L < WIN; i++) r += (double)s[i] * s[i + L];
        r /= e0;
        if (r > best) { best = r; bestlag = L; }
    }
    if (best < 0.3 || !bestlag) { s_rate = 0; return; }     /* periyodik hareket yok (eşik ölçülecek) */
    const float P = (float)bestlag / FS;
    s_rate = (uint16_t)(60.0f / P + 0.5f);
    /* tepeler */
    int pk[MAXPK]; float amp[MAXPK]; int np = 0;
    for (int i = 1; i < WIN - 1 && np < MAXPK; i++) if (s[i] > s[i - 1] && s[i] >= s[i + 1] && s[i] > 0) { pk[np] = i; amp[np] = s[i]; np++; }
    if (!np) return;
    /* genlik sırasıyla kabul, minPeriod ve 0,75·P */
    const int minsep = (int)fmaxf(s_min_p * FS, 0.75f * P * FS);
    bool acc[MAXPK] = {};
    int order[MAXPK]; for (int i = 0; i < np; i++) order[i] = i;
    for (int i = 0; i < np; i++) for (int j = i + 1; j < np; j++) if (amp[order[j]] > amp[order[i]]) { int t = order[i]; order[i] = order[j]; order[j] = t; }
    for (int k = 0; k < np; k++) {
        const int i = order[k]; bool ok = true;
        for (int j = 0; j < np; j++) if (acc[j] && abs(pk[j] - pk[i]) < minsep) { ok = false; break; }
        acc[i] = ok;
    }
    /* %40'lık tepe genliğinin yarısı */
    float a2[MAXPK]; int na = 0; for (int i = 0; i < np; i++) if (acc[i]) a2[na++] = amp[i];
    if (!na) return;
    qsort(a2, na, sizeof(float), cmpf);
    const float thr = 0.5f * a2[(int)(0.4f * (na - 1))];
    /* yeni sayılacaklar: son 1 sn hariç (kararlı), önce sayılandan sonraki */
    for (int i = 0; i < np; i++) {
        if (!acc[i] || amp[i] < thr) continue;
        const uint32_t abs_i = base + (uint32_t)pk[i];
        if (abs_i > *last_counted && abs_i + FS < s_n) { s_count++; *last_counted = abs_i; }
    }
}

static void task(void*)
{
    float hp[3] = {}, lp[3] = {}, prev[3] = {};
    bool first = true;
    const float dt = 1.0f / FS;
    const float a_hp = 1.0f / (1.0f + 2.0f * (float)M_PI * 0.15f * dt);          /* 1. derece YG 0,15 Hz */
    const float rc_lp = 1.0f / (2.0f * (float)M_PI * 11.0f), a_lp = dt / (rc_lp + dt);   /* 1. derece AG 11 Hz */
    uint32_t last_counted = 0;
    TickType_t wake = xTaskGetTickCount();
    while (s_run) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(1000 / FS));
        icm42670_data_t d;
        if (icm42670_read(&d) != ESP_OK) continue;
        const float v[3] = { d.accel_x, d.accel_y, d.accel_z };
        if (first) { for (int k = 0; k < 3; k++) { prev[k] = v[k]; lp[k] = 0; hp[k] = 0; } first = false; }
        float* o = &s_x[(s_n % WIN) * 3];
        for (int k = 0; k < 3; k++) {
            hp[k] = a_hp * (hp[k] + v[k] - prev[k]); prev[k] = v[k];
            lp[k] += a_lp * (hp[k] - lp[k]);
            o[k] = lp[k];
        }
        s_n++;
        if (s_n % FS == 0) process(&last_counted);
    }
    s_task = NULL;
    vTaskDelete(NULL);
}

extern "C" void workout_counter_start(bool rowing)
{
    if (s_run) return;
    if (!s_x) s_x = (float*)heap_caps_malloc(sizeof(float) * WIN * 3, MALLOC_CAP_SPIRAM);
    if (!s_x) { ESP_LOGW(TAG, "bellek yok"); return; }
    memset(s_x, 0, sizeof(float) * WIN * 3);
    s_n = 0; s_count = 0; s_rate = 0;
    s_min_p = rowing ? 1.2f : 0.75f; s_max_p = rowing ? 4.3f : 4.0f;
    s_run = true;
    if (xTaskCreatePinnedToCore(task, "wo_count", 6144, NULL, 3, &s_task, 1) != pdPASS) s_run = false;
    ESP_LOGI(TAG, "sayac basladi (%s, P %.2f-%.2f sn)", rowing ? "kurek" : "tekrar", (double)s_min_p, (double)s_max_p);
}

extern "C" void workout_counter_stop(void) { s_run = false; }
extern "C" uint32_t workout_counter_count(void) { return s_count; }
extern "C" uint16_t workout_counter_rate(void) { return s_rate; }
