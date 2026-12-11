#pragma once
#include <stdint.h>
/** 2026-12-10 kullanıcı: "connected olduğunda gözüksün, bildirim düşsün (Wi-Fi, BLE için)". Saat içi sistem bildirimi:
 *  ekran açıksa bant + bildirim listesi, kapalıysa yalnız liste (ekranı uyandırmaz). Aynı tür tek kayıt (uid sabit). */
#define SISTEM_BILDIRIM_BLE  0x7FFE0001u
#define SISTEM_BILDIRIM_WIFI 0x7FFE0002u
/** sessiz: true → ekran açık olsa da bant / titreşim yok, yalnız liste güncellenir (kısa kopma sonrası yeniden bağlanma) */
void sistem_bildirim(uint32_t uid, const char* uygulama_kimligi, const char* baslik, const char* metin, bool sessiz = false);
