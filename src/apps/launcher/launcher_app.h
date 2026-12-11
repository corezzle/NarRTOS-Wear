#pragma once
#include "../../core/app_manager.h"

const app_interface_t* launcher_app_get_interface(void);
/* 2026-12-08: menü arka plandayken görüntü önbelleğini bırak (kadran seçici PSRAM ister) */
void launcher_menu_onbellek_birak(void);
