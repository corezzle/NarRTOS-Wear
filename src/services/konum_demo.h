#pragma once
/**
 * @file konum_demo.h
 * @brief Konum Planlayıcı (GitLab corezzle-electronics/konum-planlayici) için saat çıktısı (2026-12-06).
 *
 * Uygulama USB seri porttan şu satırları okur (TASARIM.md §10):
 *   [demo] KT <ms> - <n> <bssid12>:<rssi>:<kanal> ...          Wi-Fi taraması
 *   [demo] IM <ms> <apex> <basit> <hareket> <yon_x10> <jiro> <yurume> <kapi>   5 Hz hareket özeti
 *   [demo] HM ...                                              bilgi (uygulama yok sayar)
 * ve şu komutları yollar: `durum` (bu kipi açar), `kanal hepsi` | `kanal 6 11 ...`. `konum demo off` kapatır.
 *
 * Güç: kip YALNIZ USB takılıyken çalışır (USB çıkınca kendiliğinden kapanır); sürekli Wi-Fi taraması + 50 Hz IMU +
 * jiroskop pille kullanım için değildir (guc-kurallari.md). Wi-Fi taraması BLE ile anteni paylaşır; iPhone bağlantısı
 * bu sırada kopabilir.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

bool konum_demo_start(void);                           /* zaten açıksa true */
void konum_demo_stop(void);
bool konum_demo_running(void);
/* 2026-12-07 kablosuz takip: IM satırları (adım + yön, 5 Hz) 1 sn'lik paketlerle MQTT'ye (<önek>/saat/<cihaz>/hareket).
 * USB gerekmez; jiroskop açık kalır (~0,5-1 mA, ölçülmedi) → yalnız komutla, kalıcı değil (yeniden başlatınca kapalı). */
bool konum_hareket_start(void);
void konum_hareket_stop(void);
bool konum_hareket_running(void);
void konum_demo_set_channels(const uint8_t* ch, int n); /* n = 0 → hepsi */
void konum_demo_status(char* out, size_t n);

#ifdef __cplusplus
}
#endif
