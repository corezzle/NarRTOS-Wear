#pragma once
/**
 * @file notification_banner.h
 * @brief Apple Watch-style notification banner overlay.
 *
 * Yeni bildirim geldiğinde ekran üstünde slide-down overlay gösterir.
 *
 * UX davranışı:
 *   1. Bildirim arrival → ekran wake (power_service)
 *   2. lv_layer_top()'a banner çiz (her app üstünde görünür)
 *   3. App icon + sender + preview, Apple Watch tarzı kompakt format
 *   4. 5 saniye sonra otomatik dismiss (slide-up animasyonu)
 *   5. Tap → Notifications app aç + detail göster
 *   6. Yeni bildirim sırasında varsa eskisini değiştir (replace)
 *
 * Thread safety: notification_store listener BLE task'tan tetiklenir,
 * lv_async_call ile UI thread'e geçer.
 */

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Init — boot'ta bir kez. notification_store_init'ten SONRA çağrılmalı.
 * Banner servisi store'a listener olarak register olur. */
esp_err_t notification_banner_init(void);

/* Şu an gösterilen banner var mı (test/debug için). */
bool notification_banner_is_showing(void);

/* Force dismiss (mesela kullanıcı bir app açtığında). */
void notification_banner_dismiss(void);
/** Dokunuş bandın üstünde mi (ekran koordinatı). */
bool notification_banner_hit(int x, int y);
/** 2026-12-07 (Apple: bilek inince bildirim kapanır, Bildirim Merkezi'nde kalır): ekran kapanırken çağrılır (LVGL kilidi
 *  altında). Bant / kısa görünüm ve bildirim perdesi kapanır; bir sonraki uyanışta kadran ya da açık uygulama görünür. */
void notification_banner_on_display_off(void);
/** 2026-12-07: ekran kapalıyken bu depo olayı UI döngüsünü uyandırmalı mı (main.cpp ui_kick_listener). Bastırılan
 *  (Center / DND / Off), eski ya da içeriksiz bildirim için false → LVGL turu ve CPU kilidi yok. evt = notif_event_type_t. */
bool notification_banner_should_kick(int evt, uint32_t uid);

#ifdef __cplusplus
}
#endif
