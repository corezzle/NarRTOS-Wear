#pragma once
/**
 * @file workout_app.h
 * @brief Workout uygulaması (Apple Workout düzeni) ve otomatik algılama arayüzü (2026-12-06).
 *        Bkz. workout_app.cpp (kaynaklar), workout_prompt.cpp, services/workout_service.h.
 */
#include <lvgl.h>
#include <stdint.h>
#include "../../services/workout_service.h"

/* lv_async_call geri çağrısı: arg = wo_det_ev_t* (çağıranın kalıcı belleği). UI görevinde çalışır. */
void workout_prompt_event(void* ev);
/* Açık oturumu göster (uygulama önde değilse açar). */
void workout_app_show_active(void);
/* Bitmiş oturumun özetini göster (bitiş hatırlatmasından "End"). */
void workout_app_show_summary(const wo_live_t* L);
/* Kısa bilek dokunuşu (GPIO18 motor; Apple bildirim haptiği). Yalnız UI görevinden. */
void workout_haptic(uint32_t ms);
/* Spor simgesi: yuvarlak zemin + glif (yürüyüş / koşu) ya da baş harf. */
lv_obj_t* workout_sport_icon(lv_obj_t* parent, uint8_t sport, int32_t d);
