#pragma once
/**
 * @file workout_detect.h
 * @brief Kürek otomatik algılama (DENEYSEL, 2026-12-06): uyku kaydının mevcut ivme FIFO okumasına biner
 *        (sleep_log_tick → workout_detect_feed, sensör görevi, 3 sn'de bir). Yeni ODR / uyanma / görev yok.
 *        Yöntem ve kaynaklar workout_detect.cpp başında ve docs/spor-modu-plani.md §9.
 *        2026-12-07: araç sürüşü (DADA, beta) aynı FIFO yoluna biner; API aşağıda, kod workout_dada.cpp.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "../drivers/imu/icm42670_driver.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Sensör görevinden: FIFO örnekleri (25 Hz, 4096 LSB/g). Kapalıyken ilk satırda döner (maliyet ~0). */
void workout_detect_feed(const icm42670_fifo_sample_t* s, int k);
/* Güç görevinden (10 sn): algılayıcı açık mı (ayar açık ve oturum yok). */
void workout_detect_row_enable(bool on);
/* Son değerlendirme: art arda periyodik pencere sayısı (10 sn), tempo (çekiş/dk), en iyi özilişki ×100,
 * son değerlendirmeden beri geçen sn. Döner: veri akıyor mu (NAR_SLEEP_LOG kapalıysa false). */
bool workout_detect_row_get(uint8_t* consec, uint16_t* spm, uint8_t* r100, uint32_t* age_s);

/* ── Araç sürüşü "Driving (beta)" — DADA, 2026-12-07 (workout_dada.cpp; yöntem dada_core.cpp) ──
 * Kapı: son 60 sn'de APEX adımı yok VE bilek hareketli (mevcut 25 Hz FIFO'da ivme büyüklüğü std > 10 mg). Kapı açıkken
 * (ya da "sürüş" durumundayken kapıdan bağımsız) 60 sn'de bir 10 sn'lik 50 Hz LN patlama (icm42670_burst_ln).
 * Karar: son 5 geçerli patlamanın 4'ü pozitif → sürüş (2026-12-07 saha: 2/3 → 4/5); art arda 3 negatif ya da
 * ~60 sn'de ≥ 10 adım → bitti. Giriş USB / şarjda ve uyku / dinlenme mandalında (sleep_log_resting) hiç denenmez. */
/* Sensör görevinden (sleep_log_tick, FIFO okumasından hemen sonra). Patlamadaysa 50 Hz örnekleri toplar ve diziyi
 * yerinde 25 Hz'e indirir (düşme v2, kürek, uyku kaydı eskisi gibi 25 Hz görür). Döner: dizideki yeni örnek sayısı. */
int     workout_dada_fifo(icm42670_fifo_sample_t* s, int k);
/* Sensör görevinden, FIFO işlendikten sonra: kapı, patlama başlat / bitir, karar. */
void    workout_dada_step(void);
/* sleep_log FIFO yoklama aralığı: patlamada 1 sn (FIFO 1 KB = 128 paket ≈ 2,56 sn @ 50 Hz), değilse normal. */
int64_t workout_dada_poll_us(int64_t normal_us);
/* Güç görevinden (10 sn): algılayıcı çalışsın mı. */
void    workout_dada_enable(bool on);
/* Sürüş durumu; episode her yeni sürüşte artar (öneri bölüm başına bir kez), onset_us ilk pozitif patlamanın başı. */
bool    workout_dada_driving(uint32_t* episode, int64_t* onset_us);
/** 2026-12-10: son pozitif patlamanın zamanı (esp_timer µs; 0 = hiç). Araç titreşimi varken yürüme / koşu algısı bastırılır. */
int64_t workout_dada_last_pos_us(void);
/* Seri komutlar (spor dada ...): kapıdan bağımsız tek patlama, patlama kaydı aç/kapa (2026-12-07: NVS'de kalıcı,
 * beta süresince varsayılan açık), durum, ham döküm. */
void    workout_dada_force(void);
void    workout_dada_rec(bool on);
void    workout_dada_rec_clear(void);
void    workout_dada_status(char* out, size_t n);
int     workout_dada_dump(void (*line)(const char* s, void* ctx), void* ctx, int max_bursts);

/* ── Pil modeli için ek akım (battery_profile.cpp, 2026-12-07) ──
 * Ekran kapalıyken AÇIK algılayıcıların ortalama ek akımı (mA). TAHMİN; sabitler yalnız burada, ölçülünce güncellenecek.
 *  - yürüyüş / koşu: 10 sn'de birkaç karşılaştırma ≈ 0,03 µA (spor-modu-plani §9a) → 0 sayılır.
 *  - kürek (beta): hareketliyken ~2,5 µA, hareketsizken ~0,1 µA → üst değer 2,5 µA.
 *  - sürüş (beta): kapı açık / sürüşteyken ~58 µA (60 sn'de bir ~3,5 mA·s; dökümü workout_dada.cpp başında);
 *    kapı kapalıyken ~0,3 µA. Günlük ortalama, günde ~6 saat kapı açık / sürüş varsayımıyla ≈ 15 µA.
 *    Kapının gerçek açık kalma oranı bilinmiyor (masa başı işi kapıyı açık tutabilir): `spor dada` "patlama/sa"
 *    satırından ölçülüp güncellenecek. */
#define WO_ROW_EXTRA_UA   2.5f    /* tahmin, ölçülünce güncellenecek */
#define WO_DADA_EXTRA_UA  15.0f   /* tahmin, ölçülünce güncellenecek */
float workout_detect_extra_ma(void);

#ifdef __cplusplus
}
#endif
