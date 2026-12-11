/**
 * @file ble_service.cpp
 * @brief NimBLE peripheral implementation — central'a (iPhone) bağlanılabilir
 *        bir periferik olarak görünüp ANCS gibi servisleri kullanmamızı sağlar.
 *
 * Pattern referans: ESP-IDF nimble bleprph örneği + Wasp-OS yaklaşımı.
 *
 * iOS/ANCS notları:
 *   - iPhone "Solicit Service" advertise edersek ANCS'i hızlı keşfeder
 *     (Apple güvenlik politikası: ANCS'e erişmek için pairing + bond şart).
 *   - Pairing tipi: LE Secure Connections (LESC), Just Works veya Passkey.
 *     v1: Just Works (kullanıcı saatta confirm), v2: passkey display.
 *   - Bond NVS'te tutulur — power cycle sonrası otomatik reconnect.
 */

#include "ble_service.h"
#include "ancs_service.h"
#include "cts_client.h"
#include "evlog.h"
#include "ble_cmd_service.h"   /* NarRTOS CMD — telefondan komut */
#include "sistem_bildirim.h"   /* 2026-12-10: bağlandı bildirimi */
#include <esp_log.h>
#include <esp_system.h>
#include <esp_attr.h>
#include <driver/usb_serial_jtag.h>
#include <stdio.h>
#include <esp_timer.h>
#include <esp_nimble_hci.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <string.h>

/* NimBLE headers */
#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>
#include <host/ble_hs.h>
#include <host/ble_gap.h>
#include <host/util/util.h>
#include <services/gap/ble_svc_gap.h>
#include <services/gatt/ble_svc_gatt.h>

/* NimBLE config store — NVS-backed bond persistence (v1.4.67).
 * Header not always in public include path; declare forward. */
extern "C" void ble_store_config_init(void);

static const char* TAG = "BLE";

#define BLE_DEVICE_NAME   "NarRTOS Watch"

/* ANCS service UUID (Apple spec): 7905F431-B5CE-4E99-A40F-4B1E122D00D0
 * Solicit (advertise'da bildiğimiz peer service) → iOS hızlı bonding'i hak verir. */
static const ble_uuid128_t s_ancs_uuid = BLE_UUID128_INIT(
    0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4,
    0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79
);

/* ─── State ────────────────────────────────────────────────────────────────── */

static ble_state_t            s_state            = BLE_STATE_OFF;
static uint16_t               s_conn_handle      = 0xFFFF;
static uint8_t                s_own_addr_type    = BLE_OWN_ADDR_PUBLIC;
static char                   s_peer_name[64]    = {0};

static ble_state_cb_t         s_state_cb         = NULL;
static void*                  s_state_cb_ud      = NULL;
static ble_connected_cb_t     s_on_connect       = NULL;
static ble_disconnected_cb_t  s_on_disconnect    = NULL;
static void*                  s_conn_cb_ud       = NULL;

/* ─── Helpers ──────────────────────────────────────────────────────────────── */

static void set_state(ble_state_t s)
{
    if (s_state == s) return;
    s_state = s;
    ESP_LOGI(TAG, "state → %d", (int)s);
    if (s_state_cb) s_state_cb(s, s_conn_handle, s_state_cb_ud);
}

/* Forward decl'lar */
static int  gap_event_cb(struct ble_gap_event* event, void* arg);
static void start_advertising_internal(void);

#define BLE_DISC_LOG_N 8
typedef struct { uint32_t uptime_s; uint16_t reason; bool usb; uint8_t boot; } ble_disc_log_t;
/* RTC_NOINIT: yazılım sıfırlaması, çökme, bekçi ve derin uykudan sonra da kalır (güç kesilince silinir) */
#define BLE_DISC_MAGIC 0xB1E5D15Cu
static RTC_NOINIT_ATTR ble_disc_log_t s_disc[BLE_DISC_LOG_N];
static RTC_NOINIT_ATTR uint32_t       s_disc_n;
static RTC_NOINIT_ATTR uint32_t       s_disc_magic;
static RTC_NOINIT_ATTR uint32_t       s_boot_n;
static RTC_NOINIT_ATTR uint8_t        s_rst_hist[8];   /* son açılışların sıfırlanma nedenleri */

void ble_service_note_boot(void)
{
    if (s_disc_magic != BLE_DISC_MAGIC) { s_disc_magic = BLE_DISC_MAGIC; s_disc_n = 0; s_boot_n = 0; }
    s_rst_hist[s_boot_n % 8] = (uint8_t)esp_reset_reason();
    s_boot_n++;
}

void ble_service_disc_log(char* out, size_t n)
{
    static const char* k_rst[] = {"?","guc","harici","yazilim","PANIK","KESME-BEKCI","GOREV-BEKCI","BEKCI",
                                  "derin-uyku","BROWNOUT","sdio","usb","jtag","efuse","guc-glitch","cpu-kilit"};
    int w = snprintf(out, n, "acilis %lu, son nedenler:", (unsigned long)s_boot_n);
    uint32_t b0 = s_boot_n > 8 ? s_boot_n - 8 : 0;
    for (uint32_t i = b0; i < s_boot_n && w > 0 && (size_t)w < n; i++) {
        uint8_t r = s_rst_hist[i % 8];
        w += snprintf(out + w, n - w, " %s", r < 16 ? k_rst[r] : "?");
    }
    w += snprintf(out + w, n - w, " || kopma %lu kez", (unsigned long)s_disc_n);
    uint32_t first = s_disc_n > BLE_DISC_LOG_N ? s_disc_n - BLE_DISC_LOG_N : 0;
    for (uint32_t i = first; i < s_disc_n && w > 0 && (size_t)w < n; i++) {
        const ble_disc_log_t* r = &s_disc[i % BLE_DISC_LOG_N];
        w += snprintf(out + w, n - w, " | acilis%u %lus 0x%03x %s", r->boot, (unsigned long)r->uptime_s, r->reason, r->usb ? "usb" : "pil");
    }
}

/* 2026-12-05 (güç planı A §3.3): ekran kapalıyken seyrek bağlantı. iPhone varsayılanı 15-30 ms aralık →
 * radyo zamanın ~%22'sinde uyanık (pm ölçümü). Apple Accessory Design Guidelines sınırları: aralık min ≥ 15 ms,
 * min + 15 ms ≤ max, max × (gecikme + 1) ≤ 2 s, denetim zaman aşımı 2-6 s ve > max × (gecikme + 1) × 3. */
static bool     s_low_power  = false;
static uint16_t s_lp_itvl_ms = 0;      /* pil profili; 0 = telefonun aralığına dokunma */
static uint8_t  s_lp_latency = 0;
static bool     s_lp_sent    = false;  /* seyrek parametre istendi → ekran açılınca hızlıya geri dön */

static void apply_conn_params(void)
{
    if (s_conn_handle == 0xFFFF) return;
    struct ble_gap_upd_params p = {};
    const bool lp = s_low_power && s_lp_itvl_ms;
    if (!lp && !s_lp_sent) return;        /* hiç seyrek istemedik: telefonun seçimi kalsın */
    if (lp) {
        /* Apple sınırları: max ≥ min + 15 ms, max × (gecikme+1) ≤ 2 s, zaman aşımı > 3 × max × (gecikme+1), 2-6 s */
        uint32_t mx = s_lp_itvl_ms, mn = mx > 45 ? mx - 30 : 15;
        uint32_t eff = mx * (s_lp_latency + 1u);
        /* 2026-12-05: 2 sn zaman aşımı 300 ms'de 75 sn içinde 6 kopma (0x208) verdi; Apple sınırı içinde en geniş
         * pay: 6 × etkin aralık, en az 4 sn, en çok 6 sn. */
        uint32_t to = eff * 6; if (to < 4000) to = 4000; if (to > 6000) to = 6000;
        p.itvl_min = (uint16_t)(mn * 4 / 5); p.itvl_max = (uint16_t)(mx * 4 / 5);
        p.latency = s_lp_latency; p.supervision_timeout = (uint16_t)(to / 10);
    } else {             /* ekran açık: 15-30 ms */
        p.itvl_min = 12;  p.itvl_max = 24;  p.latency = 0; p.supervision_timeout = 500;
    }
    p.min_ce_len = 0; p.max_ce_len = 0;
    int rc = ble_gap_update_params(s_conn_handle, &p);
    s_lp_sent = lp;
    ESP_LOGI(TAG, "baglanti parametresi istegi: %s %u ms gecikme %u (rc=%d)", lp ? "seyrek" : "hizli",
             lp ? s_lp_itvl_ms : 30, lp ? s_lp_latency : 0, rc);
}

void ble_service_set_low_power(bool low)
{
    if (low == s_low_power) return;
    s_low_power = low;
    apply_conn_params();
}

void ble_service_set_lp_params(uint16_t itvl_ms, uint8_t latency)
{
    if (itvl_ms && itvl_ms < 45) itvl_ms = 45;
    if (itvl_ms * (latency + 1u) > 2000) latency = (uint8_t)(2000 / itvl_ms - 1);
    s_lp_itvl_ms = itvl_ms; s_lp_latency = latency;
    if (s_low_power) apply_conn_params();
}

/* ─── GAP advertising ──────────────────────────────────────────────────────── */

/* ── 2026-12-10 bağlantı bildirimleri (kullanıcı: "connected olduğunda bildirim düşsün"; "eksik ne görüyorsan ekle") ──
 * Bağlandı: telefonun adı okunur (GAP Device Name 0x2A00), "Bluetooth connected: <ad>". Kopma: 30 sn içinde geri
 * bağlanmazsa "Bluetooth disconnected" (kullanıcı kapattıysa yok). 30 sn'den kısa kopma sonrası yeniden bağlanma
 * sessiz (yalnız liste): bağlantı gün içinde sık kopup geliyor (27:8c'de 13 kez), her seferinde bant gürültü olur. */
#define KOPMA_BILDIR_US (30LL * 1000000)
static int64_t            s_kopma_us = 0;
static bool               s_kopma_bildirildi = false;
static esp_timer_handle_t s_kopma_tmr = NULL;
static volatile bool      s_ad_alindi = false, s_ad_bildirildi = false;
static void baglandi_bildir(void)
{
    const bool kisa = s_kopma_us && !s_kopma_bildirildi && esp_timer_get_time() - s_kopma_us < KOPMA_BILDIR_US;
    if (s_kopma_tmr) esp_timer_stop(s_kopma_tmr);
    s_kopma_us = 0; s_kopma_bildirildi = false;
    sistem_bildirim(SISTEM_BILDIRIM_BLE, "nar.bluetooth", "Bluetooth connected", s_peer_name[0] ? s_peer_name : "Phone", kisa);
}
static int ad_okundu_cb(uint16_t conn, const struct ble_gatt_error* err, struct ble_gatt_attr* attr, void*)
{
    (void)conn;
    if (err && err->status == 0 && attr && attr->om) {
        if (s_ad_alindi) return 0;                       /* yalnız ilk değer (sonrakiler başka özniteliklerin artığı) */
        const uint16_t n = OS_MBUF_PKTLEN(attr->om);
        uint16_t k = n < sizeof(s_peer_name) - 1 ? n : (uint16_t)(sizeof(s_peer_name) - 1);
        if (os_mbuf_copydata(attr->om, 0, k, s_peer_name) != 0) k = 0;
        s_peer_name[k] = '\0';
        /* yazdırılabilir değilse (UTF-8 dahil ≥ 0x20) ad sayılmaz */
        bool gecerli = k > 0;
        for (uint16_t i = 0; i < k && gecerli; i++) if ((uint8_t)s_peer_name[i] < 0x20) gecerli = false;
        if (!gecerli) { s_peer_name[0] = '\0'; return 0; }
        s_ad_alindi = true;
        ESP_LOGI(TAG, "telefon adi: '%s'", s_peer_name);
        return 0;                                        /* EDONE ayrıca gelir */
    }
    if (!s_ad_bildirildi) { s_ad_bildirildi = true; baglandi_bildir(); }   /* bitti (EDONE) ya da hata: bir kez */
    return 0;
}
static void ad_oku_ve_bildir(uint16_t conn)
{
    s_ad_alindi = s_peer_name[0] != '\0'; s_ad_bildirildi = false;
    static const ble_uuid16_t k_ad = BLE_UUID16_INIT(0x2A00);
    if (s_peer_name[0] || ble_gattc_read_by_uuid(conn, 1, 0xFFFF, &k_ad.u, ad_okundu_cb, NULL) != 0) {
        s_ad_bildirildi = true; baglandi_bildir();
    }
}
static bool kullanici_acik_mi(void);
static void kopma_tmr_cb(void*)
{
    if (s_conn_handle != 0xFFFF || !s_kopma_us || !kullanici_acik_mi()) return;
    s_kopma_bildirildi = true;
    sistem_bildirim(SISTEM_BILDIRIM_BLE, "nar.bluetooth", "Bluetooth disconnected", s_peer_name[0] ? s_peer_name : "Phone");
}
static void kopma_basladi(void)
{
    s_kopma_us = esp_timer_get_time(); s_kopma_bildirildi = false;
    if (!s_kopma_tmr) {
        const esp_timer_create_args_t a = { .callback = kopma_tmr_cb, .arg = NULL, .dispatch_method = ESP_TIMER_TASK,
                                            .name = "ble_kopma", .skip_unhandled_events = true };
        if (esp_timer_create(&a, &s_kopma_tmr) != ESP_OK) return;
    }
    esp_timer_stop(s_kopma_tmr);
    esp_timer_start_once(s_kopma_tmr, KOPMA_BILDIR_US);
}

/* 2026-12-10 kullanıcı: "BLE çalışmadı" (Kontrol Merkezi'nde Bluetooth kutucuğuna dokununca bir şey olmuyordu — yalnız
 * göstergeydi). Kalıcı kullanıcı tercihi (NVS "ble"/"acik", varsayılan açık): kapalıyken bağlantı kesilir ve reklam
 * yayını hiçbir yoldan yeniden başlamaz (açılış, kopma, başarısız bağlantı). Wi-Fi düğmesiyle aynı mantık. */
static bool s_kullanici_acik = true;
static bool kullanici_acik_mi(void) { return s_kullanici_acik; }
static void tercih_yukle(void)
{
    nvs_handle_t h; uint8_t v = 1;
    if (nvs_open("ble", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "acik", &v); nvs_close(h); }
    s_kullanici_acik = v != 0;
}

static void start_advertising_internal(void)
{
    if (!s_kullanici_acik) { ESP_LOGI(TAG, "Bluetooth kullanicica kapali: reklam yok"); return; }
    /* BLE adv packet limit: 31 bytes. Flags(3) + Name(15) + SolicitUUID128(18)
     * + TxPwr(3) = 39 → overflow. v1.4.66 fix: Solicit UUID scan response'a
     * taşındı, TX power kaldırıldı.
     *
     *   Adv packet (18 byte): Flags + Complete Local Name
     *   Scan rsp   (18 byte): Solicit Service UUID128 (ANCS) */
    struct ble_hs_adv_fields adv = {};
    adv.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv.name             = (uint8_t*)BLE_DEVICE_NAME;
    adv.name_len         = (uint8_t)strlen(BLE_DEVICE_NAME);
    adv.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&adv);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv_set_fields fail: %d", rc);
        set_state(BLE_STATE_ERROR);
        return;
    }

    /* Scan response — iOS ANCS pairing flow için solicit hint */
    struct ble_hs_adv_fields rsp = {};
    rsp.sol_uuids128     = (ble_uuid128_t*)&s_ancs_uuid;
    rsp.sol_num_uuids128 = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGW(TAG, "adv_rsp_set_fields fail: %d (continuing without solicit)", rc);
        /* Non-fatal — adv hala çalışır, sadece iOS auto-pair UX'i biraz daha
         * yavaş olabilir. iOS yine de connect edip ANCS'i kullanabilir. */
    }

    struct ble_gap_adv_params adv_params = {};
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;       /* undirected connectable */
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;       /* general discoverable */
    /* Interval: 30-60 ms aralığı — bonding sırasında hızlı response. ANCS
     * connected olunca peripheral disconnect olur ve advertise durur, yani
     * "her zaman açık" değiliz. */
    adv_params.itvl_min  = BLE_GAP_ADV_FAST_INTERVAL1_MIN;
    adv_params.itvl_max  = BLE_GAP_ADV_FAST_INTERVAL1_MAX;

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER,
                            &adv_params, gap_event_cb, NULL);
    if (rc == BLE_HS_EALREADY) {
        /* Stack disconnect sonrası auto-resume yapıyor; çift call no-op */
        ESP_LOGD(TAG, "adv_start: already advertising");
        set_state(BLE_STATE_ADVERTISING);
        return;
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "adv_start fail: %d", rc);
        set_state(BLE_STATE_ERROR);
        return;
    }

    ESP_LOGI(TAG, "advertising as \"%s\"", BLE_DEVICE_NAME);
    set_state(BLE_STATE_ADVERTISING);
}

/* ─── GAP event handler ────────────────────────────────────────────────────── */

/* 2026-12-05: iPhone kayıtlı bond ile bağlanınca şifrelemeyi hemen kendisi başlatıyor; ENC_CHANGE olayı
 * CONNECT olayından ÖNCE gelebiliyor. Eskiden ENC_CHANGE s_conn_handle (henüz 0xFFFF) ile bakıyor, "bond yok"
 * sanıp ANCS'yi hiç başlatmıyordu; CONNECT'teki security_initiate de 30 sn'de zaman aşımına düşüyordu (13).
 * Artık olayın kendi bağlantı numarası kullanılır ve iki olaydan hangisi sonra gelirse o ANCS'yi bir kez başlatır. */
static bool s_bonded_started = false;
static bool try_start_bonded(uint16_t conn)
{
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc) != 0) return false;
    if (!desc.sec_state.encrypted) return false;
    if (!desc.sec_state.bonded) { ESP_LOGW(TAG, "encrypted but not bonded (yet)"); return true; }
    if (s_bonded_started) return true;
    s_bonded_started = true;
    if (s_conn_handle == 0xFFFF) s_conn_handle = conn;
    set_state(BLE_STATE_BONDED);
    if (s_on_connect) s_on_connect(conn, s_conn_cb_ud);
    s_lp_sent = false;
    apply_conn_params();   /* ekran kapalıysa profil aralığı */
    return true;
}

static int gap_event_cb(struct ble_gap_event* event, void* arg)
{
    (void)arg;

    switch (event->type) {

    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "connected, handle=%d", s_conn_handle);
            evlog_add(EV_BLE_CONN, 0, 0);
            if (!s_bonded_started) set_state(BLE_STATE_CONNECTED);

            /* Şifreleme zaten kurulduysa (telefon önce davrandı) yeniden başlatma. */
            if (try_start_bonded(s_conn_handle)) return 0;
            /* Encryption başlat (iOS ANCS için şart). Eğer bond varsa
             * NimBLE otomatik restore eder; yoksa pairing prompt çıkar. */
            int rc = ble_gap_security_initiate(s_conn_handle);
            if (rc != 0 && rc != BLE_HS_EALREADY) {
                ESP_LOGW(TAG, "security_initiate fail: %d", rc);
            }
        } else {
            ESP_LOGW(TAG, "connect failed status=%d, re-advertising",
                     event->connect.status);
            start_advertising_internal();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT: {
        uint16_t old_handle = s_conn_handle;
        {   /* 2026-12-05: kopma kaydı (pilde log görülemiyor → `bt log` ile sonradan okunur) */
            ble_disc_log_t* r = &s_disc[s_disc_n % BLE_DISC_LOG_N];
            r->uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
            r->reason   = (uint16_t)event->disconnect.reason;
            r->usb      = usb_serial_jtag_is_connected();
            r->boot     = (uint8_t)s_boot_n;
            s_disc_n++;
        }
        ESP_LOGI(TAG, "disconnect reason=0x%x, re-advertising",
                 event->disconnect.reason);
        s_conn_handle  = 0xFFFF;
        s_bonded_started = false;
        /* 2026-12-10: telefon adı kopmada silinmez (kopma bildirimi ve aynı telefona yeniden bağlanma için) */
        kopma_basladi();
        if (s_on_disconnect) s_on_disconnect(old_handle, s_conn_cb_ud);
        evlog_add(EV_BLE_DISC, 0, (uint16_t)event->disconnect.reason);
        set_state(BLE_STATE_INIT);
        start_advertising_internal();
        return 0;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* 2026-12-09 (kullanıcı: "BLE gözükmüyor, bağlanamadım"): telefon saati unutup yeniden eşleşmek isteyince saat
         * eski bond'u tutuyordu; olay işlenmediği için NimBLE yeni eşleşmeyi yok sayıyordu → telefon bir daha bağlanamıyordu.
         * Eski bond silinir, eşleşme yeniden denenir (NimBLE örneklerindeki yol). */
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) ble_store_util_delete_peer(&desc.peer_id_addr);
        ESP_LOGW(TAG, "tekrar eslesme: eski bond silindi, yeniden deneniyor");
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_ENC_CHANGE:
        ESP_LOGI(TAG, "enc_change status=%d conn=%d", event->enc_change.status, event->enc_change.conn_handle);
        if (event->enc_change.status == 0) {
            try_start_bonded(event->enc_change.conn_handle);
            /* 2026-12-10: bağlandı bildirimi — önce telefonun adı okunur (GAP Device Name 0x2A00), bildirim okuma
             * bitince (başarısızsa "Phone" ile) düşer */
            ad_oku_ve_bildir(event->enc_change.conn_handle);
        }
        return 0;

    case BLE_GAP_EVENT_PASSKEY_ACTION:
        /* v1: Just Works pairing — passkey gerekli değil. Yine de event'i
         * loglarız, ileride passkey display eklenirse buraya UI prompt girer. */
        ESP_LOGI(TAG, "passkey_action: action=%d",
                 event->passkey.params.action);
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(event->conn_update.conn_handle, &d) == 0)
            ESP_LOGI(TAG, "baglanti guncellendi status=%d aralik=%u ms gecikme=%u zaman asimi=%u ms",
                     event->conn_update.status, (unsigned)(d.conn_itvl * 5 / 4),
                     (unsigned)d.conn_latency, (unsigned)(d.supervision_timeout * 10));
        return 0;
    }

    case BLE_GAP_EVENT_ADV_COMPLETE:
        ESP_LOGI(TAG, "adv_complete reason=%d",
                 event->adv_complete.reason);
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX: {
        /* ANCS notifications subscribe sonrası buraya gelir. mbuf'i flatten
         * edip ancs_service'e forward et.
         * v1.4.69 — LOGD → LOGI: bildirimlerin gerçekten gelip gelmediğini
         * görmek için her notify_rx event'i log'lansın. */
        uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
        ESP_LOGI(TAG, "notify_rx handle=%d len=%d conn=%d",
                 event->notify_rx.attr_handle, len,
                 event->notify_rx.conn_handle);
        if (len > 0 && len <= 512) {
            static uint8_t buf[512];   /* 2026-12-05: host görevi yığını taşıyordu (çökme dökümü: nimble_host stack overflow) */
            uint16_t copied = 0;
            int rc = ble_hs_mbuf_to_flat(event->notify_rx.om, buf, len, &copied);
            if (rc == 0 && copied > 0 &&
                cts_client_on_notify(event->notify_rx.conn_handle, event->notify_rx.attr_handle, buf, copied)) {
                /* iPhone saat bildirimi (CTS) işlendi */
            } else if (rc == 0 && copied > 0) {
                ancs_service_on_notify_rx(event->notify_rx.conn_handle,
                                           event->notify_rx.attr_handle,
                                           buf, copied);
            } else {
                ESP_LOGW(TAG, "mbuf_to_flat fail rc=%d copied=%d", rc, copied);
            }
        }
        return 0;
    }

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "mtu update conn=%d mtu=%d",
                 event->mtu.conn_handle, event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        ESP_LOGI(TAG, "subscribe attr=%d notify=%d indicate=%d",
                 event->subscribe.attr_handle,
                 event->subscribe.cur_notify,
                 event->subscribe.cur_indicate);
        return 0;

    default:
        return 0;
    }
}

/* ─── Host stack callbacks ─────────────────────────────────────────────────── */

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);   /* random veya public addr garanti et */
    if (rc != 0) {
        ESP_LOGE(TAG, "ensure_addr fail: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "id_infer_auto fail: %d", rc);
        return;
    }

    uint8_t addr_val[6] = {0};
    ble_hs_id_copy_addr(s_own_addr_type, addr_val, NULL);
    ESP_LOGI(TAG, "own addr: %02x:%02x:%02x:%02x:%02x:%02x",
             addr_val[5], addr_val[4], addr_val[3],
             addr_val[2], addr_val[1], addr_val[0]);

    start_advertising_internal();
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset reason=%d", reason);
    set_state(BLE_STATE_ERROR);
}

static void host_task(void* arg)
{
    (void)arg;
    nimble_port_run();   /* blocks until nimble_port_stop() */
    nimble_port_freertos_deinit();
}

/* ─── Public API ───────────────────────────────────────────────────────────── */

esp_err_t ble_service_init(void)
{
    if (s_state != BLE_STATE_OFF) {
        ESP_LOGW(TAG, "already initialized");
        return ESP_OK;
    }

    /* NVS init — bond store burada tutulur. Wi-Fi service muhtemelen zaten
     * init etmiştir, idempotent. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init fail: %s", esp_err_to_name(err));
        return err;
    }
    tercih_yukle();   /* 2026-12-10: kullanıcı Bluetooth tercihi (NVS) — reklam başlamadan önce */

    /* NimBLE port init */
    err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init fail: %s", esp_err_to_name(err));
        return err;
    }

    /* Host configuration */
    ble_hs_cfg.sync_cb              = on_sync;
    ble_hs_cfg.reset_cb             = on_reset;
    ble_hs_cfg.store_status_cb      = ble_store_util_status_rr;

    /* Security: LE Secure Connections, bonding, MITM-free Just Works.
     * iOS pairing prompt'unu accept eden kullanıcı bond oluşmasını sağlar. */
    ble_hs_cfg.sm_io_cap            = BLE_SM_IO_CAP_NO_IO;  /* Just Works */
    ble_hs_cfg.sm_bonding           = 1;
    ble_hs_cfg.sm_mitm              = 0;
    ble_hs_cfg.sm_sc                = 1;                     /* Secure Connections */
    ble_hs_cfg.sm_our_key_dist      = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist    = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    /* Standart GATT / GAP servisleri */
    ble_svc_gap_init();
    ble_svc_gatt_init();

    /* NarRTOS CMD — telefondan komut taşıyıcısı (RX write + TX notify).
     * Host task başlamadan önce kaydedilmeli. Başarısızlık BLE'yi bozmaz. */
    if (ble_cmd_gatt_register() != ESP_OK) {
        ESP_LOGW(TAG, "ble_cmd GATT register failed — komut taşıyıcısı devre dışı");
    }

    /* NVS-backed bond store — pairing info kalıcı, power cycle sonrası
     * auto-reconnect. Olmadan iOS "Peer removed pairing information" hatası
     * verir (peer bond bekler, store boş). */
    ble_store_config_init();

    int rc = ble_svc_gap_device_name_set(BLE_DEVICE_NAME);
    if (rc != 0) {
        ESP_LOGW(TAG, "device_name_set fail: %d", rc);
    }

    /* State'i host task spawn ÖNCE INIT'e set et — host task on_sync'te
     * advertise başlatacak ve state'i ADVERTISING'e çekecek. Sırayı tersine
     * yaparsak race: host task ADVERTISING set eder, biz sonra INIT'le
     * üzerine yazarız → state yanlış (advertising NimBLE'da devam eder ama
     * UI flag'lerimiz yanlış olur). */
    set_state(BLE_STATE_INIT);
    ESP_LOGI(TAG, "ble_service init OK");

    nimble_port_freertos_init(host_task);
    return ESP_OK;
}

bool ble_service_user_enabled(void) { return s_kullanici_acik; }
void ble_service_set_user_enabled(bool on)
{
    s_kullanici_acik = on;
    nvs_handle_t h;
    if (nvs_open("ble", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "acik", on ? 1 : 0); nvs_commit(h); nvs_close(h); }
    ESP_LOGI(TAG, "Bluetooth kullanici tercihi: %s", on ? "ACIK" : "KAPALI");
    if (s_state == BLE_STATE_OFF) return;                 /* yığın henüz yok: açılışta tercih okunur */
    if (!on) {
        (void)ble_gap_adv_stop();
        if (s_conn_handle != 0xFFFF) (void)ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        if (s_state == BLE_STATE_ADVERTISING) set_state(BLE_STATE_INIT);
    } else if (s_conn_handle == 0xFFFF && s_state != BLE_STATE_ADVERTISING) {
        start_advertising_internal();
    }
}

esp_err_t ble_service_start_advertising(void)
{
    if (s_state == BLE_STATE_ADVERTISING) return ESP_OK;
    if (s_state == BLE_STATE_CONNECTED || s_state == BLE_STATE_BONDED) {
        ESP_LOGW(TAG, "already connected, skip adv");
        return ESP_ERR_INVALID_STATE;
    }
    start_advertising_internal();
    return ESP_OK;
}

esp_err_t ble_service_stop_advertising(void)
{
    int rc = ble_gap_adv_stop();
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "adv_stop fail: %d", rc);
        return ESP_FAIL;
    }
    if (s_state == BLE_STATE_ADVERTISING) set_state(BLE_STATE_INIT);
    return ESP_OK;
}

esp_err_t ble_service_disconnect(void)
{
    if (s_conn_handle == 0xFFFF) return ESP_ERR_INVALID_STATE;
    int rc = ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t ble_service_clear_bonds(void)
{
    int rc = ble_store_clear();
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

ble_state_t ble_service_get_state(void)
{
    return s_state;
}

uint16_t ble_service_get_conn_handle(void)
{
    return s_conn_handle;
}

void ble_service_set_state_cb(ble_state_cb_t cb, void* user_data)
{
    s_state_cb    = cb;
    s_state_cb_ud = user_data;
}

void ble_service_set_connection_cb(ble_connected_cb_t   on_connect,
                                    ble_disconnected_cb_t on_disconnect,
                                    void* user_data)
{
    s_on_connect    = on_connect;
    s_on_disconnect = on_disconnect;
    s_conn_cb_ud    = user_data;
}

const char* ble_service_get_peer_name(void)
{
    return (s_peer_name[0] != '\0') ? s_peer_name : NULL;
}
