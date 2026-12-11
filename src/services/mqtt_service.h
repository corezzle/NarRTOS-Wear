#pragma once
/**
 * @file mqtt_service.h
 * @brief MQTT istemcisi (2026-12-07). Plan, konular, bellek ve güç: docs/mqtt-plani.md (2. sürüm konu düzeni).
 *
 * Varsayılan KAPALI (`mqtt on` ile açılır, NVS "mqtt"/"on"). Açıkken kayıtlı Wi-Fi'a ve mqtt_config'teki sunucuya
 * bağlanır. Konular (önek varsayılan `corezzle`, tesis varsayılan `ofis1`):
 *   <önek>/tesis/<tesis>/imzalar  → saat  saklı imza seti {"surum","zaman","yerler":[…]}; tesisin tam oda listesi
 *   <önek>/saat/<cihaz>/komut     → saat  disa | yerler | durum (beyaz liste)
 *   <önek>/saat/<cihaz>/cevap     saat → komut cevabı (USB satırları)
 *   <önek>/saat/<cihaz>/konum     saat → saklı; oda değişince + 60 sn'de bir
 *   <önek>/saat/<cihaz>/olay      saat → oda değişimi, imza seti yükleme sonucu
 *   <önek>/saat/<cihaz>/durum     saat → saklı; bağlanınca; son vasiyet {"cevrimici":false}
 * Bu aşama yalnız düz `mqtt://` (TLS sonraki aşama, plan §5).
 */
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void mqtt_service_init(void);                  /* NVS'ten açık/kapalı; açıksa yönetici görevi başlar */
void mqtt_service_set_enabled(bool on);        /* kalıcı */
bool mqtt_service_enabled(void);
bool mqtt_service_connected(void);
void mqtt_service_reconnect(void);             /* bağlantıyı kapatıp yeniden kur (sunucu / tesis değişince) */
void mqtt_service_status_line(char* out, size_t n);
bool mqtt_service_set_tesis(const char* name); /* [A-Za-z0-9_-], 1–23 karakter; kalıcı (NVS "mqtt"/"tesis") */
void mqtt_service_get_tesis(char* out, size_t n);
/* location_publish()'ten: oda değişti (place -1 = Unknown). Bağlı değilse sessizce geçer; engellemez. */
void mqtt_service_publish_room(int place, const char* name, float conf);
/* Ham tarama satırını <önek>/saat/<cihaz>/tarama konusuna gönderir (kapalıysa hiçbir şey yapmaz). */
void mqtt_service_publish_scan(const char* line);
/* IM satırları paketi (\n ayrılmış) → <önek>/saat/<cihaz>/hareket (QoS 0). */
void mqtt_service_publish_motion(const char* lines);
/* {"t":unix,"tur":"<tur>",<extra_json>} → <önek>/saat/<cihaz>/olay (QoS 1). extra_json: "\"cm\":45" gibi, NULL olabilir. */
void mqtt_service_publish_event(const char* tur, const char* extra_json);

#ifdef __cplusplus
}
#endif
