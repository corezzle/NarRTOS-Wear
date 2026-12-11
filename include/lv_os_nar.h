/**
 * lv_os_nar.h — LVGL 9.2 özel işletim sistemi katmanı (LV_OS_CUSTOM) türleri.
 * 2026-12-07 deney (ui/cizim-seritli), yalnız NAR_DRAW_2CORE=1 iken kullanılır (lv_conf.h).
 * LVGL'in kendi FreeRTOS katmanı (lv_freertos.c) çizim iş parçacıklarını çekirdeğe sabitlemeden açıyor;
 * bu katman 1. çizim birimini 0. çekirdeğe, 2.'yi 1. çekirdeğe sabitler ve önceliği bizim belirlememizi sağlar.
 */
#ifndef LV_OS_NAR_H
#define LV_OS_NAR_H

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

typedef struct {
    TaskHandle_t handle;
    void (*callback)(void *);
    void * user_data;
} lv_thread_t;

typedef struct {
    SemaphoreHandle_t mutex;     /* özyinelemeli muteks */
} lv_mutex_t;

typedef struct {
    SemaphoreHandle_t sem;       /* ikili semafor: sinyal beklemeden önce gelirse kaybolmaz */
} lv_thread_sync_t;

#endif /* LV_OS_NAR_H */
