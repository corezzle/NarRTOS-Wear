#pragma once
#include <stddef.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
/**
 * @brief Power Service - Battery monitoring and sleep state machine.
 *
 * State machine:
 *
 *   ACTIVE ──(inactivity 30s)──► DIM ──(5s)──► DISPLAY_OFF ──(inactivity 10min)──► DEEP_SLEEP
 *      ▲                          │                  │
 *      └──(touch/button/WOM)──────┘                  │
 *      └──(touch/button/WOM)─────────────────────────┘
 *
 * Deep sleep: esp_deep_sleep_start() with RTC wakeup (alarm) or EXT0 (button/WOM).
 */

#include <stdint.h>

typedef enum {
    POWER_STATE_ACTIVE       = 0,
    POWER_STATE_DIM          = 1,
    POWER_STATE_DISPLAY_OFF  = 2,
    POWER_STATE_DEEP_SLEEP   = 3,
} power_state_t;

/** Hangi olayın aktiviteyi tetiklediğini ayırt etmek için.
 *  Sahte uyandırmaları teşhis ederken log'a yazılır. */
typedef enum {
    POWER_WAKE_SRC_UNKNOWN     = 0,
    POWER_WAKE_SRC_TOUCH       = 1,  // ekran tap (ACTIVE iken normal etkileşim)
    POWER_WAKE_SRC_TOUCH_OFF   = 2,  // DISPLAY_OFF'tan ekran dokunuşuyla uyanma
    POWER_WAKE_SRC_TOUCH_DIM   = 3,  // DIM'den ekran dokunuşuyla uyanma
    POWER_WAKE_SRC_BTN_TOP     = 4,
    POWER_WAKE_SRC_BTN_BOTTOM  = 5,
    POWER_WAKE_SRC_WOM         = 6,  // wrist-up (ICM42670 INT1)
    POWER_WAKE_SRC_NOTIF       = 7,  // bildirim bandı (2026-12-05)
    POWER_WAKE_SRC_COUNT
} power_wake_source_t;

void          power_service_init(void);
void          power_service_update(void);
power_state_t power_service_get_state(void);
/** Son kesintisiz pil diliminin özeti (süre, yüzde/gerilim düşüşü, ortalama akım tahmini). */
void power_service_battery_log(char* out, size_t n);
/** Güç görevini hemen çalıştır (hareket/eğim olayı → bilek kaldırma kontrolü). */
void power_service_kick(void);
/* 2026-12-06 bilek kaldırma: yüz yukarı bekleme süresi (ms, NVS pwr/wr_hold; komut `bilek bekle <ms>`) */
uint16_t power_service_wrist_hold_ms(void);
/* 2026-12-06 gece parlaklığı (ortam ışığı sensörü yok; saat aralığıyla) */
void     power_service_night_get(bool* en, uint8_t* on_h, uint8_t* off_h, uint8_t* bright);
void     power_service_night_set(bool en, uint8_t on_h, uint8_t off_h, uint8_t bright);
void     power_service_set_wrist_hold_ms(uint16_t ms);
void power_service_set_task(TaskHandle_t t);

/** Call on any user interaction to reset inactivity timer.
 *  @param src Tetikleyici kaynak — sahte wake teşhisi için log'a yazılır. */
void          power_service_user_activity(power_wake_source_t src);

/** Immediately enter deep sleep (e.g., on critical low battery). */
void          power_service_enter_deep_sleep(void);

/**
 * Deep sleep'e gir ama N saniye sonra RTC timer ile UYANDIRMA da aktif olsun.
 * Mevcut button (EXT1) wake source'larına ek olarak ESP_SLEEP_WAKEUP_TIMER da
 * tetiklenir. Sync wake feature'ı için kullanılır: cihaz periyodik uyanır,
 * WiFi açar, heartbeat + OTA check yapar, sonra tekrar uyur.
 *
 * @param seconds Uyumadan önceki uyanma süresi (saniye). 0 = sadece button wake.
 */
void          power_service_enter_deep_sleep_with_timer(uint32_t seconds);

/**
 * Mevcut boot, deep sleep timer wake'ten mi geliyor? main.cpp boot path'inde
 * handle_wakeup_reason set eder; sync_wake_task bunu kontrol edip OTA check
 * + tekrar sleep flow'unu çalıştırır.
 */
bool          power_service_is_sync_wake(void);

/**
 * v1.0.1 fix (Bug #4): Mevcut boot, alarm timer wake'ten mi geliyor?
 * Deep sleep'e girmeden önce bir sonraki alarm sync interval'dan erken ise
 * RTC slow memory'de işaretlenir. handle_wakeup_reason bunu okur ve sync
 * wake olarak işaretlemekten kaçınır → UI normal spawn olur → alarm fire.
 */
bool          power_service_is_alarm_wake(void);

/**
 * v1.0.1 fix (Bug #4): Alarm wake flag'ini oku ve temizle.
 * alarm_service_init kullanır: alarm wake ise s_last_min=-1 bırakır →
 * mevcut dakikadaki alarmı tick_cb yakalar; değilse mevcut dakikaya set
 * eder → geçmiş alarmları refire etmez.
 */
bool          power_service_consume_alarm_wake(void);

/* Session 34: kullanıcı parlaklık seviyesi — TEK KAYNAK.
 * Daha önce seviye settings_app içinde static duruyordu ve power_service her
 * uyanışta co5300_set_brightness(255) yazdığı için kullanıcının seçimi ilk
 * ekran kapanışında kayboluyordu. Artık burada tutulur, NVS'e yazılır;
 * Control Center ile Ayarlar aynı değeri paylaşır. 10-255'e kırpılır
 * (0 = ekran kapalı görünür, kasten yasak). */
void          power_service_set_brightness(uint8_t level);
/** Pil profili: karartma/kapanma süresi, ekran kapalıyken dokunmatik uykusu, bilek kaldırma, sensör yoklama. */
void          power_service_set_profile(uint32_t dim_ms, uint32_t off_ms, bool touch_sleep, bool wrist_raise,
                                        uint16_t off_poll_ms);
bool          power_service_touch_sleep(void);   /* etkin: profil uyutur VE Tap to Wake kapalı */
bool          power_service_tap_wake(void);
/* 2026-12-09: ekran kapalıyken ölçülen hafif uyku oranı 0..1 (USB'siz 5 dk pencereler, EMA); < 0 = ölçüm yok.
 * mqtt_acikken: son ölçüm MQTT açıkken mi alındı. */
float         power_service_kapali_uyku(bool* mqtt_acikken);
void          power_service_set_tap_wake(bool on);   /* 2026-12-07, kalıcı */
uint16_t      power_service_off_poll_ms(void);
/** 2026-12-07: USB bağlı ya da şarj oluyor / dolu (PMIC) → harici besleme; I²C yapmaz (güç turunun önbelleği). */
bool          power_service_ext_power(void);
/** Kara kutu: işlemcinin meşgul kaldığı dakikalar (RTC belleği). */
void          power_service_busy_log(void (*out)(const char*));
uint8_t       power_service_get_brightness(void);
/** 2026-12-07 kontrol merkezi: ekranda görünen gerçek seviye (gece sınırı dahil) ve sınır şu an devrede mi. */
uint8_t       power_service_get_effective_brightness(void);
bool          power_service_night_limit_active(void);
/** Gece sınırını değiştir (kalıcı); sınır devredeyse ekran hemen güncellenir. */
void          power_service_set_night_brightness(uint8_t level);

