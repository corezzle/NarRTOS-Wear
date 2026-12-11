/**
 * @file notif_center.h
 * @brief Bildirim merkezi perdesi (2026-12-05): kontrol merkezi gibi üstten iner, altındaki uygulama durmaz.
 * İçerik notifications_app arayüzüdür (lv_layer_top üzerindeki tam ekran kapta). Hareketler ui_service'te.
 * 2026-12-07: giriş / çıkış yaylı (perde_yay.h), hareket boyunca çizim kompozitörde (kompozitor_perde_*).
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
void notif_center_open(uint32_t uid);   /* uid != 0 → o bildirimin ayrıntısı açılır */
void notif_center_close(void);
void notif_center_close_now(void);   /* animasyonsuz (ekran kapanırken) */
bool notif_center_is_open(void);
/** y0'dan başlayan yukarı kaydırma perdeyi kapatabilir mi (ayrıntı kapalı; liste kayıyorsa yalnız alt kenar). */
bool notif_center_can_close_by_swipe(int y0);
/** Yatay "geri": ayrıntı açıksa listeye, değilse perdeyi kapat. */
void notif_center_back(void);
/** 2026-12-07 (watchOS 10+): alttan yukarı sürükleyerek kapatma — dy (≤ 0) kadar taşı; bırakınca kapat ya da geri
 *  yayla. v_px_s: bırakma hızı (px/sn, + aşağı), yaya başlangıç hızı olarak aktarılır. */
void notif_center_drag_to(int dy);
void notif_center_drag_end(bool close, int v_px_s);
/** 2026-12-07 (watchOS 10+): kadranda üstten aşağı çekerek açma, perde parmağı birebir izler.
 *  arm(dy): jest tanındı (UI okuma geri çağrısında, eşzamanlı); begin(): perdeyi oluşturur (lv_async_call ile);
 *  to(dy): parmağı izle; end(open, v): bırakınca açık konuma ya da geri (kapanır) yayla. */
void notif_center_pull_arm(int dy);
void notif_center_pull_begin(void);
void notif_center_pull_to(int dy);
void notif_center_pull_end(bool open, int v_px_s);
#ifdef __cplusplus
}
#endif
