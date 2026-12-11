/**
 * @file battery_profile.h
 * @brief Pil profili (Ayarlar → Battery): hedef şarj süresine göre güç ayarları (2026-12-05).
 *
 * Profil ekran süreleri, parlaklık, Bluetooth bağlantı aralığı, dokunmatik uykusu, bilek kaldırma ve
 * sensör yoklama aralığını birlikte ayarlar. Tahmini gün sayısı pil testi 9 ölçümüyle kalibre modelden
 * (battery_profile.cpp; gündüz profil parlaklığı, gece en çok 60): 300 mAh pil, kullanılabilir %90 = 270 mAh.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define BATT_CAPACITY_MAH_NOMINAL 300

typedef enum { BP_PERF = 0, BP_BALANCED = 1, BP_LONG = 2, BP_MAX = 3, BP_COUNT } bat_profile_t;

typedef struct {
    const char* name;          /* ekranda */
    const char* desc;          /* kısa açıklama */
    uint32_t dim_ms, off_ms;   /* hareketsizlikte karartma / ekran kapanma */
    uint8_t  brightness;       /* 0-255 */
    uint16_t ble_itvl_ms;      /* ekran kapalıyken BLE bağlantı aralığı (0 = telefonun varsayılanı) */
    uint8_t  ble_latency;
    bool     touch_sleep;      /* ekran kapalıyken dokunmatik uykuda (dokunarak açma yok) */
    bool     wrist_raise;      /* bilek kaldırınca aç */
    uint16_t sensor_poll_ms;   /* ekran kapalıyken sensör yoklama */
} bat_profile_cfg_t;

void                     battery_profile_init(void);              /* NVS'ten yükle ve uygula (yoksa Maksimum) */
bat_profile_t            battery_profile_get(void);
void                     battery_profile_set(bat_profile_t p);     /* uygula + NVS */
const bat_profile_cfg_t* battery_profile_cfg(bat_profile_t p);
/** Modelden ortalama akım (mA) ve dolu pille gün tahmini. */
float                    battery_profile_avg_ma(bat_profile_t p);
float                    battery_profile_full_days(bat_profile_t p);

/** 2026-12-08: ekranın açık kalma süresi (sn; 0 = profilin kendi süresi). Karartma 2/3'ünde. Model (gün tahmini) ve
 *  güç servisi bu değeri kullanır; NVS'te kalır. */
uint16_t battery_profile_timeout_s(void);
void     battery_profile_set_timeout_s(uint16_t s);
uint32_t battery_profile_effective_off_ms(void);
