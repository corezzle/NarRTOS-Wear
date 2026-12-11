/**
 * @file cts_client.cpp
 * @brief iPhone Current Time Service istemcisi. Bkz. cts_client.h.
 */
#include "cts_client.h"
#include "time_service.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <host/ble_hs.h>
#include <host/ble_gatt.h>
#include <string.h>
#include <time.h>

static const char* TAG = "CTS";

static uint16_t           s_conn = 0xFFFF;
static uint16_t           s_val_handle = 0;
static esp_timer_handle_t s_timer = NULL;

static const ble_uuid16_t k_svc  = BLE_UUID16_INIT(0x1805);
static const ble_uuid16_t k_chr  = BLE_UUID16_INIT(0x2A2B);

static void apply(const uint8_t* b, uint16_t len)
{
    if (len < 7) return;
    struct tm t = {};
    t.tm_year = (int)(b[0] | (b[1] << 8)) - 1900;
    t.tm_mon  = b[2] - 1; t.tm_mday = b[3];
    t.tm_hour = b[4]; t.tm_min = b[5]; t.tm_sec = b[6];
    if (t.tm_year < 120 || t.tm_mon < 0 || t.tm_mon > 11 || t.tm_mday < 1) return;
    time_service_set_from_phone(&t);
}

static int read_cb(uint16_t conn, const struct ble_gatt_error* err, struct ble_gatt_attr* attr, void* arg)
{
    (void)conn; (void)arg;
    if (err->status == 0 && attr && attr->om) {
        uint8_t b[16]; uint16_t n = 0;
        ble_hs_mbuf_to_flat(attr->om, b, sizeof b, &n);
        apply(b, n);
    } else if (err->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "okuma hatasi %d", err->status);
    }
    return 0;
}

static int subscribe_cb(uint16_t conn, const struct ble_gatt_error* err, struct ble_gatt_attr* attr, void* arg)
{
    (void)conn; (void)attr; (void)arg;
    ESP_LOGI(TAG, "bildirim aboneligi: %d", err->status);
    return 0;
}

static int chr_cb(uint16_t conn, const struct ble_gatt_error* err, const struct ble_gatt_chr* chr, void* arg)
{
    (void)arg;
    if (err->status == 0 && chr) {
        s_val_handle = chr->val_handle;
        return 0;
    }
    if (err->status == BLE_HS_EDONE && s_val_handle) {
        ble_gattc_read(conn, s_val_handle, read_cb, NULL);
        static const uint8_t on[2] = {0x01, 0x00};   /* CCCD = val+1 (ANCS'te de geçerli varsayım) */
        ble_gattc_write_flat(conn, s_val_handle + 1, on, sizeof on, subscribe_cb, NULL);
    } else if (err->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "karakteristik bulunamadi (%d)", err->status);
    }
    return 0;
}

static int svc_cb(uint16_t conn, const struct ble_gatt_error* err, const struct ble_gatt_svc* svc, void* arg)
{
    (void)arg;
    if (err->status == 0 && svc) {
        ble_gattc_disc_chrs_by_uuid(conn, svc->start_handle, svc->end_handle, &k_chr.u, chr_cb, NULL);
    } else if (err->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "iPhone'da Current Time Service yok (%d)", err->status);
    }
    return 0;
}

static void start_cb(void* arg)
{
    (void)arg;
    if (s_conn == 0xFFFF) return;
    s_val_handle = 0;
    int rc = ble_gattc_disc_svc_by_uuid(s_conn, &k_svc.u, svc_cb, NULL);
    if (rc) ESP_LOGW(TAG, "servis arama baslatilamadi (%d)", rc);
}

void cts_client_on_connected(uint16_t conn_handle)
{
    s_conn = conn_handle;
    if (!s_timer) {
        const esp_timer_create_args_t a = { .callback = start_cb, .arg = NULL, .dispatch_method = ESP_TIMER_TASK,
                                            .name = "cts", .skip_unhandled_events = true };
        esp_timer_create(&a, &s_timer);
    }
    esp_timer_stop(s_timer);
    esp_timer_start_once(s_timer, 2500000);   /* ANCS keşfi bitsin diye 2,5 sn sonra */
}

void cts_client_on_disconnected(void)
{
    s_conn = 0xFFFF; s_val_handle = 0;
    if (s_timer) esp_timer_stop(s_timer);
}

bool cts_client_on_notify(uint16_t conn_handle, uint16_t attr_handle, const uint8_t* data, uint16_t len)
{
    if (conn_handle != s_conn || !s_val_handle || attr_handle != s_val_handle) return false;
    apply(data, len);
    return true;
}
