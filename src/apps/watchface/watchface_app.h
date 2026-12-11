#pragma once
/**
 * @brief WatchFace App - Default home screen.
 *
 * Displays: Time, Date, Battery %, Step count
 * Registers with AppManager via watchface_app_get_interface().
 *
 * LVGL objects are created in on_start(), destroyed in on_stop().
 * Battery and step count labels are updated via EVENT_BATTERY_LEVEL
 * and EVENT_STEP_COUNT events dispatched through on_event().
 */

#include "../../core/app_manager.h"

const app_interface_t* watchface_app_get_interface(void);
/** Etkin kadranın adı (seçici açıkken "Selector"); UI profilleyici için, işaretçi sabit dizge (2026-12-07). */
const char* watchface_app_prof_face(void);
/* 2026-12-07: kadran seçici açıksa kapat (ekran kapanınca, Apple düzenleme kipi gibi; test için `perde kapat`).
 * LVGL kilidi altında çağrılır. */
void watchface_app_close_selector(void);
