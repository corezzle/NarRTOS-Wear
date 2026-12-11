/**
 * @file co5300_driver.cpp
 * @brief CO5300/SH8601 QSPI AMOLED driver — panel_io (1-bit cmd, 4-bit data)
 *
 * Protocol analysis (from esp_lcd_panel_io_spi.c source):
 *   quad_mode=1 adds SPI_TRANS_MODE_QIO ONLY to the pixel-data transaction.
 *   Commands (tx_param) are always sent in 1-bit SPI — no MULTILINE_CMD/ADDR.
 *   So SH8601 receives:
 *     - Init commands : 1-bit SPI  [0x02][0x00][cmd][0x00]
 *     - Pixel data    : 4-bit QSPI [pixel bytes]
 *
 * v1–v3 used raw spi_device_polling_transmit with SPI_TRANS_MODE_QIO for ALL
 * bytes (commands + data).  SH8601 expects commands in 1-bit SPI; it likely
 * ignored them all → Display ON never executed → black screen.
 *
 * v4 (this file): back to esp_lcd_panel_io_spi with quad_mode=1.
 *   Command format: SH8601_CMD(c) puts cmd at address[15:8] of the 32-bit
 *   word.  After panel_io's byte-reversal, wire order is [0x02][0x00][cmd][0x00].
 *   This matches the SH8601 datasheet encoding per the vendor BSP comment.
 *
 * LVGL flush: lv_display_flush_ready() called synchronously after tx_color.
 *   on_color_trans_done ISR also calls it; the second call is a no-op.
 * 2026-12-07: NAR_FB_DOUBLE / NAR_SWAP_IN_FLUSH (varsayılan açık) → ping-pong gönderim + ekran_tx görevi; flush_ready
 *   gönderim bitince görevden verilir (aşağıda "ekran hattı" bölümü).
 */

#include "co5300_driver.h"
#include "../../core/os_config.h"
#include "../power/axp2101_driver.h"  // ALDO2 enable — sync wake'te skip için

#include <esp_lcd_panel_io.h>
#include <driver/spi_master.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include "src/display/lv_display_private.h"
#include <esp_rom_sys.h>
#include <nvs.h>   /* flush_wait_cb: disp->flushing */

static const char* TAG = "CO5300";

#define BUF_LINE_COUNT  DISPLAY_BUF_LINES
#define BUF_SIZE_BYTES  (BUF_LINE_COUNT * CO5300_H_RES * CO5300_COLOR_SIZE)

// SH8601 32-bit QSPI command encoding (from vendor BSP protocol analysis).
// Panel_io reverses bytes before sending → wire order:
//
//   SH8601_CMD(c)  : [0x02][0x00][c][0x00]  — standard write (1-bit SPI)
//                    opcode 0x02 = SPI Page Program (1-bit data follows)
//
//   SH8601_RAMWR   : [0x32][0x00][0x2C][0x00] — pixel write (4-bit QSPI data)
//                    opcode 0x32 = Quad Input Page Program → chip expects
//                    subsequent data on all 4 QSPI lines simultaneously.
//                    This is why pixel data goes through quad_mode path.
#define SH8601_CMD(c)  ((uint32_t)(0x02000000 | ((uint32_t)(uint8_t)(c) << 8)))
/* Session 46h teşhis: CO5300_QUAD_PIXELS=0 → pikseller de 1 hattan (opcode 0x02),
 * GPIO5/6/7 hiç sürülmez. NAR'da IMU yalnız bu moddayken bulunuyor (A/B). */
#ifndef CO5300_QUAD_PIXELS
#define CO5300_QUAD_PIXELS 1
#endif
/* 2026-12-04: 4 hat / 1 hat ve 180° döndürme çalışma anında değiştirilebilir (`disp quad|rot` komutları);
 * derleme bayrakları yalnız açılış değerini belirler. */
static bool s_quad = (CO5300_QUAD_PIXELS != 0);
#ifdef CO5300_ROTATE_180
static bool s_rot180 = true;
#else
static bool s_rot180 = false;
#endif
#define SH8601_RAMWR   ((uint32_t)((s_quad ? 0x32000000u : 0x02000000u) | ((uint32_t)(0x2C) << 8)))

/* Sütun ofseti panele göre değişir: Waveshare 2.06 = 20. NAR saat paneli (Disen DS0198) için
 * platformio.ini'den -DCO5300_COL_OFFSET verilir (2026-12-04: görüntü 45 px sola kaymıştı → 65). */
#ifndef CO5300_COL_OFFSET
#define CO5300_COL_OFFSET 20
#endif
/* Çalışma anında ayarlanabilir (`disp off <n>` komutu). CO5300 sütun başlangıcının ÇİFT olmasını ister;
 * tek değer piksel çiftlerini kaydırır (noktalı/bozuk görüntü, 2026-12-04 ofset 65 ile görüldü). */
static int s_col_offset = (CO5300_COL_OFFSET) & ~1;
/* 2026-12-08 yırtılma: MADCTL MY ile görüntü bellekte alttan üste yazılıyor, panel ise üstten alta tarıyordu → ikisi
 * her karede ekranın ortasında kesişiyordu (TE eşlemesi bunu çözemez; ML biti bu panelde görüntüyü bozdu). Dikey
 * çevirme yongadan alınıp yazılımda yapılır: satırlar ters sırayla gönderilir, bellek üstten alta dolar, tarama ile
 * aynı yönde. CO5300_Y_YAZILIM=1 → MADCTL'de MY yok (platformio.ini 0x40). */
#ifndef CO5300_Y_YAZILIM
#define CO5300_Y_YAZILIM 0
#endif
static bool s_y_ters = CO5300_Y_YAZILIM != 0;
#define COL_OFFSET  s_col_offset
#ifndef CO5300_ROW_OFFSET
#define CO5300_ROW_OFFSET 0
#endif
static int s_row_offset = (CO5300_ROW_OFFSET) & ~1;   /* disp roff <n> (çift) */
#define ROW_OFFSET  s_row_offset

static esp_lcd_panel_io_handle_t s_io       = NULL;

static bool on_color_trans_done(esp_lcd_panel_io_handle_t panel_io,
                                esp_lcd_panel_io_event_data_t* edata,
                                void* user_ctx);

#ifndef CO5300_PCLK_MHZ
#define CO5300_PCLK_MHZ 40      /* v1.0: 80; eski NAR flex/B2B konnektöründe pay için 40'a inmişti */
#endif
static int s_pclk_mhz = CO5300_PCLK_MHZ;

/* 2026-12-04 (performans ölçümü): flush sayısı, piksel, aktarım süresi, flush içinde bekleme süresi */
static co5300_perf_t      s_perf = {};
static uint32_t           s_tx_fail = 0;
volatile uint32_t g_flush_in = 0, g_flush_out = 0, g_flush_done = 0;   /* teşhis: flush giriş/çıkış/DMA bitti */
static volatile int64_t   s_tx_start_us = 0;
/* 2026-12-07 oyun doğrudan aktarımı (co5300_push_frame): bu bayrak açıkken biten renk aktarımı LVGL'e flush_ready
 * olarak bildirilmez (aktarım LVGL'in değil). Yalnız LVGL'in uçuştaki son aktarımı bittikten SONRA açılır. */
static volatile bool      s_direct = false;
#if defined(NAR_PSRAM_FB) && NAR_PSRAM_FB
/* 2026-12-06 kararlılık: kare PSRAM'de olduğu için SPI sürücüsü her aktarımda iç RAM'den 8 KB geçici DMA tamponu
 * istiyordu; BLE açıldıktan sonra iç RAM'in en büyük bloğu ~10 KB'a inince bu istek başarısız oluyor, kare
 * düşüyordu (ekran bozulması). Çözüm: açılışta bir kez ayrılan sabit iç RAM tamponu; kare satır bantları hâlinde
 * bu tampona kopyalanıp gönderilir (her bantta CASET/RASET), çalışırken hiç bellek istenmez. */
#define CO5300_BOUNCE_SZ 4096
static uint8_t*      s_bounce = NULL;
static volatile bool s_band_mode = false;
#endif

/* 2026-12-07 ekran hattı (NAR_FB_DOUBLE / NAR_SWAP_IN_FLUSH, bayraklar include/lv_conf.h'de çözülür) ─────────────
 * Ping-pong gönderim (pp_send): alan satır bantları hâlinde iki iç RAM DMA tamponuna sırayla kopyalanır (istenirse
 * RGB565 bayt çevirmesiyle); bant k panele DMA ile giderken CPU bant k+1'i öbür tampona hazırlar. Her bant kendi
 * RASET + RAMWR'ıyla gider (band_send ile aynı, cihazda kanıtlı panel protokolü; yeni panel komutu yok). esp_lcd'nin
 * tx_param'ı kuyruktaki aktarımları beklediği için RASET k+1, bant k bitmeden gönderilmez: tampon yeniden kullanımı
 * bununla güvende. SPI sürücüsü iç RAM'e kendisi kopyalamaz (kaynak zaten DMA uyumlu), çalışırken bellek istenmez.
 * NAR_FB_DOUBLE: pp_send ayrı görevde ("ekran_tx"); flush_cb yalnız işi bırakır, LVGL öbür tampona çizer. */
#if NAR_FB_DOUBLE || NAR_SWAP_IN_FLUSH || (defined(NAR_PP_FORCE) && NAR_PP_FORCE)
#define CO5300_PP 1
#include <freertos/semphr.h>
#ifndef NAR_PP_BYTES
#define NAR_PP_BYTES 8192
#endif
static uint8_t*          s_pp[2]   = {NULL, NULL};
static size_t            s_pp_sz   = 0;
static bool              s_pp_ok   = false;
/* Panel G/Ç kilidi: gönderim görevi bir alanı gönderirken başka görev (parlaklık, uyku, oyun karesi, teşhis
 * komutları) bantların arasına girmesin. Ekran kapalıyken kimse tutmaz (yalnız komut anında alınır). */
static SemaphoreHandle_t s_io_mtx  = NULL;
#if NAR_FB_DOUBLE
static TaskHandle_t      s_tx_task = NULL;
static SemaphoreHandle_t s_tx_done = NULL;     /* gönderim bitti (flush_wait_cb uyanır) */
typedef struct { const uint8_t* px; int w, h; uint8_t caset[4]; int y1; int ax, ay; } tx_job_t;
static tx_job_t          s_job;                /* LVGL yeni flush'ı ancak önceki bitince verir: tek iş yeter */
static volatile bool     s_job_pending = false;
static void te_bekle_lvgl(void);
#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR
/* 2026-12-07 ayna kare: panelde ne varsa (LVGL yerel bayt sırası) PSRAM'de; kompozitör geçişte eski ekranı yeniden
 * çizmek yerine buradan alır (hazırlık ~100 → ~50 ms). Doğrudan yazımlar (kompozitör, oyun) aynayı eskitir; bir tam
 * ekran LVGL karesi yeniden geçerli yapar. */
static uint8_t*          s_ayna = NULL;
static volatile bool     s_ayna_ok = false;
#endif
/* 2026-12-07 cihaz: esp_lcd/SPI çağrıları 1. çekirdekteki görevlerden (UI artık orada) birkaç kez sonra kalıcı
 * takılıyor (SPI kesmesi 0. çekirdekte): ekran_tx 1. çekirdekte açılışta, kompozitör gönderimi, oyun karesi.
 * Bu yüzden 0. çekirdek dışından gelen her panel işi ekran_tx'e yaptırılır (tx_rpc). */
typedef esp_err_t (*tx_rpc_fn_t)(void* arg);
static volatile bool        s_rpc_req = false;
static tx_rpc_fn_t          s_rpc_fn  = NULL;
static void*                s_rpc_arg = NULL;
static volatile esp_err_t   s_rpc_ret = ESP_OK;
static SemaphoreHandle_t    s_rpc_done = NULL, s_rpc_mtx = NULL;
static esp_err_t tx_rpc(tx_rpc_fn_t f, void* a);
#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR
/* 2026-12-07: beklemesiz kompozitör karesi — UI sonraki kareyi hazırlarken bu kare gönderilir (aralık 21 → ~17,5 ms) */
/* 2026-12-08: bant doldurmayı iki çekirdeğe böl — ölçüm: seçicide doldurma 23 ms (karartma 19 ms/tam kare), gönderim
 * ~11 ms; kompozitör sürerken 1. çekirdek (UI) neredeyse boş. Yardımcı görev (1. çekirdek) bandın alt yarısını, ekran_tx
 * üst yarısını doldurur. Doldurma işlevleri satır bağımsız ve yalnız okur (kompozitör kaynakları). */
typedef struct { co5300_rows_fn_t fn; uint8_t* dst; int y, n; void* ctx; } yard_is_t;
static volatile yard_is_t s_yard_is;
static TaskHandle_t      s_yard = NULL;
static SemaphoreHandle_t s_yard_bitti = NULL;
static void yard_task(void*)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        s_yard_is.fn(s_yard_is.dst, s_yard_is.y, s_yard_is.n, s_yard_is.ctx);
        xSemaphoreGive(s_yard_bitti);
    }
}
static void doldur_par(co5300_rows_fn_t fn, uint8_t* dst, int y, int n, void* ctx, int row_b)
{
    if (!s_yard && !s_yard_bitti) {
        s_yard_bitti = xSemaphoreCreateBinary();
        if (s_yard_bitti && xTaskCreatePinnedToCore(yard_task, "ekran_yard", 3072, NULL, UI_TASK_PRIORITY + 1, &s_yard, 1) != pdPASS)
            s_yard = NULL;
    }
    if (!s_yard || n < 4) { fn(dst, y, n, ctx); return; }
    const int h = n / 2;
    s_yard_is.fn = fn; s_yard_is.dst = dst + (size_t)h * row_b; s_yard_is.y = y + h; s_yard_is.n = n - h; s_yard_is.ctx = ctx;
    xTaskNotifyGive(s_yard);
    fn(dst, y, h, ctx);
    xSemaphoreTake(s_yard_bitti, portMAX_DELAY);
}
static volatile bool     s_arows_req = false, s_arows_busy = false;
volatile uint32_t g_komp_fill_us = 0;
volatile uint32_t g_komp_tx_us = 0, g_komp_tx_n = 0, g_komp_tx_max = 0;   /* teşhis: ekran_tx kare süresi */
static co5300_rows_fn_t  s_arows_fn = NULL;
static int               s_arows_ya = 0, s_arows_yb = -1;   /* 2026-12-08: gönderilecek ekran satırları */
static void*             s_arows_ctx = NULL;
static SemaphoreHandle_t s_arows_done = NULL;
#endif
#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR
static esp_err_t push_rows_now(co5300_rows_fn_t fn, void* ctx, int ya = 0, int yb = -1);   /* kompozitör karesi (ekran_tx'te çalışır); [ya, yb] ekran satırları, yb < 0: tam ekran */
#endif
#endif
static void pp_init(void);
#else
#define CO5300_PP 0
#endif

static inline void io_lock(void)
{
#if CO5300_PP
    if (s_io_mtx) xSemaphoreTake(s_io_mtx, portMAX_DELAY);
#endif
}
static inline void io_unlock(void)
{
#if CO5300_PP
    if (s_io_mtx) xSemaphoreGive(s_io_mtx);
#endif
}
#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
#if !(defined(NAR_PSRAM_FB) && NAR_PSRAM_FB)
#error "NAR_STRIP_RENDER, NAR_PSRAM_FB=1 ister (sabit aktarim tamponu ve bant yolu ondan gelir)"
#endif
/* 2026-12-07 şeritli çizim: biten renk aktarımı LVGL'e flush_ready verir mi? Yalnız iç RAM şeridinden doğrudan
 * gönderimde (DMA şeridi okurken LVGL tamponu yeniden kullanmasın). Aynadan gönderimde flush_ready flush_cb
 * içinde eşzamanlı verilir: SPI sürücüsü PSRAM kaynağı kuyruğa alırken parça parça iç RAM'e kopyalar, yani
 * tx_color dönünce ayna artık okunmaz. */
static volatile bool s_isr_ready = true;
#endif

void co5300_perf_take(co5300_perf_t* out)
{
    if (out) *out = s_perf;
    s_perf = (co5300_perf_t){};
}

static esp_err_t make_panel_io(void)
{
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num         = PIN_DISP_CS,
        .dc_gpio_num         = -1,
        .spi_mode            = 0,
        .pclk_hz             = (unsigned)s_pclk_mhz * 1000 * 1000,
#if defined(NAR_PSRAM_FB) && NAR_PSRAM_FB
        .trans_queue_depth   = 2,
#else
        .trans_queue_depth   = 10,
#endif
        .on_color_trans_done = on_color_trans_done,
        .user_ctx            = NULL,
        .lcd_cmd_bits        = 32,
        .lcd_param_bits      = 8,
        .flags = {
            .quad_mode = s_quad ? 1u : 0u,
        },
    };
    return esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &s_io);
}
static bool                      s_panel_ok  = false;   /* [panel-id] sonucu */
static bool                      s_ready     = false;   /* co5300_init bitti */
static lv_display_t*             s_lvgl_disp = NULL;

// ─── DMA completion ISR ───────────────────────────────────────────────────────
/* 2026-12-08 kompozitör bant akışı: satır adresi (RASET) kare başına bir kez; bantlar RAMWR + RAMWRC (0x3C,
 * "yazmaya devam") ile art arda. Eski yolda her bant için eşzamanlı RASET (önceki bandın bitmesini bekleyen
 * yoklamalı komut) kadran seçicide kare başına ~8 ms ekliyordu. Tampon yeniden kullanımı ISR sayacıyla beklenir. */
#ifndef NAR_KOMP_RAMWRC
#define NAR_KOMP_RAMWRC 1
#endif
/* 2026-12-08 akşam: bant başına RAMWRC de esp_lcd'de bekletiyordu (her komutlu tx_color önce uçuştaki aktarımın
 * bitmesini bekleyip komutu yoklamalı gönderir): siyah tam kare 80 MHz'de 20 ms (tel süresi 10,3 ms; 40 MHz'de 30 ms
 * → bant başına ~0,4 ms sabit kayıp). Kare artık tek RAMWR: CS kare boyunca aktif tutulur (SPI_TRANS_CS_KEEP_ACTIVE,
 * veri yolu kare boyunca tutulur), bantlar komutsuz art arda kuyruğa girer. */
#ifndef NAR_KOMP_CS_TUT
#define NAR_KOMP_CS_TUT 1
#endif
#if NAR_KOMP_CS_TUT
#include "esp_lcd_panel_io_interface.h"
#include "driver/spi_master.h"
typedef struct { esp_lcd_panel_io_t base; spi_device_handle_t spi_dev; size_t spi_trans_max_bytes; } komp_io_ayna_t;  /* esp_lcd_panel_io_spi_t başı */
typedef struct { spi_transaction_t base; struct { unsigned int dc_gpio_level: 1; unsigned int en_trans_done_cb: 1; } flags; } komp_tr_t;  /* lcd_spi_trans_descriptor_t */
#endif
#if NAR_KOMP_RAMWRC
static volatile bool     s_komp_akis  = false;
static volatile uint32_t s_komp_bitti = 0;
#endif

static bool on_color_trans_done(esp_lcd_panel_io_handle_t panel_io,
                                esp_lcd_panel_io_event_data_t* edata,
                                void* user_ctx)
{
    (void)panel_io; (void)edata; (void)user_ctx;
#if NAR_KOMP_RAMWRC
    if (s_komp_akis) { s_komp_bitti++; return false; }   /* kompozitör bant akışı: biten bant sayısı */
#endif
    if (s_direct) return false;      /* oyunun doğrudan aktarımı: LVGL'e ait değil */
#if defined(NAR_PSRAM_FB) && NAR_PSRAM_FB
    /* bant / ping-pong kipinde flush_ready gönderen tarafından eşzamanlı verilir; süre de orada sayılır */
    if (s_band_mode) return false;
#endif
    s_perf.tx_us += (uint32_t)(esp_timer_get_time() - s_tx_start_us);
    g_flush_done++;
#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
    if (!s_isr_ready) return false;  /* aynadan gönderim: flush_ready flush_cb içinde verildi */
#endif
    if (s_lvgl_disp) lv_display_flush_ready(s_lvgl_disp);
    return false;
}

// ─── Init sequence ────────────────────────────────────────────────────────────

typedef struct { uint32_t cmd; const uint8_t* data; uint8_t len; uint16_t delay_ms; } sh_cmd_t;

static const uint8_t d_fe[]  = {0x00};
static const uint8_t d_3a[]  = {0x55};
#ifdef CO5300_MADCTL
/* 2026-12-05: panel kasaya ters monte; 180° döndürme yongada (MADCTL MY|MX), yazılım döndürmesi yok.
 * Aynalama sütun başlangıcını değiştirir: CO5300_COL_OFFSET buna göre (4, gözle doğrulandı). */
static uint8_t d_36[]  = {CO5300_MADCTL};   /* 2026-12-08: değişken — Ayarlar > Rotate Screen (co5300_yon_cevir) */
#endif
static const uint8_t d_c4[]  = {0x80};
static const uint8_t d_44[]  = {0x01, 0xD1};
static const uint8_t d_35[]  = {0x00};
static const uint8_t d_53[]  = {0x20};
static const uint8_t d_63[]  = {0xFF};
static const uint8_t d_51a[] = {0x00};
static const uint8_t d_2a[]  = {0x00, 0x00, 0x01, 0x99};
static const uint8_t d_2b[]  = {0x00, 0x00, 0x01, 0xF5};
static const uint8_t d_51b[] = {0xFF};

/* Brightness ramp-up (0x51 d_51b=0xFF) init sequence'in SONUNDAN ÇIKARILDI.
 * Sebep: DISPON (0x29) sonrası panel internal RAM rastgele içerik (genelde
 * yeşil bar) gösteriyor; brightness=255 ramp-up bunu görünür yapıyordu →
 * "wake sırasında yeşil flash" (kullanıcı raporu 2026-05-04). Şimdi init
 * brightness=0 ile bitiyor (DISPON yapılır ama görünmez); ui_service_init
 * sonrasında ilk LVGL frame'i flush edilir, SONRA boot kodu manuel olarak
 * co5300_set_brightness(255) çağırır → panel RAM'de garbage yerine bizim
 * frame görünür. */
static const sh_cmd_t s_init_cmds[] = {
    { SH8601_CMD(0x11), NULL,   0, 120 },
    { SH8601_CMD(0xFE), d_fe,   1, 0   },   /* CO5300: kullanıcı komut sayfası (page 0) */
    { SH8601_CMD(0x3A), d_3a,   1, 0   },
#ifdef CO5300_MADCTL
    { SH8601_CMD(0x36), d_36,   1, 0   },
#endif
    { SH8601_CMD(0xC4), d_c4,   1, 0   },
    { SH8601_CMD(0x44), d_44,   2, 0   },
    { SH8601_CMD(0x35), d_35,   1, 0   },
    { SH8601_CMD(0x53), d_53,   1, 10  },
    { SH8601_CMD(0x63), d_63,   1, 10  },
    { SH8601_CMD(0x51), d_51a,  1, 10  },   /* brightness=0 (black-out) */
    { SH8601_CMD(0x2A), d_2a,   4, 0   },
    { SH8601_CMD(0x2B), d_2b,   4, 0   },
    { SH8601_CMD(0x29), NULL,   0, 10  },   /* DISPON (görünmez, çünkü brightness=0) */
};

// ─── Panel okuma teşhisi (Session 46f) ───────────────────────────────────────
/* Ana io oluşturulmadan ÖNCE geçici io'larla panel kimliği okunur (aynı CS
 * pinini iki cihaz aynı anda paylaşmasın diye). Varyantlar:
 *   - 1 MHz, cevap D1 hattından (standart 4-telli SPI, MISO=GPIO D1)
 *   - 1 MHz, cevap D0 hattından (sio_mode: tek hat, 3-telli okuma)
 * Hepsi FF/00 → panel hiçbir hattan cevap vermiyor. */
static void panel_id_probe(const char* label, int hz, bool sio)
{
    esp_lcd_panel_io_spi_config_t cfg = {};
    cfg.cs_gpio_num       = PIN_DISP_CS;
    cfg.dc_gpio_num       = -1;
    cfg.spi_mode          = 0;
    cfg.pclk_hz           = hz;
    cfg.trans_queue_depth = 2;
    cfg.lcd_cmd_bits      = 32;
    cfg.lcd_param_bits    = 8;
    cfg.flags.sio_mode    = sio ? 1 : 0;
    esp_lcd_panel_io_handle_t io = NULL;
    if (esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &cfg, &io) != ESP_OK) {
        ESP_LOGW(TAG, "[panel-diag] %s: io olusturulamadi", label);
        return;
    }
    uint8_t id04[3] = {0}, pm = 0, da = 0, db = 0, dc = 0;
    esp_err_t e = esp_lcd_panel_io_rx_param(io, (int)(0x03000000 | (0x04 << 8)), id04, 3);
    esp_lcd_panel_io_rx_param(io, (int)(0x03000000 | (0x0A << 8)), &pm, 1);
    esp_lcd_panel_io_rx_param(io, (int)(0x03000000 | (0xDA << 8)), &da, 1);
    esp_lcd_panel_io_rx_param(io, (int)(0x03000000 | (0xDB << 8)), &db, 1);
    esp_lcd_panel_io_rx_param(io, (int)(0x03000000 | (0xDC << 8)), &dc, 1);
    bool dead = ((id04[0] & id04[1] & id04[2] & pm & da & db & dc) == 0xFF) ||
                ((id04[0] | id04[1] | id04[2] | pm | da | db | dc) == 0x00);
    ESP_LOGW(TAG, "[panel-diag] %-22s 04h=%02X %02X %02X 0Ah=%02X DA/DB/DC=%02X %02X %02X (%s) -> %s",
             label, id04[0], id04[1], id04[2], pm, da, db, dc, esp_err_to_name(e),
             dead ? "cevap YOK" : "CEVAP VAR");
    esp_lcd_panel_io_del(io);
}

// ─── co5300_init ─────────────────────────────────────────────────────────────

esp_err_t co5300_init(void)
{
    ESP_LOGI(TAG, "Initializing CO5300 QSPI AMOLED (%dx%d)", CO5300_H_RES, CO5300_V_RES);

    // 0. Display power rail (ALDO2 / DS1_PWR_EN) — burada AÇILIYOR.
    //    axp2101_init voltajı 3.3V'a ayarladı ama enable bit'i SET ETMEDİ.
    //    co5300_init çağrıldığında demek ki UI başlatılıyor → display lazım →
    //    rail'i şimdi açıyoruz. Sync wake'te co5300_init çağrılmazsa rail
    //    kapalı kalır → display IC tamamen güçsüz → ekran asla açılamaz.
    axp2101_set_rail(AXP_RAIL_LDO2, true);
    vTaskDelay(pdMS_TO_TICKS(10));  // rail settle (LDO turn-on ~5ms tipik)
#if CO5300_PP
    pp_init();               /* ping-pong tamponları (+ gönderim görevi); s_bounce = s_pp[0] */
#endif
#if defined(NAR_PSRAM_FB) && NAR_PSRAM_FB
    if (!s_bounce) {
        s_bounce = (uint8_t*)heap_caps_aligned_alloc(64, CO5300_BOUNCE_SZ, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        ESP_LOGI(TAG, "sabit aktarim tamponu: %s (%d B)", s_bounce ? "hazir" : "AYRILAMADI", CO5300_BOUNCE_SZ);
    }
#endif
    ESP_LOGI(TAG, "Display rail (ALDO2) enabled");

    // 1. Hardware reset
    gpio_reset_pin((gpio_num_t)PIN_DISP_RST);
    gpio_set_direction((gpio_num_t)PIN_DISP_RST, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)PIN_DISP_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level((gpio_num_t)PIN_DISP_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    // 2. SPI bus
    spi_bus_config_t bus_cfg = {
        .data0_io_num    = PIN_DISP_D0,
        .data1_io_num    = PIN_DISP_D1,
        .sclk_io_num     = PIN_DISP_SCLK,
        .data2_io_num    = PIN_DISP_D2,
        .data3_io_num    = PIN_DISP_D3,
        .data4_io_num    = -1,
        .data5_io_num    = -1,
        .data6_io_num    = -1,
        .data7_io_num    = -1,
        /* NAR_PSRAM_FB: kare PSRAM'de; esp_lcd PSRAM DMA bayrağını vermediği için SPI sürücüsü her parçayı iç
         * RAM'e kopyalar. Parça 8 KB ve kuyruk derinliği 2 → en fazla ~16 KB geçici iç RAM. */
        .max_transfer_sz = 16400,  /* 2026-12-08: kompozitörün 16 KB bandı tek aktarım (kaynak zaten iç DMA RAM; PSRAM kaynak yok) */
        .flags           = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_GPIO_PINS,
        .isr_cpu_id      = ESP_INTR_CPU_AFFINITY_0,   /* 2026-12-07: SPI kesmesi ekran_tx ile 0. çekirdekte; UI 1. çekirdekte (ui-hiz §1) */
        .intr_flags      = 0,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO));

    /* Session 46f: panel hangi hattan / hangi hızda cevap veriyor? (reset sonrası) */
    panel_id_probe("1MHz, cevap D1 (MISO)", 1 * 1000 * 1000, false);
    panel_id_probe("1MHz, cevap D0 (3-tel)", 1 * 1000 * 1000, true);
    /* SLPOUT sonrası da dene (bazı paneller uykudayken okumaya cevap vermez) */
    {
        esp_lcd_panel_io_spi_config_t c = {};
        c.cs_gpio_num = PIN_DISP_CS; c.dc_gpio_num = -1; c.pclk_hz = 1000000;
        c.trans_queue_depth = 2; c.lcd_cmd_bits = 32; c.lcd_param_bits = 8;
        esp_lcd_panel_io_handle_t t = NULL;
        if (esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &c, &t) == ESP_OK) {
            esp_lcd_panel_io_tx_param(t, (int)SH8601_CMD(0x11), NULL, 0);
            esp_lcd_panel_io_del(t);
        }
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    panel_id_probe("SLPOUT sonrasi, D1", 1 * 1000 * 1000, false);
    panel_id_probe("SLPOUT sonrasi, D0", 1 * 1000 * 1000, true);

    // 3. Panel IO — quad_mode=1: commands in 1-bit SPI, pixel data in 4-bit QSPI.
    //    lcd_cmd_bits=32 so the full [0x02][0x00][cmd][0x00] frame is sent as cmd.
    //    Session 46d: v1.4.81 teşhis kalıntısı quad_mode=0 geri alındı. RAMWR
    //    opcode'u 0x32 (Quad Page Program) → panel pikselleri 4 hattan bekler;
    //    1-bit gönderilince hiçbir piksel doğru yazılmıyordu (siyah ekran).
    //    Saat 40 MHz bırakıldı (v1.0: 80) — yeni flex/B2B konnektörde güvenli pay.
    /* 2026-12-09: karta özel tek hat (1-bit SPI) kipi, NVS "disp"/"tekhat". D1/D2 hattı kopuk kart (29:68) için;
     * `disp tekhat 1|0` ile yazılır. Yalnız bu kartın NVS'inde durur, diğer saatleri etkilemez. */
    {
        nvs_handle_t h; uint8_t th = 0;
        if (nvs_open("disp", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "tekhat", &th); nvs_close(h); }
        if (th) { s_quad = false; ESP_LOGW(TAG, "tek hat kipi (NVS disp/tekhat=1): ekran 1-bit SPI"); }
    }
    ESP_ERROR_CHECK(make_panel_io());

    // 4. Send init sequence
    for (size_t i = 0; i < sizeof(s_init_cmds) / sizeof(s_init_cmds[0]); i++) {
        const sh_cmd_t* c = &s_init_cmds[i];
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_io, (int)c->cmd, c->data, c->len));
        if (c->delay_ms) vTaskDelay(pdMS_TO_TICKS(c->delay_ms));
    }

    ESP_LOGI(TAG, "CO5300 init OK");

    /* Session 46e teşhis: panel QSPI'ye cevap veriyor mu? Okuma opcode'u 0x03.
     * Hepsi FF ya da 00 → panel hiç cevap vermiyor (temas / besleme / arayüz
     * modu); anlamlı değer → panel canlı, sorun başka yerde. 0x0A (RDDPM):
     * bit7 booster, bit4 sleep-out... bit2 display-on beklenir (~0x9C). */
    {
        uint8_t id04[3] = {0}, pm = 0, da = 0, db = 0, dc = 0;
        esp_err_t e1 = esp_lcd_panel_io_rx_param(s_io, (int)(0x03000000 | (0x04 << 8)), id04, 3);
        esp_err_t e2 = esp_lcd_panel_io_rx_param(s_io, (int)(0x03000000 | (0x0A << 8)), &pm, 1);
        esp_lcd_panel_io_rx_param(s_io, (int)(0x03000000 | (0xDA << 8)), &da, 1);
        esp_lcd_panel_io_rx_param(s_io, (int)(0x03000000 | (0xDB << 8)), &db, 1);
        esp_lcd_panel_io_rx_param(s_io, (int)(0x03000000 | (0xDC << 8)), &dc, 1);
        bool dead = ((id04[0] & id04[1] & id04[2] & pm & da & db & dc) == 0xFF) ||
                    ((id04[0] | id04[1] | id04[2] | pm | da | db | dc) == 0x00);
        s_panel_ok = !dead;
        ESP_LOGW(TAG, "[panel-id] 04h=%02X %02X %02X (%s) 0Ah(power)=%02X (%s) DA/DB/DC=%02X %02X %02X -> %s",
                 id04[0], id04[1], id04[2], esp_err_to_name(e1), pm, esp_err_to_name(e2), da, db, dc,
                 dead ? "PANEL CEVAP VERMIYOR" : "panel cevap veriyor");
    }

    // ── VRAM temizleme ─────────────────────────────────────────────────────────
    // Fiziksel display LVGL'nin bildiği 410px'den daha geniş.
    // Fazla sütunların VRAM değeri yeşil (0x07E0) kalır → sağda şerit görünür.
    // CASET'i 440px'e genişleterek tüm fiziksel sütunları siyaha yazıyoruz.
    // LVGL yine 410px render eder; 410..439 arası sütunlar siyah kalır.
    {
        const int PHYS_W      = (CO5300_COL_OFFSET > 20) ? 480 : 440;   /* 440: eski kartlar (ofset 20); 480: CO5300 VRAM azamisi */
        const int CHUNK_LINES = 10;
        const size_t chunk_sz = (size_t)PHYS_W * CHUNK_LINES * CO5300_COLOR_SIZE;
        uint8_t* black = (uint8_t*)heap_caps_calloc(1, chunk_sz,
                                                     MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (black) {
            for (int y = 0; y < CO5300_V_RES; y += CHUNK_LINES) {
                int h    = ((y + CHUNK_LINES) <= CO5300_V_RES) ? CHUNK_LINES : (CO5300_V_RES - y);
                int yend = y + h - 1;
                uint8_t caset[4] = { 0x00, 0x00,
                                     (uint8_t)((PHYS_W - 1) >> 8),
                                     (uint8_t)((PHYS_W - 1) & 0xFF) };
                uint8_t raset[4] = { (uint8_t)(y    >> 8), (uint8_t)(y    & 0xFF),
                                     (uint8_t)(yend >> 8), (uint8_t)(yend & 0xFF) };
                esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
                esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2B), raset, 4);
                esp_lcd_panel_io_tx_color(s_io, (int)SH8601_RAMWR, black,
                                          (size_t)PHYS_W * h * CO5300_COLOR_SIZE);
                vTaskDelay(pdMS_TO_TICKS(3));
            }
            heap_caps_free(black);
            ESP_LOGI(TAG, "VRAM cleared: 0..%d x 0..%d", PHYS_W - 1, CO5300_V_RES - 1);
        } else {
            ESP_LOGW(TAG, "VRAM clear skipped: alloc failed");
        }
    }

    /* Session 46d: v1.4.79 "AGGRESSIVE PANEL RECOVERY" teşhis bloğu kaldırıldı.
     * İnit bittikten SONRA SWRESET + HW reset atıp 0xFE/0xC4'ü yeniden
     * göndermiyordu (QSPI yazma modu sıfırlanıyordu), ALDO2'yi kapatıp açıyor
     * ve her açılışı 10 sn bekletiyordu. */

    s_ready = true;
    return ESP_OK;
}

bool co5300_is_ready(void) { return s_ready; }

esp_err_t co5300_raw_cmd(uint8_t cmd, const uint8_t* data, size_t len)
{
    if (!s_io) return ESP_ERR_INVALID_STATE;
#if CO5300_PP && NAR_FB_DOUBLE
    struct { uint8_t c; const uint8_t* d; size_t n; } a = { cmd, data, len };
    esp_err_t e = tx_rpc([](void* p) -> esp_err_t { auto* q = (decltype(a)*)p;
        io_lock(); esp_err_t r = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(q->c), q->d, q->n); io_unlock(); return r; }, &a);
#else
    io_lock();
    esp_err_t e = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(cmd), data, len);
    io_unlock();
#endif
    if (s_lvgl_disp) lv_obj_invalidate(lv_display_get_screen_active(s_lvgl_disp));
    return e;
}
bool co5300_get_rotate180(void) { return s_rot180; }
void co5300_set_rotate180(bool on)
{
    s_rot180 = on;
    if (s_lvgl_disp) lv_obj_invalidate(lv_display_get_screen_active(s_lvgl_disp));
}
int  co5300_get_pclk_mhz(void) { return s_pclk_mhz; }
esp_err_t co5300_set_pclk_mhz(int mhz)
{
    if (!s_io) return ESP_ERR_INVALID_STATE;
    if (mhz < 1) mhz = 1;
    if (mhz > 80) mhz = 80;
    io_lock();                               /* 2026-12-07: ekran_tx'in uçuştaki gönderimi bitsin */
    vTaskDelay(pdMS_TO_TICKS(100));          /* uçuştaki DMA aktarımı bitsin (çağıran LVGL kilidini tutar) */
    esp_lcd_panel_io_del(s_io); s_io = NULL;
    s_pclk_mhz = mhz;
    esp_err_t e = make_panel_io();
    io_unlock();
    if (e == ESP_OK && s_lvgl_disp) lv_obj_invalidate(lv_display_get_screen_active(s_lvgl_disp));
    return e;
}
bool co5300_get_quad(void) { return s_quad; }
esp_err_t co5300_set_quad(bool on)
{
    if (!s_io) return ESP_ERR_INVALID_STATE;
    io_lock();                               /* 2026-12-07: ekran_tx'in uçuştaki gönderimi bitsin */
    vTaskDelay(pdMS_TO_TICKS(100));          /* uçuştaki DMA aktarımı bitsin (çağıran LVGL kilidini tutar) */
    esp_lcd_panel_io_del(s_io); s_io = NULL;
    s_quad = on;
    esp_err_t e = make_panel_io();
    io_unlock();
    if (e == ESP_OK && s_lvgl_disp) lv_obj_invalidate(lv_display_get_screen_active(s_lvgl_disp));
    return e;
}
int  co5300_get_row_offset(void) { return s_row_offset; }
void co5300_set_row_offset(int off)
{
    if (off < 0) off = 0;
    if (off > 120) off = 120;
    s_row_offset = off & ~1;
    if (s_lvgl_disp) lv_obj_invalidate(lv_display_get_screen_active(s_lvgl_disp));
}
int  co5300_get_col_offset(void) { return s_col_offset; }
void co5300_set_col_offset(int off)
{
    if (off < 0) off = 0;
    if (off > 480 - CO5300_H_RES) off = 480 - CO5300_H_RES;
    s_col_offset = off & ~1;
    if (s_lvgl_disp) lv_obj_invalidate(lv_display_get_screen_active(s_lvgl_disp));
}

/* 2026-12-08 kullanıcı: "ekranı 180° döndürmek için ayarlardan bir özellik". Döndürme ekran yongasında (MADCTL):
 * varsayılan MY|MX|ML (panel kasaya ters monte; ML tazeleme sırasını yazmayla aynı yöne çevirir → yırtılmasız),
 * çevrik 0 (yazma da tarama da üstten alta). Sütun ofseti aynalamayla değişir. Dokunmatik ters çevrilir
 * (cst820: co5300_yon_cevrik). Uyanıştaki yeniden kurulum d_36'yı kullandığı için seçim kalır. */
#ifndef CO5300_COL_OFFSET_CEVRIK
#define CO5300_COL_OFFSET_CEVRIK 70   /* 480 - 410 - 0 (aynalı ofset); gözle doğrulanacak: disp off <n> */
#endif
static bool s_yon_cevrik = false;
bool co5300_yon_cevrik(void) { return s_yon_cevrik; }
void co5300_yon_cevir(bool cevrik)
{
#ifdef CO5300_MADCTL
    if (cevrik == s_yon_cevrik) return;
    s_yon_cevrik = cevrik;
    d_36[0] = cevrik ? (uint8_t)((CO5300_MADCTL) & ~0xD0) : (uint8_t)(CO5300_MADCTL);
    s_y_ters = !cevrik && CO5300_Y_YAZILIM;   /* çevrik yönde ne yonga ne yazılım dikey çevirmez */
    s_col_offset = (cevrik ? CO5300_COL_OFFSET_CEVRIK : CO5300_COL_OFFSET) & ~1;
    s_ayna_ok = false;
    if (s_io) {
#if CO5300_PP && NAR_FB_DOUBLE
        (void)tx_rpc([](void* p) -> esp_err_t {
            io_lock(); esp_err_t e = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x36), (uint8_t*)p, 1); io_unlock(); return e; }, d_36);
#else
        io_lock(); (void)esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x36), d_36, 1); io_unlock();
#endif
    }
    if (s_lvgl_disp) lv_obj_invalidate(lv_display_get_screen_active(s_lvgl_disp));
#else
    (void)cevrik;
#endif
}

bool co5300_panel_responded(void) { return s_panel_ok; }

// ─── LVGL flush callback ─────────────────────────────────────────────────────

#if defined(NAR_PSRAM_FB) && NAR_PSRAM_FB
/* Güvenli yol: sabit iç RAM tamponundan satır bantları (eşzamanlı). Hızlı yolun iç RAM isteği başarısız olunca. */
/* src_stride_b: kaynak satır aralığı (bayt). LVGL tamponunda = w*2 (bitişik); oyun tamponundan alt dikdörtgen
 * gönderilirken tam tampon genişliği (2026-12-07). */
static esp_err_t band_send(const uint8_t* px, int w, int h, int src_stride_b, const uint8_t caset[4], int y1)
{
    const int row_b = w * 2;
    int rows = CO5300_BOUNCE_SZ / row_b;
    if (rows < 1) rows = 1;
    if ((row_b & 3) && rows > 1) rows &= ~1;          /* DMA 4 bayt hizası: tek genişlikte çift satır */
    s_band_mode = true;
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
    esp_err_t ret = ESP_OK;
    for (int r = 0; r < h && ret == ESP_OK; r += rows) {
        const int n = (h - r) < rows ? (h - r) : rows;
        const int ya = y1 + r, yb = ya + n - 1;
        uint8_t rs[4] = {(uint8_t)(ya>>8),(uint8_t)(ya&0xFF),(uint8_t)(yb>>8),(uint8_t)(yb&0xFF)};
        esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2B), rs, 4);   /* önceki bant bitene kadar bekler */
        if (src_stride_b == row_b) {
            memcpy(s_bounce, px + (size_t)r * row_b, (size_t)n * row_b);
        } else {
            for (int k = 0; k < n; k++)
                memcpy(s_bounce + (size_t)k * row_b, px + (size_t)(r + k) * src_stride_b, (size_t)row_b);
        }
        ret = esp_lcd_panel_io_tx_color(s_io, (int)SH8601_RAMWR, s_bounce, (size_t)n * row_b);
    }
    /* son bant bitsin (komut, kuyruktaki aktarımları bekler) */
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
    s_band_mode = false;
    return ret;
}
#endif

#if CO5300_PP
/* n satırı dst'ye (bitişik, satır = row_b) kopyala; swap: her RGB565 pikselin iki baytını çevir (LVGL yerel küçük
 * uç → panelin istediği büyük uç). 4 bayt hizalı yolda iki piksel birden; değilse piksel piksel. */
static inline void pp_copy_rows(uint8_t* __restrict dst, const uint8_t* __restrict src, int n,
                                          int row_b, int stride_b, bool swap)
{
    if (!swap) {
        if (stride_b == row_b) { memcpy(dst, src, (size_t)n * row_b); return; }
        for (int k = 0; k < n; k++) memcpy(dst + (size_t)k * row_b, src + (size_t)k * stride_b, (size_t)row_b);
        return;
    }
    const bool al4 = ((((uintptr_t)src) | (uintptr_t)stride_b | (uintptr_t)row_b) & 3) == 0;
    for (int k = 0; k < n; k++) {
        const uint8_t* s = src + (size_t)k * stride_b;
        uint8_t*       d = dst + (size_t)k * row_b;
        if (al4) {
            const uint32_t* s32 = (const uint32_t*)s;
            uint32_t*       d32 = (uint32_t*)d;
            int i = 0;
            const int nw = row_b >> 2;
            for (; i + 4 <= nw; i += 4) {
                uint32_t a = s32[i], b = s32[i + 1], c = s32[i + 2], e = s32[i + 3];
                d32[i]     = ((a & 0x00FF00FFu) << 8) | ((a >> 8) & 0x00FF00FFu);
                d32[i + 1] = ((b & 0x00FF00FFu) << 8) | ((b >> 8) & 0x00FF00FFu);
                d32[i + 2] = ((c & 0x00FF00FFu) << 8) | ((c >> 8) & 0x00FF00FFu);
                d32[i + 3] = ((e & 0x00FF00FFu) << 8) | ((e >> 8) & 0x00FF00FFu);
            }
            for (; i < nw; i++) {
                uint32_t a = s32[i];
                d32[i] = ((a & 0x00FF00FFu) << 8) | ((a >> 8) & 0x00FF00FFu);
            }
        } else {
            const uint16_t* s16 = (const uint16_t*)s;
            uint16_t*       d16 = (uint16_t*)d;
            for (int i = 0; i < (row_b >> 1); i++) d16[i] = (uint16_t)((s16[i] << 8) | (s16[i] >> 8));
        }
    }
}

/* Alanı (w x h, kaynak satır aralığı stride_b) ping-pong bantlarla gönder; dönüşte son bant da bitmiştir.
 * Çağıran io_lock tutar. caset/y1 panel koordinatı (ofset ve döndürme uygulanmış). */
static esp_err_t pp_send(const uint8_t* px, int w, int h, int stride_b, const uint8_t caset[4], int y1, bool swap)
{
    const int row_b = w * 2;
    int rows = (int)(s_pp_sz / (size_t)row_b);
    if (rows < 1) return ESP_ERR_INVALID_SIZE;
    /* 2026-12-07 cihaz: 9 satırlık bantlarda ekranda yatay çizgiler → bant yüksekliği çift (panel satır başlangıcı
     * çift ister; alanın kendisi LVGL'den tek başlangıçla gelse de bant sınırları hep çift adımla ilerler) */
    if (rows > 1) rows &= ~1;
    s_band_mode = true;
    esp_err_t ret = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
    int k = 0;
    /* yazılım dikey çevirmesi: bellek satırı m ↔ ekran satırı KH-1-m; bellek üstten alta, kaynak alttan üste */
    const int mtop = s_y_ters ? (CO5300_V_RES - 1 - (y1 - ROW_OFFSET + h - 1)) + ROW_OFFSET : y1;
    for (int r = 0; r < h && ret == ESP_OK; r += rows, k ^= 1) {
        const int n = (h - r) < rows ? (h - r) : rows;
        const int ya = mtop + r, yb = ya + n - 1;
        uint8_t*  b  = s_pp[k];
        /* önceki bant (öbür tampon) DMA ile giderken bu bant hazırlanır */
        if (!s_y_ters) pp_copy_rows(b, px + (size_t)r * stride_b, n, row_b, stride_b, swap);
        else for (int j = 0; j < n; j++)
            pp_copy_rows(b + (size_t)j * row_b, px + (size_t)(h - 1 - r - j) * stride_b, 1, row_b, stride_b, swap);
        uint8_t rs[4] = {(uint8_t)(ya>>8),(uint8_t)(ya&0xFF),(uint8_t)(yb>>8),(uint8_t)(yb&0xFF)};
        ret = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2B), rs, 4);   /* önceki bant bitene kadar bekler */
        if (ret == ESP_OK) ret = esp_lcd_panel_io_tx_color(s_io, (int)SH8601_RAMWR, b, (size_t)n * row_b);
    }
    /* son bant bitsin (komut, kuyruktaki aktarımları bekler) */
    esp_err_t e2 = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
    s_band_mode = false;
    return ret == ESP_OK ? e2 : ret;
}

static void pp_fail_log(esp_err_t ret, int w, int h)
{
    s_tx_fail++;
    if (s_tx_fail < 5 || (s_tx_fail % 500) == 0)
        ESP_LOGE(TAG, "ping-pong gonderim hatasi 0x%x %dx%d (toplam %lu)", ret, w, h, (unsigned long)s_tx_fail);
}

#if NAR_FB_DOUBLE
/* Gönderim görevi: iş gelene kadar bildirimde bloklu (ekran kapalıyken hiç uyanmaz, kilit tutmaz). */
static void tx_task(void* arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {   /* aynı bildirimde birden çok iş olabilir: hepsi bitene kadar */
            bool is = false;
            if (s_rpc_req) {   /* 0. çekirdek dışından panel işi (çağıran bekliyor) */
                s_rpc_ret = s_rpc_fn(s_rpc_arg);
                s_rpc_req = false; is = true;
                xSemaphoreGive(s_rpc_done);
            }
#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR
            if (s_arows_req) {
                s_arows_req = false; is = true;
                { const int64_t a0 = esp_timer_get_time();
                  (void)push_rows_now(s_arows_fn, s_arows_ctx, s_arows_ya, s_arows_yb);
                  const uint32_t d = (uint32_t)(esp_timer_get_time() - a0);
                  g_komp_tx_us += d; g_komp_tx_n++; if (d > g_komp_tx_max) g_komp_tx_max = d; }
                s_arows_busy = false;
                xSemaphoreGive(s_arows_done);
            }
#endif
            if (s_job_pending) {
                s_job_pending = false; is = true;
                const tx_job_t j = s_job;
                /* 2026-12-08 kullanıcı: "kırılmalar hâlâ oluyor" — LVGL'in büyük alan gönderimleri de panel taramasına
                 * eşlenir (çift tampon: LVGL beklerken öbür tampona çizer, hız kaybı küçük) */
                /* 2026-12-08 akşam: kaldırıldı — LVGL karesi 48 ms'ye çıktı, 5 sn'de 1,35 sn bekleme (kullanıcı: "saati
                 * kullanmak mümkün değil"). Yırtılma yalnız kompozitör karelerinde TE ile önlenir. */
                (void)te_bekle_lvgl;
                io_lock();
                const int64_t t0 = esp_timer_get_time();
                esp_err_t ret = s_io ? pp_send(j.px, j.w, j.h, j.w * 2, j.caset, j.y1, NAR_SWAP_IN_FLUSH != 0)
                                     : ESP_ERR_INVALID_STATE;
                s_perf.tx_us += (uint32_t)(esp_timer_get_time() - t0);
                io_unlock();
                if (ret != ESP_OK) pp_fail_log(ret, j.w, j.h);
                g_flush_done = g_flush_done + 1;
                if (s_lvgl_disp) lv_display_flush_ready(s_lvgl_disp);
                xSemaphoreGive(s_tx_done);
#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR
                if (s_ayna && j.ax >= 0) {   /* flush_ready SONRA: LVGL öbür tampona çizer; bu tampon ancak bir sonraki iş (bu kopyadan sonra) bitince yeniden yazılır */
                    const int W = CO5300_H_RES;
                    for (int r = 0; r < j.h; r++)
                        memcpy(s_ayna + ((size_t)(j.ay + r) * W + j.ax) * 2, j.px + (size_t)r * j.w * 2, (size_t)j.w * 2);
                    if (j.w == W && j.h == CO5300_V_RES) s_ayna_ok = true;
                } else if (j.ax < 0) s_ayna_ok = false;
#endif

            }
            if (!is) break;
        }
    }
}

static esp_err_t tx_rpc(tx_rpc_fn_t f, void* a)
{
    if (!s_tx_task || xTaskGetCurrentTaskHandle() == s_tx_task || xPortGetCoreID() == 0) return f(a);
    if (!s_rpc_mtx) s_rpc_mtx = xSemaphoreCreateMutex();
    if (!s_rpc_done) s_rpc_done = xSemaphoreCreateBinary();
    if (!s_rpc_mtx || !s_rpc_done) return f(a);
    xSemaphoreTake(s_rpc_mtx, portMAX_DELAY);
    xSemaphoreTake(s_rpc_done, 0);
    s_rpc_fn = f; s_rpc_arg = a; s_rpc_req = true;
    xTaskNotifyGive(s_tx_task);
    esp_err_t r = ESP_ERR_TIMEOUT;
    if (xSemaphoreTake(s_rpc_done, pdMS_TO_TICKS(1500)) == pdTRUE) r = s_rpc_ret;
    else ESP_LOGW(TAG, "panel isi ekran_tx'te 1,5 sn'de bitmedi");
    xSemaphoreGive(s_rpc_mtx);
    return r;
}
#endif

static void pp_init(void)
{
    if (s_pp_ok) return;
    static const size_t k_sz[] = { NAR_PP_BYTES, 4096 };
    for (size_t i = 0; i < sizeof(k_sz) / sizeof(k_sz[0]) && !s_pp_ok; i++) {
        if (k_sz[i] < CO5300_BOUNCE_SZ) continue;
        uint8_t* a = (uint8_t*)heap_caps_aligned_alloc(64, k_sz[i], MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        uint8_t* b = a ? (uint8_t*)heap_caps_aligned_alloc(64, k_sz[i], MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) : NULL;
        if (a && b) { s_pp[0] = a; s_pp[1] = b; s_pp_sz = k_sz[i]; s_pp_ok = true; break; }
        if (a) heap_caps_free(a);
    }
    if (!s_pp_ok) {
        ESP_LOGW(TAG, "[perf] ping-pong tamponlari ayrilamadi: eski gonderim yolu");
        return;
    }
    s_bounce = s_pp[0];                                     /* eski bant yolu (yedek) aynı tamponu kullanır */
    s_io_mtx = xSemaphoreCreateMutex();
#if NAR_FB_DOUBLE
    s_tx_done = xSemaphoreCreateBinary();
    /* 2026-12-07 cihaz: 1. çekirdekte ilk karelerde SPI sonucu beklerken kalıcı takıldı (kilit ekran_tx'te, UI
     * flush_wait'te). SPI kesmesi ve UI 0. çekirdekte: görev de orada, UI'dan bir yüksek öncelik. DMA beklerken
     * çekirdek UI'a kalır (çizim ile gönderim yine örtüşür); bant kopyası UI'ı kısa süre keser. */
    if (!s_io_mtx || !s_tx_done ||
        xTaskCreatePinnedToCore(tx_task, "ekran_tx", 3072, NULL, UI_TASK_PRIORITY + 1, &s_tx_task, 0) != pdPASS) {
        s_tx_task = NULL;
        ESP_LOGW(TAG, "[perf] ekran_tx gorevi kurulamadi: gonderim flush_cb icinde (eszamanli)");
    }
#endif
    ESP_LOGI(TAG, "[perf] ping-pong gonderim: 2 x %u B ic RAM, cevirme %s, gorev %s",
             (unsigned)s_pp_sz, NAR_SWAP_IN_FLUSH ? "gonderimde" : "LVGL'de",
#if NAR_FB_DOUBLE
             s_tx_task ? "acik (cekirdek 0)" : "YOK"
#else
             "kapali (NAR_FB_DOUBLE=0)"
#endif
             );
}

#if NAR_FB_DOUBLE
void co5300_lvgl_flush_wait_cb(lv_display_t* disp)
{
    /* LVGL bunu yalnız flushing=1 iken çağırır. Semafor eski bir "bitti" taşıyabilir: bayrak tekrar sınanır. */
    const int64_t t0 = esp_timer_get_time();
    while (disp->flushing) {
        if (!s_tx_task) break;                              /* görev yok: gönderim zaten eşzamanlı yapıldı */
        if (xSemaphoreTake(s_tx_done, pdMS_TO_TICKS(500)) != pdTRUE && disp->flushing) {
            static uint32_t s_slow = 0;
            if (s_slow++ < 5) ESP_LOGW(TAG, "ekran_tx 500 ms'de bitmedi (bekleniyor)");
        }
    }
    s_perf.block_us += (uint32_t)(esp_timer_get_time() - t0);
}
#endif
#endif /* CO5300_PP */

#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
// ─── Şeritli çizim + PSRAM ayna kare (2026-12-07) ────────────────────────────
/* Tasarım:
 *  - LVGL, iç RAM'deki küçük DMA şeritlerine (2 x NAR_STRIP_LINES satır, PARTIAL) çizer: PSRAM'e çizimden hızlı
 *    (önbellek ıskalaması ve PSRAM bant genişliği yok; LV_COLOR_16_SWAP bayt çevirmesi de iç RAM'de).
 *  - Her şerit flush'ta PSRAM'deki tek ayna kareye kopyalanır (tam genişlikte ve hizalıysa GDMA ile arka planda,
 *    LVGL bu sırada sonraki şeridi çizer; değilse CPU memcpy). Şeridin dikdörtgeni kirli listeye eklenir.
 *  - Karenin son şeridinde (lv_display_flush_is_last) kirli dikdörtgenler aynadan arka arkaya panele gönderilir:
 *    panel kareyi çizim boyunca şerit şerit değil, aktarım süresi içinde bir seferde alır (dalgalanma yok).
 *  - Kare tek şeritse (saniye ibresi gibi küçük güncelleme) doğrudan iç RAM şeridinden gönderilir (SPI sürücüsü
 *    geçici iç RAM tamponu istemez); ayna yine kopyalanır.
 *  - Ayna paneldekiyle aynı değilse (oyun doğrudan aktarımı, yazılım döndürmesi, aktarım hatası) "eski" sayılır;
 *    o kareler şerit şerit doğrudan gönderilir (eski davranış). Tam ekranı kaplayan bir kare aynayı yeniden
 *    eşitler (oyundan çıkışta gk tam ekranı geçersiz kılar). */
#include <esp_async_memcpy.h>
#ifndef NAR_STRIP_ASYNC
#define NAR_STRIP_ASYNC 1           /* 0: aynaya kopya hep CPU memcpy (A/B için) */
#endif
#define MIRROR_STRIDE   (CO5300_H_RES * CO5300_COLOR_SIZE)
#define STRIP_MAX_RECTS 16
#define STRIP_DMA_ALIGN 32          /* GDMA PSRAM hedefi: adres ve boy = patlama boyunun katı */

static uint8_t*               s_mirror       = NULL;
static bool                   s_mirror_stale = true;    /* ayna ≠ panel olabilir: kirli dışı alan aynadan gönderilemez */
static async_memcpy_handle_t  s_amcp         = NULL;
static volatile bool          s_copy_busy    = false;
static bool                   s_frame_open   = false;   /* bir karenin şeritleri geliyor */
static bool                   s_frame_legacy = false;   /* bu kare şerit şerit doğrudan gönderilir */
static bool                   s_frame_full   = false;   /* bu karede tam ekran kaplandı */
static lv_area_t              s_rects[STRIP_MAX_RECTS];
static int                    s_nrects       = 0;
static bool                   s_rect_over    = false;   /* liste taştı: birleşim (bbox) gönderilir */
static lv_area_t              s_union;

bool co5300_strip_init(void)
{
    if (s_mirror) return true;
    const size_t sz = (size_t)MIRROR_STRIDE * CO5300_V_RES;
    s_mirror = (uint8_t*)heap_caps_aligned_alloc(64, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_mirror) {
        ESP_LOGW(TAG, "[perf] ayna kare ayrilamadi: seritler dogrudan gonderilecek");
        return false;
    }
    memset(s_mirror, 0, sz);
    s_mirror_stale = true;                                  /* ilk tam kareye kadar */
#if NAR_STRIP_ASYNC
    async_memcpy_config_t cfg = {};                         /* varsayılan makro C++'ta eksik alan uyarısı veriyor */
    cfg.backlog        = 2;
    cfg.dma_burst_size = STRIP_DMA_ALIGN;
    if (esp_async_memcpy_install(&cfg, &s_amcp) != ESP_OK) s_amcp = NULL;
#endif
    ESP_LOGI(TAG, "[perf] serit cizim: ayna kare PSRAM'de (%u B), GDMA kopya %s", (unsigned)sz, s_amcp ? "acik" : "kapali");
    return true;
}

static bool strip_copy_done(async_memcpy_handle_t h, async_memcpy_event_t* e, void* arg)
{
    (void)h; (void)e;
    s_copy_busy = false;
    lv_display_flush_ready((lv_display_t*)arg);            /* şerit tamponu boşaldı, LVGL sonrakini çizebilir */
    return false;
}

/* Şeridi aynaya CPU ile kopyala (px: bitişik, satır = w*2 bayt). */
static void mirror_copy_cpu(const lv_area_t* a, const uint8_t* px)
{
    const int w = a->x2 - a->x1 + 1, h = a->y2 - a->y1 + 1;
    uint8_t* dst = s_mirror + (size_t)a->y1 * MIRROR_STRIDE + (size_t)a->x1 * 2;
    if (w == CO5300_H_RES) { memcpy(dst, px, (size_t)h * MIRROR_STRIDE); return; }
    const size_t row_b = (size_t)w * 2;
    for (int r = 0; r < h; r++) memcpy(dst + (size_t)r * MIRROR_STRIDE, px + (size_t)r * row_b, row_b);
}

/* Kirli listeye ekle: aynı alanın ardışık şeritleri (aynı x, bitişik y) tek dikdörtgende birleşir. */
static void rect_add(const lv_area_t* a)
{
    if (s_nrects == 0 && !s_rect_over) s_union = *a;
    else {
        if (a->x1 < s_union.x1) s_union.x1 = a->x1;
        if (a->y1 < s_union.y1) s_union.y1 = a->y1;
        if (a->x2 > s_union.x2) s_union.x2 = a->x2;
        if (a->y2 > s_union.y2) s_union.y2 = a->y2;
    }
    if (s_rect_over) return;
    lv_area_t* l = s_nrects > 0 ? &s_rects[s_nrects - 1] : NULL;
    if (l && l->x1 == a->x1 && l->x2 == a->x2 && l->y2 + 1 == a->y1) {
        l->y2 = a->y2;
    } else if (s_nrects == STRIP_MAX_RECTS) {
        s_rect_over = true;
        return;
    } else {
        l = &s_rects[s_nrects++];
        *l = *a;
    }
    if (l->x1 == 0 && l->y1 == 0 && l->x2 == CO5300_H_RES - 1 && l->y2 == CO5300_V_RES - 1) s_frame_full = true;
}

/* Aynadaki (x1..x2, y1..y2) dikdörtgenini panele gönder. Dar alan ucuzsa tam genişliğe açılır: aynada bitişik
 * olur, tek aktarım (ayna eski değilken kirli dışı piksel panelde zaten aynı). Değilse sabit tampondan bantlar. */
static esp_err_t mirror_send_rect(lv_area_t r)
{
    int w = r.x2 - r.x1 + 1;
    if (w != CO5300_H_RES && CO5300_H_RES * 10 <= w * 16) { r.x1 = 0; r.x2 = CO5300_H_RES - 1; w = CO5300_H_RES; }
    const int h  = r.y2 - r.y1 + 1;
    const int x1 = r.x1 + COL_OFFSET, x2 = r.x2 + COL_OFFSET;
    const int y1 = r.y1 + ROW_OFFSET, y2 = r.y2 + ROW_OFFSET;
    uint8_t caset[4] = {(uint8_t)(x1>>8),(uint8_t)(x1&0xFF),(uint8_t)(x2>>8),(uint8_t)(x2&0xFF)};
    uint8_t raset[4] = {(uint8_t)(y1>>8),(uint8_t)(y1&0xFF),(uint8_t)(y2>>8),(uint8_t)(y2&0xFF)};
    const uint8_t* src = s_mirror + (size_t)r.y1 * MIRROR_STRIDE + (size_t)r.x1 * 2;
    esp_err_t ret = ESP_ERR_NOT_SUPPORTED;
    s_isr_ready = false;
    if (w == CO5300_H_RES) {
        esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
        esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2B), raset, 4);
        s_tx_start_us = esp_timer_get_time();
        ret = esp_lcd_panel_io_tx_color(s_io, (int)SH8601_RAMWR, src, (size_t)w * h * 2);
    }
    if (ret != ESP_OK && s_bounce) ret = band_send(src, w, h, MIRROR_STRIDE, caset, y1);
    if (ret == ESP_OK) s_perf.mirror_px += (uint32_t)(w * h);
    return ret;
}

/* Karenin kirli alanlarını aynadan gönder. Dikdörtgenler toplamı birleşimin büyük kısmıysa tek birleşim. */
static void mirror_send_frame(void)
{
    esp_err_t ret = ESP_OK;
    uint32_t sum = 0;
    for (int i = 0; i < s_nrects; i++) sum += lv_area_get_size(&s_rects[i]);
    if (s_rect_over || (s_nrects > 1 && sum * 4 >= lv_area_get_size(&s_union) * 3)) {
        ret = mirror_send_rect(s_union);
    } else {
        for (int i = 0; i < s_nrects && ret == ESP_OK; i++) ret = mirror_send_rect(s_rects[i]);
    }
    if (ret != ESP_OK) {
        s_mirror_stale = true;                              /* panel eksik kaldı: sonraki kareler eski yoldan */
        s_tx_fail++;
        if (s_tx_fail < 5 || (s_tx_fail % 500) == 0)
            ESP_LOGE(TAG, "aynadan gonderim hatasi 0x%x (toplam %lu)", ret, (unsigned long)s_tx_fail);
    }
}

static void strip_frame_close(void)
{
    /* Eski yoldan gönderilen tam ekran kare paneli ve aynayı eşitler (yazılım döndürmesi kapalıysa). */
    if (s_frame_legacy && s_frame_full && !s_rot180) s_mirror_stale = false;
    s_frame_open = false;
}

/* true: şerit burada işlendi. false: eski yol (aşağıdaki gövde) bu şeridi doğrudan göndersin. */
static bool strip_flush(lv_display_t* disp, const lv_area_t* a, uint8_t* px)
{
    if (!s_mirror) return false;
    const bool last = lv_display_flush_is_last(disp);
    const int  w = a->x2 - a->x1 + 1, h = a->y2 - a->y1 + 1;
    if (w <= 0 || h <= 0 || a->x1 < 0 || a->y1 < 0 || a->x2 >= CO5300_H_RES || a->y2 >= CO5300_V_RES) {
        if (last) strip_frame_close();
        return false;                                       /* boş/geçersiz alan: eski yol hazır bildirir */
    }
    bool first = false;
    if (!s_frame_open) {
        s_frame_open = true; first = true;
        s_nrects = 0; s_rect_over = false; s_frame_full = false;
        s_frame_legacy = s_mirror_stale || s_rot180;
        if (s_frame_legacy) s_perf.legacy_frames++;
    }
    while (s_copy_busy) { }                                 /* güvenlik: LVGL zaten flush_ready'yi bekledi */
    rect_add(a);
    s_perf.strips++;
    const int64_t t0 = esp_timer_get_time();

    if (s_frame_legacy || (first && last)) {
        /* Eski yol ya da tek şeritlik kare: aynayı güncelle, şeridi iç RAM'den doğrudan gönder (DMA bitince ISR
         * flush_ready verir). Yazılım döndürmesi şeridi yerinde çevirir: kopya ondan ÖNCE. */
        mirror_copy_cpu(a, px);
        s_perf.copy_us += (uint32_t)(esp_timer_get_time() - t0);
        if (!s_frame_legacy) s_perf.direct_strip++;
        if (last) strip_frame_close();
        return false;                                       /* s_isr_ready, eski yolda CASET'ten sonra açılır */
    }

#if NAR_STRIP_ASYNC
    if (!last && s_amcp && w == CO5300_H_RES) {
        uint8_t* dst = s_mirror + (size_t)a->y1 * MIRROR_STRIDE;
        const size_t n = (size_t)h * MIRROR_STRIDE;
        if ((((uintptr_t)dst | n) & (STRIP_DMA_ALIGN - 1)) == 0) {
            s_copy_busy = true;
            if (esp_async_memcpy(s_amcp, dst, px, n, strip_copy_done, disp) == ESP_OK) {
                s_perf.async_n++;
                s_perf.copy_us += (uint32_t)(esp_timer_get_time() - t0);
                return true;                                /* flush_ready kopya bitince (GDMA ISR) */
            }
            s_copy_busy = false;
        }
    }
#endif
    mirror_copy_cpu(a, px);
    const int64_t t1 = esp_timer_get_time();
    s_perf.copy_us += (uint32_t)(t1 - t0);
    if (last) {
        mirror_send_frame();
        s_perf.send_us += (uint32_t)(esp_timer_get_time() - t1);
        strip_frame_close();
    }
    lv_display_flush_ready(disp);
    return true;
}
#endif


void co5300_lvgl_flush_cb(lv_display_t* disp, const lv_area_t* area, uint8_t* px_map)
{
    s_lvgl_disp = disp;
    g_flush_in++;
    const int64_t t_in = esp_timer_get_time();
#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
    if (strip_flush(disp, area, px_map)) {
        g_flush_out = g_flush_out + 1; s_perf.flushes++; s_perf.pixels += (uint32_t)lv_area_get_size(area);
        s_perf.block_us += (uint32_t)(esp_timer_get_time() - t_in);
        return;
    }
#endif

    static bool first = true;
    if (first) {
        first = false;
        ESP_LOGI(TAG, "First flush: x1=%d y1=%d x2=%d y2=%d",
                 area->x1, area->y1, area->x2, area->y2);
    }

    /* NOT (2026-05-03): Önceki tur eklenen "QSPI 2-pixel-per-burst column
     * alignment" patch'i (ax1 = x1 & ~1, ax2 = x2 | 1, slow-path padding)
     * geri alındı. Patch toggle/row gibi geniş widget'larda görsel artifact
     * tetikledi (kullanıcı raporu: WiFi + Airplane mode toggle'larda label
     * iki yana ayrılıp toggle ortada). Alarm dial double-dot için ayrı
     * çözüm aranıyor; bu sırada panel'in default davranışı (LVGL'nin verdiği
     * ham bbox) korunuyor — uzun süredir çalışan, kanıtlanmış patika. */
    int w  = area->x2 - area->x1 + 1;
    int h  = area->y2 - area->y1 + 1;
    if (w <= 0 || h <= 0) {   /* 2026-12-05: boş alan → 0 bayt aktarım SPI'de hata, flush_ready gelmez, arayüz donar */
        static uint32_t s_empty = 0;
        if (s_empty++ < 5) ESP_LOGE(TAG, "bos flush alani x %d..%d y %d..%d", (int)area->x1, (int)area->x2, (int)area->y1, (int)area->y2);
        lv_display_flush_ready(disp);
        return;
    }
    /* 2026-12-04: panel kasaya ters monte (NAR saat). Yazılımla 180°: bölge ekranın karşı köşesine
     * yansıtılır, piksel sırası ters çevrilir (RGB565 piksel = 16 bit, bayt sırası korunur). */
    int x1, x2, y1, y2;
    if (s_rot180) {
        uint16_t* p = (uint16_t*)px_map;
        for (int i = 0, j = w * h - 1; i < j; i++, j--) { uint16_t t = p[i]; p[i] = p[j]; p[j] = t; }
        x1 = (CO5300_H_RES - 1 - area->x2) + COL_OFFSET; x2 = (CO5300_H_RES - 1 - area->x1) + COL_OFFSET;
        y1 = (CO5300_V_RES - 1 - area->y2) + ROW_OFFSET; y2 = (CO5300_V_RES - 1 - area->y1) + ROW_OFFSET;
    } else {
        x1 = area->x1 + COL_OFFSET;  x2 = area->x2 + COL_OFFSET;
        y1 = area->y1 + ROW_OFFSET;  y2 = area->y2 + ROW_OFFSET;
    }

    uint8_t caset[4] = {(uint8_t)(x1>>8),(uint8_t)(x1&0xFF),(uint8_t)(x2>>8),(uint8_t)(x2&0xFF)};
    uint8_t raset[4] = {(uint8_t)(y1>>8),(uint8_t)(y1&0xFF),(uint8_t)(y2>>8),(uint8_t)(y2&0xFF)};
#if CO5300_PP
    if (s_pp_ok) {
        /* 2026-12-07: ping-pong gönderim (çevirme kopyada). PARTIAL kip: alan bitişik, satır = w*2. */
#if NAR_FB_DOUBLE
        if (s_tx_task) {
            /* LVGL bu flush'ı ancak önceki gönderim bitince verir (flush_wait_cb): s_job boş. flush_ready görevde. */
            s_job.px = px_map; s_job.w = w; s_job.h = h; s_job.y1 = y1;
            s_job.ax = s_rot180 ? -1 : area->x1; s_job.ay = area->y1;
            memcpy(s_job.caset, caset, 4);
            s_job_pending = true;
            xTaskNotifyGive(s_tx_task);
            g_flush_out = g_flush_out + 1; s_perf.flushes++; s_perf.pixels += (uint32_t)(w * h);
            s_perf.block_us += (uint32_t)(esp_timer_get_time() - t_in);
            return;
        }
#endif
        io_lock();
        const int64_t t0 = esp_timer_get_time();
        esp_err_t r = pp_send(px_map, w, h, w * 2, caset, y1, NAR_SWAP_IN_FLUSH != 0);
        s_perf.tx_us += (uint32_t)(esp_timer_get_time() - t0);
        io_unlock();
        if (r != ESP_OK) pp_fail_log(r, w, h);
        g_flush_done = g_flush_done + 1;
        lv_display_flush_ready(disp);
        g_flush_out = g_flush_out + 1; s_perf.flushes++; s_perf.pixels += (uint32_t)(w * h);
        s_perf.block_us += (uint32_t)(esp_timer_get_time() - t_in);
        return;
    }
#endif
#if NAR_SWAP_IN_FLUSH
    /* ping-pong tamponu yok (iç RAM yetmedi): LVGL çevirmediği için alan burada yerinde çevrilir (eski yol) */
    lv_draw_sw_rgb565_swap(px_map, (uint32_t)(w * h));
#endif
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2B), raset, 4);
#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
    /* Komut önceki aktarımların hepsini bekledi (aynadan gönderimin son parçaları dahil): artık biten aktarım bu
     * şeride aittir ve flush_ready'yi ISR verir. */
    s_isr_ready = true;
#endif

    s_tx_start_us = esp_timer_get_time();
    esp_err_t ret = esp_lcd_panel_io_tx_color(s_io, (int)SH8601_RAMWR,
                                              px_map, (size_t)(w * h * 2));
#if defined(NAR_PSRAM_FB) && NAR_PSRAM_FB
    if (ret != ESP_OK && s_bounce) {
        /* 2026-12-06: iç RAM geçici tamponu ayrılamadı → kareyi düşürme, sabit tampondan bant bant gönder */
        static uint32_t s_band_used = 0;
        if (s_band_used++ < 3 || (s_band_used % 200) == 0)
            ESP_LOGW(TAG, "hizli aktarim icin ic RAM yok (en buyuk DMA blok %u B), guvenli yol (%lu. kez)",
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
                     (unsigned long)s_band_used);
        ret = band_send(px_map, w, h, w * 2, caset, y1);
        lv_display_flush_ready(disp);
        if (ret == ESP_OK) {
            g_flush_out++; s_perf.flushes++; s_perf.pixels += (uint32_t)(w * h);
            s_perf.block_us += (uint32_t)(esp_timer_get_time() - t_in);
            return;
        }
    }
#endif
    if (ret != ESP_OK) {
        /* 2026-12-05: aktarım kuyruğa alınamazsa (SPI sürücüsünün iç RAM ara tamponu ayrılamadı) DMA bitti
         * geri çağrısı hiç gelmez ve LVGL flush_ready'yi sonsuza kadar bekler → arayüz donuyordu (yarış oyunu).
         * Kare düşürülür, hemen hazır bildirilir. */
        s_tx_fail++;
#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
        s_mirror_stale = true;                              /* kare düştü: panel aynadan farklı */
#endif
        if (s_tx_fail < 5 || (s_tx_fail % 500) == 0)
            ESP_LOGE(TAG, "tx_color failed: 0x%x alan %d,%d %dx%d (toplam %lu, en buyuk DMA blok %u B)", ret,
                     area->x1, area->y1, w, h, (unsigned long)s_tx_fail,
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        lv_display_flush_ready(disp);
    }
    g_flush_out++;
    s_perf.flushes++;
    s_perf.pixels  += (uint32_t)(w * h);
    s_perf.block_us += (uint32_t)(esp_timer_get_time() - t_in);
}

// ─── Oyun doğrudan aktarımı (2026-12-07) ─────────────────────────────────────
/* Tam kare oyunlarda LVGL'in 410×502 lv_image'ı kendi tamponuna çizmesi ~43 ms sürüyordu (aktarım ~12 ms). Oyun
 * karesi zaten panelin istediği biçimde (RGB565, LVGL yerel bayt sırası) PSRAM'de hazır: LVGL flush'ıyla aynı
 * pencere (CASET/RASET + ofset) ve aynı aktarım yolu (hızlı yol, olmazsa sabit iç RAM tamponundan bantlar)
 * kullanılarak doğrudan gönderilir. LVGL'in pencere durumuna bağımlılığı yok: her LVGL flush'ı kendi CASET/RASET'ini
 * yeniden gönderir. */
static esp_err_t push_frame_now(const uint16_t* fb, int stride_px, int x, int y, int w, int h);
esp_err_t co5300_push_frame(const uint16_t* fb, int stride_px, int x, int y, int w, int h)
{
#if CO5300_PP && NAR_FB_DOUBLE
    struct { const uint16_t* fb; int s, x, y, w, h; } a = { fb, stride_px, x, y, w, h };
    return tx_rpc([](void* p) -> esp_err_t { auto* q = (decltype(a)*)p; return push_frame_now(q->fb, q->s, q->x, q->y, q->w, q->h); }, &a);
#else
    return push_frame_now(fb, stride_px, x, y, w, h);
#endif
}
static esp_err_t push_frame_now(const uint16_t* fb, int stride_px, int x, int y, int w, int h)
{
#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR && NAR_FB_DOUBLE
    s_ayna_ok = false;
#endif
    if (!s_io || !s_ready || !fb) return ESP_ERR_INVALID_STATE;
    if (s_rot180) return ESP_ERR_NOT_SUPPORTED;          /* yazılım döndürmesi tamponu yerinde çevirir: oyun tamponu bozulur */
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > CO5300_H_RES || y + h > CO5300_V_RES || stride_px < x + w)
        return ESP_ERR_INVALID_ARG;
    if ((x | w) & 1) return ESP_ERR_INVALID_ARG;          /* CO5300: çift sütun başlangıcı ve genişliği */
    const int64_t t_in = esp_timer_get_time();

    const int x1 = x + COL_OFFSET, x2 = x + w - 1 + COL_OFFSET;
    const int y1 = y + ROW_OFFSET, y2 = y + h - 1 + ROW_OFFSET;
    uint8_t caset[4] = {(uint8_t)(x1>>8),(uint8_t)(x1&0xFF),(uint8_t)(x2>>8),(uint8_t)(x2&0xFF)};
    uint8_t raset[4] = {(uint8_t)(y1>>8),(uint8_t)(y1&0xFF),(uint8_t)(y2>>8),(uint8_t)(y2&0xFF)};

#if CO5300_PP
    if (s_pp_ok) {
        /* 2026-12-07 ping-pong yol: oyun tamponu LVGL yerel (küçük uç) sırada, panel büyük uç ister → kopyada
         * çevrilir (eski doğrudan yol çevirmeden gönderiyordu). Kilit, ekran_tx'in uçuştaki LVGL gönderiminin
         * bitmesini de bekler. pp_send son bandı bekleyerek döner: eşzamanlı, tampon hemen yeniden çizilebilir. */
        const uint8_t* psrc = (const uint8_t*)(fb + (size_t)y * stride_px + x);
        io_lock();
        s_direct = true;
        esp_err_t r = pp_send(psrc, w, h, stride_px * 2, caset, y1, true);
        s_direct = false;
        io_unlock();
        if (r == ESP_OK) {
            s_perf.direct++;
            s_perf.direct_px += (uint32_t)(w * h);
            s_perf.direct_us += (uint32_t)(esp_timer_get_time() - t_in);
        }
        return r;
    }
#endif

    /* İlk komut, esp_lcd'de kuyruktaki tüm aktarımların (LVGL'in uçuştaki son flush'ı) bitmesini bekler; onların
     * DMA-bitti geri çağrısı flush_ready'yi normal yoldan verir. Bayrak ancak ondan sonra açılır. */
    esp_err_t ret = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
    if (ret != ESP_OK) return ret;
    s_direct = true;
#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
    s_mirror_stale = true;   /* panel artık LVGL aynasından farklı; çıkışta gk tam ekranı geçersiz kılar → eşitlenir */
#endif

    const uint8_t* src = (const uint8_t*)(fb + (size_t)y * stride_px + x);
    if (w == stride_px) {                                  /* tam genişlik: bellekte bitişik, hızlı yol */
        ret = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2B), raset, 4);
        if (ret == ESP_OK)
            ret = esp_lcd_panel_io_tx_color(s_io, (int)SH8601_RAMWR, src, (size_t)w * h * 2);
    } else {
        ret = ESP_ERR_NOT_SUPPORTED;                       /* bitişik değil: bant yolu satır satır kopyalar */
    }
#if defined(NAR_PSRAM_FB) && NAR_PSRAM_FB
    if (ret != ESP_OK && s_bounce) ret = band_send(src, w, h, stride_px * 2, caset, y1);
#endif
    /* Bitişi bekle (komut kuyruğu boşaltır): dönüşte aktarım bitmiş olur, oyun tamponu hemen yeniden çizilebilir
     * ve sonraki LVGL flush'ının DMA-bitti bildirimi bu bayrağa takılmaz. */
    esp_err_t e2 = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
    s_direct = false;
    if (ret == ESP_OK) ret = e2;
    if (ret == ESP_OK) {
        s_perf.direct++;
        s_perf.direct_px += (uint32_t)(w * h);
        s_perf.direct_us += (uint32_t)(esp_timer_get_time() - t_in);
    }
    return ret;
}

// ─── Kompozitör satır gönderimi (2026-12-07) ─────────────────────────────────
#if NAR_KOMPOZITOR
bool co5300_rows_ok(void)
{
#if CO5300_PP
    return s_io && s_ready && s_pp_ok && !s_rot180;
#else
    return false;
#endif
}

/* pp_send ile aynı panel protokolü (CASET bir kez, her bantta RASET + RAMWR, bant yüksekliği ÇİFT), tek fark bandın
 * kaynaktan kopyalanması yerine üreticiyle doldurulması. pp_send'e dokunulmadı (NAR_KOMPOZITOR=0 → eski yol birebir). */
#if CO5300_PP
#if NAR_FB_DOUBLE
/* 2026-12-07 cihaz: UI 1. çekirdekteyken kompozitör gönderimi UI görevinden esp_lcd çağırınca birkaç geçişte kalıcı
 * takıldı (SPI kesmesi 0. çekirdekte; ekran_tx 1. çekirdekteyken açılışta görülen takılmanın aynısı). Gönderim
 * ekran_tx'e (0. çekirdek) yaptırılır; çağıran bitene kadar bekler. */
#endif
#endif

esp_err_t co5300_push_rows(co5300_rows_fn_t fn, void* ctx)
{
#if CO5300_PP
    if (!fn || !co5300_rows_ok()) return ESP_ERR_NOT_SUPPORTED;
#if NAR_FB_DOUBLE
    /* LVGL'in son flush'ı ekran_tx'te uçuşta olabilir: bitmeden gönderirsek eski alan karemizin üstüne biner */
    if (s_lvgl_disp && s_lvgl_disp->flushing) co5300_lvgl_flush_wait_cb(s_lvgl_disp);
    {
        struct { co5300_rows_fn_t fn; void* ctx; } a = { fn, ctx };
        return tx_rpc([](void* p) -> esp_err_t {
            auto* q = (decltype(a)*)p; return push_rows_now(q->fn, q->ctx); }, &a);
    }
#endif
    return push_rows_now(fn, ctx);
#else
    (void)fn; (void)ctx;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

#if CO5300_PP
/* 2026-12-08: kompozitör sürerken iç RAM yeterliyse iki 16 KB bant (63 → 32 bant; bant başı RASET beklemesi yarıya);
 * kompozitör durunca geri verilir (co5300_komp_buyuk_birak). Yer yoksa 8 KB ping-pong. */
#define KOMP_BUYUK_B   (20 * CO5300_H_RES * 2)   /* 20 satır = 16400 B */
static uint8_t* s_buyuk[2] = {NULL, NULL};
void co5300_komp_buyuk_birak(void)
{
    co5300_push_rows_bekle(1000);
    for (int i = 0; i < 2; i++) { if (s_buyuk[i]) { heap_caps_free(s_buyuk[i]); s_buyuk[i] = NULL; } }
}
/* 2026-12-08 TE (tearing effect) eşlemesi: panel 60 Hz tarar ve tarama 465. satıra gelince TE (GPIO13) darbesi
 * verir. Kompozitör karesi bu darbeden hemen sonra yazılmaya başlarsa yazma (kare ~14,7 ms) taramadan (16,7 ms)
 * hızlı ilerler, tarama yazmayı geçemez: yırtılma (yarısı eski yarısı yeni kare) olmaz. Gönderimi 16 ms'yi aşan
 * karelerde (kadran seçici) beklenmez, yoksa 30 kare/sn'ye düşerdi. Kesme yalnız kompozitör çalışırken açık
 * (co5300_te_kullan): boşta 60 Hz uyanma yok. */
#if PIN_DISP_TE >= 0
#include "driver/gpio.h"
static SemaphoreHandle_t s_te_sem   = NULL;
static volatile bool     s_te_on    = false;
static bool              s_te_hazir = false;
static uint32_t          s_son_push_us = 0;
uint32_t co5300_son_push_us(void) { return s_son_push_us; }
static volatile int64_t  s_te_son_us   = 0;
volatile uint32_t        g_te_atla = 0;
volatile uint32_t        g_te_bekle_us = 0, g_te_n = 0, g_te_zaman_asimi = 0;
static void IRAM_ATTR te_isr(void* arg)
{
    (void)arg;
    BaseType_t w = pdFALSE;
    s_te_son_us = esp_timer_get_time();
    if (s_te_sem) xSemaphoreGiveFromISR(s_te_sem, &w);
    if (w) portYIELD_FROM_ISR();
}
static bool s_te_daima = false;   /* ekran açıkken TE hep dinlenir (LVGL gönderimleri de eşlenir) */
void co5300_te_kullan(bool acik)
{
    if (!acik && s_te_daima) return;
    if (acik == s_te_on) return;
    if (acik && !s_te_hazir) {
        s_te_sem = xSemaphoreCreateBinary();
        if (!s_te_sem) return;
        gpio_config_t c = {};
        c.pin_bit_mask = 1ULL << PIN_DISP_TE;
        c.mode         = GPIO_MODE_INPUT;
        c.pull_up_en   = GPIO_PULLUP_DISABLE;
        c.pull_down_en = GPIO_PULLDOWN_DISABLE;
        c.intr_type    = GPIO_INTR_POSEDGE;
        if (gpio_config(&c) != ESP_OK) return;
        (void)gpio_install_isr_service(0);    /* zaten kuruluysa INVALID_STATE */
        if (gpio_isr_handler_add((gpio_num_t)PIN_DISP_TE, te_isr, NULL) != ESP_OK) return;
        gpio_intr_disable((gpio_num_t)PIN_DISP_TE);
        s_te_hazir = true;
    }
    if (!s_te_hazir) return;
    if (acik) { xSemaphoreTake(s_te_sem, 0); gpio_intr_enable((gpio_num_t)PIN_DISP_TE); }
    else gpio_intr_disable((gpio_num_t)PIN_DISP_TE);
    s_te_on = acik;
}
/* Darbe 465. satırda; tarama ~1,8 ms sonra 0. satıra döner. O süre içinde başlayan yazma taramanın önünde kalır.
 * Sonraki darbeye ≤ 6 ms varsa beklenir; daha geç kalmış kare beklemez (tek kare olası yırtılma, ama akıcılık
 * bozulmaz: tam dönem beklemek kare atlamak demek, 2026-12-08 ölçüm: aralık 16,7 → 17,5-19 ms, en uzun 30 ms). */
#define TE_DONEM_US 16750
static void te_bekle(void)
{
    if (!s_te_on || !s_te_sem || s_son_push_us > 16000) return;
    const int64_t t0 = esp_timer_get_time();
    const int64_t son = s_te_son_us;
    if (son && t0 - son < 1700) { g_te_n++; return; }        /* darbe az önce: hemen başla */
    if (son && t0 - son < 200000) {
        const int64_t kalan = TE_DONEM_US - ((t0 - son) % TE_DONEM_US);
        if (kalan > 9000) { g_te_atla++; return; }
    }
    xSemaphoreTake(s_te_sem, 0);                              /* önceki kare sırasında gelmiş darbe: eski */
    if (xSemaphoreTake(s_te_sem, pdMS_TO_TICKS(25)) != pdTRUE) g_te_zaman_asimi++;
    g_te_bekle_us += (uint32_t)(esp_timer_get_time() - t0);
    g_te_n++;
}
/* Kare istemek için uygun an mı: darbe az önce geldi ya da sonrakine ≤ 5 ms var (gönderim görevi kısa bekler).
 * Darbe gelmiyorsa / eşleme kapalıysa her an uygun. */
bool co5300_te_pencere(void)
{
    if (!s_te_on || s_son_push_us > 16000) return true;
    const int64_t son = s_te_son_us;
    if (!son) return true;
    const int64_t gecen = esp_timer_get_time() - son;
    if (gecen > 50000) return true;
    if (gecen < 1700) return true;
    return TE_DONEM_US - (gecen % TE_DONEM_US) <= 8500;
}
/* LVGL'in büyük alan gönderimi: darbe az önce geldiyse hemen, yoksa sonraki darbe (en çok 20 ms) */
static void te_bekle_lvgl(void)
{
    if (!s_te_on || !s_te_sem) return;
    const int64_t son = s_te_son_us;
    if (son && esp_timer_get_time() - son < 1700) return;
    xSemaphoreTake(s_te_sem, 0);
    (void)xSemaphoreTake(s_te_sem, pdMS_TO_TICKS(20));
}
void co5300_te_daima(void) { s_te_daima = true; co5300_te_kullan(true); }
#else
static void te_bekle_lvgl(void) {}
void co5300_te_daima(void) {}
bool co5300_te_pencere(void) { return true; }
void co5300_te_kullan(bool acik) { (void)acik; }
static inline void te_bekle(void) {}
#endif

/* Ters doldurma: bant bellek satırı a → ekran satırı ust - a (ust = bandın ilk bellek satırının ekran satırı) */
typedef struct { co5300_rows_fn_t fn; void* ctx; int ust; int row_b; } ters_ctx_t;
static void ters_satirlar(uint8_t* dst, int y, int n, void* ctx)
{
    const ters_ctx_t* c = (const ters_ctx_t*)ctx;
    for (int i = 0; i < n; i++) c->fn(dst + (size_t)i * c->row_b, c->ust - (y + i), 1, c->ctx);
}
static esp_err_t push_rows_now(co5300_rows_fn_t fn, void* ctx, int ya, int yb)
{
    te_bekle();
    const int64_t push_t0 = esp_timer_get_time();
    s_ayna_ok = false;
    if (!s_buyuk[0] &&
        heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) > 2 * KOMP_BUYUK_B + 40 * 1024 &&
        heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) > KOMP_BUYUK_B + 1024) {
        s_buyuk[0] = (uint8_t*)heap_caps_aligned_alloc(64, KOMP_BUYUK_B, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        s_buyuk[1] = s_buyuk[0] ? (uint8_t*)heap_caps_aligned_alloc(64, KOMP_BUYUK_B, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) : NULL;
        if (!s_buyuk[1] && s_buyuk[0]) { heap_caps_free(s_buyuk[0]); s_buyuk[0] = NULL; }
    }
    uint8_t* const bant[2] = { s_buyuk[0] ? s_buyuk[0] : s_pp[0], s_buyuk[0] ? s_buyuk[1] : s_pp[1] };
    const size_t bant_sz = s_buyuk[0] ? (size_t)KOMP_BUYUK_B : s_pp_sz;
    {
    const int w = CO5300_H_RES, h = CO5300_V_RES, row_b = w * 2;
    int rows = (int)(bant_sz / (size_t)row_b);
    if (rows < 2) return ESP_ERR_INVALID_SIZE;
    rows &= ~1;                                          /* tek satırlık bant panelde yatay çizgi yaptı */
    const int x1 = COL_OFFSET, x2 = w - 1 + COL_OFFSET, y1 = ROW_OFFSET;
    uint8_t caset[4] = {(uint8_t)(x1>>8),(uint8_t)(x1&0xFF),(uint8_t)(x2>>8),(uint8_t)(x2&0xFF)};
    io_lock();
    s_direct = true;                                     /* biten aktarım LVGL'e flush_ready olarak bildirilmez */
    s_band_mode = true;
    esp_err_t ret = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);
#if NAR_KOMP_RAMWRC
    {
    /* 2026-12-08: yalnız [ya, yb] ekran satırları (değişmeyen satırlar gönderilmez). Bellek satırı aralığı [m0, m1):
     * yazılım dikey çevirmede ters. Panel kısmi pencerede çift başlangıç / tek bitiş ister: çifte yuvarlanır. */
    int m0 = 0, m1 = h;
    if (yb >= 0 && ya >= 0 && yb >= ya && yb < h) {
        if (s_y_ters) { m0 = h - 1 - yb; m1 = h - ya; } else { m0 = ya; m1 = yb + 1; }
        m0 &= ~1; m1 = (m1 + 1) & ~1; if (m1 > h) m1 = h;
    }
    const int ys = y1 + m0, ye = y1 + m1 - 1;
    uint8_t rs[4] = {(uint8_t)(ys>>8),(uint8_t)(ys&0xFF),(uint8_t)(ye>>8),(uint8_t)(ye&0xFF)};
    if (ret == ESP_OK) ret = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2B), rs, 4);
    s_komp_bitti = 0;
    s_komp_akis  = true;
#if NAR_KOMP_CS_TUT
    const komp_io_ayna_t* ia = (const komp_io_ayna_t*)s_io;
    if (ret == ESP_OK && (size_t)rows * row_b <= ia->spi_trans_max_bytes) {
        spi_device_handle_t dev = ia->spi_dev;
        static komp_tr_t kt, tr[2];
        static uint32_t komut;
        int ucus = 0;
        ret = spi_device_acquire_bus(dev, portMAX_DELAY);
        if (ret == ESP_OK) {
            komut = __builtin_bswap32(SH8601_RAMWR);                  /* panel komutu büyük uçlu */
            memset(&kt, 0, sizeof kt);
            kt.base.length = 32; kt.base.tx_buffer = &komut; kt.base.user = s_io;
            kt.base.flags = SPI_TRANS_CS_KEEP_ACTIVE;
            ret = spi_device_polling_transmit(dev, &kt.base);
            int k = 0;
            for (int r = m0; r < m1 && ret == ESP_OK; r += rows, k ^= 1) {
                const int n = (m1 - r) < rows ? (m1 - r) : rows;
                if (ucus >= 2) {                                       /* bant[k]'yi iki önceki bant kullandı */
                    spi_transaction_t* rt;
                    ret = spi_device_get_trans_result(dev, &rt, pdMS_TO_TICKS(50));
                    if (ret != ESP_OK) break;
                    ucus--;
                }
                { const int64_t f0 = esp_timer_get_time();
                  if (!s_y_ters) doldur_par(fn, bant[k], r, n, ctx, row_b);
                  else {
                      static ters_ctx_t tc;
                      tc.fn = fn; tc.ctx = ctx; tc.ust = h - r - 1; tc.row_b = row_b;
                      doldur_par(ters_satirlar, bant[k], 0, n, &tc, row_b);
                  }
                  g_komp_fill_us += (uint32_t)(esp_timer_get_time() - f0); }
                komp_tr_t& tt = tr[k];
                memset(&tt, 0, sizeof tt);
                tt.base.length = (size_t)n * row_b * 8; tt.base.tx_buffer = bant[k]; tt.base.user = s_io;
                tt.base.flags = (s_quad ? SPI_TRANS_MODE_QIO : 0) | (r + n < m1 ? SPI_TRANS_CS_KEEP_ACTIVE : 0);
                ret = spi_device_queue_trans(dev, &tt.base, pdMS_TO_TICKS(50));
                if (ret == ESP_OK) ucus++;
            }
            while (ucus > 0) {
                spi_transaction_t* rt;
                if (spi_device_get_trans_result(dev, &rt, pdMS_TO_TICKS(100)) != ESP_OK) break;
                ucus--;
            }
            spi_device_release_bus(dev);
        }
    } else
#endif
    {
    const uint32_t devam = (uint32_t)((s_quad ? 0x32000000u : 0x02000000u) | (0x3Cu << 8));
    uint32_t gonderilen = 0;
    int k = 0;
    for (int r = m0; r < m1 && ret == ESP_OK; r += rows, k ^= 1) {
        const int n = (m1 - r) < rows ? (m1 - r) : rows;
        /* bant[k]'yi iki önceki bant kullandı: o bitmeden doldurma */
        if (gonderilen >= 2) {
            const int64_t b0 = esp_timer_get_time();
            while (s_komp_bitti + 1 < gonderilen) {
                if (esp_timer_get_time() - b0 > 50000) { ret = ESP_ERR_TIMEOUT; break; }
            }
            if (ret != ESP_OK) break;
        }
        { const int64_t f0 = esp_timer_get_time();
          if (!s_y_ters) doldur_par(fn, bant[k], r, n, ctx, row_b);
          else {   /* bellek satırları [r, r+n) = ekran satırları [h-r-n, h-r) ters sırada.
                    * 2026-12-08: satırlar doğrudan ters konuma doldurulur (önce doldurup sonra bant içinde satır
                    * takası her karede ~0,6 MB fazladan iç RAM kopyasıydı) */
              static ters_ctx_t tc;
              tc.fn = fn; tc.ctx = ctx; tc.ust = h - r - 1; tc.row_b = row_b;
              doldur_par(ters_satirlar, bant[k], 0, n, &tc, row_b);
          }
          g_komp_fill_us += (uint32_t)(esp_timer_get_time() - f0); }
        ret = esp_lcd_panel_io_tx_color(s_io, (int)(r == m0 ? SH8601_RAMWR : devam), bant[k], (size_t)n * row_b);
        gonderilen++;
    }
    }
    }
    esp_err_t e2 = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);   /* son bant bitsin */
    s_komp_akis = false;
#else
    int k = 0;
    for (int r = 0; r < h && ret == ESP_OK; r += rows, k ^= 1) {
        const int n = (h - r) < rows ? (h - r) : rows;
        const int ya = y1 + r, yb = ya + n - 1;
        { const int64_t f0 = esp_timer_get_time();
          doldur_par(fn, bant[k], r, n, ctx, row_b);     /* önceki bant (öbür tampon) DMA ile giderken; iki çekirdek */
          g_komp_fill_us += (uint32_t)(esp_timer_get_time() - f0); }
        uint8_t rs[4] = {(uint8_t)(ya>>8),(uint8_t)(ya&0xFF),(uint8_t)(yb>>8),(uint8_t)(yb&0xFF)};
        ret = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2B), rs, 4);   /* önceki bant bitene kadar bekler */
        if (ret == ESP_OK) ret = esp_lcd_panel_io_tx_color(s_io, (int)SH8601_RAMWR, bant[k], (size_t)n * row_b);
    }
    esp_err_t e2 = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x2A), caset, 4);   /* son bant bitsin */
#endif
    s_band_mode = false;
    s_direct = false;
    io_unlock();
#if defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER
    s_mirror_stale = true;                               /* panel artık aynadan farklı */
#endif
    if (ret == ESP_OK) ret = e2;
    if (ret != ESP_OK) pp_fail_log(ret, w, h);
#if PIN_DISP_TE >= 0
    s_son_push_us = (uint32_t)(esp_timer_get_time() - push_t0);
#else
    (void)push_t0;
#endif
    return ret;
    }
}
#endif
#endif /* NAR_KOMPOZITOR */

// ─── Brightness / Sleep ───────────────────────────────────────────────────────

static uint8_t s_parlak = 0;   /* 2026-12-10: son parlaklık (ESD yeniden kurulum / tazeleme geri yükler) */
esp_err_t co5300_set_brightness(uint8_t brightness)
{
    s_parlak = brightness;
    /* NULL-safe — bkz co5300_sleep yorumu. */
    if (!s_io) {
        return ESP_OK;
    }
    // [wake-trace] her brightness çağrısını log'la — ekranın "kendi kendine
    // açılması" şikayetinde hangi kod yolunun parlaklığı 255'e döndürdüğünü
    // tespit için. (255'in yanı sıra 0/40/N tüm değerler basılır.)
    ESP_LOGI(TAG, "[wake-trace] set_brightness(%u)", (unsigned)brightness);
#if CO5300_PP && NAR_FB_DOUBLE
    uint8_t b = brightness;
    return tx_rpc([](void* p) -> esp_err_t {
        io_lock(); esp_err_t e = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x51), (uint8_t*)p, 1); io_unlock(); return e; }, &b);
#else
    io_lock();               /* 2026-12-07: ekran_tx bant gönderirken araya girme */
    esp_err_t e = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x51), &brightness, 1);
    io_unlock();
    return e;
#endif
}

esp_err_t co5300_sleep(bool enable)
{
    /* NULL-safe: co5300_init henüz çağrılmamışsa s_io == NULL.
     * Sync wake'te task_ui spawn edilmediği için bu durum oluşur. SPI
     * io handle yokken esp_lcd_panel_io_tx_param panic eder → 60sn cycle
     * reboot (kullanıcı raporu 2026-05-12). Display zaten unpowered olduğu
     * için bu sefer no-op yeterli. */
    if (!s_io) {
        ESP_LOGW(TAG, "co5300_sleep: SPI io NULL — display unpowered, skipping");
        return ESP_OK;
    }
    // [wake-trace] SLPIN/SLPOUT çağrılarını log'la (ekran on/off pivot noktası).
    ESP_LOGI(TAG, "[wake-trace] sleep(%s)", enable ? "SLPIN" : "SLPOUT");
#if CO5300_PP && NAR_FB_DOUBLE
    int en = enable ? 1 : 0;
    esp_err_t ret = tx_rpc([](void* p) -> esp_err_t {
        io_lock(); esp_err_t e = esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(*(int*)p ? 0x10 : 0x11), NULL, 0); io_unlock(); return e; }, &en);
#else
    io_lock();               /* 2026-12-07: SLPIN, uçuştaki ekran_tx gönderimi bittikten sonra */
    esp_err_t ret = esp_lcd_panel_io_tx_param(
        s_io, (int)SH8601_CMD(enable ? 0x10 : 0x11), NULL, 0);
    io_unlock();
#endif
    vTaskDelay(pdMS_TO_TICKS(enable ? 5 : 120));
    return ret;
}


#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR && CO5300_PP && NAR_FB_DOUBLE
const uint8_t* co5300_ayna(bool olustur)
{
    if (!s_ayna && olustur) {
        s_ayna = (uint8_t*)heap_caps_malloc((size_t)CO5300_H_RES * CO5300_V_RES * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_ayna_ok = false;   /* bir sonraki tam ekran karede dolar */
    }
    return (s_ayna && s_ayna_ok) ? s_ayna : NULL;
}
#else
const uint8_t* co5300_ayna(bool olustur) { (void)olustur; return NULL; }
#endif

#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR && CO5300_PP && NAR_FB_DOUBLE
bool co5300_push_rows_bekle(uint32_t ms)
{
    if (!s_arows_busy) return true;
    if (!s_arows_done) return false;
    if (xSemaphoreTake(s_arows_done, pdMS_TO_TICKS(ms)) != pdTRUE) return false;
    return true;
}
esp_err_t co5300_push_rows_async(co5300_rows_fn_t fn, void* ctx) { return co5300_push_rows_async_aralik(fn, ctx, 0, -1); }
esp_err_t co5300_push_rows_async_aralik(co5300_rows_fn_t fn, void* ctx, int ya, int yb)
{
    if (!fn || !co5300_rows_ok() || !s_tx_task) return ESP_ERR_NOT_SUPPORTED;
    if (!s_arows_done) { s_arows_done = xSemaphoreCreateBinary(); if (!s_arows_done) return ESP_ERR_NO_MEM; }
    if (!co5300_push_rows_bekle(1000)) { ESP_LOGW(TAG, "kompozitor karesi 1 sn'de bitmedi"); return ESP_ERR_TIMEOUT; }
    if (s_lvgl_disp && s_lvgl_disp->flushing) co5300_lvgl_flush_wait_cb(s_lvgl_disp);
    xSemaphoreTake(s_arows_done, 0);
    s_arows_fn = fn; s_arows_ctx = ctx; s_arows_ya = ya; s_arows_yb = yb; s_arows_busy = true; s_arows_req = true;
    xTaskNotifyGive(s_tx_task);
    return ESP_OK;
}
#else
bool co5300_push_rows_bekle(uint32_t ms) { (void)ms; return true; }
esp_err_t co5300_push_rows_async(co5300_rows_fn_t fn, void* ctx) { return co5300_push_rows(fn, ctx); }
esp_err_t co5300_push_rows_async_aralik(co5300_rows_fn_t fn, void* ctx, int ya, int yb) { (void)ya; (void)yb; return co5300_push_rows(fn, ctx); }
#endif


/* ─── ESD bekçisi (2026-12-10) ────────────────────────────────────────────────
 * Kullanıcı: "statikten çok etkileniyor ekran, bunun önüne geçmek lazım". Telefon panel sürücülerinin standart ESD
 * denetimi panelin durum yazmacını (0x0A, beklenen 0x9C) okumaktır (Qualcomm MDSS "reg_read"); bu kartta panelin okuma
 * hattı bağlı değil (açılışta [panel-id] hep FF). Aynı sürücülerin ikinci kipi TE denetimidir ("te_signal_check"):
 * çalışan panel tarama başına bir TE darbesi verir (60 Hz, GPIO13); ESD paneli sıfırlar / uyutursa darbe kesilir.
 *  - Denetim (UI, 2 sn'de bir, ekran açık ve ≥ 1,5 sn'dir açıkken): son TE darbesi 200 ms'den eskiyse kötü; art arda 2
 *    kötü → donanım sıfırlama + açılış komut dizisi + parlaklık, ardından çağıran tam ekranı yeniden çizer. TE açılıştan
 *    beri hiç görülmediyse (TE'si bağlı olmayan kart) denetim kapalıdır, sonsuz sıfırlama olmaz.
 *  - Tazeleme (10 sn'de bir): yazma kipi / sayfa (0xFE, 0xC4), renk biçimi (0x3A), yön (0x36), TE (0x35, 0x44), parlaklık
 *    (0x53, 0x51) yeniden yazılır. ESD paneli çökertmeden yalnız bir yazmacı bozarsa (renkler / yön / bozuk görüntü) TE
 *    sürdüğü için denetim fark etmez; bu komutlar aynı değeri yazdığından görüntüyü değiştirmez. Maliyet: birkaç bayt.
 * Kaynak: ST AN3960 (ESD'de geçici işlev kaybı → yazılım bekçisi + sıfırlama ile kendini kurtaran uygulama). */
#if defined(NAR_KOMPOZITOR) && NAR_KOMPOZITOR && CO5300_PP && NAR_FB_DOUBLE && PIN_DISP_TE >= 0
static uint8_t  s_esd_kotu = 0;
static bool     s_esd_te_goruldu = false;
static uint32_t s_esd_kurtarma = 0, s_esd_tazele_n = 0, s_esd_kontrol_n = 0;
static int64_t  s_esd_tazele_us = 0;
static esp_err_t esd_yeniden_kur(void*)
{
    io_lock();
    gpio_set_level((gpio_num_t)PIN_DISP_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level((gpio_num_t)PIN_DISP_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));
    esp_err_t e = ESP_OK;
    for (size_t i = 0; i < sizeof(s_init_cmds) / sizeof(s_init_cmds[0]); i++) {
        const sh_cmd_t* c = &s_init_cmds[i];
        const esp_err_t r = esp_lcd_panel_io_tx_param(s_io, (int)c->cmd, c->data, c->len);
        if (r != ESP_OK) e = r;
        if (c->delay_ms) vTaskDelay(pdMS_TO_TICKS(c->delay_ms));
    }
    uint8_t b = s_parlak;
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x51), &b, 1);
    io_unlock();
    return e;
}
static esp_err_t esd_tazele(void*)
{
    io_lock();
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0xFE), d_fe, 1);
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0xC4), d_c4, 1);
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x3A), d_3a, 1);
#ifdef CO5300_MADCTL
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x36), d_36, 1);
#endif
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x44), d_44, 2);
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x35), d_35, 1);
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x53), d_53, 1);
    uint8_t b = s_parlak;
    esp_lcd_panel_io_tx_param(s_io, (int)SH8601_CMD(0x51), &b, 1);
    io_unlock();
    return ESP_OK;
}
bool co5300_esd_kontrol(void)
{
    if (!s_ready || !s_io) return false;
    s_esd_kontrol_n++;
    const int64_t now = esp_timer_get_time();
    const int64_t son = s_te_son_us;
    if (s_te_on && son && now - son < 200000) { s_esd_te_goruldu = true; s_esd_kotu = 0; }
    else if (s_esd_te_goruldu && s_te_on) {
        if (++s_esd_kotu < 2) return false;
        s_esd_kotu = 0;
        s_esd_kurtarma++;
        ESP_LOGW(TAG, "[esd] TE %lld ms yok: panel yeniden kuruluyor (%lu. kez)", (long long)(son ? (now - son) / 1000 : -1),
                 (unsigned long)s_esd_kurtarma);
        (void)tx_rpc(esd_yeniden_kur, NULL);
        s_ayna_ok = false;
        s_esd_tazele_us = esp_timer_get_time();
        return true;
    }
    if (now - s_esd_tazele_us >= 10LL * 1000000) {
        s_esd_tazele_us = now; s_esd_tazele_n++;
        (void)tx_rpc(esd_tazele, NULL);
    }
    return false;
}
uint32_t co5300_esd_kurtarma_sayisi(void) { return s_esd_kurtarma; }
void co5300_esd_durum(char* out, size_t n)
{
    const int64_t son = s_te_son_us;
    snprintf(out, n, "esd: denetim %lu, kurtarma %lu, tazeleme %lu, te %s (son %lld ms once), te goruldu %d",
             (unsigned long)s_esd_kontrol_n, (unsigned long)s_esd_kurtarma, (unsigned long)s_esd_tazele_n,
             s_te_on ? "acik" : "kapali", (long long)(son ? (esp_timer_get_time() - son) / 1000 : -1), (int)s_esd_te_goruldu);
}
#else
bool co5300_esd_kontrol(void) { return false; }
uint32_t co5300_esd_kurtarma_sayisi(void) { return 0; }
void co5300_esd_durum(char* out, size_t n) { snprintf(out, n, "esd: bu derlemede yok"); }
#endif
