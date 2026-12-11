#pragma once
/**
 * @file mqtt_config.h
 * @brief MQTT sunucu bilgileri (2026-12-07): telefondan QR + sayfa ile girilir, NVS "mqtt" ad alanında saklanır.
 *
 * Kurulum kodu: mqtt[s]://[kullanici[:parola]@]sunucu[:port][/onek]  (mqtts → TLS, varsayılan port 8883; mqtt → 1883).
 * Saat ekranından yazılmaz (wifi-konum-plani §2). TLS'de özel CA verilmezse ESP-IDF sertifika paketi kullanılacak.
 * NOT: NVS şifreleme bu derlemede kapalı; parola düz NVS'te durur (flash şifreleme ürün aşamasında).
 * MQTT istemcisi henüz yok: bilgiler saklanır, location_publish() bağlanınca kullanacak.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char     host[64];
    uint16_t port;
    bool     tls;
    char     user[48];
    char     pass[64];
    char     prefix[48];
    char     device[24];   /* boşsa saatin MAC'inden üretilir */
} mqtt_cfg_t;

bool mqtt_config_get(mqtt_cfg_t* out);           /* kayıtlıysa true */
bool mqtt_config_set(const mqtt_cfg_t* c);       /* host zorunlu */
bool mqtt_config_parse_code(const char* code, mqtt_cfg_t* out);   /* kurulum kodunu çöz (alanları doldurur) */
void mqtt_config_clear(void);
bool mqtt_config_has_ca(void);
bool mqtt_config_set_ca(const char* pem);        /* NULL/"" = sil; en çok 4 KB */
void mqtt_config_summary(char* out, size_t n);   /* "mqtts://user@host:8883/onek" (parola gizli) ya da "not set" */

#ifdef __cplusplus
}
#endif
