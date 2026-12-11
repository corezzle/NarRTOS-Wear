/**
 * lv_os_nar.c — LVGL 9.2 özel işletim sistemi katmanı (LV_OS_CUSTOM), NAR_DRAW_2CORE=1 deneyi (2026-12-07).
 *
 * Amaç: LVGL'in yazılım çiziminde 2 çizim birimi (LV_DRAW_SW_DRAW_UNIT_CNT=2), her biri kendi iş parçacığında,
 * biri 0. diğeri 1. çekirdekte. UI görevi (0. çekirdek, öncelik 5) yalnız çizim görevlerini dağıtır ve çizim
 * bitene kadar bekler (lv_draw_dispatch_wait_for_request); bu sırada 0. çekirdekteki birim çalışır.
 *
 * Öncelikler (main.cpp ile karşılaştır): ui 5, sensor 4 (1. çekirdek), power 6, mic_raw 12 (1. çekirdek),
 * wo_count 3 (1. çekirdek), activity 2 / vib 2 (1. çekirdek).
 *   - 0. çekirdek birimi NAR_DRAW_PRIO_C0 (3): UI'nın altında (UI zaten bekliyor), Wi-Fi/BLE görevlerinin altında.
 *   - 1. çekirdek birimi NAR_DRAW_PRIO_C1 (2): activity/vib ile EŞİT → 1 ms dilimle paylaşır, sürekli kaydırma
 *     animasyonunda bile titreşim/aktivite aç kalmaz; sensor (4), mic (12), power (6) çizimi her an keser.
 *     1. çekirdeğin IDLE görevi animasyon boyunca çalışamayabilir: görev bekçisi IDLE1'i izlemiyor (sdkconfig
 *     CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1 kapalı).
 * Yığınlar iç RAM'de (LV_DRAW_THREAD_STACK_SIZE, lv_conf.h): PSRAM yığını çizimi yavaşlatır.
 */
#include "lvgl.h"

#if LV_USE_OS == LV_OS_CUSTOM

#include "esp_log.h"

#ifndef NAR_DRAW_PRIO_C0
#define NAR_DRAW_PRIO_C0 3
#endif
#ifndef NAR_DRAW_PRIO_C1
#define NAR_DRAW_PRIO_C1 2
#endif

static const char * TAG = "lv_os_nar";

static void thread_entry(void * arg)
{
    lv_thread_t * t = (lv_thread_t *)arg;
    t->callback(t->user_data);
    t->handle = NULL;
    vTaskDelete(NULL);
}

lv_result_t lv_thread_init(lv_thread_t * thread, lv_thread_prio_t prio, void (*callback)(void *), size_t stack_size,
                           void * user_data)
{
    (void)prio;   /* LVGL'in önerisi yerine çekirdek başına sabit öncelik (yukarıdaki açıklama) */
    static int s_n = 0;
    const int core = (s_n++) & 1;
    thread->callback  = callback;
    thread->user_data = user_data;
    thread->handle    = NULL;
    const UBaseType_t p = core == 0 ? NAR_DRAW_PRIO_C0 : NAR_DRAW_PRIO_C1;
    if (xTaskCreatePinnedToCore(thread_entry, core == 0 ? "lv_ciz0" : "lv_ciz1",
                                (uint32_t)stack_size, thread, p, &thread->handle, core) != pdPASS) {
        ESP_LOGE(TAG, "cizim is parcacigi acilamadi (cekirdek %d, yigin %u B)", core, (unsigned)stack_size);
        return LV_RESULT_INVALID;
    }
    ESP_LOGI(TAG, "[perf] cizim birimi cekirdek %d, oncelik %u, yigin %u B", core, (unsigned)p, (unsigned)stack_size);
    return LV_RESULT_OK;
}

lv_result_t lv_thread_delete(lv_thread_t * thread)
{
    if (thread->handle) vTaskDelete(thread->handle);
    thread->handle = NULL;
    return LV_RESULT_OK;
}

lv_result_t lv_mutex_init(lv_mutex_t * mutex)
{
    mutex->mutex = xSemaphoreCreateRecursiveMutex();
    return mutex->mutex ? LV_RESULT_OK : LV_RESULT_INVALID;
}

lv_result_t lv_mutex_lock(lv_mutex_t * mutex)
{
    if (!mutex->mutex) return LV_RESULT_INVALID;
    return xSemaphoreTakeRecursive(mutex->mutex, portMAX_DELAY) == pdTRUE ? LV_RESULT_OK : LV_RESULT_INVALID;
}

lv_result_t lv_mutex_lock_isr(lv_mutex_t * mutex)
{
    /* Özyinelemeli muteks kesmede alınamaz; LVGL bunu yalnız lv_lock_isr'de kullanır (projede çağrılmıyor). */
    (void)mutex;
    return LV_RESULT_INVALID;
}

lv_result_t lv_mutex_unlock(lv_mutex_t * mutex)
{
    if (!mutex->mutex) return LV_RESULT_INVALID;
    return xSemaphoreGiveRecursive(mutex->mutex) == pdTRUE ? LV_RESULT_OK : LV_RESULT_INVALID;
}

lv_result_t lv_mutex_delete(lv_mutex_t * mutex)
{
    if (mutex->mutex) vSemaphoreDelete(mutex->mutex);
    mutex->mutex = NULL;
    return LV_RESULT_OK;
}

lv_result_t lv_thread_sync_init(lv_thread_sync_t * sync)
{
    sync->sem = xSemaphoreCreateBinary();
    return sync->sem ? LV_RESULT_OK : LV_RESULT_INVALID;
}

lv_result_t lv_thread_sync_wait(lv_thread_sync_t * sync)
{
    if (!sync->sem) return LV_RESULT_INVALID;
    return xSemaphoreTake(sync->sem, portMAX_DELAY) == pdTRUE ? LV_RESULT_OK : LV_RESULT_INVALID;
}

lv_result_t lv_thread_sync_signal(lv_thread_sync_t * sync)
{
    if (!sync->sem) return LV_RESULT_INVALID;
    xSemaphoreGive(sync->sem);
    return LV_RESULT_OK;
}

lv_result_t lv_thread_sync_signal_isr(lv_thread_sync_t * sync)
{
    if (!sync->sem) return LV_RESULT_INVALID;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(sync->sem, &woken);
    portYIELD_FROM_ISR(woken);
    return LV_RESULT_OK;
}

lv_result_t lv_thread_sync_delete(lv_thread_sync_t * sync)
{
    if (sync->sem) vSemaphoreDelete(sync->sem);
    sync->sem = NULL;
    return LV_RESULT_OK;
}

#endif /* LV_USE_OS == LV_OS_CUSTOM */
