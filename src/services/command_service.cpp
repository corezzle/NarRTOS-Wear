/**
 * @file command_service.cpp
 * @brief Metin komutlarıyla cihazı sürme — taşıyıcıdan bağımsız çekirdek
 *        + USB seri taşıyıcısı (bkz. header). BLE taşıyıcısı: ble_cmd_service.
 *
 * Tasarım notları:
 *  - UART0 RX: log çıkan konsol hattının okuma yönü. uart_driver_install
 *    yalnızca RX buffer'ı kurar; log/printf TX yolu (VFS polling) DEĞİŞMEZ.
 *  - Uygulama açma: doğrudan app_manager_launch ÇAĞRILMAZ (LVGL task işi).
 *    alarm_service ile aynı kalıp: event_bus_publish(EVENT_APP_SWITCH, id)
 *    → app_manager kendi dispatch timer'ında (LVGL task) launch eder.
 *  - Geri: lv_async_call ile LVGL task'ına atlanır (wifi callback kalıbı).
 *  - Jest: g_swipe_dir tek byte volatile — başka task'tan yazmak güvenli;
 *    app_manager'ın 50 ms'lik check_swipe'ı tüketir. Yön eşlemesi kullanıcı
 *    algısıyla verilir (bkz. app_manager.cpp: -1 = sağa, +1 = sola).
 *  - Yanıtlar reply-sink üzerinden akar: USB için printf, BLE için notify.
 *    exec çağrıları mutex ile serileştirilir (USB task + NimBLE host task
 *    aynı anda komut çalıştırabilir).
 */


#include "workout_service.h"
#include "workout_detect.h"
#include "konum_demo.h"
#include "mqtt_config.h"
#include "mqtt_service.h"
#include "location_service.h"
#include "command_service.h"
#include "pwrkey_service.h"
#include <driver/gpio.h>
#include "sleep_summary.h"
#include <nvs.h>
#include "../core/button_handler.h"
#include "memo_service.h"
#include "ancs_service.h"
#include "fall_service.h"
#include "sleep_log.h"
#include "evlog.h"
#include "fall_capture.h"
#include "../core/event_bus.h"
#include "battery_profile.h"
#include "notification_store.h"
#include <time.h>
#include "ui_service.h"
#include "weather_service.h"
#include <esp_pm.h>
#include <esp_core_dump.h>
#include "control_center.h"
#include "notif_center.h"
#include "kompozitor.h"
#include "../apps/watchface/watchface_app.h"
#include "wifi_service.h"
#include "ble_service.h"
#include "power_service.h"
#include "activity_service.h"
#include "vibration_service.h"
#include "notif_prefs.h"
#include "mic_service.h"
#include "sensor_service.h"
#include "../drivers/imu/icm42670_driver.h"
#include <math.h>
#include "../core/os_config.h"
#include "../core/app_manager.h"
#include "../core/event_bus.h"
#include "../drivers/display/co5300_driver.h"
#include "../drivers/power/axp2101_driver.h"

#include <driver/uart.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include "esp_rom_gpio.h"
#include "soc/gpio_sig_map.h"
#include <driver/gpio.h>
#include <esp_memory_utils.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <lvgl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <ctype.h>

static const char* TAG = "CmdSvc";

#define CMD_UART        UART_NUM_0
#include <esp_partition.h>   /* flashtest komutu */
/* NAR: UART0 (GPIO43/44) nRF9151 modeme gider; konsol USB-Serial-JTAG. */
#include <driver/usb_serial_jtag.h>
#include <driver/usb_serial_jtag_vfs.h>   /* 2026-12-07: stdout sürücü üzerinden */
#include <driver/temperature_sensor.h>
#include "../hal/i2c_bus.h"
#include "mbedtls/base64.h"
#include "call_screen.h"
#include <lvgl.h>
extern "C" void watchface_debug_select(int idx);

/* 2026-12-06: "ekran" = etkin ekranın RGB565 görüntüsü, base64 satırlarla (tools/nar_ekran.py PNG'ye çevirir) */
static void cmd_screenshot(void)
{
    ui_service_lock();
    /* üst katmanda tam ekran kaplama (çağrı ekranı vb.) varsa onu al */
    lv_obj_t* top = lv_layer_top();
    /* üst katmanda tam ekran görünür bir kaplama varsa (arama ekranı, güç menüsü) onu al */
    bool top_full = false;
    for (uint32_t i = 0; top && i < lv_obj_get_child_count(top); i++) {
        lv_obj_t* ch = lv_obj_get_child(top, (int32_t)i);
        if (!lv_obj_has_flag(ch, LV_OBJ_FLAG_HIDDEN) && lv_obj_get_width(ch) >= 400 && lv_obj_get_height(ch) >= 490) top_full = true;
    }
    lv_obj_t* src = (top && (call_screen_is_showing() || top_full)) ? top : lv_screen_active();
    /* 2026-12-09: LVGL havuzunda 411 KB'lık tek parça çoğu zaman yok ("ekran (bellek)"); tampon doğrudan PSRAM'den */
    static lv_draw_buf_t db;
    lv_draw_buf_t* b = NULL;
    lv_obj_update_layout(src);
    const uint32_t w = (uint32_t)lv_obj_get_width(src), h = (uint32_t)lv_obj_get_height(src);
    const uint32_t st = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB565);
    void* mem = heap_caps_aligned_alloc(64, (size_t)st * h, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem && lv_draw_buf_init(&db, w, h, LV_COLOR_FORMAT_RGB565, st, mem, st * h) == LV_RESULT_OK &&
        lv_snapshot_take_to_draw_buf(src, LV_COLOR_FORMAT_RGB565, &db) == LV_RESULT_OK) b = &db;
    ui_service_unlock();
    if (!b) { if (mem) heap_caps_free(mem); printf("[cmd] ERR: ekran (bellek)\n"); return; }
    esp_log_level_set("*", ESP_LOG_NONE);
    printf("\n@EKRAN %d %d %d\n", (int)b->header.w, (int)b->header.h, (int)b->header.stride);
    const size_t total = (size_t)b->header.stride * b->header.h;
    unsigned char out[80];
    for (size_t off = 0; off < total; off += 57) {
        size_t n = total - off < 57 ? total - off : 57, ol = 0;
        mbedtls_base64_encode(out, sizeof out, &ol, b->data + off, n);
        out[ol] = 0;
        printf("@%s\n", out);
    }
    printf("@SON\n");
    fflush(stdout);
    esp_log_level_set("*", ESP_LOG_INFO);
    heap_caps_free(mem);
}
#define CMD_USE_USB_JTAG 1
#define CMD_LINE_MAX    768   /* 2026-12-07: konum ice satırı (20 AP ~560 karakter) */
#define CMD_REPLY_MAX   768   /* 2026-12-07 konum disa satırı ~600; piezo capture ~210; pil satiri (ekran/uyanma eki) ~380 karakter (2026-12-05) */

/* ── Yanıt sink'i (exec süresince aktif taşıyıcıya işaret eder) ─────────── */
static SemaphoreHandle_t s_exec_mutex = NULL;
static cmd_reply_fn_t    s_reply      = NULL;
static void*             s_reply_ctx  = NULL;

/* printf tarzı formatla + aktif sink'e teslim et */
static void R(const char* fmt, ...)
{
    static char buf[CMD_REPLY_MAX];   /* yalnız komut görevinde; yığına yük olmasın */
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (s_reply) s_reply(buf, s_reply_ctx);
}

#include "ble_cmd_service.h"
#define CMD_BLE_AYNA 1
/* USB'den gelen komutun yanıtı BLE istemcisine de yazılsın mı (`set ble ayna on`; kalıcı değil).
 * Tabletten BLE ile izleyip komutu USB'den (Corezzle CAN) verenler için. */
static bool s_ble_ayna = false;

static void serial_reply(const char* line, void* ctx)
{
    (void)ctx;
    printf("%s\n", line);
#if CMD_BLE_AYNA
    if (s_ble_ayna) ble_cmd_notify_line(line);
#endif
}

/* ── İsim → APP_ID eşlemesi ─────────────────────────────────────────────── */
typedef struct { const char* name; app_id_t id; } app_name_t;
static const app_name_t s_apps[] = {
    { "watchface",     APP_ID_WATCHFACE    },
    { "steps",         APP_ID_STEP_COUNTER },
    { "settings",      APP_ID_SETTINGS     },
    { "launcher",      APP_ID_LAUNCHER     },
    { "heartrate",     APP_ID_HEARTRATE    },
    { "weather",       APP_ID_WEATHER      },
    { "timer",         APP_ID_TIMER        },
    { "notifications", APP_ID_NOTIFY       },
    { "gallery",       APP_ID_GALLERY      },
    { "alarm",         APP_ID_ALARM        },
    { "store",         APP_ID_STORE        },
    { "race",          APP_ID_RACE         },
    { "health",        APP_ID_HEALTH       },
    { "card",          APP_ID_CARD         },
    { "platform",      APP_ID_PLATFORM     },
    { "snake",         APP_ID_SNAKE        },
    { "workout",       APP_ID_WORKOUT      },
    { "location",      APP_ID_LOCATION     },
    { "memo",          APP_ID_MEMO         },
};
#define APP_COUNT (sizeof(s_apps) / sizeof(s_apps[0]))

static const char* app_name_by_id(app_id_t id)
{
    for (size_t i = 0; i < APP_COUNT; i++)
        if (s_apps[i].id == id) return s_apps[i].name;
    return "?";
}

static int app_id_by_name(const char* s)
{
    for (size_t i = 0; i < APP_COUNT; i++)
        if (strcasecmp(s_apps[i].name, s) == 0) return (int)s_apps[i].id;
    if (isdigit((unsigned char)s[0])) {
        int id = atoi(s);
        if (id >= 0 && id < APP_ID_COUNT) return id;
    }
    return -1;
}

/* ── LVGL task köprüleri ────────────────────────────────────────────────── */
static void async_back(void* arg)
{
    (void)arg;
    app_manager_back();
}

/* Session 34: Control Center'ı komutla aç/kapat. Panel üst kenardan aşağı
 * sürüklemeyle açılıyor; bu jest touch_read_cb'nin GERÇEK dokunuş dalında
 * işlendiği için sentetik `drag` ile tetiklenemiyor → otonom testte CC'ye
 * ulaşmanın yolu yoktu. */
static void async_cc_open(void* arg)  { (void)arg; control_center_open(); }
static void async_cc_close(void* arg) { (void)arg; control_center_close(); }
/* 2026-12-07 `perde kapat`: açık perdeleri ve kadran seçiciyi animasyonsuz kapatır (dokunma testi başlangıç durumu) */
static void async_perde_kapat(void* arg)
{
    (void)arg;
    if (control_center_is_open()) control_center_close_now();
#if defined(NOTIF_SHEET) && NOTIF_SHEET
    if (notif_center_is_open()) notif_center_close_now();
#endif
    watchface_app_close_selector();
}

/* ── Komut işleyiciler ──────────────────────────────────────────────────── */
static void cmd_help(void)
{
    R("[cmd] commands:");
    R("[cmd]   help | info | reboot | wake");
    R("[cmd]   app launch <name|id> | app back | app current | app list");
    R("[cmd]   swipe left|right|up|down");
    R("[cmd]   tap <x> <y> [hold_ms]   (sentetik dokunuş)  |  ui dump  (LVGL ağacı)");
    R("[cmd]   drag <x0> <y0> <x1> <y1> [dur_ms]   (sentetik sürükleme / scroll)");
    R("[cmd]   prof [sifirla]   (ekran basina kare suresi, acilistan beri; NAR_UI_PROF)");
    R("[cmd]   cc open|close   (Control Center)  |  tus ust|alt [uzun]   (tus benzetimi; ust = geri, alt = Control Center)");
    R("[cmd]   bildirim [sessiz|rahatsiz|uyku|gizlilik|gosterge|dokun on|off] | bildirim uygulama <paket|no> izin|merkez|kapali");
    R("[cmd]   brightness <0-255>");
    R("[cmd]   set wifi|bt on|off  |  get wifi|bt  |  toggle wifi|bt");
    R("[cmd]   set rail <aldo1-4|dcdc2-4|bldo1-2> on|off  |  get rails  |  get temp  (PMIC'li board)");
    R("[cmd]   set wifi ssid \"<ag adi>\" \"<sifre>\"   (ekransiz kartta WiFi'ye baglan, kalici)");
    R("[cmd]   get activity | activity sim rest|walk|run|off");
    R("[cmd]   get piezo   (titresim sensoru teshis: pin seviyesi + darbe sayaci)");
    R("[cmd]   piezo capture [sn] [hz]   (A modu: ham analog dalga -> nabiz/solunum deneyi)");
    R("[cmd]   set ble ayna on|off | get ble ayna   (USB komutlarinin cevabini BLE'ye de yaz; kalici degil)");
    R("[cmd]   mic capture [sn=10] [hz=1000] [kanal=1] [varyant=0]   (ES7210 ham ses; varyant 1/2 = esp-bsp kodek dizisi)");
    R("[cmd]   mic raw [sn=10] [kanal=3] [bit=24] [varyant=0]   (48 kHz ikili akis; kanal 13 = MIC1+MIC3 ayni anda; varyant 3 = HPF kapali; tools/mic_raw.py okur)");
    R("[cmd]   mic sdrec [sn=10] [kanal=3] [bit=24] [varyant=0]   (yalniz SD karta WAV: /sdcard/KAYIT/K######.WAV; mic raw da kart varsa SD'ye kopyalar)");
    R("[cmd]   mic sdls   (SD karttaki kayitlari listele)");
    R("[cmd]   mic nabiz [sn] [kanal=3] [bit=24] [varyant=0] [insan|kopek|kedi] [usb] [nosd]   (kartta nabiz + solunum, alg A2 (kedide mirlama, kopekte soluma tespiti); ham WAV SD'ye; usb = akis bilgisayara: tools/nar_olcum.py)");
    R("[cmd]   mic etiket <metin>   (kayit etiketi: tur/hayvan/yer/durum; LISTE.TXT ve sonuc satirina yazilir)");
    R("[cmd]   mem | mem peek <hex> [n=8] | mem bit <hex> [tur=1000] | mem psram [bekle_sn=2]   (bellek teshisi: butunluk, hucre yaz/oku, PSRAM tarama)");
    R("[cmd]   imu status | imu events [sn=10] | imu apex <ped|tilt|smd|ff|lowg|wom> on|off");
    R("[cmd]   imu wom <mg> | imu tilt <0-3:0/2/4/6 s> | imu smd <0-4> | imu ff <min 0-15> <max 0-15> | imu lowg <peak 0-31> <time 0-7>");
    R("[cmd]   konum | konum yer ekle <ad> | konum yerler | konum sil <ad> | konum tara | konum ayar on|off|hasta|personel|fabrika|fabrika30|evcil|anlik|ozel [hareket sn] [durgun sn] | konum ayar yontem knn|olas | konum demo on|off   (Wi-Fi oda bulma)");
    R("[cmd]   konum sunucu kod mqtt://[kul[:parola]@]sunucu[:port][/onek] | konum sunucu tesis <ad> | mqtt | mqtt on|off|yeniden   (MQTT: <onek>/tesis/<ad>/imzalar ve saat/<cihaz>/komut gelir; konum/olay/durum/cevap gider)");
}

static void cmd_info(void)
{
    R("[cmd] {\"version\":\"%s\",\"uptime_s\":%lld,\"heap_free\":%u,"
      "\"wifi\":%s,\"app\":\"%s\",\"screen_ok\":%s,\"power_state\":%d}",
      OS_VERSION_STR,
      (long long)(esp_timer_get_time() / 1000000),
      (unsigned)esp_get_free_heap_size(),
      wifi_service_is_connected() ? "true" : "false",
      app_name_by_id(app_manager_current_id()),
      app_manager_screen_consistent() ? "true" : "false",
      (int)power_service_get_state());
}

static void cmd_app(char* sub, char* arg)
{
    if (!sub) { R("[cmd] ERR: app launch|back|current|list"); return; }

    if (strcasecmp(sub, "launch") == 0) {
        if (!arg) { R("[cmd] ERR: app launch <name|id>"); return; }
        int id = app_id_by_name(arg);
        if (id < 0) { R("[cmd] ERR: unknown app '%s' (bkz. app list)", arg); return; }
        /* Ekran uykudaysa önce uyandır — geçiş animasyonu ekran kapalıyken
         * tamamlanamıyor. */
        power_service_user_activity(POWER_WAKE_SRC_BTN_TOP);
        /* Thread-safe yol: alarm_service kalıbı — app_manager LVGL task'ında açar */
        event_bus_publish(EVENT_APP_SWITCH, (uint32_t)id);
        R("[cmd] OK: launch %s (id=%d)", app_name_by_id((app_id_t)id), id);
    } else if (strcasecmp(sub, "back") == 0) {
        power_service_user_activity(POWER_WAKE_SRC_BTN_TOP);
        lv_async_call(async_back, NULL);
        R("[cmd] OK: back");
    } else if (strcasecmp(sub, "current") == 0) {
        app_id_t id = app_manager_current_id();
        R("[cmd] OK: current=%s (id=%d)", app_name_by_id(id), (int)id);
    } else if (strcasecmp(sub, "list") == 0) {
        for (size_t i = 0; i < APP_COUNT; i++)
            R("[cmd]   %-13s id=%d", s_apps[i].name, (int)s_apps[i].id);
    } else {
        R("[cmd] ERR: app launch|back|current|list");
    }
}

static void cmd_swipe(const char* dir)
{
    /* Kullanıcı algısı eşlemesi (app_manager.cpp check_swipe ile aynı):
     * sağa=-1 sola=+1 yukarı=-2 aşağı=+2. Ekran uykudaysa önce uyandır. */
    int8_t v = 0;
    if      (!dir)                          { R("[cmd] ERR: swipe left|right|up|down"); return; }
    else if (strcasecmp(dir, "right") == 0) v = -1;
    else if (strcasecmp(dir, "left")  == 0) v = +1;
    else if (strcasecmp(dir, "up")    == 0) v = -2;
    else if (strcasecmp(dir, "down")  == 0) v = +2;
    else { R("[cmd] ERR: swipe left|right|up|down"); return; }

    power_service_user_activity(POWER_WAKE_SRC_TOUCH);
    g_swipe_dir = v;
    R("[cmd] OK: swipe %s (dir=%d)", dir, (int)v);
}

/* ── Otonom test: sentetik tap/drag + UI ağaç dökümü (C6 Session 9 portu) ── */
static void cmd_tap(const char* xs, const char* ys, const char* hs)
{
    if (!xs || !ys) { R("[cmd] ERR: tap <x> <y> [hold_ms]"); return; }
    int x = atoi(xs), y = atoi(ys);
    int hold = hs ? atoi(hs) : 80;
    if (hold < 20)   hold = 20;
    if (hold > 5000) hold = 5000;
    power_service_user_activity(POWER_WAKE_SRC_TOUCH);
    ui_service_inject_tap(x, y, (uint32_t)hold);
    R("[cmd] OK: tap %d,%d hold=%dms", x, y, hold);
}

static void cmd_drag(char** save)
{
    const char* a[5] = {0};
    int n = 0;
    for (; n < 5; n++) { a[n] = strtok_r(NULL, " \t", save); if (!a[n]) break; }
    if (n < 4) { R("[cmd] ERR: drag <x0> <y0> <x1> <y1> [dur_ms]"); return; }
    int dur = a[4] ? atoi(a[4]) : 300;
    if (dur < 50)   dur = 50;
    if (dur > 5000) dur = 5000;
    power_service_user_activity(POWER_WAKE_SRC_TOUCH);
    ui_service_inject_drag(atoi(a[0]), atoi(a[1]), atoi(a[2]), atoi(a[3]), (uint32_t)dur);
    R("[cmd] OK: drag %s,%s -> %s,%s dur=%dms", a[0], a[1], a[2], a[3], dur);
}

/* Döküm satırları ÖNCE belleğe toplanır, LVGL kilidi bırakıldıktan SONRA
 * seri porta yazılır. Doğrudan yazma, kilidi 100+ ms tutup UI task'ını
 * blokluyordu → ölçüm aracının kendisi sahte [stall] üretiyordu. */
typedef struct { char* buf; size_t cap; size_t len; } dump_sink_t;

static void dump_line_cb(const char* line, void* ctx)
{
    dump_sink_t* d = (dump_sink_t*)ctx;
    if (!d || !d->buf) return;
    size_t n = strlen(line);
    if (d->len + n + 2 >= d->cap) return;      /* tampon doldu — sessizce kes */
    memcpy(d->buf + d->len, line, n);
    d->len += n;
    d->buf[d->len++] = '\n';
    d->buf[d->len]   = '\0';
}

static void cmd_ui(const char* sub)
{
    if (sub && strcasecmp(sub, "kose") == 0) {
#ifdef DISP_CORNER_R
        dump_sink_t k = { NULL, 8 * 1024, 0 };
        k.buf = (char*)heap_caps_malloc(k.cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!k.buf) { R("[cmd] ERR: bellek"); return; }
        k.buf[0] = 0;
        ui_service_corner_scan(DISP_CORNER_R, dump_line_cb, &k);
        char* p = k.buf; int n = 0;
        while (p && *p) { char* nl = strchr(p, '\n'); if (nl) *nl = 0; R("[kose] %s", p); n++; if (!nl) break; p = nl + 1; }
        free(k.buf);
        R("[cmd] OK: ui kose (%d tasma)", n);
#else
        R("[cmd] ERR: DISP_CORNER_R tanimsiz");
#endif
        return;
    }
    if (sub && strcasecmp(sub, "iz") == 0) { ui_service_touch_trace_dump([](const char* l) { R("%s", l); }); R("[cmd] OK: ui iz"); return; }
    if (!sub || strcasecmp(sub, "dump") != 0) { R("[cmd] ERR: ui dump"); return; }

    dump_sink_t d = { NULL, 48 * 1024, 0 };
    d.buf = (char*)heap_caps_malloc(d.cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!d.buf) d.buf = (char*)malloc(d.cap = 12 * 1024);
    if (!d.buf) { R("[cmd] ERR: ui dump (bellek yok)"); return; }
    d.buf[0] = '\0';

    ui_service_dump_tree(dump_line_cb, &d);      /* kilit yalnız gezinti boyunca */

    char* p = d.buf;
    while (p && *p) {
        char* nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        R("[ui] %s", p);
        vTaskDelay(pdMS_TO_TICKS(2));            /* host FIFO'sunu boşaltsın */
        if (!nl) break;
        p = nl + 1;
    }
    free(d.buf);
    R("[cmd] OK: ui dump");
}

static void cmd_cc(const char* sub)
{
    if (sub && strcasecmp(sub, "open") == 0) {
        lv_async_call(async_cc_open, NULL);
        R("[cmd] OK: cc open");
    } else if (sub && strcasecmp(sub, "close") == 0) {
        lv_async_call(async_cc_close, NULL);
        R("[cmd] OK: cc close");
    } else {
        R("[cmd] ERR: cc open|close");
    }
}

static void cmd_brightness(const char* arg)
{
    if (!arg || !isdigit((unsigned char)arg[0])) {
        R("[cmd] ERR: brightness <0-255>");
        return;
    }
    int v = atoi(arg);
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    esp_err_t err = co5300_set_brightness((uint8_t)v);
    if (err == ESP_OK) R("[cmd] OK: brightness=%d", v);
    else               R("[cmd] ERR: brightness failed (%s)", esp_err_to_name(err));
}

/* ── Parametre kontrolü: set / get / toggle ─────────────────────────────────
 * Gerçek backend etkisi olan anahtarlar. (Control Center'daki bazı toggle'lar
 * yalnızca görseldir; burada YALNIZCA gerçekten çalışan API'ler sunulur.)
 *   wifi : kullanıcı tercihi (NVS, kalıcı) + bağlan/kopar
 *   bt   : BLE advertise başlat / bağlantıyı kes + advertise durdur
 */
static void wifi_connect_worker(void* arg)
{
    (void)arg;
    /* Bloklayıcı bağlanma komut task'ında/NimBLE host'unda ÇALIŞTIRILMAZ —
     * (BLE host'u bloklamak bağlantıyı düşürür). Kısa ömürlü işçi görev. */
    wifi_service_connect(15000);
    vTaskDelete(NULL);
}

static bool parse_onoff(const char* v, bool* out)
{
    if (!v) return false;
    if (strcasecmp(v, "on") == 0 || strcmp(v, "1") == 0)  { *out = true;  return true; }
    if (strcasecmp(v, "off") == 0 || strcmp(v, "0") == 0) { *out = false; return true; }
    return false;
}

static void set_wifi(bool on)
{
    wifi_service_set_user_preference(on);   /* NVS'e kalıcı yazılır */
    if (on) {
        xTaskCreate(wifi_connect_worker, "wifi_conn", 4096, NULL, 3, NULL);
        R("[cmd] OK: wifi=on (connecting async — 'get wifi' ile kontrol et)");
    } else {
        wifi_service_disconnect();
        R("[cmd] OK: wifi=off");
    }
}

static void set_bt(bool on)
{
    if (on) {
        ble_service_start_advertising();
        R("[cmd] OK: bt=on (advertising)");
    } else {
        /* DİKKAT: komut BLE'den geldiyse bu, telefonla bağlantıyı da keser. */
        R("[cmd] OK: bt=off (bağlıysa bağlantı kesilecek)");
        ble_service_disconnect();
        ble_service_stop_advertising();
    }
}

/* ── Güç rayları (AXP2101 PMIC — yalnız AMOLED board'da mevcut) ──────────
 * Settings → Güç Rayları sayfasının komut karşılığı. PMIC olmayan board'da
 * (LCD128) sürücü hata döner; komut bunu dürüstçe raporlar. */
typedef struct { const char* name; axp2101_rail_t rail; } rail_name_t;
static const rail_name_t s_rails[] = {
    { "dcdc2", AXP_RAIL_DCDC2 }, { "dcdc3", AXP_RAIL_DCDC3 },
    { "dcdc4", AXP_RAIL_DCDC4 },
    { "aldo1", AXP_RAIL_LDO1  }, { "aldo2", AXP_RAIL_LDO2  },
    { "aldo3", AXP_RAIL_LDO3  }, { "aldo4", AXP_RAIL_LDO4  },
    { "bldo1", AXP_RAIL_BLDO1 }, { "bldo2", AXP_RAIL_BLDO2 },
    /* DCDC1 bilerek listede YOK: sistem rayı (MCU/Flash) — kapatmak cihazı
     * öldürür; Settings sayfası da sunmuyor. */
};
#define RAIL_COUNT (sizeof(s_rails) / sizeof(s_rails[0]))

static int rail_by_name(const char* s)
{
    for (size_t i = 0; i < RAIL_COUNT; i++)
        if (strcasecmp(s_rails[i].name, s) == 0) return (int)i;
    return -1;
}

static void set_rail(const char* name, bool on)
{
    int i = rail_by_name(name);
    if (i < 0) {
        R("[cmd] ERR: unknown rail '%s' (aldo1-4|dcdc2-4|bldo1-2)", name);
        return;
    }
    /* ALDO2/DCDC2 = display rayları: kapatınca ekran kararır (Settings
     * sayfasındaki davranışın aynısı) — komut yine de izin verir, uyarır. */
    esp_err_t err = axp2101_set_rail(s_rails[i].rail, on);
    if (err == ESP_OK) {
        R("[cmd] OK: rail %s=%s%s", s_rails[i].name, on ? "on" : "off",
          (!on && (s_rails[i].rail == AXP_RAIL_LDO2 ||
                   s_rails[i].rail == AXP_RAIL_DCDC2))
              ? " (display rayı — ekran kararabilir)" : "");
    } else {
        R("[cmd] ERR: rail %s failed (%s — bu board'da PMIC olmayabilir)",
          s_rails[i].name, esp_err_to_name(err));
    }
}

static void get_rails(void)
{
    for (size_t i = 0; i < RAIL_COUNT; i++) {
        bool en = false;
        esp_err_t err = axp2101_get_rail_state(s_rails[i].rail, &en);
        if (err == ESP_OK) R("[cmd]   %-6s %s", s_rails[i].name, en ? "on" : "off");
        else { R("[cmd] ERR: PMIC okunamadı (%s) — bu board'da yok olabilir",
                 esp_err_to_name(err)); return; }
    }
}

/* Tırnaklı argüman ayrıştırıcı: "abc def" → abc def; tırnaksızsa boşluğa kadar */
static bool parse_quoted(char** rest, char* out, size_t n)
{
    char* p = *rest; while (*p == ' ' || *p == '\t') p++;
    if (!*p) return false;
    size_t i = 0;
    if (*p == '"') { p++; while (*p && *p != '"' && i < n - 1) out[i++] = *p++; if (*p == '"') p++; }
    else { while (*p && *p != ' ' && *p != '\t' && i < n - 1) out[i++] = *p++; }
    out[i] = '\0'; *rest = p; return i > 0 || true;
}
static void wifi_cmd_result_cb(bool connected, void* ud)
{
    (void)ud;
    printf("[cmd] %s: wifi %s\n", connected ? "OK" : "ERR", connected ? "baglandi" : "baglanamadi (ag adi/sifre?)");
}

static void cmd_set(const char* param, const char* val, char** save)
{
    /* "set wifi ssid "<ssid>" "<pass>"" — tırnaklı argümanlar; sifre bos olabilir */
    if (param && strcasecmp(param, "wifi") == 0 && val && strcasecmp(val, "ssid") == 0) {
        char* rest = *save;                     /* kalan ham metin */
        char ssid[64] = {0}, pass[64] = {0};
        if (!rest || !parse_quoted(&rest, ssid, sizeof(ssid))) { R("[cmd] ERR: set wifi ssid \"<ag>\" \"<sifre>\""); return; }
        parse_quoted(&rest, pass, sizeof(pass)); /* yoksa acik ag */
        R("[cmd] .. wifi: '%s' agina baglaniliyor (15 sn'ye kadar)", ssid);
        wifi_service_set_user_preference(true);
        wifi_service_connect_to_ap(ssid, pass, wifi_cmd_result_cb, NULL);
        return;
    }
    /* "set rail <isim> on|off" — üç argümanlı özel biçim */
    if (param && strcasecmp(param, "rail") == 0) {
        const char* rname = val;
        const char* v     = strtok_r(NULL, " \t", save);
        bool on;
        if (!rname || !parse_onoff(v, &on)) { R("[cmd] ERR: set rail <isim> on|off"); return; }
        set_rail(rname, on);
        return;
    }
    /* "set ble ayna on|off" — USB komut yanıtlarını BLE'ye de yaz (kalıcı değil) */
    if (param && strcasecmp(param, "ble") == 0 && val && strcasecmp(val, "ayna") == 0) {
        const char* v = strtok_r(NULL, " \t", save); bool on;
        if (!v || !parse_onoff(v, &on)) { R("[cmd] ERR: set ble ayna on|off"); return; }
#if CMD_BLE_AYNA
        s_ble_ayna = on;
        R("[cmd] OK: ble ayna=%s (USB komut yanitlari %s)", on ? "on" : "off", on ? "BLE'ye de yaziliyor" : "yalniz USB'de");
#else
        R("[cmd] ERR: bu kartta BLE komut servisi yok");
#endif
        return;
    }
    bool on;
    if (!param || !parse_onoff(val, &on)) {
        R("[cmd] ERR: set wifi|bt on|off  |  set rail <isim> on|off");
        return;
    }
    if      (strcasecmp(param, "wifi") == 0) set_wifi(on);
    else if (strcasecmp(param, "bt")   == 0) set_bt(on);
    else R("[cmd] ERR: unknown param '%s' (wifi|bt|rail)", param);
}

static void cmd_get(const char* param)
{
    if (!param) { R("[cmd] ERR: get wifi|bt|rails|temp|activity|piezo"); return; }
    if (strcasecmp(param, "rails") == 0) { get_rails(); return; }
    if (strcasecmp(param, "temp") == 0) {
        /* 2026-11-14: dort kaynak. ESP ic sensoru I2C'siz calisir; NTC (AXP2101 TS, 50 uA kaynak gecici acilir,
         * selftest t_temp ile ayni), IMU (ICM42670 0x09/0x0A), PMIC cip. Okunamayan NAN basilir. */
        float esp_c = NAN, ntc_c = NAN, imu_c = NAN, pm_c = NAN; unsigned ts_mv = 0;
        temperature_sensor_handle_t th = NULL;
        temperature_sensor_config_t tcfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
        if (temperature_sensor_install(&tcfg, &th) == ESP_OK) {
            if (temperature_sensor_enable(th) == ESP_OK) { temperature_sensor_get_celsius(th, &esp_c); temperature_sensor_disable(th); }
            temperature_sensor_uninstall(th);
        }
        uint8_t ch = 0, tsc = 0, b2[2] = {0, 0};
        if (i2c_bus_read_reg(0x34, 0x30, &ch, 1) == ESP_OK && i2c_bus_read_reg(0x34, 0x50, &tsc, 1) == ESP_OK) {
            i2c_bus_write_reg(0x34, 0x50, 0x1E); i2c_bus_write_reg(0x34, 0x30, (uint8_t)(ch | 0x02));
            vTaskDelay(pdMS_TO_TICKS(1200));
            if (i2c_bus_read_reg(0x34, 0x36, b2, 2) == ESP_OK) ts_mv = (unsigned)((((b2[0] & 0x3F) << 8) | b2[1]) / 2);
            i2c_bus_write_reg(0x34, 0x30, ch); i2c_bus_write_reg(0x34, 0x50, tsc);
            if (ts_mv > 30 && ts_mv < 3000) { float r = (float)ts_mv / 1000.0f / 50e-6f; ntc_c = 1.0f / (1.0f / 298.15f + logf(r / 10000.0f) / 3435.0f) - 273.15f; }
        }
        if (i2c_bus_read_reg(0x68, 0x09, b2, 2) == ESP_OK && !(b2[0] == 0x80 && b2[1] == 0x00)) imu_c = (float)(int16_t)((b2[0] << 8) | b2[1]) / 128.0f + 25.0f;
        axp2101_get_die_temp(&pm_c);
        R("[cmd] sicaklik: ESP %.1f C | NTC %.1f C (%u mV) | IMU %.1f C | PMIC %.1f C", esp_c, ntc_c, ts_mv, imu_c, pm_c);
        return;
    }
    if (strcasecmp(param, "ble") == 0) { R("[cmd] OK: ble ayna=%s", s_ble_ayna ? "on" : "off"); return; }
    if (strcasecmp(param, "activity") == 0) {
        activity_t a; activity_service_get(&a);
        R("[cmd] OK: activity state=%s%s steps=%u spm=%u taps/min=%u intensity=%u since_motion=%us",
          activity_state_name(a.state), a.simulated ? "(SIM)" : "", (unsigned)a.steps_total,
          (unsigned)a.steps_per_min, (unsigned)a.taps_per_min, (unsigned)a.intensity, (unsigned)a.since_motion_s);
        return;
    }
    if (strcasecmp(param, "piezo") == 0) {
        /* Teshis: level=1 surekli ise esik/besleme sorunu (sinyal hep HIGH, kenar yok);
         * level=0 ve total artmiyorsa modul tetiklenmiyor (potansiyometre/anahtar D). */
        uint32_t sl = vibration_service_since_last_s();
        R("[cmd] OK: piezo present=%s level=%d total=%u taps/min=%u since_last=%s",
          vibration_service_present() ? "yes" : "no", vibration_service_level(),
          (unsigned)vibration_service_taps_total(), (unsigned)vibration_service_taps_per_min(),
          sl == UINT32_MAX ? "-" : "");
        if (sl != UINT32_MAX) R("[cmd]   since_last=%us", (unsigned)sl);
        return;
    }
    if (strcasecmp(param, "wifi") == 0) {
        R("[cmd] OK: wifi connected=%s pref=%s",
          wifi_service_is_connected()      ? "yes" : "no",
          wifi_service_get_user_preference() ? "on" : "off");
    } else if (strcasecmp(param, "bt") == 0) {
        static const char* names[] = { "off", "init", "advertising",
                                       "connected", "bonded", "error" };
        int st = (int)ble_service_get_state();
        R("[cmd] OK: bt state=%s", (st >= 0 && st <= 5) ? names[st] : "?");
    } else {
        R("[cmd] ERR: unknown param '%s' (wifi|bt|rails|temp|ble|activity|piezo)", param);
    }
}

/* ── imu: ICM-42670-P APEX masa testi (2026-11-04) ─────────────────────────── */
static const struct { const char* n; uint32_t bit; } k_apex[] = {
    { "ped", IMU_APEX_PED }, { "tilt", IMU_APEX_TILT }, { "smd", IMU_APEX_SMD },
    { "ff", IMU_APEX_FF },   { "lowg", IMU_APEX_LOWG }, { "wom", IMU_APEX_WOM },
};

LV_FONT_DECLARE(notif_font_24);

/* 2026-12-05: bilek kaldırma kalibrasyonu — adımlar saatin ekranında yazılı, geri sayımlı.
 * Her adımın son yarısının ivme ortalaması seri konsola ve ekrana yazılır. */
static lv_obj_t* s_kal_ov  = NULL;
static lv_obj_t* s_kal_txt = NULL;
static lv_obj_t* s_kal_cnt = NULL;

static void kal_ui(const char* txt, int cnt)
{
    ui_service_lock();
    if (!s_kal_ov) {
        s_kal_ov = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(s_kal_ov);
        lv_obj_set_size(s_kal_ov, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_color(s_kal_ov, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_kal_ov, LV_OPA_COVER, 0);
        lv_obj_add_flag(s_kal_ov, LV_OBJ_FLAG_CLICKABLE);
        s_kal_txt = lv_label_create(s_kal_ov);
        lv_obj_set_width(s_kal_txt, 360);
        lv_label_set_long_mode(s_kal_txt, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(s_kal_txt, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_kal_txt, &notif_font_24, 0);
        lv_obj_set_style_text_color(s_kal_txt, lv_color_white(), 0);
        lv_obj_align(s_kal_txt, LV_ALIGN_TOP_MID, 0, 90);
        s_kal_cnt = lv_label_create(s_kal_ov);
        lv_obj_set_style_text_font(s_kal_cnt, &lv_font_montserrat_48, 0);
        lv_obj_set_style_text_color(s_kal_cnt, lv_color_make(0x30, 0xD1, 0x58), 0);
        lv_obj_align(s_kal_cnt, LV_ALIGN_BOTTOM_MID, 0, -110);
    }
    if (txt) lv_label_set_text(s_kal_txt, txt);
    if (cnt >= 0) lv_label_set_text_fmt(s_kal_cnt, "%d", cnt); else lv_label_set_text(s_kal_cnt, "");
    ui_service_unlock();
}

static void kal_close(void)
{
    ui_service_lock();
    if (s_kal_ov) { lv_obj_delete(s_kal_ov); s_kal_ov = s_kal_txt = s_kal_cnt = NULL; }
    ui_service_unlock();
}

static void kal_step(const char* txt, int sn, float avg[3])
{
    float sx = 0, sy = 0, sz = 0; int n = 0;
    for (int t = sn * 5; t > 0; t--) {
        if (t % 5 == 0) { kal_ui(txt, t / 5); power_service_user_activity(POWER_WAKE_SRC_BTN_TOP); }
        icm42670_data_t d;
        if (t <= sn * 5 / 2 && icm42670_read(&d) == ESP_OK) { sx += d.accel_x; sy += d.accel_y; sz += d.accel_z; n++; }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    avg[0] = n ? sx / n : 0; avg[1] = n ? sy / n : 0; avg[2] = n ? sz / n : 0;
}

static void imu_kalib(void)
{
    static const struct { const char* key; const char* txt; } k_steps[] = {
        { "hazir", "Kalibrasyon\n\nSaati koluna tak.\nBirazdan başlıyor." },
        { "asagi", "1 / 3\n\nKolunu aşağı sarkıt\nve öyle bekle" },
        { "bakis", "2 / 3\n\nBileğini kaldır,\nsaate bak ve bekle" },
        { "masa",  "3 / 3\n\nSaati çıkar, masaya\nekranı yukarı koy" },
    };
    float r[4][3];
    R("[cmd] imu kalib: adimlar saatin ekraninda");
    for (int i = 0; i < 4; i++) {
        kal_step(k_steps[i].txt, i == 0 ? 5 : 10, r[i]);
        if (i) R("[cmd] kalib %s x=%+.2f y=%+.2f z=%+.2f", k_steps[i].key, r[i][0], r[i][1], r[i][2]);
    }
    char sonuc[200];
    snprintf(sonuc, sizeof sonuc, "Tamam\n\naşağı  %+.1f %+.1f %+.1f\nbakış  %+.1f %+.1f %+.1f\nmasa   %+.1f %+.1f %+.1f",
             r[1][0], r[1][1], r[1][2], r[2][0], r[2][1], r[2][2], r[3][0], r[3][1], r[3][2]);
    kal_ui(sonuc, -1);
    vTaskDelay(pdMS_TO_TICKS(6000));
    kal_close();
    R("[cmd] OK: imu kalib bitti");
}

static void imu_print_status(void)
{
    uint32_t m = icm42670_apex_mask();
    imu_apex_data_t d = {};
    esp_err_t e = icm42670_apex_read(&d);
    R("[cmd] OK: imu apex=%s%s%s%s%s%s int1=GPIO%d seviye=%d (0=kesme bekliyor) kesme_sayisi=%u",
      (m & IMU_APEX_PED) ? "ped " : "", (m & IMU_APEX_TILT) ? "tilt " : "", (m & IMU_APEX_SMD) ? "smd " : "",
      (m & IMU_APEX_FF) ? "ff " : "", (m & IMU_APEX_LOWG) ? "lowg " : "", (m & IMU_APEX_WOM) ? "wom " : "",
      PIN_IMU_INT1, icm42670_int_level(), (unsigned)sensor_service_apex_event_count());
    if (e == ESP_OK)
        R("[cmd]   adim=%u (toplam %u) kadans=%u.%02u ornek aktivite=%s dmp=%s",
          d.steps, (unsigned)sensor_service_get_steps(), d.cadence_u62 >> 2, (d.cadence_u62 & 3) * 25,
          d.activity == 1 ? "YURUME" : d.activity == 2 ? "KOSU" : "bilinmiyor", d.dmp_idle ? "bosta" : "calisiyor");
    else R("[cmd]   apex okunamadi: %s", esp_err_to_name(e));
}

static void cmd_imu(char** save)
{
    const char* sub = strtok_r(NULL, " \t", save);
    const char* a1  = strtok_r(NULL, " \t", save);
    const char* a2  = strtok_r(NULL, " \t", save);
    if (!sub || strcasecmp(sub, "status") == 0) { imu_print_status(); return; }
    if (strcasecmp(sub, "kalib") == 0) { imu_kalib(); return; }
    if (strcasecmp(sub, "acc") == 0) {
        /* imu acc [sn=8]: 5 Hz ivme (g) — bilek kaldırma ekseni/işareti kalibrasyonu (2026-12-05) */
        int sn = a1 ? atoi(a1) : 8; if (sn < 1) sn = 1; if (sn > 60) sn = 60;
        for (int i = 0; i < sn * 5; i++) {
            icm42670_data_t d;
            if (icm42670_read(&d) == ESP_OK)
                R("[cmd] acc x=%+.2f y=%+.2f z=%+.2f", d.accel_x, d.accel_y, d.accel_z);
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        return;
    }
    if (strcasecmp(sub, "events") == 0) {
        /* N sn boyunca kesmeleri canlı yaz. sensor_service da aynı bayrağı tüketir; burada
         * doğrudan status okunur, böylece hangi olayın geldiği komut çıktısında görünür. */
        int sn = a1 ? atoi(a1) : 10; if (sn < 1) sn = 1; if (sn > 120) sn = 120;
        uint32_t t0 = (uint32_t)(esp_timer_get_time() / 1000), n = 0, t_cls = 0;
        uint8_t  last_act = 0xFF; bool last_idle = true;
        R("[cmd] imu events: %d sn dinleniyor (yuru / egdir / dusur / vur)...", sn);
        while ((uint32_t)(esp_timer_get_time() / 1000) - t0 < (uint32_t)sn * 1000) {
            /* 2026-11-06: aktivite sınıfı/DMP durumu hareket SIRASINDA görünsün (bitişte okununca
             * çip çoktan "bilinmiyor"a dönmüş oluyordu — T2 koşu testi). 500 ms'de bir, değişince yaz. */
            uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
            if (now - t_cls >= 500) {
                t_cls = now;
                imu_apex_data_t d;
                if (icm42670_apex_read(&d) == ESP_OK && (d.activity != last_act || d.dmp_idle != last_idle)) {
                    last_act = d.activity; last_idle = d.dmp_idle;
                    R("[imu] +%5u ms aktivite=%s adim=%u kadans=%u.%02u dmp=%s", (unsigned)(now - t0),
                      d.activity == 1 ? "YURUME" : d.activity == 2 ? "KOSU" : "bilinmiyor",
                      (unsigned)d.steps, d.cadence_u62 >> 2, (d.cadence_u62 & 3) * 25, d.dmp_idle ? "bosta" : "calisiyor");
                }
            }
            if (icm42670_int_take() || icm42670_int_level() == 0) {
                imu_apex_events_t ev;
                if (icm42670_apex_events(&ev) == ESP_OK && (ev.wom || ev.step || ev.tilt || ev.smd || ev.ff || ev.lowg || ev.step_ovf)) {
                    n++;
                    R("[imu] +%5u ms %s%s%s%s%s%s%s", (unsigned)((uint32_t)(esp_timer_get_time() / 1000) - t0),
                      ev.wom ? "WOM " : "", ev.step ? "ADIM " : "", ev.step_ovf ? "ADIM-TASMA " : "",
                      ev.tilt ? "TILT " : "", ev.smd ? "SMD " : "", ev.ff ? "DUSME " : "", ev.lowg ? "LOW-G " : "");
                    if (ev.ff) R("[imu]   dusme suresi %u ornek", ev.ff_dur);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        R("[cmd] OK: imu events bitti, %u olay", (unsigned)n);
        imu_print_status();
        return;
    }
    if (strcasecmp(sub, "apex") == 0 && a1 && a2) {
        uint32_t bit = 0;
        for (size_t i = 0; i < sizeof(k_apex) / sizeof(k_apex[0]); i++)
            if (strcasecmp(a1, k_apex[i].n) == 0) bit = k_apex[i].bit;
        if (!bit) { R("[cmd] ERR: imu apex ped|tilt|smd|ff|lowg|wom on|off"); return; }
        uint32_t m = icm42670_apex_mask();
        m = (strcasecmp(a2, "on") == 0) ? (m | bit) : (m & ~bit);
        esp_err_t e = icm42670_apex_enable(m, true);
        R("[cmd] %s: imu apex %s %s", e == ESP_OK ? "OK" : esp_err_to_name(e), a1, a2);
        return;
    }
    esp_err_t e = ESP_ERR_INVALID_ARG;
    if      (strcasecmp(sub, "wom")  == 0 && a1) e = icm42670_enable_wom((uint16_t)atoi(a1));
    else if (strcasecmp(sub, "tilt") == 0 && a1) e = icm42670_set_tilt_wait((uint8_t)atoi(a1));
    else if (strcasecmp(sub, "smd")  == 0 && a1) e = icm42670_set_smd_sensitivity((uint8_t)atoi(a1));
    else if (strcasecmp(sub, "ff")   == 0 && a1 && a2) e = icm42670_set_ff_duration((uint8_t)atoi(a1), (uint8_t)atoi(a2));
    else if (strcasecmp(sub, "lowg") == 0 && a1 && a2) e = icm42670_set_lowg((uint8_t)atoi(a1), (uint8_t)atoi(a2));
    else if (strcasecmp(sub, "ped") == 0) {
        if (a1 && a2) e = icm42670_set_ped((uint8_t)atoi(a1), (uint8_t)atoi(a2));
        else          e = ESP_OK;
        uint8_t amp = 0, cnt = 0; icm42670_get_ped(&amp, &cnt);
        R("[cmd] %s: imu ped genlik=%u (%u mg) art-arda=%u adim", e == ESP_OK ? "OK" : esp_err_to_name(e),
          amp, 30u + 4u * amp, cnt);
        return;
    }
    else { R("[cmd] ERR: imu status|events [sn]|apex <f> on|off|wom <mg>|tilt <0-3>|smd <0-4>|ff <min> <max>|lowg <peak> <time>|ped [genlik 0-15] [adim 0-15]"); return; }
    R("[cmd] %s: imu %s", e == ESP_OK ? "OK" : esp_err_to_name(e), sub);
}

static void cmd_toggle(const char* param)
{
    if (!param) { R("[cmd] ERR: toggle wifi|bt"); return; }
    if      (strcasecmp(param, "wifi") == 0) set_wifi(!wifi_service_is_connected());
    else if (strcasecmp(param, "bt")   == 0) {
        ble_state_t st = ble_service_get_state();
        set_bt(!(st == BLE_STATE_ADVERTISING || st == BLE_STATE_CONNECTED ||
                 st == BLE_STATE_BONDED));
    }
    else R("[cmd] ERR: unknown param '%s' (wifi|bt)", param);
}

/* ── Parser çekirdeği (taşıyıcıdan bağımsız) ────────────────────────────── */
static void exec_locked(char* line)
{
    /* baş/son boşluk kırp */
    while (*line == ' ' || *line == '\t') line++;
    size_t n = strlen(line);
    while (n > 0 && (line[n-1] == '\r' || line[n-1] == '\n' ||
                     line[n-1] == ' '  || line[n-1] == '\t')) line[--n] = '\0';
    if (n == 0) return;

    char* save = NULL;
    char* tok  = strtok_r(line, " \t", &save);
    if (!tok) return;

    if      (strcasecmp(tok, "help") == 0)       cmd_help();
    else if (strcasecmp(tok, "info") == 0)       cmd_info();
    else if (strcasecmp(tok, "app")  == 0)       cmd_app(strtok_r(NULL, " \t", &save),
                                                         strtok_r(NULL, " \t", &save));
    else if (strcasecmp(tok, "swipe") == 0)      cmd_swipe(strtok_r(NULL, " \t", &save));
    else if (strcasecmp(tok, "tap") == 0) {
        char* xs = strtok_r(NULL, " \t", &save);
        char* ys = strtok_r(NULL, " \t", &save);
        char* hs = strtok_r(NULL, " \t", &save);
        cmd_tap(xs, ys, hs);
    }
    else if (strcasecmp(tok, "drag") == 0)       cmd_drag(&save);
    else if (strcasecmp(tok, "ui") == 0)         cmd_ui(strtok_r(NULL, " \t", &save));
    else if (strcasecmp(tok, "cc") == 0)         cmd_cc(strtok_r(NULL, " \t", &save));
    else if (strcasecmp(tok, "perde") == 0)      { lv_async_call(async_perde_kapat, NULL); R("[cmd] OK: perde kapat"); }
    else if (strcasecmp(tok, "ekran") == 0)      cmd_screenshot();
    else if (strcasecmp(tok, "cagri") == 0) {   /* geliştirme: sahte gelen arama */
        char* nm = strtok_r(NULL, "", &save);
        call_screen_simulate(nm);
        printf("[cmd] OK: cagri\n");
    }
    else if (strcasecmp(tok, "kodek") == 0) {
        char* a1 = strtok_r(NULL, " \t", &save);
        if (a1 && strcasecmp(a1, "uyku") == 0) R("[cmd] %s: ES7210 uyku", mic_service_codec_sleep() ? "OK" : "ERR");
        else R("[cmd] ERR: kodek uyku");
    }
    else if (strcasecmp(tok, "i2c") == 0) {
        {   /* i2c hiz <kHz>: teshis icin hat hizi */
            char* kopya = save; const char* sub = strtok_r(NULL, " \t", &kopya);
            if (sub && strcasecmp(sub, "hiz") == 0) {
                const char* a = strtok_r(NULL, " \t", &kopya);
                if (a) i2c_bus_set_speed_hz((uint32_t)atoi(a) * 1000u);
                R("[cmd] i2c hiz: %lu kHz", (unsigned long)(i2c_bus_get_speed_hz() / 1000));
                return;
            }
        }
        /* 2026-12-09: salt okunur yoklama (raylara dokunmaz): bilinen yongalar cevap veriyor mu, 3 deneme */
        static const struct { uint8_t a, r; const char* ad; } d2[] = {
            {0x34, 0x00, "PMIC"}, {0x15, 0x00, "dokunmatik"}, {0x40, 0x00, "ES7210"}, {0x18, 0x00, "ES8311"},
            {0x51, 0x00, "RTC"}, {0x68, 0x75, "IMU"}};
        char out[200]; int p = 0;
        for (const auto& d : d2) {
            int ok = 0; uint8_t v = 0;
            for (int k = 0; k < 3; k++) ok += i2c_bus_read_reg(d.a, d.r, &v, 1) == ESP_OK;
            p += snprintf(out + p, sizeof out - p, " %s(0x%02X)=%d/3", d.ad, d.a, ok);
        }
        R("[cmd] i2c:%s", out);
        /* tam tarama 0x08-0x77 (ES7210 adresi AD0/AD1 ile 0x40-0x43 olabilir) */
        char bul[200]; int q = 0;
        for (int ad = 0x08; ad <= 0x77; ad++) { uint8_t v; if (i2c_bus_read_reg((uint8_t)ad, 0x00, &v, 1) == ESP_OK) q += snprintf(bul + q, sizeof bul - q, " 0x%02X", ad); }
        R("[cmd] i2c tarama: cevap verenler:%s", q ? bul : " (yok)");
    }
    else if (strcasecmp(tok, "raytest") == 0) {
        /* 2026-12-06 ray haritası: her ray kısa süre kapatılır, I²C yongaları yoklanır, ray geri açılır; sonunda
         * saat yeniden başlar (ekran / dokunmatik temiz kurulsun). ALDO4 (IMU, I²C kilidi) ve DCDC1 denenmez.
         * Derin uykuda DCDC1 dışındaki raylar zaten kapanıp saat uyandığından işlemci / flash / PSRAM bu raylarda değil. */
        static const struct { uint8_t a, r; const char* ad; } dev[] = {
            {0x34, 0x00, "PMIC"}, {0x15, 0x00, "dokunmatik"}, {0x40, 0x00, "ES7210"}, {0x18, 0x00, "ES8311"},
            {0x51, 0x00, "RTC"}, {0x68, 0x75, "IMU"}};
        static const char* const rails[] = {"dcdc2", "dcdc3", "dcdc4", "aldo1", "aldo2", "aldo3", "bldo1", "bldo2"};
        auto probe = [](char* out, size_t n) {
            int p = 0;
            for (const auto& d : dev) { uint8_t v; const bool ok = i2c_bus_read_reg(d.a, d.r, &v, 1) == ESP_OK;
                p += snprintf(out + p, n - p, " %s=%s", d.ad, ok ? "var" : "YOK"); }
        };
        /* raytest [ms=2000]: ray bu kadar kapalı kalır (çıkış kondansatörü az yükü kısa süre besleyebilir) */
        const char* msa = strtok_r(NULL, " \t", &save);
        int off_ms = msa ? atoi(msa) : 2000; if (off_ms < 50) off_ms = 50; if (off_ms > 10000) off_ms = 10000;
        power_service_user_activity(POWER_WAKE_SRC_BTN_TOP);   /* dokunmatik uyanık olsun */
        vTaskDelay(pdMS_TO_TICKS(600));
        char b[200];
        probe(b, sizeof b); R("[ray] taban:%s", b);
        ui_service_lock();
        for (const char* rn : rails) {
            const int i = rail_by_name(rn); if (i < 0) continue;
            bool was = false; (void)axp2101_get_rail_state(s_rails[i].rail, &was);
            if (!was) { R("[ray] %-6s zaten kapali, atlandi", rn); continue; }
            const esp_err_t e = axp2101_set_rail(s_rails[i].rail, false);
            vTaskDelay(pdMS_TO_TICKS(off_ms));
            probe(b, sizeof b);
            const esp_err_t e2 = axp2101_set_rail(s_rails[i].rail, true);
            vTaskDelay(pdMS_TO_TICKS(150));
            R("[ray] %-6s %d ms kapali:%s | kapatma %s, geri acma %s", rn, off_ms, b, esp_err_to_name(e), esp_err_to_name(e2));
        }
        ui_service_unlock();
        probe(b, sizeof b); R("[ray] son:%s", b);
        R("[cmd] OK: raytest bitti, yeniden baslatiliyor");
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    }
    else if (strcasecmp(tok, "i2coku") == 0) {
        /* i2coku <adres hex> <ilk yazmac hex> [adet=8] : YALNIZ OKUR (teşhis; ör. kodeklerin uyku durumu) */
        char* ad = strtok_r(NULL, " \t", &save); char* rg = strtok_r(NULL, " \t", &save); char* nn = strtok_r(NULL, " \t", &save);
        if (!ad || !rg) R("[cmd] ERR: i2coku <adres hex> <yazmac hex> [adet]");
        else {
            const uint8_t A = (uint8_t)strtol(ad, NULL, 16), r0 = (uint8_t)strtol(rg, NULL, 16);
            int n = nn ? atoi(nn) : 8; if (n < 1) n = 1; if (n > 32) n = 32;
            char b[200]; int p = snprintf(b, sizeof b, "[i2c] %02X:", A);
            for (int i = 0; i < n; i++) { uint8_t v = 0; const esp_err_t e = i2c_bus_read_reg(A, (uint8_t)(r0 + i), &v, 1);
                p += e == ESP_OK ? snprintf(b + p, sizeof b - p, " %02X=%02X", r0 + i, v) : snprintf(b + p, sizeof b - p, " %02X=--", r0 + i); }
            R("%s", b);
        }
    }

    else if (strcasecmp(tok, "durum") == 0 || strcasecmp(tok, "kanal") == 0 || strcasecmp(tok, "konum") == 0) {
        /* Konum Planlayıcı (2026-12-06): `durum` konum demo kipini açar ve durumu yazar; `kanal hepsi|<liste>`;
         * `konum demo on|off`. Yalnız USB takılıyken çalışır (bkz. konum_demo.h). */
        if (strcasecmp(tok, "kanal") == 0) {
            uint8_t ch[14]; int n = 0; const char* a;
            while ((a = strtok_r(NULL, " \t", &save)) && n < 14) {
                if (strcasecmp(a, "hepsi") == 0) { n = 0; break; }
                const int c = atoi(a); if (c >= 1 && c <= 14) ch[n++] = (uint8_t)c;
            }
            konum_demo_set_channels(ch, n);
            konum_demo_start();
        } else if (strcasecmp(tok, "konum") == 0) {
            const char* a1 = strtok_r(NULL, " \t", &save);
            if (a1 && strcasecmp(a1, "hareket") == 0) {
                /* konum hareket on|off: adım + yön MQTT ile (kablosuz takip; kalıcı değil) */
                const char* a2 = strtok_r(NULL, " \t", &save);
                extern volatile bool s_har_user_off;
                if (a2 && strcasecmp(a2, "off") == 0) { s_har_user_off = true; konum_hareket_stop(); R("[cmd] OK: konum hareket kapali (yalniz bu acilis; varsayilan hep acik)"); }
                else if (a2 && strcasecmp(a2, "on") == 0 && (s_har_user_off = false, true)) R(konum_hareket_start() ? "[cmd] OK: konum hareket acik (MQTT hareket)" : "[cmd] ERR: konum hareket baslamadi");
                else R("[cmd] konum hareket %s", konum_hareket_running() ? "acik" : "kapali");
                return;
            }
            if (a1 && strcasecmp(a1, "demo") == 0) {
                const char* a2 = strtok_r(NULL, " \t", &save);
                if (a2 && strcasecmp(a2, "off") == 0) konum_demo_stop(); else konum_demo_start();
            } else {
                /* 2026-12-07 saatte oda bulma (location_service.h; wifi-konum-plani.md §12):
                 *  konum                          : durum
                 *  konum yer ekle <ad>            : bu odada 5 tarama (~15 sn, odada dur) → parmak izi; ad varsa yeniden kayıt
                 *  konum yerler                   : kayıtlı yerler
                 *  konum sil <ad>                 : yeri sil
                 *  konum tara                     : tek tarama + eşleme (konum kapalıyken de)
                 *  konum ayar on|off|<hasta|personel|fabrika|fabrika30|evcil|anlik|ozel>
                 *  konum ayar ozel <hareket sn> <durgun sn> | konum ayar yontem knn|olas */
                char* rest = save;   /* kalan satır (ad boşluk içerebilir) */
                if (a1 && strcasecmp(a1, "yer") == 0) {
                    const char* a2 = strtok_r(NULL, " \t", &save);
                    rest = save;
                    while (rest && (*rest == ' ' || *rest == '\t')) rest++;
                    if (!a2 || strcasecmp(a2, "ekle") != 0 || !rest || !*rest) R("[cmd] ERR: konum yer ekle <ad>");
                    else if (location_record_start(rest, -1)) R("[cmd] OK: kayit basladi '%s' (5 tarama ~15 sn, odada dur; [konum] KAYIT satirlari)", rest);
                    else R("[cmd] ERR: kayit baslamadi (mesgul, yer dolu ya da demo/kart Wi-Fi acik)");
                    return;
                } else if (a1 && strcasecmp(a1, "sunucu") == 0) {
                    /* konum sunucu | konum sunucu kod <mqtt[s]://...> | konum sunucu sil  (2026-12-07; asıl giriş telefondan QR) */
                    const char* a2 = strtok_r(NULL, " \t", &save);
                    if (a2 && strcasecmp(a2, "tesis") == 0) {
                        /* konum sunucu tesis <ad>: imza seti konusu <önek>/tesis/<ad>/imzalar (docs/mqtt-plani.md §2) */
                        const char* t = strtok_r(NULL, " \t", &save);
                        if (t && !mqtt_service_set_tesis(t)) { R("[cmd] ERR: konum sunucu tesis <ad>  (harf, rakam, _ -; en cok 23)"); return; }
                    } else if (a2 && strcasecmp(a2, "sil") == 0) mqtt_config_clear();
                    else if (a2 && strcasecmp(a2, "kod") == 0) {
                        const char* k = strtok_r(NULL, " \t", &save);
                        mqtt_cfg_t c = {};
                        if (!k || !mqtt_config_parse_code(k, &c) || !mqtt_config_set(&c)) { R("[cmd] ERR: konum sunucu kod mqtt[s]://[kul[:parola]@]sunucu[:port][/onek]"); return; }
                        memset(&c, 0, sizeof c);
                    }
                    if (a2) mqtt_service_reconnect();   /* açıksa yeni sunucuya bağlanır */
                    char sm[160]; mqtt_config_summary(sm, sizeof sm);
                    char ts[24]; mqtt_service_get_tesis(ts, sizeof ts);
                    R("[cmd] konum sunucu: %s | tesis %s", sm, ts);
                    return;
                } else if (a1 && strcasecmp(a1, "disa") == 0) {
                    /* 2026-12-07: öğrenilmiş yerleri başka saate aktarma (tools/konum_aktar.py) */
                    const int n = location_place_count();
                    static char ln[LOC_FP_AP * 32 + 64];
                    for (int i = 0; i < n; i++) if (location_place_export(i, ln, sizeof ln)) R("[konum] AKTAR %s", ln);
                    R("[cmd] OK: konum disa %d yer", n);
                    return;
                } else if (a1 && strcasecmp(a1, "ice") == 0) {
                    while (rest && (*rest == ' ' || *rest == '\t')) rest++;
                    const int r = location_place_import(rest);
                    if (r >= 0) R("[cmd] OK: konum ice yer %d (%u AP)", r, location_place_aps(r));
                    else R("[cmd] ERR: konum ice %s", r == -2 ? "yer dolu" : r == -3 ? "tarama suruyor" : "bicim hatasi");
                    return;
                } else if (a1 && strcasecmp(a1, "yerler") == 0) {
                    const int n = location_place_count();
                    R("[cmd] konum yerler: %d", n);
                    for (int i = 0; i < n; i++) { char nm[32]; location_place_name(i, nm, sizeof nm); R("[konum] YER %d %s ap %u", i, nm, location_place_aps(i)); }
                    return;
                } else if (a1 && strcasecmp(a1, "sil") == 0) {
                    while (rest && (*rest == ' ' || *rest == '\t')) rest++;
                    const int i = rest && *rest ? location_place_find(rest) : -1;
                    if (i < 0) R("[cmd] ERR: yer yok: %s", rest ? rest : "");
                    else R("%s", location_place_delete(i) ? "[cmd] OK: silindi" : "[cmd] ERR: silinemedi (tarama suruyor)");
                    return;
                } else if (a1 && strcasecmp(a1, "tara") == 0) {
                    if (!location_scan_now()) { R("[cmd] ERR: tarama baslamadi (mesgul ya da demo/kart Wi-Fi acik)"); return; }
                    loc_status_t st; int w = 0;
                    do { vTaskDelay(pdMS_TO_TICKS(100)); location_get_status(&st); } while (st.busy && ++w < 100);
                    loc_match_t m;
                    if (location_last_match(&m)) {
                        char a[32], b[32];
                        location_place_name(m.place, a, sizeof a); location_place_name(m.second, b, sizeof b);
                        R("[cmd] konum tara: %s guven %.2f (ikinci %s, ap %u, %u ms, rel %.2f, p %.2f)", m.place >= 0 ? a : "Unknown",
                          (double)m.conf, m.second >= 0 ? b : "-", (unsigned)m.n_ap, (unsigned)m.scan_ms, (double)m.rel, (double)m.p1);
                    }
                } else if (a1 && strcasecmp(a1, "ayar") == 0) {
                    const char* a2 = strtok_r(NULL, " \t", &save);
                    const char* a3 = a2 ? strtok_r(NULL, " \t", &save) : NULL;
                    const char* a4 = a3 ? strtok_r(NULL, " \t", &save) : NULL;
                    int pr = -1;
                    for (int i = 0; a2 && i < LOC_PRESET_COUNT; i++) if (strcasecmp(a2, location_preset_info(i)->key) == 0) pr = i;
                    if (a2 && (strcasecmp(a2, "on") == 0 || strcasecmp(a2, "ac") == 0)) location_set_enabled(true);
                    else if (a2 && (strcasecmp(a2, "off") == 0 || strncasecmp(a2, "kapa", 4) == 0)) location_set_enabled(false);
                    else if (a2 && strcasecmp(a2, "yontem") == 0 && a3) location_set_method(strncasecmp(a3, "olas", 4) == 0 ? LOC_METHOD_PROB : LOC_METHOD_KNN);
                    else if (pr >= 0) {
                        if (pr == LOC_PRESET_CUSTOM && a3 && a4) location_set_custom((uint16_t)atoi(a3), (uint16_t)atoi(a4));
                        location_set_preset(pr);
                    } else R("[cmd] ERR: konum ayar on|off|hasta|personel|fabrika|fabrika30|evcil|anlik|ozel [hareket sn] [durgun sn]|yontem knn|olas");
                }
                static char lb[400]; location_status_line(lb, sizeof lb);
                R("[cmd] konum: %s", lb);
            }
        } else konum_demo_start();
        char b[96]; konum_demo_status(b, sizeof b);
        R("[demo] HM %s", b);
    }
    else if (strcasecmp(tok, "mqtt") == 0) {
        /* mqtt | mqtt on | mqtt off | mqtt yeniden  (2026-12-07, docs/mqtt-plani.md; sunucu: konum sunucu kod) */
        const char* a1 = strtok_r(NULL, " \t", &save);
        if (a1 && strcasecmp(a1, "on") == 0) mqtt_service_set_enabled(true);
        else if (a1 && strcasecmp(a1, "off") == 0) mqtt_service_set_enabled(false);
        else if (a1 && strcasecmp(a1, "yeniden") == 0) mqtt_service_reconnect();
        else if (a1) { R("[cmd] ERR: mqtt | mqtt on | mqtt off | mqtt yeniden"); return; }
        char b[320]; mqtt_service_status_line(b, sizeof b);
        R("[cmd] mqtt: %s", b);
    }
    else if (strcasecmp(tok, "profil") == 0) {
        /* profil | profil set <kg> <boy cm> <yas> <e|k> — kalori için (2026-12-06; telefon uygulaması gelince oradan) */
        const char* a1 = strtok_r(NULL, " \t", &save);
        wo_profile_t p;
        if (a1 && strcasecmp(a1, "set") == 0) {
            const char* kg = strtok_r(NULL, " \t", &save); const char* cm = strtok_r(NULL, " \t", &save);
            const char* ag = strtok_r(NULL, " \t", &save); const char* sx = strtok_r(NULL, " \t", &save);
            if (kg && cm && ag && sx) {
                p.kg10 = (uint16_t)(atof(kg) * 10 + 0.5); p.cm = (uint16_t)atoi(cm); p.age = (uint8_t)atoi(ag);
                p.sex = (sx[0] == 'k' || sx[0] == 'K' || sx[0] == 'f' || sx[0] == 'F') ? 2 : 1;
                workout_profile_set(&p);
            } else R("[cmd] ERR: profil set <kg> <boy cm> <yas> <e|k>");
        }
        if (workout_profile_get(&p)) R("[cmd] profil: %u.%u kg, %u cm, %u yas, %s", p.kg10 / 10, p.kg10 % 10, p.cm, p.age,
                                      p.sex == 2 ? "kadin" : (p.sex == 1 ? "erkek" : "?"));
        else R("[cmd] profil: yok (kalori hesaplanmaz)");
    }
    else if (strcasecmp(tok, "bt") == 0) {
        /* 2026-12-09: bt sil → saatteki tüm BLE eşleşmeleri (bond) silinir; telefonda da "Bu Aygıtı Unut" deyip yeniden eşleş */
        const char* a1 = strtok_r(NULL, " \t", &save);
        if (a1 && strcasecmp(a1, "sil") == 0) {
            const esp_err_t e = ble_service_clear_bonds();
            R("[cmd] %s: bt eslesmeleri silindi", e == ESP_OK ? "OK" : "ERR");
        } else if (a1 && (strcasecmp(a1, "ac") == 0 || strcasecmp(a1, "kapat") == 0)) {
            ble_service_set_user_enabled(strcasecmp(a1, "ac") == 0);
            R("[cmd] OK: bluetooth %s (bagli %d)", ble_service_user_enabled() ? "acik" : "kapali", ble_service_get_conn_handle() != 0xFFFF);
        } else R("[cmd] bluetooth %s, bagli %d | bt ac|kapat|sil", ble_service_user_enabled() ? "acik" : "kapali",
                 ble_service_get_conn_handle() != 0xFFFF);
    }
    else if (strcasecmp(tok, "spor") == 0) {
        /* 2026-12-06 Workout uygulaması (spor-modu-plani §9):
         *  spor                          : canlı oturum + son oturumlar
         *  spor algila <walk|run|row|drive> : algılanmış gibi başlangıç olayı (Auto Start ayarına göre öneri / bant)
         *  spor algila son               : bitiş hatırlatması ("Did you finish?"), açık oturum gerekir
         *  spor oneri                    : = spor algila walk (eski ad)
         *  spor durum                    : algılayıcı durumu (3 dk adım, kürek periyodikliği, erteleme)
         *  spor ayar [anahtar deger]     : hatirlat on|off, oto sor|otomatik|kapali, bitis on|off, <walk|run|row|drive> on|off
         *  spor basla <walk|run|row|cyc|str|fish|drive> [alt] | spor bitir
         *  spor dada                     : sürüş (DADA, beta) durumu: kapı, patlama sayısı/hızı, son R/f/rms, karar
         *  spor dada patla               : kapıdan bağımsız tek 10 sn patlama (algılayıcı kapalıyken de; karara girmez)
         *  spor dada kayit on|off        : her patlamada özet satırı (seri) + olay günlüğü (DADA) + ham halka (32 patlama)
         *                                  (2026-12-07: kalıcı, NVS; beta süresince varsayılan açık)
         *  spor dada dok [n]             : halkadaki son n patlamanın ham verisi (dada_hdr / dada_raw satırları)
         *  spor dada sil                 : halkayı boşalt (2026-12-07) */
        extern void workout_prompt_event(void* ev);
        static wo_det_ev_t s_fake;
        const char* sa = strtok_r(NULL, " \t", &save);
        const char* sb = sa ? strtok_r(NULL, " \t", &save) : NULL;
        const char* sc = sb ? strtok_r(NULL, " \t", &save) : NULL;
        auto det_of = [](const char* k) -> int {
            for (int d = 0; d < WO_DET_COUNT; d++) if (k && strcasecmp(k, workout_detector(d)->key) == 0) return d;
            return -1;
        };
        if (sa && (strcasecmp(sa, "algila") == 0 || strcasecmp(sa, "oneri") == 0)) {
            const char* k = strcasecmp(sa, "oneri") == 0 ? "walk" : sb;
            const bool end = k && strcasecmp(k, "son") == 0;
            const int d = det_of(k);
            if (!end && d < 0) R("[cmd] ERR: spor algila <walk|run|row|drive|son>");
            else {
                workout_detect_fake(&s_fake, end ? WD_END : WD_START, d);
                power_service_user_activity(POWER_WAKE_SRC_NOTIF);
                ui_service_lock(); lv_async_call(workout_prompt_event, &s_fake); ui_service_unlock();
                R("[cmd] OK: %s olayi gonderildi (deneme)", end ? "bitis" : workout_detector(d)->key);
            }
        } else if (sa && strcasecmp(sa, "dada") == 0) {
            if (sb && strcasecmp(sb, "patla") == 0) { workout_dada_force(); R("[cmd] OK: patlama istendi (~11 sn; sonuc DADA satirinda)"); }
            else if (sb && strcasecmp(sb, "kayit") == 0 && sc) {
                const bool on = strcasecmp(sc, "on") == 0 || strcasecmp(sc, "ac") == 0 || strcmp(sc, "1") == 0;
                workout_dada_rec(on); R("[cmd] OK: dada kayit %s (kalici)", on ? "acik" : "kapali");
            } else if (sb && strcasecmp(sb, "sil") == 0) { workout_dada_rec_clear(); R("[cmd] OK: dada halkasi bosaltildi"); }
            else if (sb && strcasecmp(sb, "dok") == 0) {
                const int nb = workout_dada_dump([](const char* l, void*) { R("%s", l); vTaskDelay(1); }, NULL, sc ? atoi(sc) : 0);
                R("[cmd] OK: dada dok %d patlama", nb);
            }
            static char b[720]; workout_dada_status(b, sizeof b); R("[cmd] dada: %s", b);
            return;
        } else if (sa && strcasecmp(sa, "durum") == 0) {
            char b[320]; workout_detect_status(b, sizeof b); R("[cmd] spor: %s", b);
        } else if (sa && strcasecmp(sa, "ayar") == 0) {
            wo_settings_t c; workout_settings_get(&c);
            if (sb && sc) {
                const bool on = strcasecmp(sc, "on") == 0 || strcasecmp(sc, "ac") == 0 || strcmp(sc, "1") == 0;
                const int d = det_of(sb);
                if (strcasecmp(sb, "hatirlat") == 0) c.start_rem = on;
                else if (strcasecmp(sb, "bitis") == 0) c.end_rem = on;
                else if (strcasecmp(sb, "oto") == 0) c.auto_mode = strncasecmp(sc, "oto", 3) == 0 ? WO_AUTO_AUTO :
                                                                 (strncasecmp(sc, "kap", 3) == 0 || strcasecmp(sc, "off") == 0 ? WO_AUTO_OFF : WO_AUTO_ASK);
                else if (d >= 0) { if (on) c.det |= 1u << d; else c.det &= ~(1u << d); }
                else R("[cmd] ERR: spor ayar <hatirlat|oto|bitis|walk|run|row|drive> <deger>");
                workout_settings_set(&c);
            }
            char b[320]; workout_detect_status(b, sizeof b); R("[cmd] spor: %s", b);
        } else if (sa && strcasecmp(sa, "basla") == 0) {
            static const struct { const char* k; wo_sport_t s; } m[] = { {"walk", WO_WALKING}, {"run", WO_RUNNING},
                {"row", WO_ROWING}, {"cyc", WO_CYCLING}, {"str", WO_WORKOUT}, {"fish", WO_FISHING}, {"drive", WO_DRIVING} };
            int si = -1; for (size_t i = 0; i < sizeof m / sizeof m[0]; i++) if (sb && strcasecmp(sb, m[i].k) == 0) si = (int)i;
            if (si < 0) R("[cmd] ERR: spor basla <walk|run|row|cyc|str|fish|drive> [alt]");
            else {
                ui_service_lock();
                const bool ok = workout_start(m[si].s, sc ? atoi(sc) : 0);
                ui_service_unlock();
                R("[cmd] %s: %s basladi", ok ? "OK" : "ERR (acik oturum var / alt tur yok)", workout_sport_name(m[si].s));
            }
        } else if (sa && strcasecmp(sa, "bitir") == 0) {
            wo_live_t L; ui_service_lock(); const bool ok = workout_end(&L); ui_service_unlock();
            R("[cmd] %s", ok ? "OK: oturum kaydedildi" : "ERR: acik oturum yok");
        }
        wo_live_t L; ui_service_lock(); workout_live(&L); ui_service_unlock();
        if (L.active) R("[cmd] spor: %s/%u %lu sn %lu adim %.1f kcal %lu tekrar%s%s", workout_sport_name((wo_sport_t)L.sport), L.sub,
                        (unsigned long)L.elapsed_s, (unsigned long)L.steps, (double)L.kcal, (unsigned long)L.reps,
                        L.paused ? " (duraklatildi)" : "", L.auto_started ? " (otomatik)" : "");
        if (sa && strcasecmp(sa, "sil") == 0) {
            const uint32_t ts = sb ? (uint32_t)strtoul(sb, NULL, 10) : 0;
            R("[cmd] %s: spor sil %lu", ts && workout_history_delete(ts) ? "OK" : "ERR", (unsigned long)ts);
            return;
        }
        wo_rec_t r[8]; const int n = workout_history(r, 8);
        for (int i = 0; i < n; i++) {
            time_t ts = (time_t)r[i].start_t; struct tm tm; localtime_r(&ts, &tm);
            R("[cmd]   %02d.%02d %02d:%02d:%02d (t=%lu) %s/%u %lu sn %lu adim kcal10 %u tekrar %u%s", tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min,
              tm.tm_sec, (unsigned long)r[i].start_t, workout_sport_name((wo_sport_t)r[i].sport), r[i].sub, (unsigned long)r[i].dur_s, (unsigned long)r[i].steps,
              r[i].kcal10, r[i].reps, (r[i].flags & WO_REC_F_AUTO) ? " oto" : "");
        }
        if (!L.active && !n) R("[cmd] spor: oturum yok");
    }
    else if (strcasecmp(tok, "bellek") == 0) {
        /* bellek — iç RAM dökümü (2026-12-06, Wi-Fi ESP_ERR_NO_MEM incelemesi): boş / en büyük blok / en düşük,
         * görevler: yığın boyu ve yerinin iç RAM mi PSRAM mi olduğu. */
        R("[cmd] ic: bos %u, en buyuk %u, en dusuk %u, toplam %u | dma bos %u | psram bos %u",
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        static TaskStatus_t ts[40]; uint32_t tot = 0;
        const UBaseType_t n = uxTaskGetSystemState(ts, 40, &tot);
        for (UBaseType_t i = 0; i < n; i++) {
            const bool ext = esp_ptr_external_ram(ts[i].pxStackBase);
            R("[cmd]   gorev %-14s yigin %s bos(en az) %u", ts[i].pcTaskName, ext ? "PSRAM" : "IC   ", (unsigned)ts[i].usStackHighWaterMark);
        }
    }
    else if (strcasecmp(tok, "kart") == 0) {
        /* kart | kart set <link> | kart sil — kartvizit QR linki (2026-12-06; varsayılan yok, herkes kendi linkini
         * ekler). BLE komut karakteristiğinden de gelir: telefondaki BLE terminaline yapıştırılabilir. */
        extern const char* card_app_get_url(void);
        extern bool        card_app_set_url(const char* url);
        const char* a1 = strtok_r(NULL, " \t", &save);
        if (a1 && strcasecmp(a1, "set") == 0) {
            const char* u = save; while (u && (*u == ' ' || *u == '\t')) u++;
            if (u && *u) R("[cmd] %s: kart linki", card_app_set_url(u) ? "OK" : "ERR (en cok 200 karakter)");
            else R("[cmd] ERR: kart set <link>");
        } else if (a1 && strcasecmp(a1, "sil") == 0) { card_app_set_url(NULL); R("[cmd] OK: kart linki silindi"); }
        else { const char* u = card_app_get_url(); R("[cmd] kart: %s", u[0] ? u : "(yok)"); }
    }
    else if (strcasecmp(tok, "gece") == 0) {
        /* gece | gece <bas_saat> <bitis_saat> <parlaklik> | gece kapat (2026-12-06: gece parlaklığı) */
        const char* a1 = strtok_r(NULL, " \t", &save); const char* a2 = strtok_r(NULL, " \t", &save);
        const char* a3 = strtok_r(NULL, " \t", &save);
        bool en; uint8_t on, off, br; power_service_night_get(&en, &on, &off, &br);
        if (a1 && strcasecmp(a1, "kapat") == 0) power_service_night_set(false, on, off, br);
        else if (a1 && strcasecmp(a1, "ac") == 0) power_service_night_set(true, on, off, br);
        else if (a1 && a2 && a3) power_service_night_set(true, (uint8_t)atoi(a1), (uint8_t)atoi(a2), (uint8_t)atoi(a3));
        power_service_night_get(&en, &on, &off, &br);
        R("[cmd] gece parlakligi: %s %02u:00-%02u:00 en cok %u", en ? "acik" : "kapali", on, off, br);
    }
    else if (strcasecmp(tok, "bilek") == 0) {
        /* bilek [bekle <ms>]: bilek kaldırma yüz-yukarı bekleme süresi (2026-12-06, 0-2000 ms, NVS'te kalır) */
        const char* a1 = strtok_r(NULL, " \t", &save); const char* a2 = strtok_r(NULL, " \t", &save);
        if (a1 && strcasecmp(a1, "bekle") == 0 && a2) power_service_set_wrist_hold_ms((uint16_t)atoi(a2));
        R("[cmd] bilek: bekleme %u ms (ayar: bilek bekle <ms>)", (unsigned)power_service_wrist_hold_ms());
    }
    else if (strcasecmp(tok, "guc") == 0) { pwrkey_service_show_menu(); R("[cmd] OK: guc menusu"); }
    else if (strcasecmp(tok, "medid") == 0) {
        /* medid set <name|born|blood|allergy|cond|meds|contact> <metin...>  |  medid clear */
        char* op = strtok_r(NULL, " \t", &save);
        nvs_handle_t h;
        if (op && strcasecmp(op, "set") == 0) {
            char* k = strtok_r(NULL, " \t", &save);
            char* v = save;
            while (v && (*v == ' ' || *v == '\t')) v++;
            if (k && v && *v && strlen(k) < 16 && nvs_open("medid", NVS_READWRITE, &h) == ESP_OK) {
                char buf[96]; strncpy(buf, v, sizeof buf - 1); buf[sizeof buf - 1] = 0;
                nvs_set_str(h, k, buf); nvs_commit(h); nvs_close(h); R("[cmd] OK: medid %s", k);
            } else R("[cmd] ERR: medid set <name|born|blood|allergy|cond|meds|contact> <metin>");
        } else if (op && strcasecmp(op, "clear") == 0 && nvs_open("medid", NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_all(h); nvs_commit(h); nvs_close(h); R("[cmd] OK: medid temizlendi");
        } else R("[cmd] ERR: medid set <alan> <metin> | medid clear");
    }
    else if (strcasecmp(tok, "kadran") == 0) {
        char* v = strtok_r(NULL, " \t", &save);
        if (v) { ui_service_lock(); watchface_debug_select(atoi(v)); ui_service_unlock(); printf("[cmd] OK: kadran %s\n", v); }
    }
    else if (strcasecmp(tok, "brightness") == 0) cmd_brightness(strtok_r(NULL, " \t", &save));
    else if (strcasecmp(tok, "set") == 0)        cmd_set(strtok_r(NULL, " \t", &save),
                                                         strtok_r(NULL, " \t", &save), &save);
    else if (strcasecmp(tok, "get") == 0)        cmd_get(strtok_r(NULL, " \t", &save));
    else if (strcasecmp(tok, "pad") == 0) {
        const char* sub = strtok_r(NULL, " \t", &save);
        int pins[8], n = 0; const char* a;
        while (n < 8 && (a = strtok_r(NULL, " \t", &save)) != NULL) pins[n++] = atoi(a);
        if (sub && strcasecmp(sub, "test") == 0 && n > 0) {
            esp_err_t e = mic_service_pad_test(pins, n, [](const char* l) { R("%s", l); });
            R("[cmd] %s: pad test", e == ESP_OK ? "OK" : esp_err_to_name(e));
        } else if (sub && strcasecmp(sub, "tut") == 0 && n >= 2) {
            esp_err_t e = mic_service_pad_hold(pins[0], pins[1], n >= 3 ? pins[2] : 20, [](const char* l) { R("%s", l); });
            R("[cmd] %s: pad tut", e == ESP_OK ? "OK" : esp_err_to_name(e));
        } else R("[cmd] ERR: pad test <gpio> [gpio...] | pad tut <gpio> <0|1> [sn]");
    }
    else if (strcasecmp(tok, "mem") == 0) {
        /* 2026-11-09 bellek teşhisi: PSRAM 0x3c2f86a0'da her açılışta aynı tek bit düşüyor (heap zehirleme yakaladı). */
        const char* sub = strtok_r(NULL, " \t", &save);
        const char* a1  = strtok_r(NULL, " \t", &save);
        const char* a2  = strtok_r(NULL, " \t", &save);
        auto in_ram = [](uintptr_t a) { return esp_ptr_external_ram((void*)a) || esp_ptr_internal((void*)a); };
        if (!sub || strcasecmp(sub, "info") == 0) {
            bool ok = heap_caps_check_integrity_all(true);
            R("[cmd] mem: dahili serbest %u (en buyuk %u), PSRAM serbest %u (en buyuk %u), butunluk %s",
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM), ok ? "OK" : "BOZUK (CORRUPT HEAP satirina bak)");
        } else if (strcasecmp(sub, "peek") == 0 && a1) {
            uintptr_t a = (uintptr_t)strtoul(a1, NULL, 16) & ~3u; int n = a2 ? atoi(a2) : 8; if (n < 1) n = 1; if (n > 32) n = 32;
            if (!in_ram(a) || !in_ram(a + n * 4 - 4)) { R("[cmd] ERR: adres RAM disinda"); goto mem_done; }
            char line[160]; int off = snprintf(line, sizeof line, "[cmd] %08x:", (unsigned)a);
            for (int i = 0; i < n; i++) { off += snprintf(line + off, sizeof line - off, " %08x", (unsigned)*(volatile uint32_t*)(a + 4 * i)); if (off > 140 || i == n - 1 || (i % 8) == 7) { R("%s", line); off = snprintf(line, sizeof line, "[cmd] %08x:", (unsigned)(a + 4 * (i + 1))); } }
        } else if (strcasecmp(sub, "bit") == 0 && a1) {
            uintptr_t a = (uintptr_t)strtoul(a1, NULL, 16) & ~3u; int tur = a2 ? atoi(a2) : 1000; if (tur < 1) tur = 1; if (tur > 100000) tur = 100000;
            if (!in_ram(a)) { R("[cmd] ERR: adres RAM disinda"); goto mem_done; }
            volatile uint32_t* p = (volatile uint32_t*)a; uint32_t orig = *p;
            const uint32_t pat[4] = { 0xFFFFFFFFu, 0x00000000u, 0xAAAAAAAAu, 0x55555555u }; int bad[4] = {0, 0, 0, 0}; uint32_t ilk[4] = {0, 0, 0, 0};
            for (int t = 0; t < tur; t++) for (int k = 0; k < 4; k++) { *p = pat[k]; uint32_t g = *p; if (g != pat[k]) { if (!bad[k]) ilk[k] = g; bad[k]++; } }
            /* bekletmeli okuma: 200 ms sonra hala tutuyor mu (tutma/sizinti) */
            int bekle_bad = 0; uint32_t bekle_got = 0;
            for (int k = 0; k < 4; k++) { *p = pat[k]; vTaskDelay(pdMS_TO_TICKS(200)); uint32_t g = *p; if (g != pat[k]) { bekle_bad++; bekle_got = g; } }
            *p = orig;
            R("[cmd] mem bit %08x (%s): ilk deger %08x; %d turda hata FF:%d 00:%d AA:%d 55:%d%s%s", (unsigned)a, esp_ptr_external_ram((void*)a) ? "PSRAM" : "dahili", (unsigned)orig, tur,
              bad[0], bad[1], bad[2], bad[3], bekle_bad ? "; 200 ms bekletmede HATA, okunan " : "; 200 ms bekletme OK", bekle_bad ? "" : "");
            if (bekle_bad) R("[cmd]   bekletme sonrasi okunan: %08x", (unsigned)bekle_got);
            for (int k = 0; k < 4; k++) if (bad[k]) R("[cmd]   desen %08x -> ilk hatali okuma %08x", (unsigned)pat[k], (unsigned)ilk[k]);
        } else if (strcasecmp(sub, "psram") == 0) {
            int bekle = a1 ? atoi(a1) : 2; if (bekle < 0) bekle = 0; if (bekle > 60) bekle = 60;
            /* PSRAM'in boş kısmını büyük bloklar hâlinde al, adrese bağlı desen yaz, bekle, doğrula; ters desenle tekrar. */
            enum { MAXB = 64 }; uint32_t* blk[MAXB]; size_t len[MAXB]; int nb = 0; size_t toplam = 0;
            while (nb < MAXB) { size_t lf = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM); if (lf < 65536) break; size_t want = lf - 4096; uint32_t* b = (uint32_t*)heap_caps_malloc(want, MALLOC_CAP_SPIRAM); if (!b) break; blk[nb] = b; len[nb] = want / 4; toplam += want; nb++; }
            R("[cmd] mem psram: %d blok, %u KB test ediliyor, bekleme %d sn (deger-adres deseni, sonra tersi)", nb, (unsigned)(toplam / 1024), bekle);
            uint32_t hata = 0; char ilk[5][48]; int nilk = 0; int64_t t0 = esp_timer_get_time();
            for (int pass = 0; pass < 2; pass++) {
                for (int i = 0; i < nb; i++) for (size_t j = 0; j < len[i]; j++) { uint32_t v = ((uint32_t)(uintptr_t)&blk[i][j]) ^ 0xA5A5A5A5u; blk[i][j] = pass ? ~v : v; }
                if (bekle) vTaskDelay(pdMS_TO_TICKS(bekle * 1000));
                for (int i = 0; i < nb; i++) for (size_t j = 0; j < len[i]; j++) {
                    uint32_t v = ((uint32_t)(uintptr_t)&blk[i][j]) ^ 0xA5A5A5A5u; if (pass) v = ~v; uint32_t g = blk[i][j];
                    if (g != v) { hata++; if (nilk < 5) { snprintf(ilk[nilk], sizeof ilk[nilk], "%08x bekl %08x oku %08x", (unsigned)(uintptr_t)&blk[i][j], (unsigned)v, (unsigned)g); nilk++; } }
                }
            }
            for (int i = 0; i < nb; i++) free(blk[i]);
            R("[cmd] mem psram: %lu hatali kelime / %u KB, %lld ms%s", (unsigned long)hata, (unsigned)(toplam / 1024), (long long)((esp_timer_get_time() - t0) / 1000), hata ? "" : " - TEMIZ");
            for (int i = 0; i < nilk; i++) R("[cmd]   %s", ilk[i]);
        } else R("[cmd] ERR: mem | mem peek <hex> [n] | mem bit <hex> [tur] | mem psram [bekle_sn]");
        mem_done: ;
    }
    else if (strcasecmp(tok, "flashtest") == 0) {
        /* assets bölümünün son sektöründe yaz/oku sınaması (NAR). Sektör sonunda silinir. */
        const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "assets");
        static uint8_t w[256], r[256];
        if (!p) R("[cmd] ERR: flashtest assets yok");
        else {
            const uint32_t off = p->size - 4096;
            for (int i = 0; i < 256; i++) w[i] = (uint8_t)(i * 7 + 0x5A);
            esp_err_t e1 = esp_partition_erase_range(p, off, 4096);
            esp_err_t e2 = e1 == ESP_OK ? esp_partition_write(p, off, w, sizeof w) : e1;
            esp_err_t e3 = esp_partition_read(p, off, r, sizeof r);
            bool ok = e2 == ESP_OK && e3 == ESP_OK && memcmp(w, r, sizeof w) == 0;
            esp_partition_erase_range(p, off, 4096);
            R("[cmd] flashtest assets=0x%lx/%lu KB yazma=%s geri_okuma=%s", (unsigned long)p->address, (unsigned long)(p->size / 1024), esp_err_to_name(e2), ok ? "OK" : "HATA");
        }
    }
    else if (strcasecmp(tok, "mic") == 0) {
        const char* sub = strtok_r(NULL, " \t", &save);
        /* `mic etiket <metin>`: satırın kalanı boşluklarıyla birlikte etiket olur (argümanlara bölünmez) */
        const bool  etk = sub && strcasecmp(sub, "etiket") == 0;
        const char* etk_metin = etk ? strtok_r(NULL, "", &save) : NULL;
        const char* a1  = etk ? NULL : strtok_r(NULL, " \t", &save);
        const char* a2  = etk ? NULL : strtok_r(NULL, " \t", &save);
        const char* a3  = etk ? NULL : strtok_r(NULL, " \t", &save);
        const char* a4  = etk ? NULL : strtok_r(NULL, " \t", &save);   /* kodek varyantı 0|1|2 (teşhis) */
        if (etk) {
            mic_service_set_label(etk_metin);
            R("[cmd] OK: mic etiket '%s'", mic_service_get_label());
        } else if (sub && strcasecmp(sub, "clocks") == 0) {
            esp_err_t e = mic_service_clock_test([](const char* l) { R("%s", l); });
            R("[cmd] %s: mic clocks", e == ESP_OK ? "OK" : esp_err_to_name(e));
        } else if (sub && strcasecmp(sub, "capture") == 0) {
            int sec = a1 ? atoi(a1) : 10, hz = a2 ? atoi(a2) : 1000, ch = a3 ? atoi(a3) : 1;
            mic_service_set_variant(a4 ? atoi(a4) : 0);
            R("[cmd] mic capture basliyor: %d sn, %d Hz, kanal %d", sec, hz, ch);
            esp_err_t e = mic_service_capture(sec, hz, ch, [](const char* l) { R("%s", l); });
            if (e == ESP_OK) R("[cmd] OK: mic capture bitti");
            else R("[cmd] ERR: mic capture %s", esp_err_to_name(e));
        } else if (sub && strcasecmp(sub, "raw") == 0) {
            esp_err_t e = mic_service_raw(a1 ? atoi(a1) : 10, a2 ? atoi(a2) : 3, a3 ? atoi(a3) : 24, a4 ? atoi(a4) : 0, [](const char* l) { R("%s", l); });
            if (e != ESP_OK) R("[cmd] ERR: mic raw %s", esp_err_to_name(e));
        } else if (sub && strcasecmp(sub, "sdrec") == 0) {
            esp_err_t e = mic_service_sdrec(a1 ? atoi(a1) : 10, a2 ? atoi(a2) : 3, a3 ? atoi(a3) : 24, a4 ? atoi(a4) : 0, [](const char* l) { R("%s", l); });
            if (e == ESP_OK) R("[cmd] OK: mic sdrec bitti");
            else R("[cmd] ERR: mic sdrec %s", e == ESP_ERR_NOT_FOUND ? "SD kart yok ya da FAT degil" : esp_err_to_name(e));
        } else if (sub && strcasecmp(sub, "nabiz") == 0) {
            /* mic nabiz [sn] [kanal=3] [bit=24] [varyant=0] [insan|kopek|kedi] [usb] [nosd]
             * Sayısal argümanlar sırayla, sözcükler herhangi bir yerde. sn verilmezse profilin süresi (insan 15, hayvan 30).
             * Ham WAV varsayılan olarak SD'ye yazılır (kart yoksa ölçüm sürer); "nosd" kapatır, "sd" eski sözdizimi (etkisiz). */
            const char* a5 = strtok_r(NULL, " \t", &save);
            const char* a6 = strtok_r(NULL, " \t", &save);
            const char* a7 = strtok_r(NULL, " \t", &save);
            const char* args[7] = { a1, a2, a3, a4, a5, a6, a7 };
            bool sd = true, usb = false; int prof = 0; int num[4] = { 0, 3, 24, 0 }; int ni = 0; const char* bilinmeyen = NULL;
            for (int i = 0; i < 7 && args[i]; i++) {
                int pi = mic_service_profil_bul(args[i]);
                if (pi >= 0) prof = pi;
                else if (strcasecmp(args[i], "sd") == 0) sd = true;
                else if (strcasecmp(args[i], "nosd") == 0) sd = false;
                else if (strcasecmp(args[i], "usb") == 0) usb = true;
                else if ((args[i][0] >= '0' && args[i][0] <= '9') && ni < 4) num[ni++] = atoi(args[i]);
                else bilinmeyen = args[i];
            }
            if (bilinmeyen) { R("[cmd] ERR: mic nabiz: bilinmeyen secenek '%s' (insan|kopek|kedi|usb|nosd)", bilinmeyen); }
            else {
                int sec = num[0] > 0 ? num[0] : mic_service_profil_sure(prof), ch = num[1] > 0 ? num[1] : 3, bits = num[2] == 16 ? 16 : 24, var = num[3];
                R("[cmd] mic nabiz: %d sn dinleniyor (profil %s, kanal %d, %d bit, varyant %d%s%s)...", sec, mic_service_profil_ad(prof), ch, bits, var, sd ? ", SD" : "", usb ? ", USB akisi" : "");
                esp_err_t e = mic_service_nabiz(sec, ch, bits, var, sd, usb, prof, [](const char* l) { R("%s", l); });
                if (e == ESP_OK) R("[cmd] OK: mic nabiz bitti");
                else R("[cmd] ERR: mic nabiz %s", esp_err_to_name(e));
            }
        } else if (sub && strcasecmp(sub, "sdls") == 0) {
            esp_err_t e = mic_service_sd_list([](const char* l) { R("%s", l); });
            R("[cmd] %s: mic sdls", e == ESP_OK ? "OK" : "ERR");
        } else R("[cmd] ERR: mic capture [sn] [hz] [kanal] | mic raw|sdrec [sn] [kanal] [16|24] [varyant] | mic nabiz [sn] [kanal] [bit] [varyant] [insan|kopek|kedi] [usb] [nosd] | mic etiket <metin> | mic sdls | mic clocks");
    }
    else if (strcasecmp(tok, "imu") == 0)        cmd_imu(&save);
    else if (strcasecmp(tok, "activity") == 0) {
        const char* sub = strtok_r(NULL, " \t", &save);
        const char* st  = strtok_r(NULL, " \t", &save);
        if (sub && strcasecmp(sub, "sim") == 0 && st) {
            if      (strcasecmp(st, "off") == 0)  { activity_service_simulate_off(); R("[cmd] OK: activity sim off"); }
            else if (strcasecmp(st, "rest") == 0) { activity_service_simulate(ACT_REST); R("[cmd] OK: activity sim rest"); }
            else if (strcasecmp(st, "walk") == 0) { activity_service_simulate(ACT_WALK); R("[cmd] OK: activity sim walk"); }
            else if (strcasecmp(st, "run") == 0)  { activity_service_simulate(ACT_RUN);  R("[cmd] OK: activity sim run"); }
            else R("[cmd] ERR: activity sim rest|walk|run|off");
        } else R("[cmd] ERR: activity sim rest|walk|run|off");
    }
    else if (strcasecmp(tok, "piezo") == 0) {
        const char* sub = strtok_r(NULL, " \t", &save);
        const char* a1  = strtok_r(NULL, " \t", &save);
        const char* a2  = strtok_r(NULL, " \t", &save);
        const char* a3  = strtok_r(NULL, " \t", &save);
        if (sub && strcasecmp(sub, "capture") == 0) {
            int sec = a1 ? atoi(a1) : 10, hz = a2 ? atoi(a2) : 200;
            int pull = a3 ? (strcasecmp(a3, "pd") == 0 ? -1 : strcasecmp(a3, "pu") == 0 ? 1 : 0) : 0;
            R("[cmd] piezo capture basliyor: %d sn @ %d Hz pull=%s (modul anahtari A olmali)", sec, hz,
              pull < 0 ? "down" : pull > 0 ? "up" : "yok");
            esp_err_t e = vibration_service_capture(sec, hz, [](const char* l) { R("%s", l); }, pull);
            if (e == ESP_OK) R("[cmd] OK: piezo capture bitti, dijital darbe moduna donuldu");
            else R("[cmd] ERR: piezo capture %s%s", esp_err_to_name(e),
                   e == ESP_ERR_INVALID_STATE ? " (pin henuz hazir degil - acilistan ~10 sn sonra tekrar dene)" : "");
        } else R("[cmd] ERR: piezo capture [sn=10] [hz=200] [pd|pu]");
    }
    else if (strcasecmp(tok, "toggle") == 0)     cmd_toggle(strtok_r(NULL, " \t", &save));
    else if (strcasecmp(tok, "wake") == 0) {
        power_service_user_activity(POWER_WAKE_SRC_BTN_TOP);
        R("[cmd] OK: wake");
    }
    else if (strcasecmp(tok, "ayarlar") == 0) {
        /* 2026-12-09 kalıcılık denemesi: kalıcı ayarların dökümü; "ayarlar set <ad> <değer>" (tap, parlak, wifi, konum, sessiz) */
        const char* op = strtok_r(NULL, " \t", &save);
        if (op && strcasecmp(op, "set") == 0) {
            const char* ad = strtok_r(NULL, " \t", &save);
            const char* v  = strtok_r(NULL, " \t", &save);
            if (!ad || !v) { R("[cmd] ERR: ayarlar set tap|parlak|wifi|konum|sessiz <deger>"); return; }
            const int n = atoi(v);
            if (!strcasecmp(ad, "tap")) power_service_set_tap_wake(n != 0);
            else if (!strcasecmp(ad, "parlak")) power_service_set_brightness((uint8_t)n);
            else if (!strcasecmp(ad, "wifi")) wifi_service_set_user_preference(n != 0);
            else if (!strcasecmp(ad, "konum")) location_set_enabled(n != 0);
            else if (!strcasecmp(ad, "sessiz")) notif_prefs_set_silent(n != 0);
            else { R("[cmd] ERR: bilinmeyen ayar %s", ad); return; }
        }
        nvs_handle_t h; uint8_t mod = 0, cev = 0;
        if (nvs_open("launcher", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "mode", &mod); nvs_close(h); }
        if (nvs_open("disp", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "cevrik", &cev); nvs_close(h); }
        loc_status_t ls; location_get_status(&ls);
        R("[cmd] ayarlar: profil %d, ekransure %u, tap %d, parlak %u, menu %u, cevrik %u (su an %d), wifi tercih %d, konum %d, sessiz %d, dnd %d, tus maske %u",
          (int)battery_profile_get(), (unsigned)battery_profile_timeout_s(), (int)power_service_tap_wake(), (unsigned)power_service_get_brightness(),
          (unsigned)mod, (unsigned)cev, (int)co5300_yon_cevrik(), (int)wifi_service_get_user_preference(), (int)ls.enabled,
          (int)notif_prefs_silent(), (int)notif_prefs_dnd_active(), (unsigned)button_handler_get_disabled());
    }
    else if (strcasecmp(tok, "memo") == 0) {
        /* 2026-12-09 sesli not: memo bas | dur | liste | sil <ad> | kanal <1-4> | kazanc <1-64> */
        const char* sub = strtok_r(NULL, " \t", &save);
        const char* v   = strtok_r(NULL, " \t", &save);
        if (sub && strcasecmp(sub, "bas") == 0) { const esp_err_t e = memo_record_start(); R("[cmd] %s: memo bas %s", e == ESP_OK ? "OK" : "ERR", memo_last_error()); }
        else if (sub && strcasecmp(sub, "dur") == 0) { memo_record_stop(); R("[cmd] OK: memo dur (%lu ms)", (unsigned long)memo_record_ms()); }
        else if (sub && strcasecmp(sub, "sil") == 0) { R("[cmd] %s: memo sil %s", memo_delete(v) ? "OK" : "ERR", v ? v : ""); }
        else if (sub && strcasecmp(sub, "dok") == 0 && v) {
            /* teşhis: kaydı USB'ye base64 dök (bilgisayarda dinlemek için; tools yok, betik scratchpad'de) */
            char p[48]; snprintf(p, sizeof p, "/spiffs/%.31s", v);
            FILE* f = fopen(p, "rb");
            if (!f) R("[cmd] ERR: memo dok %s", v);
            else {
                static const char* B = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                uint8_t in[57]; char out[80]; size_t k; unsigned long tot = 0;
                while ((k = fread(in, 1, sizeof in, f)) > 0) {
                    size_t o = 0;
                    for (size_t i = 0; i < k; i += 3) {
                        const uint32_t w = (uint32_t)in[i] << 16 | (i + 1 < k ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < k ? in[i + 2] : 0);
                        out[o++] = B[w >> 18 & 63]; out[o++] = B[w >> 12 & 63];
                        out[o++] = i + 1 < k ? B[w >> 6 & 63] : '='; out[o++] = i + 2 < k ? B[w & 63] : '=';
                    }
                    out[o] = 0; tot += k;
                    R("[memo-b64] %s", out);
                }
                fclose(f);
                R("[cmd] OK: memo dok %s %lu B", v, tot);
            }
        }
        else if (sub && strcasecmp(sub, "kanal") == 0) { if (v) memo_set_channel(atoi(v)); R("[cmd] OK: memo kanal %d", memo_get_channel()); }
        else if (sub && strcasecmp(sub, "kazanc") == 0) { if (v) memo_set_gain(atoi(v)); R("[cmd] OK: memo kazanc %d", memo_get_gain()); }
        else if (sub && strcasecmp(sub, "kalite") == 0) { if (v) memo_set_quality(atoi(v)); R("[cmd] OK: memo kalite %d", memo_get_quality()); }
        else {
            static memo_info_t a[64];
            const int n = memo_list(a, 64);
            R("[cmd] memo: %d kayit, kayitta %d (%lu ms, duzey %d), bos ~%lu sn, kanal %d kazanc %d, hata '%s'", n, (int)memo_recording(),
              (unsigned long)memo_record_ms(), memo_level(), (unsigned long)memo_free_secs(), memo_get_channel(), memo_get_gain(), memo_last_error());
            for (int i = 0; i < n; i++) R("[cmd]   %s %lu sn %lu KB t=%lu", a[i].name, (unsigned long)a[i].secs, (unsigned long)(a[i].bytes / 1024), (unsigned long)a[i].mtime);
        }
    }
    else if (strcasecmp(tok, "disp") == 0) {
        /* disp off [n] : ekran sütun ofsetini oku / ayarla (kalıcı değil; doğru değer platformio.ini'ye yazılır) */
        const char* sub = strtok_r(NULL, " \t", &save);
        const char* v   = strtok_r(NULL, " \t", &save);
        if (sub && strcasecmp(sub, "off") == 0) {
            if (v) { ui_service_lock(); co5300_set_col_offset(atoi(v)); ui_service_unlock(); }
            R("[cmd] OK: disp off %d", co5300_get_col_offset());
        } else if (sub && strcasecmp(sub, "cerceve") == 0) {
            /* hizalama deseni: ekran kenarlarında 4 px çerçeve + kenar adları (teşhis) */
            static lv_obj_t* fr = NULL;
            ui_service_lock();
            if (fr) { lv_obj_delete(fr); fr = NULL; }
            if (!v || atoi(v)) {
                fr = lv_obj_create(lv_layer_top());
                lv_obj_remove_style_all(fr);
                lv_obj_set_size(fr, LV_PCT(100), LV_PCT(100));
                lv_obj_set_style_border_width(fr, 4, 0);
                lv_obj_set_style_border_color(fr, lv_color_make(0xFF, 0x30, 0x30), 0);
                lv_obj_set_style_border_opa(fr, LV_OPA_COVER, 0);
                lv_obj_remove_flag(fr, LV_OBJ_FLAG_CLICKABLE);
                static const struct { const char* t; lv_align_t a; } k[] = {
                    {"UST", LV_ALIGN_TOP_MID}, {"ALT", LV_ALIGN_BOTTOM_MID},
                    {"SOL", LV_ALIGN_LEFT_MID}, {"SAG", LV_ALIGN_RIGHT_MID}, {"+", LV_ALIGN_CENTER} };
                for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
                    lv_obj_t* l = lv_label_create(fr);
                    lv_label_set_text(l, k[i].t);
                    lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
                    lv_obj_set_style_text_color(l, lv_color_make(0xFF, 0xD0, 0x30), 0);
                    lv_obj_align(l, k[i].a, 0, 0);
                }
            }
            ui_service_unlock();
            R("[cmd] OK: disp cerceve %d", fr ? 1 : 0);
        } else if (sub && strcasecmp(sub, "roff") == 0) {
            if (v) { ui_service_lock(); co5300_set_row_offset(atoi(v)); ui_service_unlock(); }
            R("[cmd] OK: disp roff %d", co5300_get_row_offset());
        } else if (sub && strcasecmp(sub, "yon") == 0) {
            /* 2026-12-08: disp yon 0|1 — Ayarlar > Rotate Screen (yongada; kalıcı değil) */
            if (v) { ui_service_lock(); co5300_yon_cevir(atoi(v) != 0); ui_service_unlock(); }
            R("[cmd] OK: disp yon %d (ofset %d)", (int)co5300_yon_cevrik(), co5300_get_col_offset());
        } else if (sub && strcasecmp(sub, "rot") == 0) {
            if (v) { ui_service_lock(); co5300_set_rotate180(atoi(v) != 0); ui_service_unlock(); }
            R("[cmd] OK: disp rot %d", (int)co5300_get_rotate180());
        } else if (sub && strcasecmp(sub, "pin") == 0) {
            /* 2026-12-09 teşhis: ekran veri pinini (GPIO4..7) SPI'den ayırıp sabit seviyeye çek; konnektörde voltaj ölçmek
             * için. Ekran bu sırada bozulur; bitince `reboot`. Kullanım: disp pin 5 1 */
            char* a2 = strtok_r(NULL, " \t", &save);
            const int g = v ? atoi(v) : -1, lv = a2 ? atoi(a2) : 1;
            if (g < 4 || g > 7) { R("[cmd] ERR: disp pin <4..7> <0|1>"); }
            else {
                esp_rom_gpio_connect_out_signal((uint32_t)g, SIG_GPIO_OUT_IDX, false, false);
                gpio_set_direction((gpio_num_t)g, GPIO_MODE_OUTPUT);
                gpio_set_level((gpio_num_t)g, lv ? 1 : 0);
                R("[cmd] OK: GPIO%d = %d (olc; bitince reboot)", g, lv ? 1 : 0);
            }
        } else if (sub && strcasecmp(sub, "hat") == 0) {
            /* 2026-12-09 teşhis: QSPI veri hattı testi. Her baytın yalnız Dk hattından giden iki biti (k ve k+4) 1, kalanı 0:
             * tüm ekran bu desenle doldurulur. Dk kopuksa ekran simsiyah kalır. "disp hat 4" = tümü beyaz (0xFF). */
            static uint8_t desen;
            const int k = v ? atoi(v) : 0;
            desen = (k >= 0 && k <= 3) ? (uint8_t)(0x11u << k) : 0xFF;
            ui_service_lock();
            /* k = 9: beş dikey şerit (bellek sütun sırasıyla D0, D1, D2, D3, beyaz); kopuk hattın şeridi siyah */
            const esp_err_t e = k == 9
                ? co5300_push_rows([](uint8_t* d, int y, int n, void*) {
                      (void)y;
                      for (int r = 0; r < n; r++) for (int x = 0; x < 410; x++) {
                          const int s = x * 5 / 410;
                          const uint8_t p = s < 4 ? (uint8_t)(0x11u << s) : 0xFF;
                          d[(size_t)r * 820 + 2 * x] = p; d[(size_t)r * 820 + 2 * x + 1] = p;
                      }
                  }, NULL)
                : co5300_push_rows([](uint8_t* d, int y, int n, void*) { (void)y; memset(d, desen, (size_t)n * 410 * 2); }, NULL);
            ui_service_unlock();
            R("[cmd] %s: disp hat %d (desen 0x%02X)", e == ESP_OK ? "OK" : "ERR", k, desen);
        } else if (sub && strcasecmp(sub, "tekhat") == 0) {
            /* 2026-12-09: kalıcı tek hat kipi (NVS disp/tekhat); açılışta co5300_init okur. Anında da uygulanır. */
            if (v) {
                const bool on = atoi(v) != 0;
                nvs_handle_t h;
                if (nvs_open("disp", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "tekhat", on ? 1 : 0); nvs_commit(h); nvs_close(h); }
                ui_service_lock(); co5300_set_quad(!on); ui_service_unlock();
            }
            nvs_handle_t h; uint8_t th = 0;
            if (nvs_open("disp", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "tekhat", &th); nvs_close(h); }
            R("[cmd] OK: disp tekhat %d (kalici), su an quad %d", (int)th, (int)co5300_get_quad());
        } else if (sub && strcasecmp(sub, "esd") == 0) {
            char b[200]; co5300_esd_durum(b, sizeof b); R("[cmd] %s", b);
        } else if (sub && strcasecmp(sub, "quad") == 0) {
            if (v) { ui_service_lock(); co5300_set_quad(atoi(v) != 0); ui_service_unlock(); }
            R("[cmd] OK: disp quad %d", (int)co5300_get_quad());
        } else if (sub && strcasecmp(sub, "hiza") == 0) {
            if (v) ui_service_set_round_align(atoi(v));
            R("[cmd] OK: disp hiza %d", ui_service_get_round_align());
        } else if (sub && strcasecmp(sub, "kismi") == 0) {
            extern bool g_wf_partial;
            if (v) g_wf_partial = atoi(v) != 0;
            R("[cmd] OK: disp kismi %d (kadran saniye ibresi kismi cizim)", (int)g_wf_partial);
        } else if (sub && strcasecmp(sub, "hz") == 0) {
            if (v) { ui_service_lock(); co5300_set_pclk_mhz(atoi(v)); ui_service_unlock(); }
            R("[cmd] OK: disp hz %d MHz", co5300_get_pclk_mhz());
        } else if (sub && strcasecmp(sub, "reg") == 0 && v) {
            /* disp reg <komut hex> [veri hex ...] : panele ham komut (ör. disp reg 36 02) */
            uint8_t d[8]; size_t n = 0; const char* t;
            while (n < sizeof(d) && (t = strtok_r(NULL, " \t", &save)) != NULL) d[n++] = (uint8_t)strtol(t, NULL, 16);
            uint8_t c = (uint8_t)strtol(v, NULL, 16);
            ui_service_lock(); esp_err_t e = co5300_raw_cmd(c, n ? d : NULL, n); ui_service_unlock();
            R("[cmd] %s: disp reg %02X (%u bayt)", e == ESP_OK ? "OK" : "ERR", c, (unsigned)n);
        } else R("[cmd] ERR: disp off [0..70, cift] | disp rot [0|1] | disp quad [0|1] | disp reg <hex> [hex..]");
    }
#ifdef CONFIG_PM_PROFILING
    else if (strcasecmp(tok, "pm") == 0) {
        /* güç kipleri: hafif uykuda / 40 MHz / 240 MHz geçen süre ve kilitler (açılıştan beri) */
        esp_pm_dump_locks(stdout);
        fflush(stdout);
        R("[cmd] OK: pm");
    }
#endif
    else if (strcasecmp(tok, "ekransure") == 0) {
        /* 2026-12-08: ekransure [sn] — Ayarlar > Battery > Screen Timeout (0 = profil); gün tahmini ile */
        const char* v = strtok_r(NULL, " \t", &save);
        if (v) battery_profile_set_timeout_s((uint16_t)atoi(v));
        R("[cmd] OK: ekran acik %lu sn (ayar %u), profil %d ~%.2f gun", (unsigned long)(battery_profile_effective_off_ms() / 1000),
          (unsigned)battery_profile_timeout_s(), (int)battery_profile_get(), (double)battery_profile_full_days(battery_profile_get()));
    }
    else if (strcasecmp(tok, "menu") == 0) {
        /* 2026-12-08: menu kip 0|1 — Ayarlar > App View (0 Petek, 1 Liste); menü bir sonraki önde oluşta uygular */
        const char* a = strtok_r(NULL, " \t", &save);
        const char* v = strtok_r(NULL, " \t", &save);
        if (a && v && strcasecmp(a, "kip") == 0) {
            nvs_handle_t h;
            if (nvs_open("launcher", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "mode", atoi(v) ? 1 : 0); nvs_commit(h); nvs_close(h); }
            R("[cmd] OK: menu kip %d", atoi(v) ? 1 : 0);
        } else R("[cmd] ERR: menu kip 0|1");
    }
    else if (strcasecmp(tok, "te") == 0) {
        /* 2026-12-08: panel TE (tearing effect) hattı GPIO13 (şema LCD_TE). 250 ms sıkı yoklama: yükselen kenar
         * sayısı → frekans, ortalama darbe genişliği. Ekran açık olmalı. */
        const gpio_num_t te = GPIO_NUM_13;
        gpio_set_direction(te, GPIO_MODE_INPUT);
        gpio_set_pull_mode(te, GPIO_FLOATING);
        int kenar = 0, son = gpio_get_level(te);
        int64_t yuksek_us = 0, yuksek_t0 = 0, ilk = 0, sonk = 0;
        const int64_t t0 = esp_timer_get_time(), bit = t0 + 250000;
        int64_t now;
        while ((now = esp_timer_get_time()) < bit) {
            const int l = gpio_get_level(te);
            if (l && !son) { kenar++; yuksek_t0 = now; if (!ilk) ilk = now; sonk = now; }
            else if (!l && son && yuksek_t0) yuksek_us += now - yuksek_t0;
            son = l;
        }
        const float hz = kenar > 1 ? (float)(kenar - 1) * 1e6f / (float)(sonk - ilk) : 0.0f;
        R("[cmd] te: %d kenar / 250 ms, %.2f Hz, darbe ort %lld us", kenar, hz, kenar ? yuksek_us / kenar : 0LL);
        gpio_set_pull_mode(te, GPIO_PULLUP_ONLY);   esp_rom_delay_us(200); const int lu = gpio_get_level(te);
        gpio_set_pull_mode(te, GPIO_PULLDOWN_ONLY); esp_rom_delay_us(200); const int ld = gpio_get_level(te);
        gpio_set_pull_mode(te, GPIO_FLOATING);
        R("[cmd] te: seviye bos=%d pullup=%d pulldown=%d (1/0 = hat surulmuyor, kopuk)", son, lu, ld);
    }
    else if (strcasecmp(tok, "komp") == 0) {
        const char* a = strtok_r(NULL, " \t", &save);
        if (a && strcasecmp(a, "kapat") == 0) { ui_service_lock(); kompozitor_etkin(false); ui_service_unlock(); R("[cmd] OK: kompozitor kapali (her sey LVGL)"); }
        else if (a && strcasecmp(a, "ac") == 0) { ui_service_lock(); kompozitor_etkin(true); ui_service_unlock(); R("[cmd] OK: kompozitor acik"); }
        else kompozitor_olc([](const char* l) { R("%s", l); });
    }
    else if (strcasecmp(tok, "prof") == 0) {
        /* 2026-12-07 UI profilleyici: ekran (uygulama / kadran / geçiş) başına kare süresi, açılıştan beri.
         * `prof sifirla`: yazdırıp sıfırlar (A/B ölçümünde her senaryodan önce). */
        const char* a = strtok_r(NULL, " \t", &save);
        const bool reset = a && (strcasecmp(a, "sifirla") == 0 || strcasecmp(a, "reset") == 0);
        ui_service_prof_dump([](const char* l, void*) { R("%s", l); }, NULL, reset);
        R("[cmd] OK: prof");
    }
    else if (strcasecmp(tok, "race") == 0) {
        extern volatile int g_race_stage;
        extern volatile int g_ui_stage;
        extern volatile uint32_t g_flush_in, g_flush_out, g_flush_done;
        R("[cmd] race stage=%d ui stage=%d flush in=%lu out=%lu dma_bitti=%lu", g_race_stage, g_ui_stage,
          (unsigned long)g_flush_in, (unsigned long)g_flush_out, (unsigned long)g_flush_done);
    }
#if defined(NAR_SLEEP_LOG) && NAR_SLEEP_LOG
    else if (strcasecmp(tok, "uyku") == 0) {
        /* uyku durum | uyku dok [saat=12] | uyku sil | uyku ornek on|off
         * dok çıktısı CSV: t,dang_0.5deg,enmo_mg,still_blok,steps,temp_C,flags (bayraklar: 16 USB, 32 ekran, 64 eksik)
         * 2026-12-06: `uyku ornek` ayrı bir dalda bu dalı gölgeliyordu (uyku durum / dok hiç çalışmıyordu) → birleştirildi. */
        const char* a = strtok_r(NULL, " \t", &save);
        if (a && strcasecmp(a, "ornek") == 0) {
            const char* a2 = strtok_r(NULL, " \t", &save);
            if (a2) { sleep_summary_demo(strcasecmp(a2, "on") == 0); R("[cmd] OK: uyku ornek %s", a2); }
            else R("[cmd] ERR: uyku ornek on|off");
        } else
        if (a && strcasecmp(a, "dok") == 0) {
            const char* h = strtok_r(NULL, " \t", &save);
            uint32_t hours = h ? (uint32_t)atoi(h) : 12;
            R("[uyku] t,dang,enmo,still,steps,temp,flags");
            sleep_log_foreach(hours, [](const sleep_epoch_t* e, void*) -> bool {
                R("[uyku] %lu,%u,%u,%u,%u,%d,%u", (unsigned long)e->t, e->dang, e->enmo, e->still & SLEEP_STILL_MASK,
                  e->steps, e->temp, e->still & 0xF0);
                vTaskDelay(1);   /* seri tampon boşalsın */
                return true;
            }, NULL);
            R("[cmd] OK: uyku dok %lu saat", (unsigned long)hours);
        } else if (a && strcasecmp(a, "sil") == 0) {
            sleep_log_erase();
            R("[cmd] OK: uyku kaydi silindi");
        } else {
            static char b[200]; sleep_log_status(b, sizeof b);
            R("[cmd] %s", b);
        }
    }
#endif
#if defined(CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS) && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    else if (strcasecmp(tok, "gorev") == 0) {
        /* gorev [sn=5]: görev başına işlemci kullanımı (iki anlık görüntünün farkı; %100 = bir çekirdek). */
        const char* a = strtok_r(NULL, " \t", &save);
        if (a && strcasecmp(a, "log") == 0) {
            power_service_busy_log([](const char* l) { R("[cmd] %s", l); });
            return;
        }
        int sec = a ? atoi(a) : 5; if (sec < 1) sec = 1; if (sec > 30) sec = 30;
        static TaskStatus_t t0[40], t1[40];
        uint32_t r0 = 0, r1 = 0;
        UBaseType_t n0 = uxTaskGetSystemState(t0, 40, &r0);
        vTaskDelay(pdMS_TO_TICKS(sec * 1000));
        UBaseType_t n1 = uxTaskGetSystemState(t1, 40, &r1);
        uint32_t dt = r1 - r0; if (!dt) dt = 1;
        for (UBaseType_t i = 0; i < n1; i++) {
            uint32_t prev = 0;
            for (UBaseType_t j = 0; j < n0; j++) if (t0[j].xHandle == t1[i].xHandle) { prev = t0[j].ulRunTimeCounter; break; }
            uint32_t d = t1[i].ulRunTimeCounter - prev;
            unsigned pct10 = (unsigned)((uint64_t)d * 1000 / dt);
            if (pct10 >= 5) R("[gorev] %-16s %3u.%u%% oncelik %u", t1[i].pcTaskName, pct10 / 10, pct10 % 10, (unsigned)t1[i].uxCurrentPriority);
        }
        R("[cmd] OK: gorev %d sn", sec);
    }
#endif
    else if (strcasecmp(tok, "olay") == 0) {
        /* olay [n=40] [atla=0]: kalıcı olay günlüğü, en yeniden eskiye; atla ile daha eskiler (2026-12-06: 500 sınırı
         * yüzünden uzun testin başı okunamıyordu → sayfalama: `olay 500 500`, `olay 500 1000` ...) */
        const char* a = strtok_r(NULL, " \t", &save);
        const char* sk = strtok_r(NULL, " \t", &save);
        int n = a ? atoi(a) : 40; if (n < 1) n = 1; if (n > 500) n = 500;
        int skip = sk ? atoi(sk) : 0; if (skip < 0) skip = 0;
        R("[cmd] olay gunlugu: %u kayit (atla %d)", (unsigned)evlog_count(), skip);
        for (int k = n - 1; k >= 0; k--) {
            ev_rec_t e; if (!evlog_get((size_t)(k + skip), &e)) continue;
            char ts[24];
            if (e.t & 0x80000000u) snprintf(ts, sizeof ts, "+%lus(acilis)", (unsigned long)(e.t & 0x7FFFFFFF));
            else { time_t tt = (time_t)e.t; struct tm tm; localtime_r(&tt, &tm);
                   snprintf(ts, sizeof ts, "%02d.%02d %02d:%02d:%02d", tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min, tm.tm_sec); }
            R("[olay] %s %-14s a=%u b=%u", ts, evlog_name(e.code), e.a, e.b);
            if (k % 32 == 0) vTaskDelay(1);
        }
        R("[cmd] OK: olay");
    }
    else if (strcasecmp(tok, "dusme") == 0) {
        /* dusme sim [ornek]: APEX serbest düşüş olayı taklit edilir (varsayılan 20 örnek ≈ 78 cm). Saat masada
         * hareketsizken → 8 sn sonra uyarı; elde sallanırken → "belirgin hareket" iptali. */
        const char* a = strtok_r(NULL, " \t", &save);
#if defined(NAR_SLEEP_LOG) && NAR_SLEEP_LOG
        if (a && strcasecmp(a, "log") == 0) {
            /* dusme log: çarpma adayları (düşme v2 adım 1) */
            size_t n = fall_capture_count();
            R("[cmd] carpma adaylari: %u", (unsigned)n);
            for (size_t i = 0; i < n; i++) {
                fallcap_hdr_t h;
                if (!fall_capture_get(i, &h, NULL, 0)) continue;
                time_t tt = (time_t)h.t; struct tm tm; localtime_r(&tt, &tm);
                R("[cmd] %u: %02d.%02d %02d:%02d:%02d tepe %u mg, serbest dusus %u, v1 uyari %u", (unsigned)i,
                  tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min, tm.tm_sec, h.peak_mg, h.ff, h.v1_alert);
            }
            return;
        }
        if (a && strcasecmp(a, "dok") == 0) {
            /* dusme dok <i>: adayın ham ivmesi CSV (mg), 25 Hz, ilk 75 örnek çarpma öncesi */
            const char* ns = strtok_r(NULL, " \t", &save);
            static int16_t smp[FALLCAP_N][3]; fallcap_hdr_t h;
            if (!ns || !fall_capture_get((size_t)atoi(ns), &h, smp, FALLCAP_N)) { R("[cmd] ERR: dusme dok <i>"); return; }
            R("[dusme] i,x_mg,y_mg,z_mg");
            for (int i = 0; i < h.n; i++) {
                R("[dusme] %d,%d,%d,%d", i, smp[i][0] * 1000 / 4096, smp[i][1] * 1000 / 4096, smp[i][2] * 1000 / 4096);
                if (i % 32 == 31) vTaskDelay(1);
            }
            R("[cmd] OK: dusme dok %s (%u ornek)", ns, h.n);
            return;
        }
        if (a && strcasecmp(a, "sil") == 0) { fall_capture_erase(); R("[cmd] OK: carpma adaylari silindi"); return; }
#endif
        if (a && strcasecmp(a, "sim") == 0) {
            const char* n = strtok_r(NULL, " \t", &save);
            uint32_t v = n ? (uint32_t)atoi(n) : 20;
            event_bus_publish(EVENT_IMU_FREEFALL, v);
            R("[cmd] OK: dusme sim %lu ornek", (unsigned long)v);
        } else {
            R("[cmd] dusme: toplam %lu, son ~%lu cm | dusme sim [ornek]", (unsigned long)fall_service_count(),
              (unsigned long)fall_service_last_cm());
        }
    }
    else if (strcasecmp(tok, "notiftest") == 0) {
        /* notiftest <metin> — arayüz denemesi için sahte WhatsApp bildirimi (2026-12-06; emoji / tasarım kontrolü) */
        static uint32_t s_test_uid = 0x7FFF0000u;
        static notification_entry_t e; memset(&e, 0, sizeof e);   /* yığında değil (cmd_svc yığını dar; taşma yaşandı) */
        e.uid = s_test_uid++; e.category = NOTIF_CAT_SOCIAL;
        snprintf(e.app_id, sizeof e.app_id, "net.whatsapp.WhatsApp");
        snprintf(e.title, sizeof e.title, "Test");
        const char* m = save; while (m && (*m == ' ' || *m == '\t')) m++;
        snprintf(e.message, sizeof e.message, "%s", (m && *m) ? m : "Merhaba \xF0\x9F\x98\x80 \xE2\x9D\xA4 \xF0\x9F\x91\x8D \xF0\x9F\x8E\x89");
        e.received_us = esp_timer_get_time(); e.date = time(NULL); e.alert = true;
        notification_store_add(&e, false);
        R("[cmd] OK: notiftest uid=%lu", (unsigned long)e.uid);
    }
    else if (strcasecmp(tok, "tus") == 0) {
        /* 2026-12-07: tus ust|alt [uzun] — tuş olayı benzetimi (watchOS 10+ eşlemesi testi: üst kısa = kontrol merkezi) */
        const char* w = strtok_r(NULL, " \t", &save);
        const char* l = w ? strtok_r(NULL, " \t", &save) : NULL;
        if (w && strcasecmp(w, "durum") == 0) {
            int a1 = 1, b1 = 1, na = 0, nb = 0;
            for (int i = 0; i < 50; i++) { int x, y; button_handler_levels(&x, &y); na += !button_handler_is_held(PIN_BTN_TOP) ? 0 : 1; nb += button_handler_is_held(PIN_BTN_BOTTOM) ? 1 : 0; (void)x; (void)y; vTaskDelay(pdMS_TO_TICKS(10)); if (!i) { a1 = x; b1 = y; } }
            R("[cmd] tus durum: ust GPIO%d=%d (500 ms'de %d/50 basili), alt GPIO%d=%d (%d/50 basili), kapali maske %u, ters maske %u",
              PIN_BTN_TOP, a1, na, PIN_BTN_BOTTOM, b1, nb, (unsigned)button_handler_get_disabled(), (unsigned)button_handler_get_inverted());
            return;
        }
        if (w && strcasecmp(w, "ters") == 0) {
            if (l) button_handler_set_inverted((uint8_t)atoi(l));
            R("[cmd] OK: tus ters maske %u (1 ust, 2 alt; basili seviye 1)", (unsigned)button_handler_get_inverted());
            return;
        }
        if (w && strcasecmp(w, "kapat") == 0) {
            if (l) button_handler_set_disabled((uint8_t)atoi(l));
            R("[cmd] OK: tus kapat maske %u (1 ust, 2 alt, 3 ikisi, 0 hicbiri)", (unsigned)button_handler_get_disabled());
            return;
        }
        if (!w || (strcasecmp(w, "ust") && strcasecmp(w, "alt"))) { R("[cmd] ERR: tus ust|alt [uzun]"); return; }
        event_bus_publish(strcasecmp(w, "ust") == 0 ? EVENT_BTN_TOP : EVENT_BTN_BOTTOM, (l && !strcasecmp(l, "uzun")) ? 1 : 0);
        R("[cmd] OK: tus %s%s", w, (l && !strcasecmp(l, "uzun")) ? " uzun" : "");
    }
    else if (strcasecmp(tok, "bildirim") == 0) {
        /* 2026-12-07: Apple bildirim aç/kapa ayarları (notif_prefs): durum + sessiz / rahatsiz / uyku / gizlilik /
         * gosterge / dokun on|off, uygulama <paket|no> izin|merkez|kapali. Deneme: notiftest. */
        notif_prefs_cmd(save, [](const char* l) { R("%s", l); });
    }
    else if (strcasecmp(tok, "notif") == 0) {
        /* notif: ANCS durumu + depodaki bildirimler (uid, zaman, eski/bant bayrakları, başlık) */
        static char b[200];
        ancs_service_debug(b, sizeof b);
        R("[cmd] %s", b);
        size_t n = notification_store_count();
        time_t now = time(NULL);
        for (size_t i = 0; i < n; i++) {
            const notification_entry_t* e = notification_store_at(i);
            if (!e) continue;
            R("[cmd] %u uid=%lu %lld sn once eski=%d bant=%d sessiz=%d app=%s \"%s\"", (unsigned)i,
              (unsigned long)e->uid, (long long)(e->date ? now - e->date : -1), e->pre_existing, e->alert,
              e->is_silent, e->app_id, e->title);
        }
        R("[cmd] OK: notif (%u)", (unsigned)n);
    }
#ifdef CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
    else if (strcasecmp(tok, "crash") == 0) {
        /* crash [sil]: flash'taki son çökme dökümünün özeti (görev, PC, geri iz). Adresleri çözmek için:
         * xtensa-esp32s3-elf-addr2line -pfiaC -e .pio/build/nar_esp32s3_saat/firmware.elf <adresler> */
        const char* a = strtok_r(NULL, " \t", &save);
        if (a && strcasecmp(a, "sil") == 0) { R("[cmd] %s: crash sil", esp_err_to_name(esp_core_dump_image_erase())); }
        else if (a && strcasecmp(a, "test") == 0) { R("[cmd] crash test: bilerek cokuluyor"); vTaskDelay(pdMS_TO_TICKS(200)); abort(); }
        else if (esp_core_dump_image_check() != ESP_OK) { R("[cmd] crash: kayitli cokme yok"); }
        else {
            static esp_core_dump_summary_t sm;
            if (esp_core_dump_get_summary(&sm) != ESP_OK) { R("[cmd] crash: ozet okunamadi"); }
            else {
                char bt[200]; int w = 0;
                for (uint32_t i = 0; i < sm.exc_bt_info.depth && i < 16 && w < (int)sizeof bt - 12; i++)
                    w += snprintf(bt + w, sizeof bt - w, " 0x%08lx", (unsigned long)sm.exc_bt_info.bt[i]);
                R("[cmd] crash: gorev=%s pc=0x%08lx neden=%lu adres=0x%08lx%s", sm.exc_task, (unsigned long)sm.exc_pc,
                  (unsigned long)sm.ex_info.exc_cause, (unsigned long)sm.ex_info.exc_vaddr,
                  sm.exc_bt_info.corrupted ? " (geri iz bozuk)" : "");
                R("[cmd] crash bt:%s", bt);
            }
        }
    }
#endif
    else if (strcasecmp(tok, "weather") == 0) {
        /* weather set <wmo> <sicaklik> <max> <min> <nem> <ruzgar_kmh> <yon> <uv> <gunduz 0|1> <sehir...>
         * eşlik uygulaması Bluetooth ile yollar (2026-12-05) */
        const char* sub = strtok_r(NULL, " \t", &save);
        if (sub && strcasecmp(sub, "ext") == 0) {   /* weather ext <yağış%> <bulut%> (2026-12-06) */
            const char* a = strtok_r(NULL, " \t", &save);
            const char* b = strtok_r(NULL, " \t", &save);
            if (a && b) { weather_service_set_extra(atoi(a), atoi(b)); R("[cmd] OK: weather ext"); }
            else R("[cmd] ERR: weather ext <yagis%%> <bulut%%>");
            return;
        }
        const char* f[9]; int n = 0;
        while (sub && strcasecmp(sub, "set") == 0 && n < 9 && (f[n] = strtok_r(NULL, " \t", &save)) != NULL) n++;
        const char* city = (n == 9) ? strtok_r(NULL, "", &save) : NULL;
        if (n == 9) {
            weather_service_set_from_phone(city ? city : "", atoi(f[0]), (float)atof(f[1]), (float)atof(f[2]),
                                           (float)atof(f[3]), atoi(f[4]), (float)atof(f[5]), atoi(f[6]),
                                           (float)atof(f[7]), atoi(f[8]) != 0);
            R("[cmd] OK: weather set");
        } else R("[cmd] ERR: weather set <wmo> <C> <max> <min> <nem> <kmh> <yon> <uv> <gunduz> <sehir>");
    }
    else if (strcasecmp(tok, "btlog") == 0) {
        char b[300]; ble_service_disc_log(b, sizeof b);
        R("[cmd] %s (uptime %lus)", b, (unsigned long)(esp_timer_get_time() / 1000000));
    }
    else if (strcasecmp(tok, "pil") == 0) {
        /* pil            : anlık + son USB'siz dilim
         * pil profil [n] : pil profili (0 Performans, 1 Dengeli, 2 Uzun, 3 Maksimum); n verilirse uygula */
        const char* a = strtok_r(NULL, " \t", &save);
#if defined(NAR_LIGHT_SLEEP)
        if (a && strcasecmp(a, "profil") == 0) {
            const char* n = strtok_r(NULL, " \t", &save);
            if (n && *n >= '0' && *n < '0' + BP_COUNT) battery_profile_set((bat_profile_t)(*n - '0'));
            for (int i = 0; i < BP_COUNT; i++) {
                const bat_profile_cfg_t* c = battery_profile_cfg((bat_profile_t)i);
                R("[cmd] %c %d %-10s karartma %lu kapanma %lu parlaklik %u BLE %u ms/%u dokunmatik-uyku %d bilek %d "
                  "-> ~%.2f mA ~%.1f gun", i == (int)battery_profile_get() ? '*' : ' ', i, c->name,
                  (unsigned long)c->dim_ms, (unsigned long)c->off_ms, c->brightness, c->ble_itvl_ms, c->ble_latency,
                  c->touch_sleep, c->wrist_raise, (double)battery_profile_avg_ma((bat_profile_t)i),
                  (double)battery_profile_full_days((bat_profile_t)i));
            }
        } else
#endif
        {
            (void)a;
            static char b[420]; power_service_battery_log(b, sizeof b);
            R("[cmd] %s", b);
        }
    }
    else if (strcasecmp(tok, "reboot") == 0) {
        R("[cmd] OK: rebooting...");
        vTaskDelay(pdMS_TO_TICKS(200));   /* yanıt kanaldan çıksın */
        esp_restart();
    }
    else R("[cmd] ERR: unknown command '%s' (help)", tok);
}

static char s_last_result[160] = "-";
void command_service_set_result(const char* text)
{
    if (!text) { strlcpy(s_last_result, "-", sizeof s_last_result); return; }
    strlcpy(s_last_result, text, sizeof s_last_result);
}
const char* command_service_get_result(void) { return s_last_result; }

void command_service_exec_ex(char* line, cmd_reply_fn_t reply, void* ctx)
{
    if (!line) return;
    if (!s_exec_mutex) s_exec_mutex = xSemaphoreCreateMutex();
    if (s_exec_mutex) xSemaphoreTake(s_exec_mutex, portMAX_DELAY);

    s_reply     = reply;
    s_reply_ctx = ctx;
    exec_locked(line);
    s_reply     = NULL;
    s_reply_ctx = NULL;

    if (s_exec_mutex) xSemaphoreGive(s_exec_mutex);
}

void command_service_exec(char* line)
{
    command_service_exec_ex(line, serial_reply, NULL);
}

/* ── UART okuyucu görevi ────────────────────────────────────────────────── */
static void command_task(void* arg)
{
    (void)arg;
    static char line[CMD_LINE_MAX];
    size_t pos = 0;

    for (;;) {
        uint8_t ch;
#ifdef CMD_USE_USB_JTAG
        int r = usb_serial_jtag_read_bytes(&ch, 1, portMAX_DELAY);
#else
        int r = uart_read_bytes(CMD_UART, &ch, 1, portMAX_DELAY);
#endif
        if (r <= 0) continue;

        if (ch == '\n' || ch == '\r') {
            if (pos > 0) {
                line[pos] = '\0';
                command_service_exec(line);
                pos = 0;
            }
        } else if (pos < CMD_LINE_MAX - 1) {
            line[pos++] = (char)ch;
        } else {
            pos = 0;   /* taşan satırı at */
            printf("[cmd] ERR: line too long\n");
        }
    }
}

esp_err_t command_service_init(void)
{
    if (!s_exec_mutex) s_exec_mutex = xSemaphoreCreateMutex();

    /* RX icin surucu kur — TX buffer 0: log/printf yolu degismez.
     * Konsol UART'ı boot'ta zaten konfigure (115200); yeniden ayarlamiyoruz. */
#ifdef CMD_USE_USB_JTAG
    usb_serial_jtag_driver_config_t jcfg = { .tx_buffer_size = 4096, .rx_buffer_size = 512 };   /* mic raw: 144 kB/s */
    esp_err_t err = usb_serial_jtag_driver_install(&jcfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "usb_serial_jtag_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }
    /* 2026-12-07: sürücü kurulunca stdout / ESP_LOG da sürücüden geçsin (FIFO'ya tek yazıcı). Eskiden konsol VFS'i
     * FIFO'ya doğrudan (sürücüsüz) yazarken mikrofon ham akışı ve sürücü de yazıyordu; iki yazıcı FIFO'da yarışıyordu
     * ve log yazan görev (UI dahil) FIFO boşalana kadar meşgul bekleyebiliyordu. Sürücü yolunda yazma halka
     * tampona gider; host okumuyorsa en çok bir kez 50 ms beklenir, sonra karakter atılır (IDF davranışı). */
    usb_serial_jtag_vfs_use_driver();
#else
    esp_err_t err = uart_driver_install(CMD_UART, 512, 0, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "uart_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }
#endif

    BaseType_t r = xTaskCreatePinnedToCore(
        command_task, "cmd_svc",
        8192 /* 2026-11-09: SD'ye WAV yazımı (FATFS) + nabız analizi bu görevde; 4 KB dardı */, NULL, 3, NULL, 1 /* Core 1 — UI'yi bloklamaz */);
    if (r != pdPASS) {
        ESP_LOGE(TAG, "task spawn failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "init OK (USB serial, satır tabanlı; 'help' yazın)");
    return ESP_OK;
}

