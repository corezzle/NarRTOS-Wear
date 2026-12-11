/**
 * @file mqtt_config.cpp
 * @brief Bkz. mqtt_config.h.
 */
#include "mqtt_config.h"
#include <esp_log.h>
#include <esp_mac.h>
#include <nvs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* TAG = "MqttCfg";
#define NS "mqtt"
#define CA_MAX 4096

static void dev_default(mqtt_cfg_t* c)
{
    if (c->device[0]) return;
    uint8_t m[6] = {};
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    snprintf(c->device, sizeof c->device, "nar-%02x%02x%02x", m[3], m[4], m[5]);
}

bool mqtt_config_get(mqtt_cfg_t* out)
{
    memset(out, 0, sizeof *out);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = sizeof *out;
    const bool ok = nvs_get_blob(h, "cfg", out, &n) == ESP_OK && n == sizeof *out && out->host[0];
    nvs_close(h);
    if (!ok) memset(out, 0, sizeof *out);
    else dev_default(out);
    return ok;
}

bool mqtt_config_set(const mqtt_cfg_t* c)
{
    if (!c || !c->host[0]) return false;
    mqtt_cfg_t v = *c;
    if (!v.port) v.port = v.tls ? 8883 : 1883;
    dev_default(&v);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    const bool ok = nvs_set_blob(h, "cfg", &v, sizeof v) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    ESP_LOGI(TAG, "sunucu kaydedildi: %s:%u tls=%d", v.host, (unsigned)v.port, (int)v.tls);
    return ok;
}

static void cpy(char* dst, size_t n, const char* a, const char* b)
{
    size_t l = (size_t)(b - a);
    if (l >= n) l = n - 1;
    memcpy(dst, a, l); dst[l] = 0;
}

bool mqtt_config_parse_code(const char* code, mqtt_cfg_t* o)
{
    if (!code || !o) return false;
    while (*code == ' ') code++;
    const char* p;
    if (!strncmp(code, "mqtts://", 8)) { o->tls = true;  p = code + 8; }
    else if (!strncmp(code, "mqtt://", 7)) { o->tls = false; p = code + 7; }
    else return false;
    const char* end = p + strcspn(p, " \r\n");
    const char* at = (const char*)memchr(p, '@', (size_t)(end - p));
    if (at) {
        const char* col = (const char*)memchr(p, ':', (size_t)(at - p));
        if (col) { cpy(o->user, sizeof o->user, p, col); cpy(o->pass, sizeof o->pass, col + 1, at); }
        else cpy(o->user, sizeof o->user, p, at);
        p = at + 1;
    }
    const char* sl = (const char*)memchr(p, '/', (size_t)(end - p));
    const char* hp_end = sl ? sl : end;
    const char* pc = (const char*)memchr(p, ':', (size_t)(hp_end - p));
    if (pc) { cpy(o->host, sizeof o->host, p, pc); o->port = (uint16_t)atoi(pc + 1); }
    else { cpy(o->host, sizeof o->host, p, hp_end); o->port = 0; }
    if (sl && sl + 1 < end) cpy(o->prefix, sizeof o->prefix, sl + 1, end);
    if (!o->port) o->port = o->tls ? 8883 : 1883;
    return o->host[0] != 0;
}

void mqtt_config_clear(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_all(h); nvs_commit(h); nvs_close(h);
    ESP_LOGI(TAG, "sunucu bilgisi silindi");
}

bool mqtt_config_has_ca(void)
{
    nvs_handle_t h; size_t n = 0;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    const bool ok = nvs_get_blob(h, "ca", NULL, &n) == ESP_OK && n > 0;
    nvs_close(h);
    return ok;
}

bool mqtt_config_set_ca(const char* pem)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok;
    if (!pem || !pem[0]) ok = nvs_erase_key(h, "ca") == ESP_OK || true;
    else {
        const size_t n = strlen(pem) + 1;
        ok = n <= CA_MAX && strstr(pem, "BEGIN CERTIFICATE") && nvs_set_blob(h, "ca", pem, n) == ESP_OK;
    }
    nvs_commit(h); nvs_close(h);
    return ok;
}

void mqtt_config_summary(char* out, size_t n)
{
    mqtt_cfg_t c;
    if (!mqtt_config_get(&c)) { snprintf(out, n, "not set"); return; }
    snprintf(out, n, "%s://%s%s%s:%u%s%s%s", c.tls ? "mqtts" : "mqtt", c.user, c.user[0] ? "@" : "", c.host,
             (unsigned)c.port, c.prefix[0] ? "/" : "", c.prefix, mqtt_config_has_ca() ? " +CA" : "");
}
