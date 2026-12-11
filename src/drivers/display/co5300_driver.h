#pragma once
/**
 * @brief CO5300 AMOLED Display Driver
 *
 * Interface: QSPI (4-bit SPI), 410x502 resolution
 * Connected via ESP32-S3 SPI2_HOST with DMA
 *
 * Strategy:
 *  - esp_lcd panel API → portable, DMA-backed
 *  - Partial refresh via TE (Tearing Effect) pin to prevent tearing
 *  - Two PSRAM frame buffers for double-buffering (swap on flush complete)
 *  - LVGL flush callback signals DMA complete via semaphore (zero-copy)
 */

#include <esp_err.h>
#include <stdint.h>
#include <stdbool.h>
#include <lvgl.h>

// ─── Display Geometry ────────────────────────────────────────────────────────
// #ifndef guard'ları build flag ile çözünürlük ezilebilsin diye (saat: 410×502).
#ifndef CO5300_H_RES
#define CO5300_H_RES    410
#endif
#ifndef CO5300_V_RES
#define CO5300_V_RES    502
#endif
#define CO5300_COLOR_SIZE 2   // RGB565 = 2 bytes/pixel

// ─── CO5300 Register Definitions ─────────────────────────────────────────────
#define CO5300_CMD_SWRESET  0x01
#define CO5300_CMD_SLPIN    0x10
#define CO5300_CMD_SLPOUT   0x11
#define CO5300_CMD_NORON    0x13
#define CO5300_CMD_INVON    0x21   // AMOLED: inversion ON for correct colors
#define CO5300_CMD_DISPOFF  0x28
#define CO5300_CMD_DISPON   0x29
#define CO5300_CMD_CASET    0x2A
#define CO5300_CMD_RASET    0x2B
#define CO5300_CMD_RAMWR    0x2C
#define CO5300_CMD_MADCTL   0x36
#define CO5300_CMD_COLMOD   0x3A   // Color format: 0x55 = RGB565
#define CO5300_CMD_WRCTRLD  0x53   // Brightness control

// ─── Public API ───────────────────────────────────────────────────────────────

/**
 * Initialize CO5300: SPI bus, reset sequence, init commands, DMA buffers.
 * Must be called before LVGL init.
 */
esp_err_t co5300_init(void);

/**
 * co5300_init tamamlandı mı (QSPI hattı kuruldu, panel komutları gönderildi)?
 * Ekransız tasma derlemesinde ekran veri pinini (D2/GPIO6) başka bir girişe
 * (piezo) devretmeden önce bunun true olması beklenir; aksi hâlde ekran init'i
 * pini geri alır. Her ekran varyantı aynı sembolü verir.
 */
bool co5300_is_ready(void);

/** Sütun ofseti (panelin VRAM içindeki yatay başlangıcı). Çift sayıya yuvarlanır; ekran yeniden çizilir. */
int  co5300_get_col_offset(void);
void co5300_set_col_offset(int off);
int  co5300_get_row_offset(void);
void co5300_set_row_offset(int off);
/** 180° döndürme ve 4 hat / 1 hat piksel kipi (teşhis; çağıran LVGL kilidini tutmalı). */
/** Panele ham komut (teşhis: MADCTL vb.). Çağıran LVGL kilidini tutmalı. */
esp_err_t co5300_raw_cmd(uint8_t cmd, const uint8_t* data, size_t len);
bool co5300_get_rotate180(void);
void co5300_set_rotate180(bool on);
/** Performans sayaçları (okununca sıfırlanır). */
typedef struct {
    uint32_t flushes;    /* flush_cb çağrısı */
    uint32_t pixels;     /* gönderilen piksel */
    uint32_t tx_us;      /* DMA aktarım süresi toplamı (kuyruğa veriliş → bitiş) */
    uint32_t block_us;   /* flush_cb içinde geçen süre (önceki aktarımı bekleme + pencere komutları) */
    uint32_t direct;     /* 2026-12-07: oyunun doğrudan aktarımı (co5300_push_frame) sayısı */
    uint32_t direct_px;  /* doğrudan gönderilen piksel */
    uint32_t direct_us;  /* doğrudan aktarım süresi toplamı (eşzamanlı, bitişe kadar) */
    /* 2026-12-07 NAR_STRIP_RENDER (iç RAM şeridi + PSRAM ayna kare): */
    uint32_t strips;     /* şerit flush'ı (her biri aynaya kopyalanır) */
    uint32_t async_n;    /* GDMA (esp_async_memcpy) ile aynaya kopyalanan şerit */
    uint32_t copy_us;    /* CPU kopyası + GDMA kuyruklama süresi (flush_cb içinde) */
    uint32_t send_us;    /* kare sonunda aynadan panele gönderim (flush_cb içinde bloklanan süre) */
    uint32_t mirror_px;  /* aynadan gönderilen piksel */
    uint32_t direct_strip; /* tek şeritlik kare: iç RAM şeridinden doğrudan gönderildi */
    uint32_t legacy_frames; /* ayna eski (oyun doğrudan aktarımı / döndürme) → şerit şerit gönderilen kare */
    /* 2026-12-07 ping-pong yolunda: tx_us = alanın gönderimi (kopya+çevirme+DMA, ekran_tx'te), block_us = flush_cb
     * süresi + LVGL'in flush_wait_cb'de gönderimi beklediği süre. */
} co5300_perf_t;
void co5300_perf_take(co5300_perf_t* out);

int  co5300_get_pclk_mhz(void);
esp_err_t co5300_set_pclk_mhz(int mhz);
bool co5300_get_quad(void);
esp_err_t co5300_set_quad(bool on);

/**
 * LVGL flush callback.
 * Called by LVGL when a region is ready to be sent to the display.
 * Uses DMA; signals lv_display_flush_ready() on DMA-complete ISR.
 */
void co5300_lvgl_flush_cb(lv_display_t* disp, const lv_area_t* area, uint8_t* px_map);

#if NAR_FB_DOUBLE
/**
 * 2026-12-07 (NAR_FB_DOUBLE): LVGL flush bekleme geri çağrısı (lv_display_set_flush_wait_cb). flush_cb alanı
 * "ekran_tx" görevine bırakıp hemen döner; LVGL öbür tampona çizer ve bir sonraki flush'tan önce bununla gönderimin
 * bitmesini bloklu bekler (meşgul döngü yok). Bekleme süresi [perf] "bekleme" sayacına eklenir.
 */
void co5300_lvgl_flush_wait_cb(lv_display_t* disp);
#endif

/**
 * Oyun doğrudan aktarımı (2026-12-07): PSRAM'deki RGB565 tampondan (x, y, w, h) dikdörtgenini LVGL'i atlayarak panele
 * gönderir. Adresleme (CASET/RASET, sütun/satır ofseti) LVGL flush'ı ile aynı; aktarım yolu da aynı
 * (hızlı yol, olmazsa sabit iç RAM tamponundan bantlar). Önce LVGL'in uçuştaki aktarımının bitmesi beklenir.
 * 2026-12-07: ping-pong yol açıkken (NAR_FB_DOUBLE/NAR_SWAP_IN_FLUSH) tampon LVGL yerel (küçük uç) RGB565 kabul
 * edilir ve kopyada panelin büyük uç sırasına çevrilir; tampon değiştirilmez.
 * EŞZAMANLI: dönüşte aktarım bitmiştir, tampon hemen yeniden çizilebilir.
 *   fb        : tamponun (0,0) pikseli;  stride_px : tampon satır genişliği (piksel)
 *   x, w      : çift olmalı (CO5300 sütun kuralı)
 * Çağıran LVGL kilidini tutmalı (UI görevi; oyun zamanlayıcısı zaten öyle). Hata dönerse (yazılım 180° döndürmesi
 * açık: ESP_ERR_NOT_SUPPORTED, aktarım hatası) çağıran LVGL yoluna (invalidate) dönmeli.
 */
esp_err_t co5300_push_frame(const uint16_t* fb, int stride_px, int x, int y, int w, int h);

#if NAR_KOMPOZITOR
/**
 * 2026-12-07 kompozitör: tam ekranı (410×502) satır üreticiyle gönderir. Sürücü ping-pong bantlarını (çift satır)
 * sırayla verir; fn, bandın n satırını (y..y+n-1) dst'ye panel bayt sırasında (büyük uç RGB565, satır = 820 B,
 * dst 4 bayt hizalı) yazar. Bant k panele DMA ile giderken fn bant k+1'i hazırlar. LVGL'in uçuştaki gönderimi önce
 * beklenir. EŞZAMANLI: dönüşte son bant bitmiştir. Çağıran LVGL kilidini tutar.
 * Ping-pong yolu yoksa ya da yazılım 180° döndürmesi açıksa ESP_ERR_NOT_SUPPORTED (çağıran LVGL yoluna döner).
 */
typedef void (*co5300_rows_fn_t)(uint8_t* dst, int y, int n, void* ctx);
esp_err_t co5300_push_rows(co5300_rows_fn_t fn, void* ctx);
/** co5300_push_rows şu an kullanılabilir mi (ping-pong tamponları hazır, döndürme yok, panel hazır). */
bool co5300_rows_ok(void);
/** 2026-12-07: panelin PSRAM aynası (410×502 RGB565, LVGL yerel bayt sırası); geçerli değilse NULL.
 *  olustur=true ilk çağrıda yer ayırır (bir sonraki tam ekran LVGL karesiyle dolar). */
const uint8_t* co5300_ayna(bool olustur);
/** 2026-12-07: beklemesiz gönderim — önceki kare bitene kadar bekler, bunu ekran_tx'e verip hemen döner.
 *  ctx/kaynak bir sonraki çağrıya ya da co5300_push_rows_bekle'ye kadar geçerli kalmalı. */
esp_err_t co5300_push_rows_async(co5300_rows_fn_t fn, void* ctx);
/** 2026-12-08: yalnız [ya, yb] ekran satırlarını gönderir (yb < 0: tam ekran); fn yalnız bu satırlar için çağrılır. */
esp_err_t co5300_push_rows_async_aralik(co5300_rows_fn_t fn, void* ctx, int ya, int yb);
bool co5300_push_rows_bekle(uint32_t ms);
/** Kompozitörün geçici 16 KB bantlarını iç RAM'e geri ver (kompozitör durunca). */
void co5300_komp_buyuk_birak(void);
/** 2026-12-08: kompozitör karelerini panel TE darbesine eşle (yırtılmasız). Kompozitör başlarken true, biterken false. */
void co5300_te_kullan(bool acik);
/** 2026-12-08: TE hep dinlensin (ekran kapalıyken panel darbe vermez; maliyet yok). Açılışta bir kez. */
void co5300_te_daima(void);
/** 2026-12-10 ESD bekçisi: ekran açıkken ~2 sn'de bir çağrılır. true: panel yeniden kuruldu, çağıran tam ekranı yeniden
 *  çizmeli. Ayrıca 10 sn'de bir panel ayarlarını tazeler. */
bool     co5300_esd_kontrol(void);
uint32_t co5300_esd_kurtarma_sayisi(void);
void     co5300_esd_durum(char* out, size_t n);
/** Kompozitör karesi istemek için TE penceresi uygun mu (eşleme kapalıysa hep true). */
bool co5300_te_pencere(void);
/** 2026-12-08: ekranı 180° çevir (Ayarlar > Rotate Screen); dokunmatik de çevrilir. */
void co5300_yon_cevir(bool cevrik);
bool co5300_yon_cevrik(void);
#endif

#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
#ifndef NAR_STRIP_LINES
#define NAR_STRIP_LINES 24   /* şerit yüksekliği (satır): 8'in katı (yuvarlayıcı hizası); 2 x 24 x 410 x 2 = 39,4 KB iç RAM */
#endif
/**
 * 2026-12-07 şeritli çizim: PSRAM'de tek ayna kare (410×502×2 B) ayırır ve GDMA kopya sürücüsünü kurar.
 * LVGL iç RAM şeritlerine çizer; flush_cb her şeridi aynaya kopyalar, karenin son şeridinde kirli alanları
 * aynadan tek seferde panele gönderir (şerit şerit güncelleme dalgalanması yok). Ayna ayrılamazsa sürücü
 * şeritleri doğrudan gönderir (eski davranış). ui_service_reserve_buffers çağırır.
 */
bool co5300_strip_init(void);
#endif

/**
 * Set display brightness (0–255).
 */
esp_err_t co5300_set_brightness(uint8_t brightness);

/**
 * Enter/exit display sleep mode (SLPIN/SLPOUT).
 */
esp_err_t co5300_sleep(bool enable);

/**
 * Açılışta yapılan panel kimlik okumasının sonucu (Session 46e [panel-id]).
 * true = panel QSPI'de cevap verdi; false = hepsi FF/00 (cevap yok) ya da
 * henüz okunmadı. Checklist "Ekran" satırı bunu kullanır.
 */
bool co5300_panel_responded(void);
