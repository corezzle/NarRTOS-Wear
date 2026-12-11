#pragma once
/**
 * @file location_app.h
 * @brief Location uygulaması (APP_ID_LOCATION, 2026-12-07): Wi-Fi oda bulma — durum, ayar (kullanım ayarı + pil
 *        maliyeti), yerler (ekle / yeniden kaydet / ad değiştir / sil). Servis: services/location_service.h.
 */
#include "../../core/app_manager.h"

const app_interface_t* location_app_get_interface(void);
