/**
 * @file cts_client.h
 * @brief iPhone Current Time Service (0x1805) istemcisi — Bluetooth ile saat eşitleme (2026-12-05).
 * Bağlanıp eşleşince 2 sn sonra servis bulunur, Current Time (0x2A26... 0x2A2B) okunur ve bildirimlere abone
 * olunur (iPhone saat değişince / saat dilimi değişince yollar). Wi-Fi gerekmez.
 */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void cts_client_on_connected(uint16_t conn_handle);
void cts_client_on_disconnected(void);
/** ble_service NOTIFY_RX'ten: kendi tutamacıysa işler, true döner. */
bool cts_client_on_notify(uint16_t conn_handle, uint16_t attr_handle, const uint8_t* data, uint16_t len);
#ifdef __cplusplus
}
#endif
