/**
 * @file sistem_bildirim.cpp
 * @brief Saat içi sistem bildirimi (Wi-Fi / Bluetooth bağlandı). Bkz. sistem_bildirim.h.
 */
#include "sistem_bildirim.h"
#include "notification_store.h"
#include "power_service.h"
#include <esp_timer.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

void sistem_bildirim(uint32_t uid, const char* uygulama_kimligi, const char* baslik, const char* metin, bool sessiz)
{
    static notification_entry_t e;   /* yığında değil (çağıran görevlerin yığını dar olabilir) */
    memset(&e, 0, sizeof e);
    e.uid = uid;
    e.category = NOTIF_CAT_OTHER;
    snprintf(e.app_id, sizeof e.app_id, "%s", uygulama_kimligi ? uygulama_kimligi : "nar.sistem");
    snprintf(e.title, sizeof e.title, "%s", baslik ? baslik : "");
    snprintf(e.message, sizeof e.message, "%s", metin ? metin : "");
    e.received_us = esp_timer_get_time();
    e.date = time(NULL);
    /* ekran kapalıyken bant / uyanma yok: her yeniden bağlanmada saat uyanıp pil harcamasın, yalnız listeye girer */
    e.alert = !sessiz && power_service_get_state() != POWER_STATE_DISPLAY_OFF;
    notification_store_add(&e, notification_store_get(uid) != NULL);
}
