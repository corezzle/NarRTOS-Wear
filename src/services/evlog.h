/**
 * @file evlog.h
 * @brief Kalıcı olay günlüğü (2026-12-05): flash halkası, yeniden başlatmada ve güç kesilince silinmez.
 *
 * Neden: "tuşa basınca ekran açılmadı" gibi sorunlar yeniden başlatma sonrası teşhis edilemiyordu (seri log ve RTC
 * kayıtları kayboluyor). Her olay 8 bayt: zaman (yerel time_t; saat geçersizse açılıştan beri sn, bit31 işaretli),
 * kod, iki parametre. `olay [n]` komutu okur.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EV_BOOT = 1,        /* a: esp_reset_reason, b: PMIC (açılış<<8 | kapanış) nedeni */
    EV_WAKE,            /* a: power_wake_source_t (ekran kapalıdan açıldı) */
    EV_SCREEN_OFF,
    EV_BLE_CONN,
    EV_BLE_DISC,        /* b: HCI nedeni */
    EV_FALL_CAND,       /* b: tepe mg */
    EV_FALL_ALERT,      /* b: tahmini cm */
    EV_FALL_SOS,
    EV_BUSY,            /* a: uyku %, b: boşta ‰ (iki çekirdek, en çok 2000) */
    EV_BAT,             /* a: %, b: mV */
    EV_CHG,             /* a: 1 = USB/şarj takıldı, 0 = çıkarıldı */
    EV_POWEROFF,        /* a: 1 yan tuş, 2 PMIC güç tuşu, 3 ayarlar */
    EV_PWRKEY_SHORT,
    EV_FALL_OK,         /* kullanıcı "I'm OK" bastı */
    /* 2026-12-06 ölçüm altyapısı (pil testi 9 raporu §5): 5 dk'lık özet, ayar değişikliği, düşme ayrıntısı */
    EV_STAT_A,          /* 5 dk: a = hafif uyku %, b = ekran açık sn */
    EV_STAT_B,          /* 5 dk: a = BLE APB kilidi %, b = I2C işlem sayısı */
    EV_STAT_C,          /* 5 dk: a = en uzun UI karesi / 4 ms (255 = ≥1 sn), b = IMU kesme sayısı */
    EV_SETTING,         /* a = profil | bilek<<4 | dokunmatik-uyku<<5 | yeni-bilek-algoritması<<6, b = parlaklık */
    EV_FALL_INFO,       /* düşme doğrulandı: a = hareket std × 100 (g), b = kol yönü değişimi (derece, 0xFFFF bilinmiyor) */
    EV_TOUCH_WAKE,      /* dokunmatik standby dönüşü yavaş / hatalı: a = 1 tamam 0 hata, b = ms */
    EV_WR_REJ,          /* 5 dk: bilek tetiği reddedildi — a = önce-aşağı yok, b = bekleme tutmadı (2026-12-06) */
    EV_DRIVE,           /* 2026-12-07 DADA sürüş durumu: a = 1 başladı (b = patlama no) / 0 bitti (b = süre dk) */
    EV_DADA,            /* 2026-12-07 DADA patlaması (yalnız `spor dada kayit on`): a = poz | sürüş<<1 | rms mg<<2,
                           b = min(R×2000, 1023) | f* dizini<<10 (f* = 10 + dizin × 50/512 Hz) */
    EV_ROOM,            /* 2026-12-07 Wi-Fi oda bulma: oda değişti — a = yer dizini + 1 (0 = Unknown), b = güven × 1000 */
    EV_HOSP_CODE,       /* 2026-12-08 hastane acil durum kodu gönderildi: a = 0 mavi, 1 beyaz, 2 pembe, 3 kırmızı */
    EV_NAV,             /* 2026-12-09 teşhis (kolda istemeden menü / menüden kadrana zor dönüş): a = 1 kadran→menü kaydırma,
                           2 kadran→menü üst tuş, 3 menü→kadran kaydırma (kenardan), 4 menüde kenara yakın ama kenar dışı
                           yatay kaydırma (geri sayılmadı), 6 kadran→kartvizit kaydırma; b = (başlangıç x / 2) << 8 | min(|dx|, 255). */
    EV_ESD,             /* 2026-12-10 ESD bekçisi: a = 1 ekran yeniden kuruldu (TE kesildi, b = kaçıncı), 2 dokunmatik
                           sıfırlandı (b = 1 okuma hatası dizisi, 2 aynı noktada takılı basılı) */
} ev_code_t;

typedef struct __attribute__((packed)) { uint32_t t; uint8_t code, a; uint16_t b; } ev_rec_t;

void   evlog_init(void);
void   evlog_add(ev_code_t code, uint8_t a, uint16_t b);
/** 2026-12-07 (akıcılık): flash'a yazmadan RAM kuyruğuna ekler (16 kayıt; zaman damgası EKLEME anında alınır).
 *  UI görevinden (uyanış yolu) çağrılır: flash silme / yazma UI döngüsünü tutmasın. Kuyruğu güç görevinin 1 sn'lik
 *  turu evlog_flush() ile yazar. Sıra korunur: evlog_add() kendi kaydından önce kuyruğu boşaltır. Kuyruk doluysa
 *  kayıt kaybolmasın diye o anda senkron yazılır (nadir). */
void   evlog_add_async(ev_code_t code, uint8_t a, uint16_t b);
/** Bekleyen RAM kayıtlarını flash'a yazar (güç görevi). */
void   evlog_flush(void);
size_t evlog_count(void);
bool   evlog_get(size_t i_from_newest, ev_rec_t* out);   /* 0 = en yeni */
const char* evlog_name(uint8_t code);

#ifdef __cplusplus
}
#endif
