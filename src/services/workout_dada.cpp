/**
 * @file workout_dada.cpp
 * @brief Araç sürüşü algılama "Driving (beta)" — DADA, düşük güçlü kapılı patlama sürümü (kullanıcı kararı 2026-12-07).
 *
 * Yöntem: Strączkiewicz ve ark. 2016, Physiol Meas 37(10):1757-1769 (PMC5360545); öznitelik dada_core.cpp.
 * Parametreler: docs/arastirma/dada-dogrulama-2026-12-07.md §3 (PhysioNet, Karas 2021, 32 kişi, çevrimdışı LOSO):
 *  - Kapı (§2c): son 60 sn'de adım yok VE hareket var (VM std > 10 mg). Adım: APEX pedometre (sensor_service önbelleği,
 *    I²C yok). Hareket: WOM eşiği (150 mg, bilek kaldırma) sürüş titreşimi için kaba olduğundan, uyku kaydının ZATEN
 *    okunan 25 Hz FIFO verisinde ivme büyüklüğünün std'si (her ~3 sn'lik okuma); 15 sn tutulur (bizim, ölçülecek).
 *  - Patlama: 50 Hz, LN mod, yalnız ivme, 10 sn (500 örnek, 512 FFT), 60 sn'de bir. "Sürüş" durumundayken kapıdan
 *    bağımsız sürer. Patlama pozitif: R > 0,031 VE rms(8-25 Hz) ≥ 2 mg (durgun saat tuzağı: beyaz gürültüde R ≈ 0,2).
 *  - Giriş: son 5 geçerli patlamanın 4'ü pozitif (2026-12-07 saha düzeltmesi; doğrulama §2b'deki 2/3 masa başında
 *    yanlış alarm verdi, aşağıda K_ON).
 *  - Çıkış (bizim seçim, simüle edilmedi; doküman §3 önerisi): art arda 3 negatif patlama (≈ 3 dk; kırmızı ışıkta
 *    motor rölantisi titreşim kapısının altına inebilir, tipik bekleme < 2 dk) YA DA son kararın üstünden ≥ 10 adım
 *    (APEX PED_CNT_TH = 10 art arda adım olmadan saymaz; araçtan inip yürümek ≤ 60 sn'de bitirir).
 *  - Beklenen (veri seti): gecikme ≈ 3,7 dk, kapsama ≈ 0,84, yürürken ≈ 0,08 yanlış alarm/sa.
 * EŞİKLER ActiGraph verisinden → saat verisiyle yeniden kalibre edilecek (`spor dada kayit on` + `spor dada dok`).
 *
 * IMU yaklaşımı (icm42670_burst_ln): ODR 50 Hz ve DMP ODR 50 Hz aynen kalır (APEX adım / serbest düşüş / eğim / WOM
 * kesintisiz). Yalnız güç modu LP → LN ve FIFO seyreltmesi 1/2 → 1/1 (25 → 50 Hz). FIFO'nun tek okuyucusu uyku kaydı
 * (sleep_log_tick); patlama boyunca örnekler burada 2'de 1 seyreltilip 25 Hz olarak geri verilir → düşme v2 adayı,
 * kürek ve uyku kaydı aynı hızı görür (LN modda gürültü biraz daha düşük; ENMO'ya etkisi ihmal edilebilir). FIFO 1 KB
 * (128 paket) 50 Hz'de 2,56 sn'de dolar → patlamada FIFO 1 sn'de bir okunur (sensör görevinin mevcut turunda; yeni
 * görev / zamanlayıcı yok).
 *
 * Güç (TAHMİN, ölçülmedi; guc-kurallari §1 değerleri, IMU akımı DS-000451'den DOĞRULANACAK — veri sayfasına erişilemedi):
 *  - LN ek akımı ≈ 0,18 mA (LN ivme ~0,2 mA tahmini − LP ~0,02 mA) × ~11 sn            ≈ 2,0 mA·s / patlama
 *  - FIFO'dan fazladan ~2,2 KB I²C (400 kHz, ~50 ms) + ~7 ek okuma, uyanık ~25 mA       ≈ 1,4 mA·s
 *  - FFT + aday arama ~0,1 M çevrim (~1-2 ms) × 25 mA                                   ≈ 0,05 mA·s
 *  → ~3,5 mA·s / patlama; 60 patlama/sa → kapı açık ya da sürüşte ≈ 58 µA. Kapı kapalıyken ≈ 0,3 µA (std hesabı).
 *  Günlük ortalama gerçek kapı açıklığına bağlı (workout_detect.h WO_DADA_EXTRA_UA = 15 µA varsayımı). Kapı tüm gün açık
 *  kalırsa (masa başı) ~58 µA > 50 µA → guc-kurallari §0 gereği varsayılan KAPALI, kullanıcı onayı gerekir.
 * Bellek: ~12 KB PSRAM (ham 3 KB + FFT 4 KB + tablolar ~5 KB), ilk açılışta; kayıt halkası açılınca +97 KB PSRAM.
 */
#include "workout_detect.h"
#include "dada_core.h"
#include "sensor_service.h"
#include "evlog.h"
#include "power_service.h"
#include "sleep_log.h"
#include "../drivers/imu/icm42670_driver.h"

#include <esp_heap_caps.h>
#include <nvs.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char* TAG = "DADA";

#define LSB_PER_G       4096.0f                 /* ±8 g (icm42670_driver ACCEL_CONFIG0) */
#define BB_TH           0.1f                    /* geniş bant şartı (titreme takibi 2026-12-07); saatte yeniden ayar */
/* 2026-12-07 saha: takılı değil / masada denetimi. 1 sn'lik pencerelerin en sakininde VM std < 1 mg → saat duruyor
 * (masada, klavye / dokunma darbeleri arasında sessiz anlar). IMU LN gürültüsü ~70-100 µg/√Hz × √25 Hz ≈ 0,35-0,5 mg
 * (dada-titreme §kurulum); araçta bilekte 16-25 Hz rms medyan 14 mg, 5. persentil 2,2 mg (aynı belge §1). Eşik BİZİM,
 * saat verisiyle ölçülecek (`spor dada dok` başlığındaki taban_mg). */
#define FLOOR_TH_G      0.001f
#define R_TH            0.031f                  /* doğrulama §3 (güç spektrumu, tek 10 sn pencere); saatte yeniden ayar */
#define RMS_TH_G        0.002f                  /* doğrulama §2a: 8-25 Hz rms < 2 mg → negatif (durgun saat) */
#define PERIOD_US       (60LL * 1000000)        /* patlama aralığı (§3) */
#define QUIET_US        (60LL * 1000000)        /* son 60 sn adım yok (§2c, T_sessiz = 60) */
#define MOTION_STD_G    0.010f                  /* hareket: VM std > 10 mg (§2c) */
#define MOTION_HOLD_US  (15LL * 1000000)        /* hareket kararının geçerlilik süresi (bizim, ölçülecek) */
#define SETTLE_N        25                      /* LN'e geçişten sonra atılan 0,5 sn (TDK: ilk ~20 ms veri hatalı; pay) */
#define BURST_TMO_US    (16LL * 1000000)        /* 500 + 25 örnek ≈ 10,5 sn; aşılırsa geçersiz */
#define FS_MIN          40.0f                   /* ölçülen FIFO hızı bu aralıkta değilse patlama geçersiz */
#define FS_MAX          60.0f                   /* (FDR yazımı tutmadıysa ~25 Hz görülür) */
/* 2026-12-07 saha: 2/3 ile masa başı / yatakta kısa "sürüş" bölümleri (09:47, 09:57 birkaç sn; ofis 10:42, ~12:00).
 * Karar 4/5'e çıkarıldı: tek bir negatif tolere edilir, yalıtılmış pozitifler yetmez. Gecikme: en erken karar ilk
 * pozitif patlamadan 3 dk sonra (2/3'te 1 dk) → doğrulamadaki ~3,7 dk medyan ≈ 6-7 dk'ya çıkar (sahadaki 4,4 dk →
 * ~6,5 dk). Öneri yine ilk pozitif patlamaya geri tarihlenir (kayıp süre yok). Simüle edilmedi, ölçülecek. */
#define K_ON            4                       /* 4/5 (2026-12-07 saha; önceki 2/3 doğrulama §2b) */
#define N_ON            5
#define NEG_END         3                       /* art arda 3 negatif → bitti (bizim seçim) */
#define END_STEPS       10                      /* (eski) son karardan beri ≥ 10 adım → bitti — 2026-12-10'dan beri kullanılmıyor */
/* 2026-12-10 kullanıcı: "aracım vitesli, saat sağ kolumda; sürüşü bitirdi sonra yeniden algıladı" (19:13 / 19:45 tek
 * sürüş üç kayda bölündü, kayıtlarda 14 ve 25 adım). Vites değiştirme bilek hareketi APEX'e dağınık adım saydırıyor;
 * "son karardan beri ≥ 10 adım" sürüşü bitiriyordu. Bitiş artık sürekli yürüme ister: 60 sn'lik pencerede
 * ≥ END_WALK_STEPS adım (araçtan inip yürümek ~100 adım/dk). Motor durunca 3 negatif patlama kuralı aynen. BİZİM. */
#define END_WALK_STEPS  30
#define HIST_STALE_US   (180LL * 1000000)       /* sürüş yokken 3 dk patlama olmadıysa geçmiş silinir */
#define HIST_MASK       ((1u << N_ON) - 1)
#define POLL_BURST_US   1000000                 /* patlamada FIFO okuma aralığı (1 KB @ 50 Hz = 2,56 sn) */
/* 2026-12-10 kullanıcı: "çoklu spor, araç sürme iyice bozuldu" (27:8c: masada 29 dk ve gece 23 dk otomatik "Driving").
 * Ortak nokta: uzun süre adım yok + bilek hareketi (klavye, yatak, el titremesi) → kapı saatlerce açık, er geç 4/5.
 * Ulaşım modu tanımada araç bölümü yürümeyle çevrilidir: yürü → dur → araç → dur → yürü (Hemminki, Nurmi, Tarkoma
 * 2013, SenSys "Accelerometer-based transportation mode detection on smartphones" §4: önce yürüme / durağan ayrımı,
 * araç yalnız yürümeyen bölümlerde aranır; Reddy ve ark. 2010, ACM TOSN 6(2):13: geçişler yürümeden geçer).
 * GİRİŞ kapısına "yakın zamanda yürüme" eklendi: son WALK_RECENT_US içinde ≥ WALK_BOUT_STEPS adımlık bir dakika.
 * Araca yürüyerek binilir; masada / yatakta saatlerce oturmak sürüş başlatamaz. Sürüş başladıktan sonra kapı yok
 * (uzun yol). Süreler BİZİM (yürü → otur → kalkış + 4/5 karar ≈ 7-8 dk < 15 dk), ölçülecek. Yan etki: masa başında
 * patlama hiç başlamaz → DADA'nın en pahalı durumu (kapı tüm gün açık, ~58 µA) ortadan kalkar. */
#define WALK_BOUT_STEPS 20                      /* 1 dk'da ≥ 20 adım = yürüme bölümü (bizim) */
#define WALK_RECENT_US  (15LL * 60 * 1000000)   /* yürümeden sonra sürüş girişine izin süresi (bizim) */
#define REC_N           32                      /* kayıt halkası: son 32 patlama (~97 KB PSRAM) */

typedef struct { int16_t xyz[DADA_N][3]; } raw_t;
typedef struct {
    uint32_t id, t;                    /* patlama no, duvar saati (sn; saat yoksa 0) */
    float    R, f, rms_mg, fs, vm, floor_mg;
    uint8_t  pos, drv, gate, valid;
    int16_t  xyz[DADA_N][3];
} rec_t;

/* tamponlar (PSRAM) */
static raw_t*            s_raw = NULL;
static dada_ws_t         s_ws;
static volatile int      s_alloc = 0;          /* 0 yok, 1 ayrılıyor, 2 hazır, -1 hata */
static SemaphoreHandle_t s_mx = NULL;          /* kayıt halkası */
static StaticSemaphore_t s_mx_buf;
static rec_t*            s_ring = NULL;
static uint32_t          s_ring_w = 0, s_ring_n = 0;

/* ayar / istek (diğer görevlerden) */
static volatile bool     s_on = false, s_force_req = false, s_rec = false;
/* 2026-12-07: patlama kaydı kalıcı (NVS "dada"/"rec"), beta süresince varsayılan AÇIK (saha kalibrasyonu: her patlamanın
 * özeti olay günlüğüne, ham verisi PSRAM halkasına). Halka ilk patlamadan önce ayrılır (~97 KB PSRAM). */
static int8_t            s_rec_cfg = -1;       /* -1 okunmadı, 0 kapalı, 1 açık */

/* patlama (sensör görevi) */
static bool     s_burst = false, s_b_bad = false, s_b_forced = false, s_b_gate = false;
/* 2026-12-07 saatte bulunan yanlış alarm: masada oyun oynarken 2 kez "sürüş" (rms 4-30 mg, f* hep ~10 Hz = bandın alt
 * ucu). Kol kalkıkken fizyolojik el titremesi (8-12 Hz) ve oyun/bildirim titreşim motoru bu banda düşüyor. Sürücü
 * araçta saate nadiren bakar → ölçüm yalnız ekran SCREEN_QUIET_US'dir kapalıyken; ölçüm sırasında ekran açılırsa
 * patlama geçersiz (karara girmez). */
#define SCREEN_QUIET_US (15LL * 1000000)
static int64_t  s_screen_us = 0;     /* ekranın son açık görüldüğü an */
static uint32_t s_n_screen = 0;      /* ekran açıldığı için geçersiz sayılan patlama */
/* 2026-12-07 saha (kullanıcı saati takarken, evlog SURUS): yanlış "sürüş" bölümlerinin ortak noktası adım yok + bilek
 * hareketi (yatak, masa, klavye, saati elleme). Biri saat masada USB'de şarj olurken. Bastırma kuralları (patlama hiç
 * başlamaz, geçmiş silinir; sayaçlar durum satırında):
 *  - harici besleme (USB / şarj / dolu): saat takılı değil → hiç ölçülmez; sürüşteyken takılırsa bölüm biter.
 *  - dinlenme mandalı (sleep_log_resting: uzun hareketsizlik / uyku, adım atılana kadar): yalnız GİRİŞİ engeller. */
static int64_t  s_skip_us = 0;       /* bastırma sayaçlarını dakikada bir artırmak için */
static uint32_t s_n_usb = 0, s_n_rest = 0, s_n_static = 0;
static int64_t  s_b_t0 = 0, s_b_tlast = 0, s_b_start_us = 0;
static int      s_b_n = 0, s_b_raw = 0, s_b_skip = 0;
static uint32_t s_par = 0;

/* kapı */
static int64_t  s_step_us = 0, s_motion_us = 0;
static uint32_t s_st_last = 0, s_st_dec = 0;
static int64_t  s_end_ref_us = 0;     /* bitiş yürüme penceresi başı */
static uint32_t s_end_ref_st = 0;
static int64_t  s_walk_us = 0, s_walk_ref_us = 0;     /* son yürüme bölümü; dakikalık pencere başı */
static uint32_t s_walk_ref_st = 0, s_n_nowalk = 0;
static int64_t  s_last_pos_us = 0;                    /* son pozitif patlama (yürüme / koşu algısını bastırmak için) */
static float    s_motion_mg = 0;

/* karar */
static uint8_t           s_hist = 0, s_hist_n = 0, s_neg_run = 0;
static int64_t           s_hist_t[N_ON] = {}, s_neg_t0 = 0;
static volatile bool     s_driving = false;
static volatile uint32_t s_episode = 0;
static volatile int64_t  s_onset_us = 0, s_end_us = 0;

/* istatistik (durum satırı; güç tahminini ölçümle güncellemek için) */
static uint32_t    s_n_burst = 0, s_n_valid = 0, s_n_pos = 0, s_n_fsbad = 0, s_n_err = 0;
static int64_t     s_on_t0 = 0, s_on_acc_us = 0, s_ln_acc_us = 0;
static dada_feat_t s_last = {};
static float       s_last_fs = 0;
static bool        s_last_pos = false, s_last_valid = false;
static int64_t     s_last_us = 0;

static bool ensure_ws(void)
{
    if (s_alloc == 2) return true;
    if (s_alloc != 0) return false;
    int expect = 0;
    if (!__atomic_compare_exchange_n(&s_alloc, &expect, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return s_alloc == 2;
    const uint32_t cap = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    s_raw     = (raw_t*)heap_caps_calloc(1, sizeof(raw_t), cap);
    s_ws.cbuf = (float*)heap_caps_calloc(2 * DADA_NFFT, sizeof(float), cap);
    s_ws.tw   = (float*)heap_caps_calloc(DADA_NFFT, sizeof(float), cap);
    s_ws.hann = (float*)heap_caps_calloc(DADA_N, sizeof(float), cap);
    s_ws.pref = (float*)heap_caps_calloc(DADA_NFFT / 2 + 2, sizeof(float), cap);
    if (!s_raw || !s_ws.cbuf || !s_ws.tw || !s_ws.hann || !s_ws.pref) {
        ESP_LOGE(TAG, "PSRAM ayrilamadi");
        __atomic_store_n(&s_alloc, -1, __ATOMIC_RELEASE);
        return false;
    }
    dada_ws_init(&s_ws);
    s_mx = xSemaphoreCreateMutexStatic(&s_mx_buf);
    __atomic_store_n(&s_alloc, 2, __ATOMIC_RELEASE);
    return true;
}

static void reset_decision(void)
{
    s_hist = 0; s_hist_n = 0; s_neg_run = 0;
}

static void end_drive(int64_t t_end, const char* why)
{
    s_driving = false; s_end_us = t_end;
    reset_decision();
    const int64_t min = (t_end - s_onset_us) / 60000000;
    evlog_add(EV_DRIVE, 0, (uint16_t)(min < 0 ? 0 : (min > 65535 ? 65535 : min)));
    ESP_LOGI(TAG, "surus bitti (%s), ~%lld dk", why, (long long)min);
}

/* ── FIFO kancası (sensör görevi, sleep_log_tick) ── */
int workout_dada_fifo(icm42670_fifo_sample_t* s, int k)
{
    if (k <= 0) return k;
    const int64_t now = esp_timer_get_time();
    int out = k;
    if (s_burst) {
        if (k >= 126) s_b_bad = true;               /* FIFO neredeyse doluydu: örnek kaçmış olabilir */
        int j = 0;
        for (int i = 0; i < k; i++) {
            s_b_raw++;
            if (s_b_skip > 0) s_b_skip--;
            else if (s_b_n < DADA_N) {
                s_raw->xyz[s_b_n][0] = s[i].x; s_raw->xyz[s_b_n][1] = s[i].y; s_raw->xyz[s_b_n][2] = s[i].z;
                s_b_n++;
            }
            if ((s_par++ & 1u) == 0) s[j++] = s[i];   /* diğer tüketicilere 25 Hz (FDR 1/2'nin eşi: 2'de 1) */
        }
        s_b_tlast = now;
        out = j;
    }
    if (s_on && out >= 10) {
        /* hareket kapısı: ivme büyüklüğünün std'si (g) */
        float sum = 0, sum2 = 0;
        for (int i = 0; i < out; i++) {
            const float x = s[i].x / LSB_PER_G, y = s[i].y / LSB_PER_G, z = s[i].z / LSB_PER_G;
            const float m = sqrtf(x * x + y * y + z * z);
            sum += m; sum2 += m * m;
        }
        const float mu = sum / out, var = sum2 / out - mu * mu;
        const float sd = var > 0 ? sqrtf(var) : 0.0f;
        s_motion_mg = sd * 1000.0f;
        if (sd > MOTION_STD_G) s_motion_us = now;
    }
    return out;
}

int64_t workout_dada_poll_us(int64_t normal_us) { return s_burst ? POLL_BURST_US : normal_us; }

/* ── karar ── */
static void decide(bool pos, int64_t start_us)
{
    s_hist = (uint8_t)(((s_hist << 1) | (pos ? 1 : 0)) & HIST_MASK);   /* bit i = i patlama önce (0 en yeni) */
    if (s_hist_n < N_ON) s_hist_n++;
    for (int i = N_ON - 1; i > 0; i--) s_hist_t[i] = s_hist_t[i - 1];
    s_hist_t[0] = start_us;
    s_st_dec = sensor_service_get_steps();
    if (!s_driving) {
        if (__builtin_popcount(s_hist) >= K_ON) {
            int64_t onset = start_us;
            for (int i = s_hist_n - 1; i >= 0; i--) if ((s_hist >> i) & 1) { onset = s_hist_t[i]; break; }
            s_onset_us = onset; s_neg_run = 0;
            s_episode = s_episode + 1;
            s_driving = true;
            evlog_add(EV_DRIVE, 1, (uint16_t)(s_n_burst > 65535 ? 65535 : s_n_burst));
            ESP_LOGI(TAG, "surus algilandi (bolum %lu, %lld sn once basladi)", (unsigned long)s_episode,
                     (long long)((esp_timer_get_time() - onset) / 1000000));
        }
    } else if (pos) {
        s_neg_run = 0;
    } else {
        if (s_neg_run == 0) s_neg_t0 = start_us;
        if (++s_neg_run >= NEG_END) end_drive(s_neg_t0, "3 negatif patlama");
    }
}

static void finish_burst(int64_t now)
{
    const float dt = (s_b_tlast - s_b_t0) / 1e6f;
    const float fs = dt > 0.5f ? s_b_raw / dt : 0.0f;
    const bool full = s_b_n >= DADA_N;
    const bool fs_ok = fs >= FS_MIN && fs <= FS_MAX;
    const bool valid = full && !s_b_bad && fs_ok;
    dada_feat_t f = {};
    if (full) dada_feature(&s_ws, s_raw->xyz, LSB_PER_G, &f);
    const bool spec = valid && f.R > R_TH && f.hf_rms_g >= RMS_TH_G && f.bb_ratio >= BB_TH;
    const bool still = valid && f.floor_g < FLOOR_TH_G;    /* masada duruyor / takılı değil */
    const bool pos = spec && !still;
    if (spec && still) s_n_static++;
    if (full && !fs_ok) s_n_fsbad++;
    if (valid) s_n_valid++;
    if (pos) { s_n_pos++; s_last_pos_us = now; }
    s_last = f; s_last_fs = fs; s_last_pos = pos; s_last_valid = valid; s_last_us = now;
    if (valid && s_on && !s_b_forced) decide(pos, s_b_start_us);   /* elle patlama karara girmez (komut yardımı; USB'de de yapılabilir) */

    const bool rec = s_rec;
    if (rec || s_b_forced)
        ESP_LOGI(TAG, "#%lu R=%.4f f=%.2f rms=%.2f mg bb=%.2f taban=%.2f mg vm=%.3f g fs=%.1f n=%d kapi=%d poz=%d surus=%d gecerli=%d%s",
                 (unsigned long)s_n_burst, (double)f.R, (double)f.fstar, (double)(f.hf_rms_g * 1000.0f), (double)f.bb_ratio,
                 (double)(f.floor_g * 1000.0f),
                 (double)f.vm_mean_g, (double)fs, s_b_n, s_b_gate, pos, s_driving, valid, s_b_forced ? " (elle)" : "");
    if (rec) {
        /* olay günlüğü: a = poz | sürüş<<1 | rms mg (0-63)<<2, b = min(R×2000, 1023) | f* dizini (0-61)<<10 */
        const float rms_mg = f.hf_rms_g * 1000.0f;
        const uint8_t a = (uint8_t)((pos ? 1 : 0) | (s_driving ? 2 : 0) | ((rms_mg > 63 ? 63 : (int)rms_mg) << 2));
        const float r2k = f.R * 2000.0f;
        int fi = (int)lroundf((f.fstar - 10.0f) * DADA_NFFT / DADA_FS_HZ);
        if (fi < 0) fi = 0;
        if (fi > 63) fi = 63;
        evlog_add(EV_DADA, a, (uint16_t)((r2k > 1023 ? 1023 : (int)r2k) | (fi << 10)));
        if (full && s_ring && s_mx && xSemaphoreTake(s_mx, pdMS_TO_TICKS(20)) == pdTRUE) {
            rec_t* r = &s_ring[s_ring_w];
            const time_t t = time(NULL);
            r->id = s_n_burst; r->t = t > 1700000000 ? (uint32_t)t : 0;
            r->R = f.R; r->f = f.fstar; r->rms_mg = rms_mg; r->fs = fs; r->vm = f.vm_mean_g; r->floor_mg = f.floor_g * 1000.0f;
            r->pos = pos; r->drv = s_driving; r->gate = s_b_gate; r->valid = valid;
            memcpy(r->xyz, s_raw->xyz, sizeof r->xyz);
            s_ring_w = (s_ring_w + 1) % REC_N;
            if (s_ring_n < REC_N) s_ring_n++;
            xSemaphoreGive(s_mx);
        }
    }
}

/* ── tur (sensör görevi, FIFO işlendikten sonra) ── */
void workout_dada_step(void)
{
    const int64_t now = esp_timer_get_time();
    const bool screen_on = power_service_get_state() != POWER_STATE_DISPLAY_OFF;
    if (screen_on) s_screen_us = now;
    if (s_burst && screen_on && !s_b_forced && !s_b_bad) { s_b_bad = true; s_n_screen++; }   /* kullanıcı saate baktı */
    if (s_burst) {
        const bool done = s_b_n >= DADA_N || s_b_bad || now - s_b_t0 > BURST_TMO_US || (!s_on && !s_b_forced);
        if (!done) return;
        if (icm42670_burst_ln(false) != ESP_OK && icm42670_burst_active()) {
            s_b_bad = true; s_n_err++;                   /* LP'ye dönülemedi: sonraki turda yeniden dene */
            return;
        }
        s_burst = false;
        s_ln_acc_us += now - s_b_t0 + 20000;
        finish_burst(now);
        return;
    }
    if (!s_on && !s_force_req) return;

    const uint32_t st = sensor_service_get_steps();
    if (st != s_st_last) { s_st_last = st; s_step_us = now; }
    /* yürüme bölümü: dakikalık pencerede ≥ WALK_BOUT_STEPS adım (sayaç geri giderse pencere yeniden) */
    if (!s_walk_ref_us || st < s_walk_ref_st) { s_walk_ref_us = now; s_walk_ref_st = st; }
    else if (now - s_walk_ref_us >= 60LL * 1000000) {
        if (st - s_walk_ref_st >= WALK_BOUT_STEPS) s_walk_us = now;
        s_walk_ref_us = now; s_walk_ref_st = st;
    }
    if (st - s_walk_ref_st >= WALK_BOUT_STEPS) s_walk_us = now;   /* pencere dolmadan eşik aşıldıysa hemen */
    const bool recent_walk = s_walk_us && now - s_walk_us <= WALK_RECENT_US;
    const bool quiet = now - s_step_us >= QUIET_US;
    const bool moving = s_motion_us && now - s_motion_us <= MOTION_HOLD_US;
    const bool screen_quiet = !s_screen_us || now - s_screen_us >= SCREEN_QUIET_US;
    const bool gate = quiet && moving && screen_quiet;
    const bool ext = power_service_ext_power();
    const bool due = !s_b_start_us || now - s_b_start_us >= PERIOD_US;
    if (s_on) {
        if (s_driving) {   /* sürekli yürüme penceresi (60 sn) */
            if (!s_end_ref_us || st < s_end_ref_st || now - s_end_ref_us >= 60LL * 1000000) { s_end_ref_us = now; s_end_ref_st = st; }
            else if (st - s_end_ref_st >= END_WALK_STEPS) { end_drive(now, "yurume"); s_end_ref_us = 0; }
        } else s_end_ref_us = 0;
        if (s_driving && ext) end_drive(now, "USB/sarj");
        if (!s_driving && s_hist_n && (!quiet || now - s_b_start_us > HIST_STALE_US)) reset_decision();
        if (!s_driving && ext) {                         /* takılı değil: ölçme, geçmişi bırakma */
            if (s_hist_n) reset_decision();
            if (gate && due && now - s_skip_us >= PERIOD_US) { s_skip_us = now; s_n_usb++; }
            if (!s_force_req) return;
        }
        if (!s_driving && sleep_log_resting(NULL)) {     /* yatakta / uzun hareketsizlik sonrası, henüz yürünmedi */
            if (s_hist_n) reset_decision();
            if (gate && due && now - s_skip_us >= PERIOD_US) { s_skip_us = now; s_n_rest++; }
            if (!s_force_req) return;
        }
    }
    if (s_on && !s_driving && gate && !recent_walk) {     /* yürümeden sürüş yok: patlama hiç başlamaz */
        if (s_hist_n) reset_decision();
        if (due && now - s_skip_us >= PERIOD_US) { s_skip_us = now; s_n_nowalk++; }
        if (!s_force_req) return;
    }
    const bool force = s_force_req;
    if (!force && !(s_on && due && screen_quiet && (s_driving || gate))) return;
    s_force_req = false;
    if (!ensure_ws()) return;
    s_b_start_us = now;                                  /* hata olsa da bir sonraki deneme 60 sn sonra */
    const esp_err_t e = icm42670_burst_ln(true);
    if (e != ESP_OK) { s_n_err++; ESP_LOGW(TAG, "patlama baslatilamadi (0x%x)", e); return; }
    s_burst = true; s_b_forced = force; s_b_gate = gate; s_b_bad = false;
    s_b_t0 = s_b_tlast = esp_timer_get_time();
    s_b_n = 0; s_b_raw = 0; s_b_skip = SETTLE_N; s_par = 0;
    s_n_burst++;
}

/* ── güç görevi / komutlar ── */
static bool rec_apply(bool on)
{
    if (on && !ensure_ws()) return false;
    if (on && !s_ring) {
        rec_t* r = (rec_t*)heap_caps_calloc(REC_N, sizeof(rec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!r) { ESP_LOGE(TAG, "kayit halkasi ayrilamadi"); return false; }
        xSemaphoreTake(s_mx, portMAX_DELAY); s_ring = r; s_ring_w = 0; s_ring_n = 0; xSemaphoreGive(s_mx);
    }
    s_rec = on;
    return true;
}

static void rec_cfg_load(void)
{
    if (s_rec_cfg >= 0) return;
    uint8_t v = 1;                                       /* anahtar yoksa: açık (beta) */
    nvs_handle_t h;
    if (nvs_open("dada", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "rec", &v); nvs_close(h); }
    s_rec_cfg = v ? 1 : 0;
}

void workout_dada_enable(bool on)
{
    if (on) { rec_cfg_load(); if (s_rec_cfg == 1 && !s_rec) rec_apply(true); }
    if (on == s_on) return;
    const int64_t now = esp_timer_get_time();
    if (on) {
        if (!ensure_ws()) return;
        s_step_us = now; s_st_last = sensor_service_get_steps(); s_motion_us = 0;
        s_walk_ref_us = 0;                               /* yürüme: açılıştan sonra yeniden görülmeli */
        s_on_t0 = now;
        s_on = true;
        ESP_LOGI(TAG, "algilayici acik");
    } else {
        s_on = false;
        s_on_acc_us += now - s_on_t0;
        if (s_driving) { s_driving = false; s_end_us = now; }
        reset_decision();
        ESP_LOGI(TAG, "algilayici kapali");
    }
}

int64_t workout_dada_last_pos_us(void) { return s_last_pos_us; }

bool workout_dada_driving(uint32_t* episode, int64_t* onset_us)
{
    if (episode) *episode = s_episode;
    if (onset_us) *onset_us = s_onset_us;
    return s_on && s_driving;
}

void workout_dada_force(void)
{
    rec_cfg_load();
    if (s_rec_cfg == 1 && !s_rec) rec_apply(true);
    if (ensure_ws()) s_force_req = true;
}

void workout_dada_rec(bool on)
{
    s_rec_cfg = on ? 1 : 0;
    nvs_handle_t h;
    if (nvs_open("dada", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "rec", on ? 1 : 0); nvs_commit(h); nvs_close(h); }
    rec_apply(on);
}

void workout_dada_rec_clear(void)
{
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY); s_ring_w = 0; s_ring_n = 0; xSemaphoreGive(s_mx);
}

void workout_dada_status(char* out, size_t n)
{
    const int64_t now = esp_timer_get_time();
    const int64_t on_us = s_on_acc_us + (s_on ? now - s_on_t0 : 0);
    const double on_h = on_us / 3.6e9;
    const long long since_step = s_step_us ? (now - s_step_us) / 1000000 : -1;
    const long long since_mot = s_motion_us ? (now - s_motion_us) / 1000000 : -1;
    snprintf(out, n,
             "%s%s | surus %d (bolum %lu, basl. %lld sn once, son bitis %lld sn once) | kapi: adimsiz %lld sn, hareket %.1f mg "
             "(esik 10, son %lld sn once), yurume %lld sn once | patlama %lu (gecerli %lu, poz %lu, fs hatasi %lu, hata %lu, ekran %lu) | bastirilan: usb %lu, dinlenme %lu (mandal %d), durgun %lu, yurumesiz %lu | %.1f/sa, LN %%%.2f | "
             "son: R %.4f f %.2f rms %.2f mg taban %.2f mg vm %.3f fs %.1f poz %d gecerli %d (%lld sn once) | gecmis 0x%x/%u, neg %u | "
             "kayit %s %lu/%d",
             s_on ? "acik" : "kapali", s_burst ? " (patlamada)" : "", s_driving, (unsigned long)s_episode,
             (long long)(s_driving ? (now - s_onset_us) / 1000000 : 0), (long long)(s_end_us ? (now - s_end_us) / 1000000 : -1),
             since_step, (double)s_motion_mg, since_mot, (long long)(s_walk_us ? (now - s_walk_us) / 1000000 : -1),
             (unsigned long)s_n_burst, (unsigned long)s_n_valid, (unsigned long)s_n_pos, (unsigned long)s_n_fsbad,
             (unsigned long)s_n_err, (unsigned long)s_n_screen, (unsigned long)s_n_usb, (unsigned long)s_n_rest, sleep_log_resting(NULL), (unsigned long)s_n_static, (unsigned long)s_n_nowalk, on_h > 0.01 ? s_n_burst / on_h : 0.0, on_us > 0 ? 100.0 * s_ln_acc_us / on_us : 0.0,
             (double)s_last.R, (double)s_last.fstar, (double)(s_last.hf_rms_g * 1000.0f), (double)(s_last.floor_g * 1000.0f),
             (double)s_last.vm_mean_g,
             (double)s_last_fs, s_last_pos, s_last_valid, (long long)(s_last_us ? (now - s_last_us) / 1000000 : -1),
             s_hist, s_hist_n, s_neg_run, s_rec ? "acik" : "kapali", (unsigned long)s_ring_n, REC_N);
}

/* Ham döküm (etiketli veri toplama): her patlama için bir başlık + 25 satır × 20 örnek (ham LSB, 4096/g, 50 Hz).
 * dada_hdr,id,t,R,f,rms_mg,fs,vm,poz,surus,kapi,gecerli,taban_mg (taban_mg 2026-12-07'de sona eklendi)
 * dada_raw,id,ilk_ornek,x,y,z,x,y,z,... */
int workout_dada_dump(void (*line)(const char* s, void* ctx), void* ctx, int max_bursts)
{
    if (!s_ring || !s_mx || !line) return 0;
    static rec_t* tmp = NULL;
    if (!tmp) tmp = (rec_t*)heap_caps_malloc(sizeof(rec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tmp) return 0;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const uint32_t cnt = s_ring_n, w = s_ring_w;
    xSemaphoreGive(s_mx);
    const uint32_t take = (max_bursts > 0 && (uint32_t)max_bursts < cnt) ? (uint32_t)max_bursts : cnt;
    char b[440];
    for (uint32_t k = 0; k < take; k++) {
        const uint32_t i = (w + REC_N - take + k) % REC_N;
        xSemaphoreTake(s_mx, portMAX_DELAY);
        memcpy(tmp, &s_ring[i], sizeof *tmp);
        xSemaphoreGive(s_mx);
        snprintf(b, sizeof b, "dada_hdr,%lu,%lu,%.5f,%.3f,%.3f,%.1f,%.4f,%u,%u,%u,%u,%.3f", (unsigned long)tmp->id,
                 (unsigned long)tmp->t, (double)tmp->R, (double)tmp->f, (double)tmp->rms_mg, (double)tmp->fs,
                 (double)tmp->vm, tmp->pos, tmp->drv, tmp->gate, tmp->valid, (double)tmp->floor_mg);
        line(b, ctx);
        for (int s0 = 0; s0 < DADA_N; s0 += 20) {
            int o = snprintf(b, sizeof b, "dada_raw,%lu,%d", (unsigned long)tmp->id, s0);
            for (int j = s0; j < s0 + 20 && j < DADA_N && o < (int)sizeof b - 24; j++)
                o += snprintf(b + o, sizeof b - o, ",%d,%d,%d", tmp->xyz[j][0], tmp->xyz[j][1], tmp->xyz[j][2]);
            line(b, ctx);
        }
    }
    return (int)take;
}
