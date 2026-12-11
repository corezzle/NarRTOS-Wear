#pragma once
#include "../../core/app_manager.h"

/**
 * @brief Card — kişisel kartvizit linkini QR kodu olarak gösterir (2026-12-06).
 *
 * Varsayılan link YOK: her kullanıcı kendi linkini ekler (kullanıcı kararı). Ekleme yolları:
 *  - saatte klavyeyle yazma (Card > Add link / Edit),
 *  - telefondan yapıştırma: herhangi bir BLE terminal uygulamasıyla (nRF Connect, LightBlue) komut
 *    karakteristiğine `kart set <link>` yazmak; USB seri port da aynı komutu kabul eder.
 * Link NVS "card"/"url" anahtarında kalır.
 */
const app_interface_t* card_app_get_interface(void);

/* Komut / ayar arayüzü: link (boşsa ""), kaydet (NULL ya da "" = sil). */
const char* card_app_get_url(void);
bool        card_app_set_url(const char* url);

/* Bir sonraki açılışta doğrudan telefon bağlantısı sayfasını aç (Galeri'den fotoğraf ekleme). */
void card_app_request_portal(void);
