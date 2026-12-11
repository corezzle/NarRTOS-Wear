/**
 * lv_conf.h - LVGL 9.x configuration
 * Optimized for ESP32-S3 + PSRAM + CO5300 AMOLED
 */

#if 1  /* Set to "1" to enable content */

#ifndef LV_CONF_H
#define LV_CONF_H

#include <stdint.h>

/* Color depth: 16 (RGB565) matches CO5300 native format */
#define LV_COLOR_DEPTH 16

/* 2026-12-07 ekran hattı bayrakları (çözümleme burada: lv_conf.h hem LVGL'e hem lvgl.h'yi içeren her dosyaya girer).
 *  NAR_FB_DOUBLE=1     : panel gönderimi ayrı görevde (co5300 "ekran_tx", 1. çekirdek). flush_cb işi göreve verip
 *                        döner; LVGL sonraki alanı/kareyi öbür tam kare PSRAM tamponuna çizerken panel öncekini alır.
 *                        flush_ready gönderim bitince. 0: eşzamanlı gönderim (flush_cb aktarım boyunca bekler).
 *  NAR_SWAP_IN_FLUSH=1 : RGB565 bayt çevirmesi LVGL'de değil (LV_COLOR_16_SWAP=0), gönderim yolunda: tampondan iç
 *                        RAM ping-pong tamponlarına kopyalarken çevrilir (yalnız gönderilen alan). 0: LVGL her flush'ta
 *                        alanı PSRAM'de yerinde çevirir (LV_COLOR_16_SWAP=1, eski yol).
 * İkisi de NAR_PSRAM_FB=1 ister; NAR_STRIP_RENDER=1 iken kapalıdır (şerit yolu kendi düzenini kullanır). */
#ifndef NAR_FB_DOUBLE
#define NAR_FB_DOUBLE 1
#endif
#ifndef NAR_SWAP_IN_FLUSH
#define NAR_SWAP_IN_FLUSH 1
#endif
#if !(defined(NAR_PSRAM_FB) && NAR_PSRAM_FB) || (defined(NAR_STRIP_RENDER) && NAR_STRIP_RENDER)
#undef  NAR_FB_DOUBLE
#define NAR_FB_DOUBLE 0
#undef  NAR_SWAP_IN_FLUSH
#define NAR_SWAP_IN_FLUSH 0
#endif

/* 2026-12-07 kompozitör (src/services/kompozitor.cpp): uygulama geçişi ve kaydırmada içerik bir kez RGB565 görüntüye
 * çizilir, hareket boyunca LVGL çizmez; sürücü satırları görüntülerden ofsetle birleştirip gönderir. Ping-pong
 * gönderim ve gönderimde bayt çevirme (NAR_SWAP_IN_FLUSH=1) ister; yoksa kendiliğinden kapanır. 0: eski yol birebir. */
#ifndef NAR_KOMPOZITOR
#define NAR_KOMPOZITOR 1
#endif
#if !NAR_SWAP_IN_FLUSH
#undef  NAR_KOMPOZITOR
#define NAR_KOMPOZITOR 0
#endif

/* Swap bytes for SPI displays (big-endian on wire). NAR_SWAP_IN_FLUSH=1 iken çevirme sürücüde (co5300_driver.cpp). */
#if NAR_SWAP_IN_FLUSH
#define LV_COLOR_16_SWAP 0
#else
#define LV_COLOR_16_SWAP 1
#endif

/* LVGL 9.x: builtin TLSF allocator with a 1 MB pool backed by PSRAM.
 * `LV_MEM_CUSTOM` is an LVGL 8.x macro — ignored in 9.x. Default 64 KB
 * internal-SRAM pool fragmente olunca lv_draw_sw_img.c'deki per-frame
 * blend buffer mallocu ve lv_draw_buf_create_ex layer buffer'ları OOM
 * verip render task'ını donduruyordu. PSRAM (8 MB) üzerinde 1 MB'lik
 * havuz ile her ikisi de kök çözüldü. Internal SRAM, DMA framebuffer
 * (ui_service.cpp) ve FreeRTOS stack'leri için saklanır. */
#define LV_USE_STDLIB_MALLOC    LV_STDLIB_BUILTIN
/* 2026-12-07 (ui-hiz §4): LVGL'in sıcak çizim kodu IRAM'de (PSRAM'den önbellek ıskalaması olmasın), memcpy/memset
 * newlib/ROM sürümü. NAR_LV_FAST_MEM=0 ile eski hâl. */
#ifndef NAR_LV_FAST_MEM
#define NAR_LV_FAST_MEM 0   /* cihazda ölçüldü: CLIB memcpy kazanç vermedi (menü 34→36, Ayarlar 39→39 ms) */
#endif
/* Cihazda ölçüldü (2026-12-07): IRAM_ATTR iç RAM'den +65 KB yiyor (Wi-Fi açıkken iç RAM ~35-40 KB boş) → kapalı;
 * yalnız C kütüphanesi memcpy/memset (bedelsiz). */
#if NAR_LV_FAST_MEM
#define LV_USE_STDLIB_STRING    LV_STDLIB_CLIB
#endif
#define LV_MEM_SIZE             (1024U * 1024U)
#define LV_MEM_POOL_INCLUDE     <esp_heap_caps.h>
#define LV_MEM_POOL_ALLOC(size) heap_caps_malloc((size), MALLOC_CAP_SPIRAM)

/* 2026-12-07 deney (ui/cizim-seritli): NAR_DRAW_2CORE=1 → yazılım çizimi iki birimde, her çekirdekte bir iş
 * parçacığı (src/drivers/display/lv_os_nar.c: çekirdeğe sabitleme ve öncelik). UI görevi yalnız dağıtır.
 * Bedel: 2 x LV_DRAW_THREAD_STACK_SIZE iç RAM yığını. LVGL'in genel kilidi (lv_lock) lv_timer_handler içinde
 * alınır; ui_service_lock ile iç içe, sıra hep ui_service_lock → lv_lock (kilitlenme yok). */
#if defined(NAR_DRAW_2CORE) && NAR_DRAW_2CORE
#define LV_USE_OS                 LV_OS_CUSTOM
#define LV_OS_CUSTOM_INCLUDE      "lv_os_nar.h"
#define LV_DRAW_SW_DRAW_UNIT_CNT  2
#ifndef NAR_DRAW_STACK
#define NAR_DRAW_STACK            (8 * 1024)
#endif
#define LV_DRAW_THREAD_STACK_SIZE NAR_DRAW_STACK
#endif

/* Tick: use our os_tick_get_ms() */
#define LV_TICK_CUSTOM 1
#define LV_TICK_CUSTOM_INCLUDE "core/os_tick.h"
#define LV_TICK_CUSTOM_SYS_TIME_EXPR (os_tick_get_ms())

/* Display resolution (set at runtime via lv_display_set_resolution, but defaults here) */
#define LV_HOR_RES_MAX 410
#define LV_VER_RES_MAX 502

/* DPI: ~320 DPI for 2.06" AMOLED */
#define LV_DPI_DEF 320

/* Refresh + input rates — Apple Watch tarzı pürüzsüzlük için 60 FPS render
 * + 100 Hz touch sampling. Default değerler (33 ms / 30 ms) saatte gözle
 * görünür "31 FPS" hissi yaratıyordu (selector slide ve swipe stutter
 * raporları). Değerler ile birlikte src/main.cpp:task_ui adaptive delay
 * 5..16 ms aralığına çekildi (eski 5..30) — touch input lag'ı 30 ms → 16 ms.
 * Render bütçesi: 60 FPS = 16.6 ms/frame; ESP32-S3 + LVGL software renderer
 * 410×502 RGB565'i ~12 ms'de bitiriyor → marjın yeterli. */
#define LV_DEF_REFR_PERIOD       16
#define LV_INDEV_DEF_READ_PERIOD 10
#define LV_USE_FONT_COMPRESSED 1
/* Fonts */
#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_22 1
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_32 1
#define LV_FONT_MONTSERRAT_36 1
#define LV_FONT_MONTSERRAT_38 1
#define LV_FONT_MONTSERRAT_40 1
#define LV_FONT_MONTSERRAT_42 1
#define LV_FONT_MONTSERRAT_44 1
#define LV_FONT_MONTSERRAT_46 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_FONT_DEFAULT &lv_font_montserrat_14

/* Animations */
#define LV_USE_ANIM 1

/* Widgets needed */
#define LV_USE_LABEL  1
#define LV_USE_BTN    1
#define LV_USE_BAR    1
#define LV_USE_ARC    1
#define LV_USE_IMG    1
#define LV_USE_LINE   1
#define LV_USE_CHART  0  /* Not needed initially */
#define LV_USE_TABLE  0
#define LV_USE_LIST     1
#define LV_USE_ROLLER   1
#define LV_USE_SWITCH   1
#define LV_USE_SLIDER   1
#define LV_USE_SPINNER  1   /* Boot loading spinner için */
#define LV_USE_TEXTAREA 1
#define LV_USE_BTNMATRIX 1
#define LV_USE_KEYBOARD 1
#define LV_USE_QRCODE 1
#define LV_USE_IMGFONT 1  /* 2026-12-06: bildirimlerde renkli emoji (Noto Emoji görselleri, yazı tipine yedek) */   /* 2026-12-06: kartvizit QR (Nayuki qrcodegen, MIT) */
#define LV_USE_SNAPSHOT 1
#define LV_USE_CANVAS   1

/* Performance: disable unused extras */
#define LV_USE_PERF_MONITOR 0
#define LV_USE_MEM_MONITOR  0
#define LV_USE_REFR_DEBUG   0


/* GPU: ESP32-S3 has no dedicated GPU, use software renderer */
#define LV_USE_GPU_ESP32S3_ROTATE 0
#define LV_DRAW_SW_COMPLEX        1
/* 2026-12-07 (akıcılık): yuvarlak köşe / daire maskelerinin önbelleği (yarıçap başına kenar profili,
 * lv_draw_sw_mask.c circ_calc_aa4). Varsayılan 4: bir karede menüde kenarda farklı çaplı ikonlar (her biri ayrı
 * yarıçap), Ayarlar'da satır (16) + kenarlık iç yarıçapı (15) + simge dairesi (20) + düğmeler birlikte
 * kullanılınca önbellek dönüyor ve profil her seferinde yeniden hesaplanıyordu (malloc + 4x alt örnekleme).
 * 16 girdi: bellek yalnız kullanılan yarıçaplar kadar (r=50 için ~1 KB), LVGL havuzunda (PSRAM). */
#define LV_DRAW_SW_CIRCLE_CACHE_SIZE 16

/* 2026-12-07 (çizim hızı): ESP32-S3 SIMD (PIE, 128 bit q yazmaçları) ile yazılım karıştırma. Rutinler
 * Espressif'in esp_lvgl_port 2.9.2 bileşeninden (Apache-2.0, third_party/esp_lvgl_port/); assembly
 * src/drivers/display/simd/, LVGL'e bağlayan başlık include/nar_lv_blend_simd.h. Hızlanan yollar yalnız
 * maskesiz + tam opaklık: RGB565 düz dolgu, ARGB8888 katmana düz dolgu, RGB565 görüntü kopyası. Saydamlık,
 * kenar yumuşatma maskesi, yuvarlak köşe, yazı, ARGB8888 görüntü karıştırma LVGL'in C yolunda kalır.
 * NAR_LV_SIMD=0 → eski davranış birebir (makrolar tanımlanmaz). */
#ifndef NAR_LV_SIMD
#define NAR_LV_SIMD 1
#endif
#if NAR_LV_SIMD
#define LV_USE_DRAW_SW_ASM             LV_DRAW_SW_ASM_CUSTOM
#define LV_DRAW_SW_ASM_CUSTOM_INCLUDE  "nar_lv_blend_simd.h"
/* Tampon başlangıcı 16 bayt hizalı: q yazmacı yüklemesi/saklaması (ee.vld/vst.128) en hızlı yola girer.
 * Hizasız tamponda da sonuç doğru (rutinler 4/2 bayt yollarına geçer), yalnız daha yavaş. Bu değer
 * lv_display_set_buffers'ta denetlenir (hizasız tampon → LV_ASSERT); proje tamponları 64 bayt hizalı ayrılır.
 * LV_DRAW_BUF_STRIDE_ALIGN DEĞİŞTİRİLMEZ (1): ekran tamponunun satır adımı 820 B kalmalı, sürücü bitişik
 * satır bekliyor. */
#define LV_DRAW_BUF_ALIGN              16
#endif

/* File system (for loading fonts/images from SPIFFS) */
#define LV_USE_FS_POSIX 1
#define LV_FS_POSIX_LETTER 'S'   /* S:/fonts/my_font.bin */

/* Log */
#define LV_USE_LOG 1
#define LV_LOG_LEVEL LV_LOG_LEVEL_ERROR   /* 2026-12-09: WARN "Data is not aligned" seli USB yazımında kilitlendi (kesme bekçisi, cmd_svc çöküşü); yalnız hatalar */
#define LV_LOG_PRINTF 1

/* Assert */
#define LV_USE_ASSERT_NULL    1
#define LV_USE_ASSERT_MEM     1
#define LV_USE_ASSERT_OBJ     0  /* Disable in production */
#define LV_USE_ASSERT_STYLE   0

#endif /* LV_CONF_H */
#endif /* Enable content */
