#pragma once
/**
 * @file notif_prefs.h
 * @brief Bildirim tercihleri (2026-12-07): Apple Watch bildirim aç/kapa mantığı — Sessiz Mod, Rahatsız Etmeyin,
 *        Uyku sırasında (Sleep Focus benzeri), Bildirim Göstergesi, Bildirim Gizliliği, Tam Bildirim İçin Dokun ve
 *        uygulama başına Allow / Send to Notification Center / Off. Ayrıntı ve Apple kaynakları notif_prefs.cpp başında.
 *
 * Tüm ayarlar NVS "nprefs" ad alanında kalıcı. Okuma fonksiyonları her görevden çağrılabilir (bool okuma / kilitli
 * tablo). LVGL'e dokunmaz; yalnız görülen uygulama listesinin NVS'ye yazımı UI görevine (lv_async_call) bırakılır.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "notification_store.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Apple: Apple Watch app > Notifications > <app> > Custom — üç seçenek */
typedef enum {
    NP_APP_ALLOW  = 0,   /* Allow Notifications: bant / kısa görünüm + titreşim + Bildirim Merkezi */
    NP_APP_CENTER = 1,   /* Send to Notification Center: yalnız Bildirim Merkezi (bant yok, titreşim yok, uyandırma yok) */
    NP_APP_OFF    = 2,   /* Notifications Off: saate hiç gelmez (depoya girmez) */
} np_app_mode_t;

#define NP_APPS_MAX 16   /* görülen uygulama listesi (dolunca "Allow"daki en eskisi düşer) */

void notif_prefs_init(void);   /* notification_store_init içinden, açılışta bir kez */

bool notif_prefs_silent(void);          void notif_prefs_set_silent(bool on);
bool notif_prefs_dnd(void);             void notif_prefs_set_dnd(bool on);
bool notif_prefs_dnd_sleep(void);       void notif_prefs_set_dnd_sleep(bool on);
bool notif_prefs_privacy(void);         void notif_prefs_set_privacy(bool on);
bool notif_prefs_indicator(void);       void notif_prefs_set_indicator(bool on);
bool notif_prefs_tap_full(void);        void notif_prefs_set_tap_full(bool on);
/** Rahatsız Etmeyin şu an etkin mi: elle açık YA DA "During Sleep" açık ve gece penceresindeyiz. */
bool notif_prefs_dnd_active(void);
/** Kontrol Merkezi düğmesi: etkinse kapatır (uyku penceresindeyse bu pencere için de), değilse elle açar. */
void notif_prefs_toggle_dnd(void);
/** Uyku penceresi (power_service gece saatleri, varsayılan 21:00–07:00) içinde miyiz. Saat geçersizse false. */
bool notif_prefs_in_sleep_window(void);

np_app_mode_t notif_prefs_app_mode(const char* app_id);
void          notif_prefs_set_app_mode(const char* app_id, np_app_mode_t m);
size_t        notif_prefs_app_count(void);
/** i. görülen uygulama (0 = en son görülen). Çıkış tamponları NULL olabilir. */
bool          notif_prefs_app_at(size_t i, char* app_id, size_t n, uint8_t* category, np_app_mode_t* mode);
/** Depoya içerikli bildirim girince çağrılır (her görevden). Yeni uygulamaysa listeye eklenir. */
void          notif_prefs_note_app(const char* app_id, uint8_t category);
const char*   notif_prefs_mode_name(np_app_mode_t m);   /* "Allow" / "Center" / "Off" */

/* Bir bildirimin nasıl teslim edileceği (Apple mantığı). Bildirim her durumda Bildirim Merkezi'ne (okunmamış) girer;
 * "Off" uygulamalar depoya hiç girmez. */
typedef struct {
    bool banner;    /* bant (ekran açık) / kısa görünüm (ekran kapalı) */
    bool wake;      /* ekranı açar */
    bool haptic;    /* titreşim darbesi */
    bool privacy;   /* yalnız uygulama adı + "Notification"; ayrıntı dokununca */
    bool tap_full;  /* uzun görünüm yalnız dokununca (false: birkaç sn sonra kendiliğinden) */
} np_delivery_t;
np_delivery_t notif_prefs_delivery(const notification_entry_t* n);

/** Gelen arama ekranı açılsın mı (Rahatsız Etmeyin ve uygulama ayarı). Fall / SOS / alarm bu yoldan geçmez. */
bool notif_prefs_call_allowed(const notification_entry_t* n);
/** Gelen arama titreşsin mi (Sessiz Mod kapalı). */
bool notif_prefs_call_haptic(void);

/** Seri komut: "bildirim [sessiz|rahatsiz|uyku|gizlilik|gosterge|dokun on|off] | [uygulama <id|no> izin|merkez|kapali]". */
void notif_prefs_cmd(const char* args, void (*emit)(const char* line));

#ifdef __cplusplus
}
#endif
