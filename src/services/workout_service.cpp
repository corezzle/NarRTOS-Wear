/**
 * @file workout_service.cpp
 * @brief Çoklu spor oturumları + otomatik algılama. Bkz. workout_service.h ve docs/spor-modu-plani.md §8-§9 (kaynaklar).
 */
#include "workout_service.h"
#include "workout_detect.h"
#include "sensor_service.h"
#include "../drivers/imu/icm42670_driver.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char* TAG = "Workout";

/* 2024 Adult Compendium kodları (MET). Alt tür sırası ekrandaki sırayla aynı. */
static const wo_sub_t k_rowing[]  = { {"Ergometer, moderate", 5.0f, "02071"}, {"Ergometer, vigorous", 7.3f, "02070"},
                                      {"On water, leisure", 3.5f, "18070"}, {"On water, moderate", 5.8f, "18050"} };
static const wo_sub_t k_cycling[] = { {"Leisure", 4.0f, "01010"}, {"General", 7.0f, "01014"}, {"Indoor", 6.8f, "01200"} };
static const wo_sub_t k_walking[] = { {"Walking", 0.0f, "17160/17200/17220"} };   /* MET tempodan, aşağıda */
static const wo_sub_t k_workout[] = { {"Strength", 3.5f, "02054"}, {"Strength, heavy", 6.0f, "02050"},
                                      {"Circuit", 5.0f, "02035"}, {"HIIT", 7.0f, "02210"} };
static const wo_sub_t k_fishing[] = { {"From boat, sitting", 2.0f, "04030"}, {"Bank, standing", 3.5f, "04040"},
                                      {"Bank, walking", 4.0f, "04020"}, {"In waders", 6.0f, "04050"} };
static const wo_sub_t k_driving[] = { {"Driver", 2.0f, "16010"}, {"Passenger", 1.3f, "16015"} };
/* 2026-12-06: koşu (https://pacompendium.com/running/ — 12020 "Jogging, general, self-selected pace" 7,5;
 * 12145 "Running, self-selected pace" 10,5). Hız ölçülemediği (GPS yok) için hıza bağlı kodlar kullanılmaz;
 * otomatik algılanan koşu alt tür 0 (düşük olan, kaloriyi şişirmesin). */
static const wo_sub_t k_running[] = { {"Jogging", 7.5f, "12020"}, {"Running", 10.5f, "12145"} };

static const struct { const char* name; const wo_sub_t* subs; int n; } k_sports[WO_COUNT] = {
    {"Rowing", k_rowing, 4}, {"Cycling", k_cycling, 3}, {"Walking", k_walking, 1},
    {"Strength & HIIT", k_workout, 4}, {"Fishing", k_fishing, 4}, {"Driving", k_driving, 2},
    {"Running", k_running, 2},
};

const char* workout_sport_name(wo_sport_t s) { return s < WO_COUNT ? k_sports[s].name : "?"; }
int workout_sub_count(wo_sport_t s) { return s < WO_COUNT ? k_sports[s].n : 0; }
const wo_sub_t* workout_sub(wo_sport_t s, int i)
{
    if (s >= WO_COUNT || i < 0 || i >= k_sports[s].n) return NULL;
    return &k_sports[s].subs[i];
}
bool workout_sport_has_steps(wo_sport_t s) { return s == WO_WALKING || s == WO_RUNNING; }

/* ── Algılayıcı tablosu ── (eşikler ve kaynakları workout_detect_tick'te) */
static const wo_det_info_t k_det[WO_DET_COUNT] = {
    {"walk",  "Walking",        "Walking",         "walking", "steps/min",   WO_WALKING, 0, false, true,  false},
    {"run",   "Running",        "Running",         "running", "steps/min",   WO_RUNNING, 0, false, true,  false},
    {"row",   "Rowing (beta)",  "Rowing? (beta)",  "rowing",  "strokes/min", WO_ROWING,  0, true,  true,  false},   /* 2026-12-09: varsayılan açık */
    /* 2026-12-07: DADA (workout_dada.cpp). Alt tür 0 = "Driver" (16010); bilek sürücüyü yolcudan ayıramaz (plan §8),
     * kullanıcı öneride / oturumda değiştirebilir. Sessiz: sürerken ekran uyandırılmaz, titreşim yok. */
    {"drive", "Driving (beta)", "Driving? (beta)", "driving", "",            WO_DRIVING, 0, true,  true,  true },   /* 2026-12-09: varsayılan açık */
};
const wo_det_info_t* workout_detector(int d) { return d >= 0 && d < WO_DET_COUNT ? &k_det[d] : NULL; }

/* Yürüyüş: Tudor-Locke 100 / 130 adım/dk eşikleri → Compendium yürüyüş kodları */
static float walking_met(uint16_t cad) { return cad >= 130 ? 5.5f : (cad >= 100 ? 4.8f : 3.5f); }

static struct {
    bool active, paused; uint8_t sport, sub; uint32_t start_t;
    int64_t seg_us;          /* son başlatma / devam anı */
    uint64_t acc_us;         /* önceki bölümlerin toplamı */
    uint32_t steps0;         /* oturum başındaki APEX sayacı */
    uint32_t steps_pause;    /* duraklamadaki adımlar (sayılmaz) */
    uint32_t p_steps0;
    float kcal;              /* biriken (yürüyüşte dakika dakika) */
    int64_t last_kcal_us; uint32_t last_kcal_steps;
    uint16_t cadence;
    uint8_t goal; uint16_t goal_val; bool goal_done;
    bool auto_started;
} s;

static uint32_t apex_steps(void) { uint32_t v = 0; icm42670_get_steps(&v); return v; }

bool workout_profile_get(wo_profile_t* p)
{
    memset(p, 0, sizeof *p);
    nvs_handle_t h;
    if (nvs_open("profile", NVS_READONLY, &h) != ESP_OK) return false;
    nvs_get_u16(h, "kg10", &p->kg10); nvs_get_u16(h, "cm", &p->cm); nvs_get_u8(h, "age", &p->age); nvs_get_u8(h, "sex", &p->sex);
    nvs_close(h);
    return p->kg10 >= 200;   /* ≥ 20 kg */
}

void workout_profile_set(const wo_profile_t* p)
{
    nvs_handle_t h;
    if (nvs_open("profile", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u16(h, "kg10", p->kg10); nvs_set_u16(h, "cm", p->cm); nvs_set_u8(h, "age", p->age); nvs_set_u8(h, "sex", p->sex);
    nvs_commit(h); nvs_close(h);
    ESP_LOGI(TAG, "profil: %u.%u kg, %u cm, %u yas, cins %u", p->kg10 / 10, p->kg10 % 10, p->cm, p->age, p->sex);
}

/* Adım uzunluğu: boy × 0,415 (yaygın pedometre sezgisi; kaynağı DOĞRULANMADI, kişiye kalibrasyon yok → ölçülecek);
 * boy yoksa Sağlık'taki sabit 0,75 m. Koşuda adım daha uzun olduğundan mesafe az tahmin edilir. */
static float stride_m(void)
{
    wo_profile_t p; workout_profile_get(&p);
    return p.cm >= 100 ? p.cm * 0.415f / 100.0f : 0.75f;
}

/* ── ayarlar + son seçimler (NVS "wo_cfg", tek blob; yalnız değişince yazılır) ── */
#define CFG_VER  2   /* 2026-12-09: 1 → 2: varsayılanlar (otomatik, tüm algılayıcılar açık) her saatte bir kez uygulanır */
#define CFG_MAXS 16
typedef struct __attribute__((packed)) {
    uint8_t  ver, start_rem, auto_mode, end_rem;
    uint32_t det, det_known;          /* det_known: kaydedilirken var olan algılayıcılar (yenileri varsayılanını alır) */
    uint8_t  lru[CFG_MAXS];           /* spor dizini, 0xFF boş; en son kullanılan başta */
    uint8_t  sub[CFG_MAXS], goal[CFG_MAXS];
    uint16_t gval[CFG_MAXS];
} cfg_blob_t;
static cfg_blob_t s_cfg;
static bool       s_cfg_ok = false;

static uint32_t det_defaults(void)
{
    uint32_t m = 0;
    for (int d = 0; d < WO_DET_COUNT; d++) if (k_det[d].def_on) m |= 1u << d;
    return m;
}

static void cfg_load(void)
{
    if (s_cfg_ok) return;
    memset(&s_cfg, 0, sizeof s_cfg);
    memset(s_cfg.lru, 0xFF, sizeof s_cfg.lru);
    s_cfg.ver = CFG_VER; s_cfg.start_rem = 1; s_cfg.auto_mode = WO_AUTO_AUTO; s_cfg.end_rem = 1;   /* 2026-12-09 kullanıcı: otomatik varsayılan */
    s_cfg.det = det_defaults(); s_cfg.det_known = (1u << WO_DET_COUNT) - 1;
    nvs_handle_t h;
    if (nvs_open("wo_cfg", NVS_READONLY, &h) == ESP_OK) {
        cfg_blob_t b; size_t len = sizeof b;
        if (nvs_get_blob(h, "cfg", &b, &len) == ESP_OK && len == sizeof b && b.ver == CFG_VER) {
            const uint32_t all = (1u << WO_DET_COUNT) - 1, fresh = all & ~b.det_known;
            b.det = (b.det & b.det_known & all) | (det_defaults() & fresh);
            b.det_known = all;
            s_cfg = b;
        }
        nvs_close(h);
    }
    s_cfg_ok = true;
}

static void cfg_save(void)
{
    nvs_handle_t h;
    if (nvs_open("wo_cfg", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "cfg", &s_cfg, sizeof s_cfg); nvs_commit(h); nvs_close(h);
}

void workout_settings_get(wo_settings_t* o)
{
    cfg_load();
    o->start_rem = s_cfg.start_rem; o->auto_mode = s_cfg.auto_mode; o->end_rem = s_cfg.end_rem; o->det = s_cfg.det;
}

void workout_settings_set(const wo_settings_t* in)
{
    cfg_load();
    if (s_cfg.start_rem == in->start_rem && s_cfg.auto_mode == in->auto_mode && s_cfg.end_rem == in->end_rem &&
        s_cfg.det == in->det) return;
    s_cfg.start_rem = in->start_rem ? 1 : 0; s_cfg.auto_mode = in->auto_mode <= (uint8_t)WO_AUTO_OFF ? in->auto_mode : (uint8_t)WO_AUTO_ASK;
    s_cfg.end_rem = in->end_rem ? 1 : 0; s_cfg.det = in->det & ((1u << WO_DET_COUNT) - 1);
    cfg_save();
    ESP_LOGI(TAG, "ayar: hatirlat %u, oto %u, bitis %u, algilayici 0x%lx", s_cfg.start_rem, s_cfg.auto_mode,
             s_cfg.end_rem, (unsigned long)s_cfg.det);
}

void workout_sport_order(uint8_t* out)
{
    cfg_load();
    static const uint8_t def[WO_COUNT] = { WO_WALKING, WO_RUNNING, WO_CYCLING, WO_ROWING, WO_WORKOUT, WO_FISHING, WO_DRIVING };
    bool used[WO_COUNT] = {}; int n = 0;
    for (int i = 0; i < CFG_MAXS && n < WO_COUNT; i++) {
        const uint8_t v = s_cfg.lru[i];
        if (v < WO_COUNT && !used[v]) { used[v] = true; out[n++] = v; }
    }
    for (int i = 0; i < WO_COUNT && n < WO_COUNT; i++) if (!used[def[i]]) { used[def[i]] = true; out[n++] = def[i]; }
}

void workout_last_choice(wo_sport_t sp, int* sub, uint8_t* goal, uint16_t* val)
{
    cfg_load();
    if (sp >= WO_COUNT) { *sub = 0; *goal = 0; *val = 0; return; }
    *sub = s_cfg.sub[sp] < k_sports[sp].n ? s_cfg.sub[sp] : 0;
    *goal = s_cfg.goal[sp] < WO_GOAL_COUNT ? s_cfg.goal[sp] : 0;
    *val = s_cfg.gval[sp];
}

void workout_remember_choice(wo_sport_t sp, int sub, uint8_t goal, uint16_t val)
{
    cfg_load();
    if (sp >= WO_COUNT) return;
    const cfg_blob_t before = s_cfg;
    /* en başa al */
    uint8_t nl[CFG_MAXS]; memset(nl, 0xFF, sizeof nl); int n = 0;
    nl[n++] = (uint8_t)sp;
    for (int i = 0; i < CFG_MAXS && n < CFG_MAXS; i++) if (s_cfg.lru[i] != (uint8_t)sp && s_cfg.lru[i] < WO_COUNT) nl[n++] = s_cfg.lru[i];
    memcpy(s_cfg.lru, nl, sizeof nl);
    s_cfg.sub[sp] = (uint8_t)sub;
    s_cfg.goal[sp] = goal;
    if (goal != WO_GOAL_OPEN) s_cfg.gval[sp] = val;
    if (memcmp(&before, &s_cfg, sizeof s_cfg) != 0) cfg_save();
}

/* ── oturum ── */
static float cur_met(void) { return s.sport == WO_WALKING ? walking_met(s.cadence) : k_sports[s.sport].subs[s.sub].met; }

/* Kaloriyi şimdiye kadar biriktir (aktif bölüm). Yürüyüşte tempo dakika dakika değiştiği için parça parça. */
static void accrue(int64_t now)
{
    if (!s.active || s.paused) { s.last_kcal_us = now; s.last_kcal_steps = apex_steps(); return; }
    wo_profile_t pr; const bool hp = workout_profile_get(&pr);
    const uint32_t st = apex_steps();
    const double dt_h = (now - s.last_kcal_us) / 3.6e9;
    if (dt_h <= 0) return;
    if (workout_sport_has_steps((wo_sport_t)s.sport)) {
        const double dt_min = dt_h * 60.0;
        if (dt_min < 0.25) return;                       /* tempo en az 15 sn'lik pencereden */
        s.cadence = (uint16_t)((st - s.last_kcal_steps) / dt_min);
    }
    if (hp) s.kcal += (float)(cur_met() * (pr.kg10 / 10.0) * dt_h);
    s.last_kcal_us = now; s.last_kcal_steps = st;
}

bool workout_start(wo_sport_t sp, int sub)
{
    if (sp >= WO_COUNT || sub < 0 || sub >= k_sports[sp].n) return false;
    if (s.active) return false;
    memset(&s, 0, sizeof s);
    s.active = true; s.sport = (uint8_t)sp; s.sub = (uint8_t)sub;
    const time_t t = time(NULL); s.start_t = t > 1700000000 ? (uint32_t)t : 0;
    s.seg_us = s.last_kcal_us = esp_timer_get_time();
    s.steps0 = s.last_kcal_steps = apex_steps();
    ESP_LOGI(TAG, "basladi: %s / %s", k_sports[sp].name, k_sports[sp].subs[sub].name);
    if (sp == WO_ROWING) workout_counter_start(true);                      /* ergometre ve suda: aynı kol hareketi */
    else if (sp == WO_WORKOUT && sub <= 1) workout_counter_start(false);   /* kuvvet: tekrar sayımı */
    workout_detect_row_enable(false);                                     /* oturum açıkken kürek algılayıcı durur */
    return true;
}

bool workout_start_backdated(wo_sport_t sp, int sub, uint32_t back_s, uint32_t back_steps)
{
    if (!workout_start(sp, sub)) return false;
    s.acc_us = (uint64_t)back_s * 1000000ULL;
    if (s.start_t) s.start_t -= back_s;
    s.steps0 -= back_steps;
    s.last_kcal_us -= (int64_t)back_s * 1000000LL;     /* geriye dönük kalori de hesaplansın */
    s.last_kcal_steps -= back_steps;
    return true;
}

void workout_set_goal(uint8_t goal, uint16_t val)
{
    if (!s.active) return;
    s.goal = goal < WO_GOAL_COUNT ? goal : 0; s.goal_val = val; s.goal_done = false;
    if (s.goal == WO_GOAL_OPEN || !val) { s.goal = WO_GOAL_OPEN; s.goal_val = 0; }
}

void workout_mark_auto(void) { if (s.active) s.auto_started = true; }

void workout_pause(bool pause)
{
    if (!s.active || pause == s.paused) return;
    const int64_t now = esp_timer_get_time();
    accrue(now);
    if (pause) { s.acc_us += (uint64_t)(now - s.seg_us); s.p_steps0 = apex_steps(); }
    else { s.seg_us = now; s.steps_pause += apex_steps() - s.p_steps0; s.last_kcal_us = now; s.last_kcal_steps = apex_steps(); }
    s.paused = pause;
}

static uint16_t goal_pm(uint8_t goal, uint16_t val, uint32_t el_s, float kcal, uint32_t dist_m)
{
    if (!val) return 0;
    uint32_t pm = 0;
    if (goal == WO_GOAL_TIME) pm = el_s * 1000u / (val * 60u);
    else if (goal == WO_GOAL_KCAL) pm = kcal > 0 ? (uint32_t)(kcal * 1000.0f / val) : 0;
    else if (goal == WO_GOAL_DIST) pm = dist_m * 100u / val;          /* val: 10 m */
    return (uint16_t)(pm > 9999 ? 9999 : pm);
}

void workout_live(wo_live_t* o)
{
    memset(o, 0, sizeof *o);
    if (!s.active) return;
    const int64_t now = esp_timer_get_time();
    accrue(now);
    wo_profile_t pr;
    o->active = true; o->paused = s.paused; o->sport = s.sport; o->sub = s.sub; o->start_t = s.start_t;
    o->elapsed_s = (uint32_t)((s.acc_us + (s.paused ? 0 : (uint64_t)(now - s.seg_us))) / 1000000ULL);
    const uint32_t cur = s.paused ? s.p_steps0 : apex_steps();
    o->steps = cur - s.steps0 - s.steps_pause;
    o->cadence = s.cadence;
    o->kcal = workout_profile_get(&pr) ? s.kcal : -1.0f;
    o->reps = workout_counter_count(); o->rate = workout_counter_rate();
    o->dist_m = workout_sport_has_steps((wo_sport_t)s.sport) ? (uint32_t)(o->steps * stride_m() + 0.5f) : 0;
    o->goal = s.goal; o->goal_val = s.goal_val;
    o->goal_pm = goal_pm(s.goal, s.goal_val, o->elapsed_s, o->kcal, o->dist_m);
    o->auto_started = s.auto_started;
}

/* ── geçmiş (NVS "workout"/"hist2", 20 kayıt) ── */
#define HIST_N 20
typedef struct __attribute__((packed)) { uint32_t start_t, dur_s, steps; uint16_t kcal10; uint8_t sport, sub; } wo_rec_v1_t;

static int hist_load(nvs_handle_t h, wo_rec_t* buf)
{
    size_t len = sizeof(wo_rec_t) * HIST_N;
    if (nvs_get_blob(h, "hist2", buf, &len) == ESP_OK) return (int)(len / sizeof(wo_rec_t));
    /* v1'den taşı (yalnız okuma; ilk yazmada hist2 oluşur) */
    wo_rec_v1_t o[HIST_N]; len = sizeof o;
    if (nvs_get_blob(h, "hist", o, &len) != ESP_OK) return 0;
    const int n = (int)(len / sizeof(wo_rec_v1_t));
    for (int i = 0; i < n; i++) {
        memset(&buf[i], 0, sizeof buf[i]);
        buf[i].start_t = o[i].start_t; buf[i].dur_s = o[i].dur_s; buf[i].steps = o[i].steps;
        buf[i].kcal10 = o[i].kcal10; buf[i].sport = o[i].sport; buf[i].sub = o[i].sub;
    }
    return n;
}

int workout_history(wo_rec_t* out, int max)
{
    nvs_handle_t h; wo_rec_t buf[HIST_N];
    if (nvs_open("workout", NVS_READONLY, &h) != ESP_OK) return 0;
    const int n = hist_load(h, buf);
    nvs_close(h);
    int k = 0;
    for (int i = n - 1; i >= 0 && k < max; i--) out[k++] = buf[i];
    return k;
}

/* 2026-12-10: tek kaydı sil (başlangıç zamanıyla; sahte otomatik kayıtlar için). Dönüş: silindi mi. */
bool workout_history_delete(uint32_t start_t)
{
    nvs_handle_t h; wo_rec_t buf[HIST_N];
    if (nvs_open("workout", NVS_READWRITE, &h) != ESP_OK) return false;
    int n = hist_load(h, buf), k = 0;
    for (int i = 0; i < n; i++) if (buf[i].start_t != start_t) buf[k++] = buf[i];
    const bool sil = k != n;
    if (sil) { nvs_set_blob(h, "hist2", buf, sizeof(wo_rec_t) * k); nvs_commit(h); }
    nvs_close(h);
    return sil;
}

uint32_t workout_rec_dist_m(const wo_rec_t* r)
{
    return workout_sport_has_steps((wo_sport_t)r->sport) ? (uint32_t)(r->steps * stride_m() + 0.5f) : 0;
}

bool workout_end(wo_live_t* sum)
{
    if (!s.active) return false;
    workout_live(sum);
    s.active = false;
    workout_counter_stop();
    wo_rec_t r = {};
    r.start_t = sum->start_t; r.dur_s = sum->elapsed_s; r.steps = sum->steps;
    r.kcal10 = (uint16_t)(sum->kcal < 0 ? 0xFFFF : (sum->kcal * 10 > 65000 ? 65000 : sum->kcal * 10));
    r.sport = sum->sport; r.sub = sum->sub;
    r.reps = (uint16_t)(sum->reps > 65535 ? 65535 : sum->reps);
    r.goal = sum->goal; r.flags = sum->auto_started ? WO_REC_F_AUTO : 0;
    nvs_handle_t h; wo_rec_t buf[HIST_N];
    if (nvs_open("workout", NVS_READWRITE, &h) != ESP_OK) return true;
    int n = hist_load(h, buf);
    if (n >= HIST_N) { memmove(buf, buf + 1, sizeof(wo_rec_t) * (HIST_N - 1)); n = HIST_N - 1; }
    buf[n++] = r;
    nvs_set_blob(h, "hist2", buf, sizeof(wo_rec_t) * n); nvs_commit(h); nvs_close(h);
    ESP_LOGI(TAG, "bitti: %s %lu sn, %lu adim, kcal %.1f%s", k_sports[r.sport].name, (unsigned long)r.dur_s,
             (unsigned long)r.steps, (double)sum->kcal, sum->auto_started ? " (otomatik)" : "");
    return true;
}

void workout_discard(void)
{
    if (!s.active) return;
    s.active = false;
    workout_counter_stop();
    ESP_LOGI(TAG, "iptal (kaydedilmedi): %s", k_sports[s.sport].name);
}

/* ═══ Otomatik algılama (spor-modu-plani §9) ═══════════════════════════════════════════════════════════════════
 * Güç görevinden 10 sn'de bir. Ekran kapalıyken de çalışır → yalnız RAM okumaları (I²C yok; adım: sensor_service'in
 * mevcut 1 sn'lik APEX okumasının önbelleği). Ek iş: 18 elemanlı halka + birkaç karşılaştırma (< 20 µs @ 40 MHz,
 * ~0,03 µA). Eski kod her 10 sn'de I²C ile APEX sayacını okuyordu; bu kalktı.
 *
 *  Yürüyüş: son 3 dk'da ≥ 300 adım (= birleşik tempo ≥ 100 adım/dk). Tudor-Locke ve ark. 2019, IJBNPA 16:8
 *           (CADENCE-Adults, Tablo 3: 100 adım/dk duyarlılık %86, özgüllük %89,6); duraklamalar birleşik tempoyla
 *           birleştirilir (Gbadamosi 2022, Sensors 22:1720). 3 dk ürün kararı (2018 PAGAC asgari süreyi kaldırdı).
 *  Koşu:    son 3 dk'da ≥ 420 adım (= birleşik tempo ≥ 140 adım/dk). Chase, Aguiar, Moore, Chipkin, Staudenmayer,
 *           Tudor-Locke, Ducharme 2023, Hum Mov Sci 90:103117, doi:10.1016/j.humov.2023.103117: yürüme-koşma geçişi
 *           134 / 139 / 141 adım/dk eşikleri %92,9 doğruluk; 140 adım/dk %91,1; önerilen sezgisel aralık 135-140.
 *           Aralığın üst ucu (140) seçildi: tempolu yürüyüşü koşu sanmamak için. Laboratuvar (koşu bandı, 28 kişi)
 *           → serbest yaşamda doğrulanacak. Koşuya geçen yürüyüşte yanlış "Walking" sorusunu önlemek için son 1 dk
 *           ≥ 135 adım/dk iken yürüyüş önerisi en çok 1 dk ertelenir (bizim, kaynaksız).
 *  Kürek:   DENEYSEL, workout_detect.cpp (12 × 10 sn art arda periyodik pencere, 14-50 çekiş/dk) + son 2 dk'da
 *           < 24 adım (bizim, ölçülecek: oturarak yapılır).
 *  Sürüş:   BETA, workout_dada.cpp (DADA, Strączkiewicz 2016; kapılı 50 Hz patlama, 4/5 karar; eşikler
 *           docs/arastirma/dada-dogrulama-2026-12-07.md). Sürüş bölümü başına bir kez sorar; öneri sessiz (quiet).
 *           Algılayıcı yalnız oturum yokken ya da açık oturum Driving iken çalışır (bitişi algılamak için).
 *  Bisiklet / balık / kuvvet: yalnız elle (doğrulanmış bilek-yalnız yöntem yok). Yeni algılayıcı k_det + check_*().
 *  Bitiş:   yürüyüş / koşuda son 3 dk < 10 adım; kürekte çekiş sayacı 2 dk boyunca periyot bulamadı (RecoFit
 *           sayacının özilişki testi); sürüşte DADA "sürüş" durumu bitti (3 negatif patlama ya da adım). Yalnız oturumda etkinlik görüldükten sonra bir kez sorar (Apple: End Workout
 *           Reminder). Eşikler ürün kararı, ölçülecek.
 * ═════════════════════════════════════════════════════════════════════════════════════════════════════════════ */
#define RING_N        18                   /* 18 × 10 sn = 3 dk */
#define RING_2MIN     12
#define RING_1MIN     6
#define WALK_STEPS_3M 300                  /* 3 dk × 100 adım/dk (Tudor-Locke 2019) */
#define RUN_STEPS_3M  420                  /* 3 dk × 140 adım/dk (Chase 2023) */
#define RUN_HINT_1M   135                  /* Chase 2023 aralığının alt ucu */
#define ROW_WINDOWS   12                   /* 2 dk (bizim) */
#define ROW_MAX_STEPS 24                   /* 2 dk'da (bizim, ölçülecek) */
#define END_IDLE_3M   10                   /* 3 dk'da < 10 adım = durdu (bizim) */
#define END_ACTIVE_3M 100                  /* oturumda etkinlik görüldü */
#define SNOOZE_US     (30LL * 60 * 1000000)
/* 2026-12-10 kullanıcı: "çoklu spor, araç sürme iyice bozuldu" (araç sürerken sahte koşu). Toplam adım tek başına
 * yetmiyordu: sayaç sıçraması ya da kısa adım patlamaları 3 dk toplamını doldurabiliyordu. Sürekli yürüme / koşu
 * şartı: 10 sn'lik 17 dilimin en az CONT_MIN'inde tempo eşiği (yürüme ≥ 8 adım/10 sn ≈ 48/dk "hareket halinde",
 * koşu ≥ 18 adım/10 sn ≈ 108/dk). Serbest yaşamda yürüme bölümleri kısa duraklamalarla bölünür (Gbadamosi 2022);
 * 17'de 13 (~%75) bu duraklamalara pay bırakır. Eşikler BİZİM, ölçülecek.
 * Araç: son pozitif DADA patlamasından VEH_HOLD_US içinde ya da sürüş durumunda yürüme / koşu önerilmez (yol
 * sarsıntısı APEX'e adım saydırabilir; Hemminki 2013 araç bölümünü yürümeden önce ayırır). */
#define CONT_MIN      13
#define WALK_SLOT_MIN 8
#define RUN_SLOT_MIN  18
#define VEH_HOLD_US   (3LL * 60 * 1000000)

static uint32_t s_ring[RING_N]; static int s_ring_n = 0, s_ring_i = 0;
static int64_t  s_snooze_until = 0, s_end_snooze_until = 0;
static int      s_walk_defer = 0;
static bool     s_end_armed = false;
static uint8_t  s_row_idle = 0;
static uint32_t s_drive_ep_asked = 0;      /* sorulan son sürüş bölümü (DADA episode) */

uint32_t workout_detect_steps_now(void) { return sensor_service_get_steps(); }
void workout_detect_snooze(void) { s_snooze_until = esp_timer_get_time() + SNOOZE_US; }
void workout_detect_end_snooze(void)
{
    s_end_armed = false; s_row_idle = 0;
    s_end_snooze_until = esp_timer_get_time() + 5LL * 60 * 1000000;   /* en az 5 dk sorma */
}

static uint32_t ring_ago(int ticks) { return s_ring[(s_ring_i + RING_N - 1 - ticks) % RING_N]; }   /* ticks tur önce */

/* son 3 dk'nın 10 sn'lik dilimlerinden kaçında en az 'min' adım var (17 dilim) */
static int active_slots(uint32_t min)
{
    int n = 0;
    for (int k = 0; k < RING_N - 1; k++) if (ring_ago(k) - ring_ago(k + 1) >= min) n++;
    return n;
}

/* araç titreşimi yakın zamanda görüldü ya da sürüş sürüyor: yürüme / koşu önerme */
static bool in_vehicle(int64_t now)
{
    const int64_t lp = workout_dada_last_pos_us();
    return workout_dada_driving(NULL, NULL) || (lp && now - lp < VEH_HOLD_US);
}

static void ev_fill(wo_det_ev_t* ev, uint8_t kind, int det, int64_t onset_us, uint32_t onset_steps, uint16_t metric)
{
    memset(ev, 0, sizeof *ev);
    ev->kind = kind; ev->det = (uint8_t)det;
    ev->sport = k_det[det].sport; ev->sub = k_det[det].sub;
    ev->onset_us = onset_us; ev->onset_steps = onset_steps; ev->metric = metric;
}

/* Başlangıç algılayıcıları: true = olay. */
static bool check_run(wo_det_ev_t* ev, int64_t now, uint32_t st)
{
    if (s_ring_n < RING_N) return false;
    const uint32_t d3 = st - ring_ago(RING_N - 1);
    if (d3 < RUN_STEPS_3M) return false;
    if (active_slots(RUN_SLOT_MIN) < CONT_MIN || in_vehicle(now)) return false;
    ev_fill(ev, WD_START, WO_DET_RUN, now - 180LL * 1000000, ring_ago(RING_N - 1), (uint16_t)(d3 / 3));
    return true;
}

static bool check_walk(wo_det_ev_t* ev, int64_t now, uint32_t st)
{
    if (s_ring_n < RING_N) return false;
    const uint32_t d3 = st - ring_ago(RING_N - 1);
    if (d3 < WALK_STEPS_3M) { s_walk_defer = 0; return false; }
    if (active_slots(WALK_SLOT_MIN) < CONT_MIN || in_vehicle(now)) return false;
    const uint32_t d1 = st - ring_ago(RING_1MIN);
    if ((s_cfg.det & (1u << WO_DET_RUN)) && d1 >= RUN_HINT_1M && s_walk_defer < RING_1MIN) { s_walk_defer++; return false; }
    s_walk_defer = 0;
    ev_fill(ev, WD_START, WO_DET_WALK, now - 180LL * 1000000, ring_ago(RING_N - 1), (uint16_t)(d3 / 3));
    return true;
}

static bool check_row(wo_det_ev_t* ev, int64_t now, uint32_t st)
{
    uint8_t consec = 0; uint16_t spm = 0; uint32_t age = 0;
    if (!workout_detect_row_get(&consec, &spm, NULL, &age)) return false;
    if (consec < ROW_WINDOWS || age > 25 || s_ring_n < RING_2MIN + 1) return false;
    if (st - ring_ago(RING_2MIN) >= ROW_MAX_STEPS) return false;
    ev_fill(ev, WD_START, WO_DET_ROW, now - 120LL * 1000000, st, spm);
    return true;
}

/* Sürüş: DADA "sürüş" durumu (workout_dada.cpp). Bölüm başına bir kez: sürerken yeniden sorulmaz (dikkat dağıtmasın). */
static bool check_drive(wo_det_ev_t* ev, int64_t now, uint32_t st)
{
    (void)now;
    uint32_t ep = 0; int64_t onset = 0;
    if (!workout_dada_driving(&ep, &onset) || ep == s_drive_ep_asked) return false;
    s_drive_ep_asked = ep;
    ev_fill(ev, WD_START, WO_DET_DRIVE, onset, st, 0);
    return true;
}

typedef bool (*det_check_fn)(wo_det_ev_t*, int64_t, uint32_t);
static const det_check_fn k_check[WO_DET_COUNT] = { check_walk, check_run, check_row, check_drive };
static const int k_check_order[WO_DET_COUNT] = { WO_DET_RUN, WO_DET_WALK, WO_DET_ROW, WO_DET_DRIVE };   /* koşu yürüyüşten önce */

bool workout_detect_tick(wo_det_ev_t* ev)
{
    cfg_load();
    memset(ev, 0, sizeof *ev);
    const int64_t now = esp_timer_get_time();
    const uint32_t st = sensor_service_get_steps();
    /* 2026-12-10: 10 sn'de > 60 adım (360/dk) insan için olanaksız → birikmiş sayaç sıçraması (derin uyku / yeniden
     * başlama sonrası IMU'nun saydığı adımlar tek seferde geldi; 27:8c'de sahte 65 dk "koşu"). Halka sıfırlanır. */
    if (s_ring_n > 0) {
        const uint32_t onceki = s_ring[(s_ring_i + RING_N - 1) % RING_N];
        if (st > onceki + 60 || st < onceki) { ESP_LOGW(TAG, "adim sicramasi %lu -> %lu: halka sifirlandi", (unsigned long)onceki, (unsigned long)st); s_ring_n = 0; s_ring_i = 0; }
    }
    s_ring[s_ring_i] = st; s_ring_i = (s_ring_i + 1) % RING_N; if (s_ring_n < RING_N) s_ring_n++;

    workout_detect_row_enable(!s.active && s_cfg.auto_mode != WO_AUTO_OFF && (s_cfg.det & (1u << WO_DET_ROW)));
    /* DADA: oturum yokken (başlangıç) ya da açık oturum Driving iken (bitiş). Ayar kapalıysa hiç çalışmaz (güç). */
    workout_dada_enable(s_cfg.auto_mode != WO_AUTO_OFF && (s_cfg.det & (1u << WO_DET_DRIVE)) &&
                        (!s.active || s.sport == WO_DRIVING));

    if (s.active) {
        /* hedef: salt okunur yaklaşık değer; UI görevinde workout_live ile doğrulanır */
        if (s.goal != WO_GOAL_OPEN && !s.goal_done && !s.paused) {
            const uint32_t el = (uint32_t)((s.acc_us + (uint64_t)(now - s.seg_us)) / 1000000ULL);
            float kcal = s.kcal;
            if (s.goal == WO_GOAL_KCAL) {
                wo_profile_t pr;
                if (workout_profile_get(&pr)) kcal += (float)(cur_met() * (pr.kg10 / 10.0) * ((now - s.last_kcal_us) / 3.6e9));
                else kcal = -1;
            }
            uint32_t dist = 0;
            if (s.goal == WO_GOAL_DIST) dist = (uint32_t)((apex_steps() - s.steps0 - s.steps_pause) * stride_m());   /* yalnız mesafe hedefinde I²C */
            if (goal_pm(s.goal, s.goal_val, el, kcal, dist) >= 1000) {
                s.goal_done = true;
                ev->kind = WD_GOAL; ev->sport = s.sport; ev->sub = s.sub;
                return true;
            }
        }
        if (s.paused || !s_cfg.end_rem) return false;
        if (workout_sport_has_steps((wo_sport_t)s.sport)) {
            if (s_ring_n < RING_N) return false;
            const uint32_t d3 = st - ring_ago(RING_N - 1);
            if (d3 >= END_ACTIVE_3M) s_end_armed = true;
            if (s_end_armed && d3 < END_IDLE_3M && now >= s_end_snooze_until) {
                s_end_armed = false;
                ev_fill(ev, WD_END, s.sport == WO_RUNNING ? WO_DET_RUN : WO_DET_WALK, now, st, 0);
                ev->sport = s.sport; ev->sub = s.sub;
                return true;
            }
        } else if (s.sport == WO_ROWING) {
            if (workout_counter_rate()) { s_row_idle = 0; s_end_armed = true; }
            else if (s_row_idle < 255) s_row_idle++;
            if (s_end_armed && s_row_idle >= ROW_WINDOWS && now >= s_end_snooze_until) {
                s_end_armed = false; s_row_idle = 0;
                ev_fill(ev, WD_END, WO_DET_ROW, now, st, 0);
                ev->sport = s.sport; ev->sub = s.sub;
                return true;
            }
        } else if (s.sport == WO_DRIVING) {
            /* DADA bu oturumda "sürüş" dedikten sonra durum bittiyse sor (algılayıcı kapalıysa hiç kurulmaz) */
            if (workout_dada_driving(NULL, NULL)) s_end_armed = true;
            else if (s_end_armed && now >= s_end_snooze_until) {
                s_end_armed = false;
                ev_fill(ev, WD_END, WO_DET_DRIVE, now, st, 0);
                ev->sport = s.sport; ev->sub = s.sub;
                return true;
            }
        }
        return false;
    }
    s_end_armed = false; s_row_idle = 0;
    if (s_cfg.auto_mode == WO_AUTO_OFF || now < s_snooze_until) return false;
    for (int k = 0; k < WO_DET_COUNT; k++) {
        const int d = k_check_order[k];
        if (!(s_cfg.det & (1u << d))) continue;
        if (k_check[d](ev, now, st)) {
            s_snooze_until = now + SNOOZE_US;   /* bir kez sor; cevap yoksa 30 dk sonra yeniden */
            ESP_LOGI(TAG, "algilandi: %s (%u %s)", k_det[d].key, ev->metric, k_det[d].unit);
            return true;
        }
    }
    return false;
}

void workout_detect_fake(wo_det_ev_t* ev, wo_det_kind_t kind, int det)
{
    if (kind == WD_END && s.active)   /* bitiş: açık oturumun algılayıcısı */
        det = s.sport == WO_RUNNING ? WO_DET_RUN : (s.sport == WO_ROWING ? WO_DET_ROW :
              (s.sport == WO_DRIVING ? WO_DET_DRIVE : WO_DET_WALK));
    if (det < 0 || det >= WO_DET_COUNT) det = WO_DET_WALK;
    const int64_t now = esp_timer_get_time();
    const uint32_t st = sensor_service_get_steps();
    const uint16_t m = det == WO_DET_WALK ? 104 : (det == WO_DET_RUN ? 150 : (det == WO_DET_ROW ? 24 : 0));
    const uint32_t back = (det == WO_DET_WALK || det == WO_DET_RUN) ? (uint32_t)m * 3 : 0;
    /* geriye dönük başlangıç: sürüşte 4/5 kararıyla beklenen gecikme ≈ 6,5 dk (390 sn; 2026-12-07, önce 2/3 → 220) */
    const int64_t back_s = det == WO_DET_ROW ? 120 : (det == WO_DET_DRIVE ? 390 : 180);
    ev_fill(ev, (uint8_t)kind, det, now - back_s * 1000000LL, st - back, m);
    if (kind != WD_START && s.active) { ev->sport = s.sport; ev->sub = s.sub; }
}

void workout_detect_status(char* out, size_t n)
{
    cfg_load();
    uint8_t consec = 0, r100 = 0; uint16_t spm = 0; uint32_t age = 0;
    const bool fed = workout_detect_row_get(&consec, &spm, &r100, &age);
    const uint32_t st = sensor_service_get_steps();
    const uint32_t d3 = s_ring_n >= RING_N ? st - ring_ago(RING_N - 1) : 0;
    const int64_t sn = s_snooze_until - esp_timer_get_time();
    snprintf(out, n, "oto %s, hatirlat %u, bitis %u, algilayici walk %u run %u row %u drive %u | 3dk %lu adim (halka %d/%d, surekli y%d/k%d) | "
             "kurek %s ardisik %u, %u cekis/dk, r %.2f, %lu sn once | erteleme %lld sn | bitis hazir %u",
             s_cfg.auto_mode == WO_AUTO_ASK ? "sor" : (s_cfg.auto_mode == WO_AUTO_AUTO ? "otomatik" : "kapali"),
             s_cfg.start_rem, s_cfg.end_rem, (unsigned)(s_cfg.det & 1), (unsigned)((s_cfg.det >> 1) & 1),
             (unsigned)((s_cfg.det >> 2) & 1), (unsigned)((s_cfg.det >> 3) & 1), (unsigned long)d3, s_ring_n, RING_N,
             s_ring_n >= RING_N ? active_slots(WALK_SLOT_MIN) : 0, s_ring_n >= RING_N ? active_slots(RUN_SLOT_MIN) : 0, fed ? "veri var" : "veri YOK",
             consec, spm, r100 / 100.0, (unsigned long)(age == 0xFFFFFFFFu ? 0 : age), (long long)(sn > 0 ? sn / 1000000 : 0),
             s_end_armed ? 1 : 0);
}
