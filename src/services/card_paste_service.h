#pragma once
/**
 * @file card_paste_service.h
 * @brief Telefondan kartvizit linki yapıştırma (2026-12-06).
 *
 * Saat kısa süreli şifreli bir Wi-Fi erişim noktası açar (WPA2, rastgele şifre); ekrandaki Wi-Fi QR'ı iPhone kamerasıyla
 * okutulunca telefon ağa katılır, "giriş sayfası" (captive portal) kendiliğinden açılır: kopyalanan link kutuya
 * yapıştırılır, Save. Bütün DNS sorguları saate yönlenir (iOS captive.apple.com denetimi sayfayı açtırır).
 * Güç: Wi-Fi yalnız bu ekran açıkken, en çok CARD_PASTE_TIMEOUT_S; link gelince ya da iptalde hemen kapanır
 * (guc-kurallari §2.7: Wi-Fi kendiliğinden açılmaz, iş bitince kapanır).
 */
#include <stdbool.h>
#include <stddef.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CARD_PASTE_TIMEOUT_S 300

esp_err_t card_paste_start(void);
void      card_paste_stop(void);
bool      card_paste_running(void);
bool      card_paste_take_done(void);                 /* link kaydedildiyse bir kez true */
void      card_paste_wifi_qr(char* out, size_t n);    /* "WIFI:T:WPA;S:...;P:...;;" */
bool      card_paste_client_joined(void);             /* telefon ağa katıldı → ikinci QR (sayfa URL'si) */
int       card_paste_photos(void);                    /* bu oturumda gelen fotoğraf sayısı */
bool      card_paste_take_net(char* ssid, size_t sn, char* pass, size_t pn);   /* yeni Wi-Fi bilgisi */
void      card_paste_set_ssid_hint(const char* ssid);
bool      card_paste_mqtt_saved(void);                  /* bu oturumda MQTT sunucu bilgisi kaydedildi */   /* Wi-Fi formunda hazır ağ adı; NULL/"" = boş */

#ifdef __cplusplus
}
#endif
