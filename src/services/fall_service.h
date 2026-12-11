/**
 * @file fall_service.h
 * @brief Düşme algılama (ICM-42670-P APEX serbest düşüş) → tam ekran uyarı.
 *
 * APEX serbest düşüş olayı (EVENT_IMU_FREEFALL, veri = FF_DUR DMP örneği) dinlenir; eşiğin üstündeki
 * düşüşte ekran uyandırılır, üst katmanda uyarı gösterilir ve (NAR) titreşim motoru üç kez çalışır.
 * Koşu / zıplama / spor: serbest düşüş yalnız ADAY sayılır; ardından 8 sn içinde adım atılırsa ya da yeni
 * bir serbest düşüş gelirse iptal edilir. Uyarı yalnız düşüşü hareketsizlik izlerse verilir.
 * Ayrı görev yok: LVGL zamanlayıcısıyla UI görevinde çalışır (iç RAM dar).
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/** LVGL hazır olduktan SONRA, UI görevinden çağrılır. */
void     fall_service_init(void);
/** Açılıştan beri algılanan düşme sayısı ve sonuncusunun tahmini yüksekliği (cm). */
uint32_t fall_service_count(void);
uint32_t fall_service_last_cm(void);
/** Son APEX serbest düşüş / son v1 uyarısı zamanı (açılıştan beri ms, 0 = yok). */
uint32_t fall_service_last_ff_ms(void);
uint32_t fall_service_last_alert_ms(void);
/** Sensör görevinden her turda (2026-12-05): algılama burada, ekran kapalıyken de çalışır. */
void     fall_service_tick(void);
/** Aday doğrulanırken / uyarı açıkken true: sensör görevi 100 ms'de bir dönmeli. */
bool     fall_service_fast(void);
/* 2026-12-08: düşme uyarısı ekranda (acil durum: konum taraması ertelenmez) */
bool     fall_service_alert_open(void);
/* 2026-12-06: son ms içinde 1 sn'lik kol yönü kaydında kol aşağıda (y ≥ down_y) ya da yüz dönük değil (z ≤ away_z) var mı */
bool     fall_service_arm_down_within(uint32_t ms, float down_y, float away_z);
