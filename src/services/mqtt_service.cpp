/**
 * @file mqtt_service.cpp
 * @brief Bkz. mqtt_service.h ve docs/mqtt-plani.md (2026-12-07, 2. sürüm konu düzeni).
 *
 * Yöntem: ESP-IDF esp-mqtt (MQTT 3.1.1, OASIS 2014). Bütün abonelikler QoS 1 (RabbitMQ 3.12 MQTT eklentisinde QoS 0 abonelik
 * `resources_missing` ile reddediliyor, plan §7).
 *  - İmza seti (`tesis/<t>/imzalar`, saklı, ≤ 20 KB) mqtt görevinde PSRAM tampona parça parça birleştirilir; yönetici
 *    görevinde işlenir: sürüm NVS'tekinden büyükse önce sette olmayan yerler silinir (tam liste kararı, plan §8),
 *    sonra her satır location_place_import(). Konum taraması sürüyorsa (meşgul) 2 sn sonra baştan denenir
 *    (import aynı adın üzerine yazdığı için tekrar zararsız). JSON elle ayrıştırılır: cJSON her ≤ 1 KB dizgeyi iç
 *    RAM'e ayırırdı (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024).
 *  - `komut` beyaz listesi USB komut yoluna verilir (command_service_exec_ex); çıkan satırlar `cevap` konusuna QoS 0.
 *  - `konum` saklı, oda değişince + 60 sn'de bir (plan §8 karar 2). `durum` saklı, bağlanınca; son vasiyet çevrimdışı.
 * Güç: kapalıyken hiçbir görev yok, Wi-Fi'a dokunulmaz. Açıkken Wi-Fi bağlı kalır (plan §6, ölçülecek).
 */
#include "mqtt_service.h"
#include "konum_demo.h"
#include "mqtt_config.h"
#include "command_service.h"
#include "location_service.h"
#include "activity_service.h"
#include "wifi_service.h"
#include "../core/os_config.h"
#include "../drivers/power/axp2101_driver.h"

#include <mqtt_client.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char* TAG = "Mqtt";

#define MQ_NS              "mqtt"
#define MQ_DEF_PREFIX      "corezzle"
#define MQ_DEF_TESIS       "ofis1"
#define MQ_KEEPALIVE_S     60
#define MQ_HB_MS           60000       /* "hâlâ buradayım" (plan §8 karar 2) */
#define MQ_WIFI_RETRY_MS   30000       /* Wi-Fi'a bağlanamazsa yeniden deneme (ilk aralık; aşağıda giderek uzar) */
/* 2026-12-10 pil testi (27:8c, 2,33 sa, ~15,4 mA, ekran %5 açık): konum KAPALI ve kayıtlı ağ menzilde değilken MQTT her
 * 30 sn'de 15 sn Wi-Fi'a bağlanmayı denedi; Wi-Fi güç kilidi zamanın %13'ü (854 kez) → ~12 mA ek. Kontrol Merkezi /
 * Ayarlar Wi-Fi'ı "kapalı" gösterdi (bağlı değil). Düzeltme: (1) MQTT yalnız konum servisi AÇIK ve Wi-Fi tercihi açıkken
 * çalışır; değilse istemciyi kapatır, radyoya dokunmaz. (2) Bağlanamayınca aralık 30 sn → 2 → 5 → 15 dk. */
static const int32_t k_mq_geri_ms[] = { 30000, 120000, 300000, 900000 };
#define MQ_SET_RETRY_MS    2000        /* konum taraması sürüyorsa imza seti yeniden denemesi */
#define MQ_MIN_FREE        (24 * 1024) /* istemci başlarken gereken boş iç RAM (plan §5) */
#define MQ_LINE_MAX        768         /* command_service CMD_LINE_MAX ile aynı */
#define MQ_SET_MAX         (20 * 1024) /* imza seti en büyük boyut (20 oda × ~760 B + JSON) */
#define MQ_SET_LINES       40          /* bir sette okunan en çok satır (fazlası hata sayılır) */
#define MQ_TOPIC_MAX       128

static volatile bool             s_on = false;
static volatile bool             s_restart = false;
static volatile bool             s_connected = false;
static volatile bool             s_hb_due = false;
volatile bool                    s_har_user_off = false;   /* konum hareket off (yalnız bu açılış) */     /* bağlanınca hemen bir `konum` */
static volatile bool             s_durum_due = false;
static TaskHandle_t              s_task = NULL;
static esp_mqtt_client_handle_t  s_client = NULL;
static SemaphoreHandle_t         s_mx = NULL;          /* s_client (başka görevlerden yayın) + s_pend */
static uint32_t                  s_rx = 0, s_tx = 0, s_conn_n = 0;
static uint32_t                  s_ram_min = 0xFFFFFFFF;
static char                      s_err[72] = "";
static char                      s_server[136] = "";
static char                      s_device[24] = "";
static char                      s_tesis[24] = "";
static long                      s_isurum = 0;         /* son yüklenen imza seti sürümü (NVS "isurum") */
static char                      s_prev[LOC_NAME_MAX + 1] = "";  /* olay: önceki oda */
static bool                      s_prev_set = false;

static char s_t_imzalar[MQ_TOPIC_MAX], s_t_komut[MQ_TOPIC_MAX], s_t_cevap[MQ_TOPIC_MAX];
static char s_t_konum[MQ_TOPIC_MAX], s_t_olay[MQ_TOPIC_MAX], s_t_durum[MQ_TOPIC_MAX], s_t_tarama[MQ_TOPIC_MAX], s_t_hareket[MQ_TOPIC_MAX];

/* imza seti: mqtt görevi birleştirir (s_asm), tamamlanınca s_pend'e verir; yönetici görevi işler */
static char*   s_asm = NULL;
static int     s_asm_total = 0;
static uint8_t s_rx_kind = 0;         /* 0 yok/atla, 1 imzalar, 2 komut */
static char*   s_pend = NULL;
static int64_t s_set_retry_at = 0;

static void lock(void)   { if (s_mx) xSemaphoreTake(s_mx, portMAX_DELAY); }
static void unlock(void) { if (s_mx) xSemaphoreGive(s_mx); }
static void set_err(const char* e) { snprintf(s_err, sizeof s_err, "%s", e ? e : ""); }
static uint32_t free_int(void) { return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/* ── NVS ───────────────────────────────────────────────────────────────────────────────────────────────────── */
static uint8_t nvs_u8(const char* k)
{
    nvs_handle_t h; uint8_t v = 0;
    if (nvs_open(MQ_NS, NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, k, &v); nvs_close(h); }
    return v;
}
static void nvs_put_u8(const char* k, uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open(MQ_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, k, v); nvs_commit(h); nvs_close(h);
}
static long nvs_isurum(void)
{
    nvs_handle_t h; int32_t v = 0;
    if (nvs_open(MQ_NS, NVS_READONLY, &h) == ESP_OK) { nvs_get_i32(h, "isurum", &v); nvs_close(h); }
    return v;
}
static void nvs_put_isurum(long v)
{
    nvs_handle_t h;
    if (nvs_open(MQ_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "isurum", (int32_t)v); nvs_commit(h); nvs_close(h);
}

static bool tesis_valid(const char* s)
{
    if (!s || !*s || strlen(s) > 23) return false;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-') return false;
    return true;
}

void mqtt_service_get_tesis(char* out, size_t n)
{
    nvs_handle_t h; char v[24] = ""; size_t len = sizeof v;
    if (nvs_open(MQ_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, "tesis", v, &len) != ESP_OK) v[0] = 0;
        nvs_close(h);
    }
    snprintf(out, n, "%s", tesis_valid(v) ? v : MQ_DEF_TESIS);
}

bool mqtt_service_set_tesis(const char* name)
{
    if (!tesis_valid(name)) return false;
    nvs_handle_t h;
    if (nvs_open(MQ_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    const bool ok = nvs_set_str(h, "tesis", name) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

/* ── JSON yardımcıları ───────────────────────────────────────────────────────────────────────────────────── */
static void json_str(char* out, size_t n, const char* s)   /* tırnak / ters bölü / denetim karakteri kaçışı */
{
    size_t o = 0;
    for (; s && *s && o + 3 < n; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c >= 0x20) out[o++] = (char)c;
    }
    out[o] = 0;
}

static const char* skip_ws(const char* p) { while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++; return p; }

static const char* find_key(const char* s, const char* key)   /* "key" : → ':' sonrası */
{
    char pat[24]; snprintf(pat, sizeof pat, "\"%s\"", key);
    for (const char* p = strstr(s, pat); p; p = strstr(p + 1, pat)) {
        const char* q = skip_ws(p + strlen(pat));
        if (*q == ':') return skip_ws(q + 1);
    }
    return NULL;
}

/* "yerler" dizisinin dizgelerini sırayla verir. Döner: dizi okunabildiyse satır sayısı, biçim hatasında -1.
 * Uzun satır (> MQ_LINE_MAX) `*uzun`'a sayılır, cb'ye verilmez. */
typedef bool (*line_cb_t)(const char* line, void* ctx);   /* false → dur */
static int for_each_line(const char* buf, line_cb_t cb, void* ctx, int* uzun)
{
    static char line[MQ_LINE_MAX + 1];   /* yalnız yönetici görevi */
    const char* p = find_key(buf, "yerler");
    if (!p || *p != '[') return -1;
    p++;
    int n = 0;
    for (;;) {
        p = skip_ws(p);
        if (*p == ',') { p++; continue; }
        if (*p == ']') return n;
        if (*p != '"') return -1;
        p++;
        size_t o = 0; bool too_long = false;
        while (*p && *p != '"') {
            char c = *p++;
            if (c == '\\' && *p) { c = *p++; if (c == 'n' || c == 'r' || c == 't') c = ' '; }
            if (o < MQ_LINE_MAX) line[o++] = c; else too_long = true;
        }
        if (*p != '"') return -1;
        p++;
        line[o] = 0;
        if (too_long) { if (uzun) (*uzun)++; continue; }
        n++;
        if (cb && !cb(line, ctx)) return n;
    }
}

/* ── yayınlar (s_client geçerliyken) ─────────────────────────────────────────────────────────────────────── */
static int pil_pct(void)
{
    axp2101_bat_status_t b = {};
    return axp2101_get_bat_status(&b) == ESP_OK && b.bat_present ? (int)b.percent : -1;
}

static void pub(const char* topic, const char* msg, int qos, bool retain)
{
    if (s_client && s_connected && esp_mqtt_client_enqueue(s_client, topic, msg, 0, qos, retain ? 1 : 0, true) >= 0) s_tx++;
}

static void publish_durum(void)
{
    loc_status_t st; location_get_status(&st);
    wifi_ap_record_t ap = {};
    const int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? (int)ap.rssi : 0;
    const int pil = pil_pct();
    char ps[8]; if (pil >= 0) snprintf(ps, sizeof ps, "%d", pil); else snprintf(ps, sizeof ps, "null");
    char m[256];
    snprintf(m, sizeof m,
             "{\"cevrimici\":true,\"surum\":\"%d.%d.%d\",\"imza_surum\":%ld,\"yer\":%d,\"konum\":%s,\"pil\":%s,"
             "\"rssi\":%d,\"ic_ram\":%lu}",
             OS_VERSION_MAJOR, OS_VERSION_MINOR, OS_VERSION_PATCH, s_isurum, location_place_count(),
             st.enabled ? "true" : "false", ps, rssi, (unsigned long)free_int());
    pub(s_t_durum, m, 1, true);
}

/* {"t":unix,"oda":"Salon"|null,"guven":0.82,"pil":74|null,"adim":1234}  (geliştirici belgesi §3b) */
static void publish_konum(int place, const char* name, float conf)
{
    char oda[LOC_NAME_MAX * 2 + 4], ps[8], m[192];
    if (place >= 0 && name && name[0]) { char e[LOC_NAME_MAX * 2 + 1]; json_str(e, sizeof e, name); snprintf(oda, sizeof oda, "\"%s\"", e); }
    else snprintf(oda, sizeof oda, "null");
    const int pil = pil_pct();
    if (pil >= 0) snprintf(ps, sizeof ps, "%d", pil); else snprintf(ps, sizeof ps, "null");
    uint32_t steps = 0, am = 0; activity_service_today(&steps, &am);
    if (conf < 0) conf = 0;
    if (conf > 1) conf = 1;
    snprintf(m, sizeof m, "{\"t\":%lu,\"oda\":%s,\"guven\":%.2f,\"pil\":%s,\"adim\":%lu}",
             (unsigned long)time(NULL), oda, (double)conf, ps, (unsigned long)steps);
    pub(s_t_konum, m, 1, true);
}

static void publish_heartbeat(void)
{
    loc_status_t st; location_get_status(&st);
    char nm[LOC_NAME_MAX + 1] = "";
    const int r = st.enabled ? st.room : -1;
    if (r >= 0) location_place_name(r, nm, sizeof nm);
    publish_konum(r, nm, r >= 0 ? st.room_conf : 0.0f);
}

/* 2026-12-07 kablosuz takip: ham Wi-Fi taraması ("[demo] KT <ms> - <n> bssid:dBm:kanal …", USB'deki satırın aynısı)
 * <önek>/saat/<cihaz>/tarama konusuna, QoS 0, saklanmaz. Konum Planlayıcı konumu plandan (eşleşmiş cihazlar, duvarlar)
 * kendisi hesaplar; oda imzası gerekmez. Tarama zaten yapılıyor: ek maliyet yalnız ileti (~0,5-1 KB). */
void mqtt_service_publish_scan(const char* line)
{
    if (!s_on || !s_connected || !line || !line[0]) return;
    lock();
    pub(s_t_tarama, line, 0, false);
    unlock();
}

/* Olay (JSON nesnesi, "t" eklenir) → <önek>/saat/<cihaz>/olay, QoS 1. Düşme / SOS (fall_service). */
void mqtt_service_publish_event(const char* tur, const char* extra_json)
{
    if (!s_on || !s_connected || !tur) return;
    char m[192];
    snprintf(m, sizeof m, "{\"t\":%lu,\"tur\":\"%s\"%s%s}", (unsigned long)time(NULL), tur,
             extra_json && extra_json[0] ? "," : "", extra_json ? extra_json : "");
    lock();
    pub(s_t_olay, m, 1, false);
    unlock();
}

void mqtt_service_publish_motion(const char* lines)
{
    if (!s_on || !s_connected || !lines || !lines[0]) return;
    lock();
    pub(s_t_hareket, lines, 0, false);
    unlock();
}

void mqtt_service_publish_room(int place, const char* name, float conf)
{
    if (!s_on || !s_connected) return;
    char oda[LOC_NAME_MAX * 2 + 4], onc[LOC_NAME_MAX * 2 + 4], e[LOC_NAME_MAX * 2 + 1], m[192];
    if (place >= 0 && name) { json_str(e, sizeof e, name); snprintf(oda, sizeof oda, "\"%s\"", e); }
    else snprintf(oda, sizeof oda, "null");
    if (s_prev_set && s_prev[0]) { json_str(e, sizeof e, s_prev); snprintf(onc, sizeof onc, "\"%s\"", e); }
    else snprintf(onc, sizeof onc, "null");
    snprintf(m, sizeof m, "{\"t\":%lu,\"tur\":\"oda\",\"oda\":%s,\"onceki\":%s}", (unsigned long)time(NULL), oda, onc);
    lock();
    /* enqueue: engellemez (çağıran konum görevi); iletiler mqtt görevinden gider */
    publish_konum(place, name, conf);
    pub(s_t_olay, m, 1, false);
    unlock();
    snprintf(s_prev, sizeof s_prev, "%s", place >= 0 && name ? name : "");
    s_prev_set = true;
}

/* ── gelen iletiler (mqtt görevi) ──────────────────────────────────────────────────────────────────────────── */
static void reply_cb(const char* line, void* ctx)
{
    (void)ctx;
    if (!s_client || !line) return;
    if (esp_mqtt_client_publish(s_client, s_t_cevap, line, 0, 0, 0) >= 0) s_tx++;
}
static void cevap(const char* line) { reply_cb(line, NULL); }

static bool topic_is(const esp_mqtt_event_t* e, const char* t)
{
    const size_t n = strlen(t);
    return e->topic && e->topic_len == (int)n && memcmp(e->topic, t, n) == 0;
}

static void on_komut(const esp_mqtt_event_t* e)
{
    int n = e->data_len;
    while (n > 0 && (e->data[n - 1] == '\n' || e->data[n - 1] == '\r' || e->data[n - 1] == ' ')) n--;
    char v[64];
    if (n <= 0 || n >= (int)sizeof v) { cevap("[cmd] ERR: bilinmeyen komut (disa | yerler | durum | konum ayar … | konum hareket on|off)"); return; }
    memcpy(v, e->data, (size_t)n); v[n] = 0;
    static char line[72];
    /* 2026-12-07: kablosuz takipte uzaktan ayar — yalnız konum ayarı ve hareket gönderimi (Wi-Fi / sunucu ayarı değil) */
    if (!strncasecmp(v, "konum ayar ", 11) || !strncasecmp(v, "konum hareket ", 14)) {
        for (char* c = v; *c; c++) if (*c == ';' || *c == '\n' || *c == '\r') { cevap("[cmd] ERR: gecersiz karakter"); return; }
        snprintf(line, sizeof line, "%s", v);
    }
    else if (!strcasecmp(v, "disa")) snprintf(line, sizeof line, "konum disa");
    else if (!strcasecmp(v, "yerler")) snprintf(line, sizeof line, "konum yerler");
    else if (!strcasecmp(v, "durum")) { s_durum_due = true; s_hb_due = true; cevap("[cmd] OK: durum"); return; }
    else { cevap("[cmd] ERR: bilinmeyen komut (disa | yerler | durum)"); return; }
    command_service_exec_ex(line, reply_cb, NULL);
}

static void on_data(const esp_mqtt_event_t* e)
{
    if (e->current_data_offset == 0) {
        s_rx++;
        if (topic_is(e, s_t_imzalar)) {
            s_rx_kind = 1;
            free(s_asm); s_asm = NULL;
            if (e->total_data_len > MQ_SET_MAX) {
                char b[64]; snprintf(b, sizeof b, "imza seti cok buyuk (%d B)", e->total_data_len);
                set_err(b); printf("[mqtt] HATA %s\n", b); s_rx_kind = 0; return;
            }
            s_asm = (char*)heap_caps_malloc((size_t)e->total_data_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!s_asm) { set_err("imza seti icin bellek yok"); s_rx_kind = 0; return; }
            s_asm_total = e->total_data_len;
        } else if (topic_is(e, s_t_komut)) {
            s_rx_kind = 2;
        } else {
            s_rx_kind = 0;
        }
    }
    if (s_rx_kind == 1 && s_asm) {
        if (e->current_data_offset + e->data_len > s_asm_total) { free(s_asm); s_asm = NULL; s_rx_kind = 0; return; }
        memcpy(s_asm + e->current_data_offset, e->data, (size_t)e->data_len);
        if (e->current_data_offset + e->data_len == s_asm_total) {
            s_asm[s_asm_total] = 0;
            lock(); free(s_pend); s_pend = s_asm; unlock();   /* daha yenisi geldiyse eskisi atılır */
            s_asm = NULL; s_rx_kind = 0; s_set_retry_at = 0;
            printf("[mqtt] imza seti alindi (%d B)\n", s_asm_total);
        }
    } else if (s_rx_kind == 2) {
        if (e->current_data_offset == 0 && e->data_len == e->total_data_len) on_komut(e);
        else if (e->current_data_offset == 0) cevap("[cmd] ERR: komut cok uzun");
        s_rx_kind = 0;
    }
}

static void mq_event(void* arg, esp_event_base_t base, int32_t id, void* data)
{
    (void)arg; (void)base;
    esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true; s_conn_n++; set_err("");
        esp_mqtt_client_subscribe_single(s_client, s_t_imzalar, 1);
        esp_mqtt_client_subscribe_single(s_client, s_t_komut, 1);
        s_durum_due = true; s_hb_due = true;
        /* 2026-12-07 kullanıcı kararı: adım + yön hiçbir modda kapanmaz → MQTT bağlıyken hep gönderilir
         * (dururken jiroskop kapalı duruş kipi, konum_demo.cpp). `konum hareket off` yalnız bu açılış için. */
        if (!s_har_user_off) konum_hareket_start();
        printf("[mqtt] BAGLANDI %s cihaz %s tesis %s\n", s_server, s_device, s_tesis);
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (s_connected) printf("[mqtt] KOPTU\n");
        s_connected = false;
        free(s_asm); s_asm = NULL; s_rx_kind = 0;   /* yarım kalan set atılır; saklı ileti bağlanınca yeniden gelir */
        break;
    case MQTT_EVENT_DATA:
        on_data(e);
        break;
    case MQTT_EVENT_ERROR:
        if (e && e->error_handle) {
            const esp_mqtt_error_codes_t* h = e->error_handle;
            char b[72];
            if (h->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED)
                snprintf(b, sizeof b, "sunucu reddetti (kod %d%s)", (int)h->connect_return_code,
                         h->connect_return_code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED ? ": kullanici/parola" : "");
            else if (h->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT)
                snprintf(b, sizeof b, "baglanti hatasi (errno %d)", h->esp_transport_sock_errno);
            else snprintf(b, sizeof b, "hata tur %d", (int)h->error_type);
            set_err(b);
            printf("[mqtt] HATA %s\n", b);
        }
        break;
    default:
        break;
    }
    const uint32_t fr = free_int();
    if (fr < s_ram_min) s_ram_min = fr;
}

/* ── imza seti işleme (yönetici görevi) ────────────────────────────────────────────────────────────────────── */
static char s_names[MQ_SET_LINES][LOC_NAME_MAX + 1];
static int  s_nnames = 0;

static bool collect_name(const char* line, void* ctx)
{
    (void)ctx;
    if (s_nnames >= MQ_SET_LINES) return false;
    const char* b = strchr(line, '|');
    size_t n = b ? (size_t)(b - line) : 0;
    if (n == 0 || n > LOC_NAME_MAX) return true;   /* biçim hatası: import aşamasında sayılır */
    memcpy(s_names[s_nnames], line, n); s_names[s_nnames][n] = 0;
    s_nnames++;
    return true;
}

typedef struct { int ok, hata, mesgul, i; } imp_t;
static bool import_line(const char* line, void* ctx)
{
    imp_t* r = (imp_t*)ctx;
    if (r->i++ >= MQ_SET_LINES) { r->hata++; return true; }
    const int x = location_place_import(line);
    if (x == -3) { r->mesgul = 1; return false; }
    if (x < 0) r->hata++; else r->ok++;
    return true;
}

static void olay_imza(long surum, int ok, int hata, int silinen, const char* not_)
{
    char m[192];
    snprintf(m, sizeof m, "{\"t\":%lu,\"tur\":\"imza\",\"surum\":%ld,\"yuklenen\":%d,\"hata\":%d,\"silinen\":%d%s%s%s}",
             (unsigned long)time(NULL), surum, ok, hata, silinen,
             not_ ? ",\"not\":\"" : "", not_ ? not_ : "", not_ ? "\"" : "");
    lock(); pub(s_t_olay, m, 1, false); unlock();
}

static void requeue(char* buf)
{
    lock();
    if (!s_pend) s_pend = buf; else free(buf);   /* bu arada daha yenisi geldiyse o işlenir */
    unlock();
    s_set_retry_at = now_ms() + MQ_SET_RETRY_MS;
}

static void process_set(void)
{
    if (s_set_retry_at && now_ms() < s_set_retry_at) return;
    lock(); char* buf = s_pend; s_pend = NULL; unlock();
    if (!buf) return;
    s_set_retry_at = 0;

    const char* sp = find_key(buf, "surum");
    char* endp = NULL;
    const long surum = sp ? strtol(sp, &endp, 10) : 0;
    if (!sp || endp == sp) { printf("[mqtt] imza seti: surum yok, atlandi\n"); olay_imza(0, 0, 0, 0, "bicim hatasi: surum yok"); free(buf); return; }
    if (surum <= s_isurum) { printf("[mqtt] imza seti surum %ld (yuklu %ld) -> degisiklik yok\n", surum, s_isurum); free(buf); return; }

    /* 1) setteki adlar */
    s_nnames = 0; int uzun = 0;
    const int nline = for_each_line(buf, collect_name, NULL, &uzun);
    if (nline < 0) { printf("[mqtt] imza seti surum %ld: bicim hatasi\n", surum); olay_imza(surum, 0, 0, 0, "bicim hatasi: yerler"); free(buf); return; }

    /* 2) sette olmayan yerleri sil (tam liste; önce silmek: dolu saatte yeni yerler sığsın) */
    int silinen = 0;
    for (int i = location_place_count() - 1; i >= 0; i--) {
        char nm[LOC_NAME_MAX + 1];
        if (!location_place_name(i, nm, sizeof nm)) continue;
        bool keep = false;
        for (int k = 0; k < s_nnames && !keep; k++) keep = strcmp(nm, s_names[k]) == 0;
        if (keep) continue;
        if (!location_place_delete(i)) { printf("[mqtt] imza seti: konum mesgul, 2 sn sonra\n"); requeue(buf); return; }
        silinen++;
    }

    /* 3) satırları yükle */
    imp_t r = {};
    for_each_line(buf, import_line, &r, NULL);
    if (r.mesgul) { printf("[mqtt] imza seti: konum taramasi suruyor, 2 sn sonra\n"); requeue(buf); return; }
    r.hata += uzun;

    s_isurum = surum; nvs_put_isurum(surum);
    printf("[mqtt] imza seti surum %ld yuklendi: %d yer, %d hata, %d silindi\n", surum, r.ok, r.hata, silinen);
    olay_imza(surum, r.ok, r.hata, silinen, NULL);
    s_durum_due = true;
    free(buf);
}

/* ── istemci yaşam döngüsü (yalnız yönetici görevinden) ───────────────────────────────────────────────────── */
static bool client_start(void)
{
    mqtt_cfg_t c;
    if (!mqtt_config_get(&c)) { set_err("sunucu yok (konum sunucu kod ...)"); return false; }
    if (c.tls) { set_err("mqtts bu surumde yok (plan 5); mqtt:// kullanin"); return false; }
    const uint32_t fr = free_int();
    if (fr < MQ_MIN_FREE) { char b[64]; snprintf(b, sizeof b, "ic RAM yetersiz (%lu B)", (unsigned long)fr); set_err(b); return false; }

    const char* on = c.prefix[0] ? c.prefix : MQ_DEF_PREFIX;
    mqtt_service_get_tesis(s_tesis, sizeof s_tesis);
    snprintf(s_device, sizeof s_device, "%s", c.device);
    snprintf(s_server, sizeof s_server, "mqtt://%s:%u/%s", c.host, (unsigned)c.port, on);
    snprintf(s_t_imzalar, sizeof s_t_imzalar, "%s/tesis/%s/imzalar", on, s_tesis);
    snprintf(s_t_komut,   sizeof s_t_komut,   "%s/saat/%s/komut", on, c.device);
    snprintf(s_t_cevap,   sizeof s_t_cevap,   "%s/saat/%s/cevap", on, c.device);
    snprintf(s_t_konum,   sizeof s_t_konum,   "%s/saat/%s/konum", on, c.device);
    snprintf(s_t_tarama,  sizeof s_t_tarama,  "%s/saat/%s/tarama", on, c.device);
    snprintf(s_t_hareket, sizeof s_t_hareket, "%s/saat/%s/hareket", on, c.device);
    snprintf(s_t_olay,    sizeof s_t_olay,    "%s/saat/%s/olay",  on, c.device);
    snprintf(s_t_durum,   sizeof s_t_durum,   "%s/saat/%s/durum", on, c.device);

    static const char lwt[] = "{\"cevrimici\":false}";
    esp_mqtt_client_config_t k = {};
    k.broker.address.hostname = c.host;
    k.broker.address.port = c.port;
    k.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;
    k.credentials.client_id = c.device;
    if (c.user[0]) k.credentials.username = c.user;
    if (c.pass[0]) k.credentials.authentication.password = c.pass;
    k.session.keepalive = MQ_KEEPALIVE_S;
    k.session.last_will.topic = s_t_durum;
    k.session.last_will.msg = lwt;
    k.session.last_will.msg_len = (int)strlen(lwt);
    k.session.last_will.qos = 1;
    k.session.last_will.retain = 1;
    k.network.reconnect_timeout_ms = 10000;
    k.network.timeout_ms = 10000;
    k.buffer.size = 2048;          /* büyük imza seti 2 KB'lık parçalarla gelir, PSRAM'de birleştirilir */
    k.buffer.out_size = 1100;
    k.task.stack_size = 7 * 1024;  /* komut yolu (konum disa) bu görevde çalışır */
    k.task.priority = 5;

    esp_mqtt_client_handle_t cl = esp_mqtt_client_init(&k);   /* dizgeleri kopyalar */
    memset(&c, 0, sizeof c);                                   /* parola yığında kalmasın */
    if (!cl) { set_err("istemci olusturulamadi"); return false; }
    esp_mqtt_client_register_event(cl, MQTT_EVENT_ANY, mq_event, NULL);
    lock(); s_client = cl; unlock();
    if (esp_mqtt_client_start(cl) != ESP_OK) {
        lock(); s_client = NULL; unlock();
        esp_mqtt_client_destroy(cl);
        set_err("istemci baslatilamadi");
        return false;
    }
    printf("[mqtt] baslatildi %s cihaz %s tesis %s (ic RAM bos %lu -> %lu B)\n", s_server, s_device, s_tesis,
           (unsigned long)fr, (unsigned long)free_int());
    return true;
}

static void client_stop(void)
{
    lock();
    esp_mqtt_client_handle_t cl = s_client;
    s_client = NULL;
    unlock();
    if (!cl) return;
    esp_mqtt_client_stop(cl);
    esp_mqtt_client_destroy(cl);
    s_connected = false;
    free(s_asm); s_asm = NULL; s_rx_kind = 0;
    printf("[mqtt] durduruldu\n");
}

static void manager_task(void* arg)
{
    (void)arg;
    int64_t last_wifi_try = -MQ_WIFI_RETRY_MS, last_hb = 0, last_start_fail = -MQ_WIFI_RETRY_MS;
    int geri = 0;   /* art arda başarısız Wi-Fi denemesi (aralık k_mq_geri_ms[geri]) */
    while (s_on) {
        const int64_t now = now_ms();
        if (s_restart) { s_restart = false; client_stop(); last_start_fail = -MQ_WIFI_RETRY_MS; geri = 0; last_wifi_try = -MQ_WIFI_RETRY_MS; }
        if (!location_enabled() || !wifi_service_get_user_preference()) {
            /* konum kapalı ya da Wi-Fi kullanıcıca kapalı: MQTT beklemede, radyoya dokunulmaz */
            if (s_client) client_stop();
            set_err(!location_enabled() ? "beklemede: konum kapali" : "beklemede: Wi-Fi kapali");
            geri = 0; last_wifi_try = -MQ_WIFI_RETRY_MS;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        if (!wifi_service_is_connected()) {
            const int32_t aralik = k_mq_geri_ms[geri];
            if (now - last_wifi_try >= aralik) {
                last_wifi_try = now;
                set_err("wifi baglaniyor");
                const esp_err_t e = wifi_service_connect(15000);
                if (e == ESP_ERR_INVALID_ARG) set_err("kayitli Wi-Fi yok (set wifi ssid \"ag\" \"sifre\")");
                else if (e != ESP_OK) {
                    if (geri < (int)(sizeof k_mq_geri_ms / sizeof k_mq_geri_ms[0]) - 1) geri++;
                    static char m[48]; snprintf(m, sizeof m, "wifi baglanamadi (%ld sn sonra yeniden)", (long)(k_mq_geri_ms[geri] / 1000));
                    set_err(m);
                } else { set_err(""); geri = 0; }
            }
        } else if (!s_client) {
            if (now - last_start_fail >= MQ_WIFI_RETRY_MS && !client_start()) last_start_fail = now;
        } else if (s_connected) {
            if (s_durum_due) { s_durum_due = false; lock(); publish_durum(); unlock(); }
            if (s_hb_due || now - last_hb >= MQ_HB_MS) { s_hb_due = false; last_hb = now; lock(); publish_heartbeat(); unlock(); }
            process_set();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    client_stop();
    lock(); free(s_pend); s_pend = NULL; unlock();
    s_task = NULL;
    vTaskDelete(NULL);
}

static void start_task(void)
{
    if (s_task) return;
    /* 6 KB: Wi-Fi bağlanma + imza işleme (location_place_import / delete NVS yazımı) */
    if (xTaskCreate(manager_task, "mqtt_yon", 6144, NULL, 3, &s_task) != pdPASS) {
        s_task = NULL; set_err("gorev acilamadi");
    }
}

/* ── genel ─────────────────────────────────────────────────────────────────────────────────────────────────── */
void mqtt_service_init(void)
{
    if (!s_mx) s_mx = xSemaphoreCreateMutex();
    s_isurum = nvs_isurum();
    s_on = nvs_u8("on") != 0;
    if (s_on) { ESP_LOGI(TAG, "acik (NVS) -> baslatiliyor"); start_task(); }
}

void mqtt_service_set_enabled(bool on)
{
    if (!s_mx) s_mx = xSemaphoreCreateMutex();
    nvs_put_u8("on", on ? 1 : 0);
    if (on && !s_on) { s_on = true; set_err(""); s_isurum = nvs_isurum(); start_task(); }
    else if (!on) s_on = false;   /* görev döngüden çıkar, istemciyi kapatır */
}

bool mqtt_service_enabled(void) { return s_on; }
bool mqtt_service_connected(void) { return s_connected; }
void mqtt_service_reconnect(void) { if (s_on) { s_isurum = nvs_isurum(); s_restart = true; } }

void mqtt_service_status_line(char* out, size_t n)
{
    char sm[160]; mqtt_config_summary(sm, sizeof sm);
    char ts[24]; mqtt_service_get_tesis(ts, sizeof ts);
    snprintf(out, n, "%s | sunucu %s | tesis %s | cihaz %s | wifi %s | mqtt %s | baglanti %lu | gelen %lu giden %lu | "
             "imza surum %ld | ic RAM bos %lu (en az %lu) B%s%s",
             s_on ? "acik" : "kapali", sm, ts, s_device[0] ? s_device : "-",
             wifi_service_is_connected() ? "bagli" : "yok", s_connected ? "bagli" : "yok",
             (unsigned long)s_conn_n, (unsigned long)s_rx, (unsigned long)s_tx, s_isurum, (unsigned long)free_int(),
             (unsigned long)(s_ram_min == 0xFFFFFFFF ? free_int() : s_ram_min), s_err[0] ? " | " : "", s_err);
}
