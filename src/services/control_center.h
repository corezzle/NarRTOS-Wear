#pragma once
#include <stdint.h>
/**
 * control_center — Apple Watch style overlay (2026-12-07: watchOS 10+, slides UP from the bottom).
 *
 * Shows a full-screen panel containing quick toggles:
 *   WiFi | Bluetooth | Location | Do Not Disturb | Silent Mode | Battery
 *
 * 2026-12-07 (watchOS 10+): Open = yan (üst) tuş kısa basış (app_manager). Kadranda üstten aşağı artık Bildirim
 * Merkezi'ni açar. Panel alttan yukarı yaylı girer (perde_yay.h), aynı yoldan çıkar. Close = tuşa tekrar basış,
 * AŞAĞI sürükleme (parmağı izler, eşik / hız geçmezse geri yaylanır, ui_service), arka plana dokunma, alt tuş,
 * ekran kapanması. Hareket boyunca çizim kompozitörde (kompozitor_perde_*), olmazsa LVGL.
 *
 * Runs entirely on lv_layer_top() — overlays any active app screen.
 * Must be called from the LVGL task (Core 0).
 */

#ifdef __cplusplus
extern "C" {
#endif

/** Call once after app_manager_init(), before the main LVGL loop. */
void control_center_init(void);

/** Slide panel up from the bottom (spring) — no-op if already open. */
void control_center_open(void);

/** Slide panel down out of the screen (spring) — no-op if already closed. */
void control_center_close(void);

/** Animasyonsuz kapat (ekran kapanırken). */
void control_center_close_now(void);
/** Sürükleyerek kapatma: dy (≥ 0) kadar aşağı taşı; end(close, v) bırakınca kapat ya da geri yayla.
 *  v_px_s: bırakma hızı (px/sn, + aşağı), yaya başlangıç hızı olarak aktarılır. */
void control_center_drag_to(int dy);
void control_center_drag_end(bool close, int v_px_s);

/** Returns true while the panel is visible (including during close animation). */
bool control_center_is_open(void);

/** 2026-12-07 teşhis ([beat]): son okumadan beri en uzun canlı güncelleme (cc_live_cb) süresi, µs; okuyunca sıfırlanır. */
uint32_t control_center_take_live_max_us(void);

#ifdef __cplusplus
}
#endif
