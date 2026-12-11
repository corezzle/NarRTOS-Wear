/**
 * @file card_paste_service.cpp
 * @brief Telefondan kartvizit linki yapıştırma. Bkz. card_paste_service.h.
 */
#include "card_paste_service.h"
#include "wifi_service.h"

#include <esp_event.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <stdio.h>
#include <string.h>

static const char* TAG = "CardPaste";

#include "../apps/card/card_app.h"
#include "face_upload_service.h"
#include "mqtt_config.h"
#include "memo_service.h"
#include <esp_heap_caps.h>
#include <stdlib.h>

static httpd_handle_t     s_http = NULL;
static TaskHandle_t       s_dns = NULL;
static volatile bool      s_run = false, s_done = false;
static esp_timer_handle_t s_tmo = NULL;
static char               s_ssid[24], s_pass[12];
static char               s_ssid_hint[33] = "";   /* Wi-Fi formunda hazır ağ adı (Ayarlar'dan) */

static const char k_page[] =
    "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>NAR Watch</title><style>body{font-family:-apple-system,sans-serif;margin:20px;background:#000;color:#fff}"
    ".c{background:#1c1c1e;border-radius:18px;padding:16px;margin-bottom:16px}h2{margin:0 0 6px}p{color:#aaa;margin:4px 0 10px}"
    "input{width:100%;font-size:17px;padding:12px;border-radius:12px;border:0;box-sizing:border-box;margin-top:6px}"
    "button,a.b{display:block;text-align:center;text-decoration:none;margin-top:12px;width:100%;font-size:17px;padding:13px;"
    "border-radius:14px;border:0;background:#30d158;color:#000;box-sizing:border-box}a.b{background:#0a84ff;color:#fff}</style></head>"
    "<body><h1>NAR Watch</h1>"
    "<div class=c><h2>Card link</h2><p>Paste the link you copied.</p><form method=post action=/set>"
    "<input name=u type=url placeholder='https://' required><button type=submit>Save to watch</button></form></div>"
    "<div class=c><h2>Photos</h2><p>Pick photos from your library (up to 12). They are resized on the phone.</p>"
    "<a class=b href=/photos>Choose photos</a></div>"
    "<div class=c><h2>Voice memos</h2><p>Listen to or save recordings from the watch.</p><a class=b href=/memos>Open recordings</a></div>"
    "<div class=c><h2>Internet</h2><p>Wi-Fi or iPhone Personal Hotspot. The watch connects only when a feature needs it."
    "</p><form method=post action=/net><input name=s placeholder='Network name' required autocapitalize=off";
/* 2026-12-07: Ayarlar > Wi-Fi şifre ekranından açılınca seçili ağ adı burada hazır gelir (value='...') */
static const char k_page_b[] =
    "><input name=p type=password placeholder='Password'><button type=submit>Save Wi-Fi</button></form></div>"
    "<div class=c><h2>Server (MQTT)</h2><p>Paste the setup code from your admin, or fill in the fields.</p>"
    "<form method=post action=/mqtt><input name=k placeholder='mqtts://user:pass@server:8883/prefix' autocapitalize=off autocorrect=off>"
    "<input name=h placeholder='Server' autocapitalize=off autocorrect=off><input name=o type=number placeholder='Port (8883)'>"
    "<label style='display:block;margin-top:8px'><input type=checkbox name=t checked style='width:auto'> TLS</label>"
    "<input name=u placeholder='Username' autocapitalize=off autocorrect=off><input name=p type=password placeholder='Password'>"
    "<input name=x placeholder='Topic prefix' autocapitalize=off autocorrect=off>"
    "<textarea name=c rows=3 placeholder='CA certificate, PEM (optional)' style='width:100%;font-size:13px;margin-top:6px;border-radius:12px;box-sizing:border-box'></textarea>"
    "<button type=submit>Save server</button></form></div>"
    "<p>When you are done, tap Done on the watch.</p></body></html>";
static const char k_ok[] =
    "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'></head>"
    "<body style='font-family:-apple-system,sans-serif;margin:24px;background:#000;color:#fff'>"
    "<h2>Saved &#10003;</h2><p style='color:#aaa'>Sent to the watch.</p><p><a style='color:#0a84ff' href=/>Back</a></p></body></html>";

static esp_err_t get_any(httpd_req_t* r)
{
    httpd_resp_set_type(r, "text/html");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_send_chunk(r, k_page, sizeof k_page - 1);
    if (s_ssid_hint[0]) {   /* HTML kaçışlı value='…' ve şifre kutusuna odak */
        char v[24 + 6 * 32 + 16]; size_t o = 0;
        o += (size_t)snprintf(v + o, sizeof v - o, " value='");
        for (const char* c = s_ssid_hint; *c && o + 7 < sizeof v; c++) {
            switch (*c) {
            case '\'': o += (size_t)snprintf(v + o, sizeof v - o, "&#39;"); break;
            case '"':  o += (size_t)snprintf(v + o, sizeof v - o, "&quot;"); break;
            case '<':  o += (size_t)snprintf(v + o, sizeof v - o, "&lt;"); break;
            case '>':  o += (size_t)snprintf(v + o, sizeof v - o, "&gt;"); break;
            case '&':  o += (size_t)snprintf(v + o, sizeof v - o, "&amp;"); break;
            default:   v[o++] = *c; v[o] = 0;
            }
        }
        snprintf(v + o, sizeof v - o, "'");
        httpd_resp_send_chunk(r, v, HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_send_chunk(r, k_page_b, sizeof k_page_b - 1);
    return httpd_resp_send_chunk(r, NULL, 0);
}

static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }


/* x-www-form-urlencoded alanını çöz */
static bool form_get(const char* body, const char* key, char* out, size_t n)
{
    const size_t kl = strlen(key);
    for (const char* p = body; p && *p; ) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1; size_t o = 0;
            for (; *p && *p != '&' && o + 1 < n; p++) {
                if (*p == '+') out[o++] = ' ';
                else if (*p == '%' && hexv(p[1]) >= 0 && hexv(p[2]) >= 0) { out[o++] = (char)(hexv(p[1]) * 16 + hexv(p[2])); p += 2; }
                else out[o++] = *p;
            }
            out[o] = 0; return true;
        }
        p = strchr(p, '&'); if (p) p++;
    }
    out[0] = 0; return false;
}
static int read_body(httpd_req_t* r, char* body, size_t cap)
{
    int n = 0, got;
    while (n < (int)cap - 1 && (got = httpd_req_recv(r, body + n, cap - 1 - n)) > 0) n += got;
    body[n] = 0; return n;
}
static esp_err_t send_ok(httpd_req_t* r) { httpd_resp_set_type(r, "text/html"); return httpd_resp_send(r, k_ok, sizeof k_ok - 1); }

static esp_err_t post_set(httpd_req_t* r)
{
    char body[512], url[256]; read_body(r, body, sizeof body);
    if (!form_get(body, "u", url, sizeof url) || !url[0] || !card_app_set_url(url)) {
        httpd_resp_set_status(r, "400 Bad Request"); return httpd_resp_send(r, "invalid link", HTTPD_RESP_USE_STRLEN);
    }
    ESP_LOGI(TAG, "link alindi (%u karakter)", (unsigned)strlen(url));
    s_done = true;
    return send_ok(r);
}

static char s_net_ssid[33], s_net_pass[65];
static volatile bool s_net_new = false;
static volatile int  s_photos = 0;
static esp_err_t post_net(httpd_req_t* r)
{
    char body[256]; read_body(r, body, sizeof body);
    form_get(body, "s", s_net_ssid, sizeof s_net_ssid);
    form_get(body, "p", s_net_pass, sizeof s_net_pass);
    if (!s_net_ssid[0]) { httpd_resp_set_status(r, "400 Bad Request"); return httpd_resp_send(r, "network name?", HTTPD_RESP_USE_STRLEN); }
    s_net_new = true;
    ESP_LOGI(TAG, "Wi-Fi bilgisi alindi: %s", s_net_ssid);
    return send_ok(r);
}
/* 2026-12-07: MQTT sunucu bilgisi (kurulum kodu ya da alanlar); CA isteğe bağlı (en çok 4 KB) */
static volatile bool s_mqtt_new = false;
static esp_err_t post_mqtt(httpd_req_t* r)
{
    const size_t cap = 6144;
    char* body = (char*)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char* ca = (char*)heap_caps_malloc(4200, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body || !ca) { free(body); free(ca); httpd_resp_set_status(r, "500"); return httpd_resp_send(r, "memory", HTTPD_RESP_USE_STRLEN); }
    read_body(r, body, cap);
    mqtt_cfg_t c = {};
    char code[200], tmp[16];
    bool ok;
    if (form_get(body, "k", code, sizeof code) && code[0]) ok = mqtt_config_parse_code(code, &c);
    else {
        form_get(body, "h", c.host, sizeof c.host);
        if (form_get(body, "o", tmp, sizeof tmp)) c.port = (uint16_t)atoi(tmp);
        c.tls = form_get(body, "t", tmp, sizeof tmp);
        form_get(body, "u", c.user, sizeof c.user);
        form_get(body, "p", c.pass, sizeof c.pass);
        form_get(body, "x", c.prefix, sizeof c.prefix);
        ok = c.host[0] != 0;
    }
    if (ok) ok = mqtt_config_set(&c);
    if (ok && form_get(body, "c", ca, 4200) && ca[0]) ok = mqtt_config_set_ca(ca);
    memset(body, 0, cap); memset(&c, 0, sizeof c);   /* parola bellekte kalmasın */
    free(body); free(ca);
    if (!ok) { httpd_resp_set_status(r, "400 Bad Request"); return httpd_resp_send(r, "server? (check setup code / CA)", HTTPD_RESP_USE_STRLEN); }
    s_mqtt_new = true;
    return send_ok(r);
}
bool card_paste_mqtt_saved(void) { return s_mqtt_new; }

static void photo_done(int slot) { (void)slot; s_photos++; }

/* Basit captive DNS: her A sorgusuna 192.168.4.1 */
static void dns_task(void*)
{
    const int sk = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons(53); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (sk < 0 || bind(sk, (struct sockaddr*)&a, sizeof a) < 0) { if (sk >= 0) close(sk); s_dns = NULL; vTaskDelete(NULL); return; }
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 }; setsockopt(sk, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint8_t q[256];
    while (s_run) {
        struct sockaddr_in from; socklen_t fl = sizeof from;
        const int len = recvfrom(sk, q, sizeof q - 16, 0, (struct sockaddr*)&from, &fl);
        if (len < 12) continue;
        q[2] = 0x81; q[3] = 0x80;               /* yanıt, özyineleme var, hata yok */
        q[6] = 0; q[7] = 1;                     /* 1 cevap */
        q[8] = q[9] = q[10] = q[11] = 0;
        int o = len;
        const uint8_t ans[16] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 192, 168, 4, 1};
        memcpy(q + o, ans, sizeof ans); o += sizeof ans;
        sendto(sk, q, o, 0, (struct sockaddr*)&from, fl);
    }
    close(sk);
    s_dns = NULL;
    vTaskDelete(NULL);
}

/* 2026-12-06 (kullanıcı): sayfa iPhone'un kısıtlı giriş penceresinde değil Safari'de açılsın → bağlantı denetimlerine
 * "internet var" cevabı (Apple hotspot-detect, Android generate_204); sayfa ikinci QR (URL) ile Safari'de açılır. */
static esp_err_t apple_probe(httpd_req_t* r)
{
    httpd_resp_set_type(r, "text/html");
    return httpd_resp_sendstr(r, "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
}
static esp_err_t android_probe(httpd_req_t* r) { httpd_resp_set_status(r, "204 No Content"); return httpd_resp_send(r, NULL, 0); }

static volatile bool s_client = false;
static void ap_evt(void*, esp_event_base_t base, int32_t id, void*)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) s_client = true;
}
bool card_paste_client_joined(void) { return s_client; }

static void tmo_cb(void*) { ESP_LOGI(TAG, "zaman asimi: kapatiliyor"); card_paste_stop(); }

esp_err_t card_paste_start(void)
{
    if (s_run) return ESP_OK;
    s_mqtt_new = false;
    wifi_service_init();
    uint8_t mac[6] = {}; esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ssid, sizeof s_ssid, "NAR-Card-%02X%02X", mac[4], mac[5]);
    snprintf(s_pass, sizeof s_pass, "%08lu", (unsigned long)(esp_random() % 100000000UL));
    esp_wifi_stop();
    if (!esp_netif_get_handle_from_ifkey("WIFI_AP_DEF")) esp_netif_create_default_wifi_ap();
    wifi_config_t c = {};
    strncpy((char*)c.ap.ssid, s_ssid, sizeof c.ap.ssid); c.ap.ssid_len = (uint8_t)strlen(s_ssid);
    strncpy((char*)c.ap.password, s_pass, sizeof c.ap.password);
    c.ap.channel = 6; c.ap.authmode = WIFI_AUTH_WPA2_PSK; c.ap.max_connection = 2;
    /* DHCP ile telefona DNS olarak saatin kendisi verilir → captive DNS çalışır, giriş sayfası açılır */
    esp_netif_t* ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap) {
        esp_netif_dhcps_stop(ap);
        esp_netif_dns_info_t dns = {}; dns.ip.type = ESP_IPADDR_TYPE_V4; dns.ip.u_addr.ip4.addr = ESP_IP4TOADDR(192, 168, 4, 1);
        esp_netif_set_dns_info(ap, ESP_NETIF_DNS_MAIN, &dns);
        uint8_t offer = 1; /* DHCPS_OFFER_DNS */
        esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof offer);
        esp_netif_dhcps_start(ap);
    }
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_AP);
    if (e == ESP_OK) e = esp_wifi_set_config(WIFI_IF_AP, &c);
    if (e == ESP_OK) e = esp_wifi_start();
    if (e != ESP_OK) { ESP_LOGE(TAG, "AP acilamadi: %s", esp_err_to_name(e)); return e; }

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.stack_size = 8192; hc.max_uri_handlers = 16; hc.recv_wait_timeout = 30; hc.uri_match_fn = httpd_uri_match_wildcard; hc.lru_purge_enable = true;
    if ((e = httpd_start(&s_http, &hc)) != ESP_OK) { esp_wifi_stop(); return e; }
    static const httpd_uri_t set = { .uri = "/set", .method = HTTP_POST, .handler = post_set, .user_ctx = NULL };
    static const httpd_uri_t any = { .uri = "/*", .method = HTTP_GET, .handler = get_any, .user_ctx = NULL };
    static const httpd_uri_t net = { .uri = "/net", .method = HTTP_POST, .handler = post_net, .user_ctx = NULL };
    static const httpd_uri_t mq  = { .uri = "/mqtt", .method = HTTP_POST, .handler = post_mqtt, .user_ctx = NULL };
    static const httpd_uri_t ap1 = { .uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = apple_probe, .user_ctx = NULL };
    static const httpd_uri_t ap2 = { .uri = "/generate_204", .method = HTTP_GET, .handler = android_probe, .user_ctx = NULL };
    httpd_register_uri_handler(s_http, &ap1);
    httpd_register_uri_handler(s_http, &ap2);
    httpd_register_uri_handler(s_http, &set);
    httpd_register_uri_handler(s_http, &net);
    httpd_register_uri_handler(s_http, &mq);
    face_upload_register_routes(s_http, photo_done);   /* /photos + /upload (galeri) */
    memo_register_routes(s_http);                      /* 2026-12-09: /memos sesli notlar */
    httpd_register_uri_handler(s_http, &any);         /* en son: geri kalan her GET = ana sayfa (captive) */
    s_photos = 0; s_net_new = false; s_client = false;
    static bool evt = false;
    if (!evt) { esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, ap_evt, NULL); evt = true; }
    /* fotoğraf deposu: ilk kullanımda biçimlendirme 20-40 sn sürebilir → arka planda, yüklemeden önce bitsin */
    xTaskCreatePinnedToCore([](void*) { face_upload_prepare_store(); vTaskDelete(NULL); }, "kart_fs", 4096, NULL, 2, NULL, 1);
    s_run = true; s_done = false;
    xTaskCreatePinnedToCore(dns_task, "kart_dns", 3072, NULL, 3, &s_dns, 0);
    if (!s_tmo) { const esp_timer_create_args_t a = { .callback = tmo_cb, .arg = NULL, .dispatch_method = ESP_TIMER_TASK, .name = "kart_tmo", .skip_unhandled_events = true };
                  esp_timer_create(&a, &s_tmo); }
    esp_timer_stop(s_tmo); esp_timer_start_once(s_tmo, (uint64_t)CARD_PASTE_TIMEOUT_S * 1000000ULL);
    ESP_LOGI(TAG, "acik: %s (WPA2), 192.168.4.1, en cok %d sn", s_ssid, CARD_PASTE_TIMEOUT_S);
    return ESP_OK;
}

void card_paste_stop(void)
{
    if (!s_run) return;
    s_run = false;
    if (s_tmo) esp_timer_stop(s_tmo);
    if (s_http) { httpd_stop(s_http); s_http = NULL; }
    for (int i = 0; i < 15 && s_dns; i++) vTaskDelay(pdMS_TO_TICKS(100));
    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);   /* diğer Wi-Fi kullanıcıları (konum demo) istasyon kipi bekler */
    ESP_LOGI(TAG, "kapatildi (Wi-Fi kapali)");
}

bool card_paste_running(void) { return s_run; }
bool card_paste_take_done(void) { const bool d = s_done; s_done = false; return d; }
void card_paste_wifi_qr(char* out, size_t n) { snprintf(out, n, "WIFI:T:WPA;S:%s;P:%s;;", s_ssid, s_pass); }

int  card_paste_photos(void) { return s_photos; }
bool card_paste_take_net(char* ssid, size_t sn, char* pass, size_t pn)
{
    if (!s_net_new) return false;
    s_net_new = false;
    snprintf(ssid, sn, "%s", s_net_ssid); snprintf(pass, pn, "%s", s_net_pass);
    return true;
}

void card_paste_set_ssid_hint(const char* ssid)
{
    if (ssid) strlcpy(s_ssid_hint, ssid, sizeof s_ssid_hint);
    else s_ssid_hint[0] = 0;
}
