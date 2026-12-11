/**
 * @file fall_capture.h
 * @brief Düşme algılama v2, adım 1 (2026-12-05): çarpma adaylarının ham kaydı. Bkz. docs/dusme-algilama-plani.md.
 *
 * Uyku kaydının FIFO okumasından (25 Hz) beslenir. Son 8 sn RAM halkasında tutulur; vektör büyüklüğü ≥ 2,5 g olan
 * her çarpmada -3 sn..+10 sn ham ivme + bağlam (APEX serbest düşüş, v1 uyarısı) flash halkasına ("falllog",
 * 2 KB/olay) yazılır. Karar vermez; v1 uyarısı aynen sürer. Veri, v2 eşiklerini gerçek kayıtla seçmek içindir.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "../drivers/imu/icm42670_driver.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FALLCAP_HZ        25
#define FALLCAP_PRE       (3 * FALLCAP_HZ)    /* 75 örnek */
#define FALLCAP_POST      (10 * FALLCAP_HZ)   /* 250 örnek */
#define FALLCAP_N         (FALLCAP_PRE + FALLCAP_POST)

typedef struct __attribute__((packed)) {
    uint32_t magic;        /* 0xFA11CA01 */
    uint32_t t;            /* çarpma anı, yerel saat (time_t) */
    uint32_t up_ms;        /* açılıştan beri ms */
    uint16_t peak_mg;      /* en büyük vektör büyüklüğü (mg, 8 g'de doyar) */
    uint8_t  ff;           /* ±3 sn içinde APEX serbest düşüş: 1 */
    uint8_t  v1_alert;     /* v1 uyarısı çarpmadan sonraki 12 sn içinde çıktı: 1 */
    uint8_t  hz;           /* 25 */
    uint8_t  ver;          /* 1 */
    uint16_t n;            /* örnek sayısı (FALLCAP_N) */
    uint8_t  rsv[12];
} fallcap_hdr_t;            /* 32 bayt; ardından n × (int16 x,y,z) ham (4096 LSB/g) */

void   fall_capture_init(void);
void   fall_capture_feed(const icm42670_fifo_sample_t* s, int k);  /* sleep_log FIFO okumasından */
size_t fall_capture_count(void);
/** i: 0 = en eski. hdr doldurulur; samples != NULL ise n örnek kopyalanır (6*n bayt). */
bool   fall_capture_get(size_t i, fallcap_hdr_t* hdr, int16_t (*samples)[3], size_t max);
void   fall_capture_erase(void);

#ifdef __cplusplus
}
#endif
