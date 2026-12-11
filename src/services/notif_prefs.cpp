/**
 * @file notif_prefs.cpp
 * @brief Bildirim tercihleri — Apple Watch bildirim aç/kapa mantığının saate uyarlanması (2026-12-07).
 *
 * Kaynaklar (Apple Watch User Guide / Apple Support, 2026-12-07'de okundu):
 *  - Notifications on your Apple Watch — https://support.apple.com/en-us/108369
 *      · kırmızı nokta: okunmamış bildirim varsa kadranın tepesinde; "Notifications Indicator" ile gizlenir;
 *      · saat kullanımdayken bant, değilken tam ekran (kısa görünüm);
 *      · "Tap to Show Full Notification": özet ve ayrıntı gizli, dokununca görünür (gizlilik).
 *  - Change notification settings on Apple Watch —
 *    https://support.apple.com/guide/watch/change-notification-settings-apd9b833c9f3/watchos
 *      · uygulama başına: "Allow Notifications", "Send to Notification Center" (sessiz, ekran uyarısı yok),
 *        "Notifications Off" (hiç gelmez);
 *      · "Tap to Show Full Notification": kısa özetten sonra ayrıntı yalnız dokununca (kapalıysa birkaç sn sonra).
 *  - Silence alerts and notifications on Apple Watch —
 *    https://support.apple.com/guide/watch/silence-notifications-for-extended-periods-apd41eadfc95/watchos
 *      · Silent Mode: sesler kapanır, dokunsal (haptic) bildirim SÜRER; alarm/zamanlayıcı şarjdayken yine çalar;
 *      · Do Not Disturb: ses, titreşim ve görsel bildirim yok ("prevent all notifications").
 *  - Use Control Center on Apple Watch — https://support.apple.com/guide/watch/use-control-center-apd06bc15da1/watchos
 *      · Silent Mode, Focus / Do Not Disturb, Flashlight düğmeleri.
 *  - Use Focus on Apple Watch — https://support.apple.com/guide/watch/use-focus-apd6640937c4/watchos
 *      · Focus zamanlanabilir (Sleep Focus benzeri) → bizde "During Sleep": gece penceresinde Rahatsız Etmeyin.
 *
 * Donanıma uyarlama (bilinçli farklar):
 *  - Saatte hoparlör yok; Apple'ın Sessiz Mod'u (yalnız ses) bizde etkisiz kalırdı. Sahibinin tanımıyla Sessiz Mod =
 *    bildirim TİTREŞİMİ yok (bant / kısa görünüm sürer). Apple'da bu "Silent + Haptic Alerts off" karşılığıdır.
 *  - Rahatsız Etmeyin: bant yok, ekran uyanmaz, titreşim yok; bildirim Bildirim Merkezi'ne okunmamış düşer. Gelen arama
 *    ekranı da açılmaz (Apple: DND'de aramalar sessiz; arayan listesi istisnası bizde yok — basit tutuldu).
 *  - Düşme uyarısı, SOS ve alarmlar bu modülden GEÇMEZ (fall_service / pwrkey_service / alarm_service motoru doğrudan
 *    sürer) → hiçbir ayar onları susturmaz.
 *  - "Cover to Mute" (avuçla kapatınca sustur) uygulanmadı: ışık sensörü yok; IMU ile ayrı çalışma gerekir.
 */
#include "notif_prefs.h"
#include "power_service.h"
#include <esp_attr.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <lvgl.h>
#include <nvs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

static const char* TAG = "NotifPref";
#define NVS_NS "nprefs"

/* bayrak bitleri (NVS "flags") */
#define F_SILENT     (1u << 0)
#define F_DND        (1u << 1)
#define F_DND_SLEEP  (1u << 2)
#define F_PRIVACY    (1u << 3)
#define F_INDICATOR  (1u << 4)
#define F_TAP_FULL   (1u << 5)
#define F_DEFAULT    (F_INDICATOR | F_TAP_FULL)   /* Apple varsayılanı: gösterge açık; dokun-tam açık (kullanıcı 2026-12-07) */

typedef struct {
    char    id[48];   /* paket adı; daha uzunsa ilk 47 karakter (karşılaştırma da 47 karakterle) */
    uint8_t cat;
    uint8_t mode;     /* np_app_mode_t */
} np_app_t;

static volatile uint32_t s_flags = F_DEFAULT;
static np_app_t          s_apps[NP_APPS_MAX];   /* 0 = en son görülen; 800 B iç RAM (NVS yazımı PSRAM'den yapılmasın) */
static size_t            s_napps = 0;
static SemaphoreHandle_t s_lock = NULL;
static volatile bool     s_save_pending = false;

/* ─── NVS ───────────────────────────────────────────────────────────────────── */

static void save_flags(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "flags", (uint8_t)s_flags);
    nvs_commit(h); nvs_close(h);
}

static void save_apps(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);   /* tablo yazım boyunca tutarlı kalsın (seyrek; kısa) */
    if (s_napps) nvs_set_blob(h, "apps", s_apps, s_napps * sizeof(np_app_t));
    else         nvs_erase_key(h, "apps");
    xSemaphoreGive(s_lock);
    nvs_commit(h); nvs_close(h);
}

/* BLE görevinden yeni uygulama: yazım UI görevine (flash yazımı NimBLE yığınında yapılmaz) */
static void async_save_apps(void*) { s_save_pending = false; save_apps(); }
static void request_save_apps(void)
{
    if (s_save_pending) return;
    s_save_pending = true;
    lv_async_call(async_save_apps, NULL);
}

void notif_prefs_init(void)
{
    if (s_lock) return;
    s_lock = xSemaphoreCreateMutex();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t f;
        if (nvs_get_u8(h, "flags", &f) == ESP_OK) s_flags = f;
        size_t sz = sizeof s_apps;
        if (nvs_get_blob(h, "apps", s_apps, &sz) == ESP_OK) {
            s_napps = sz / sizeof(np_app_t);
            if (s_napps > NP_APPS_MAX) s_napps = NP_APPS_MAX;
            for (size_t i = 0; i < s_napps; i++) { s_apps[i].id[sizeof s_apps[i].id - 1] = 0; if (s_apps[i].mode > NP_APP_OFF) s_apps[i].mode = NP_APP_ALLOW; }
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "init: flags=0x%02x, %u uygulama", (unsigned)s_flags, (unsigned)s_napps);
}

/* ─── Bayraklar ─────────────────────────────────────────────────────────────── */

static inline bool fget(uint32_t b) { return (s_flags & b) != 0; }
static void fset(uint32_t b, bool on)
{
    const uint32_t nf = on ? (s_flags | b) : (s_flags & ~b);
    if (nf == s_flags) return;
    s_flags = nf;
    save_flags();   /* yalnız kullanıcı değiştirince: seyrek flash yazımı (guc-kurallari §2.10) */
}

bool notif_prefs_silent(void)    { return fget(F_SILENT); }
bool notif_prefs_dnd(void)       { return fget(F_DND); }
bool notif_prefs_dnd_sleep(void) { return fget(F_DND_SLEEP); }
bool notif_prefs_privacy(void)   { return fget(F_PRIVACY); }
bool notif_prefs_indicator(void) { return fget(F_INDICATOR); }
bool notif_prefs_tap_full(void)  { return fget(F_TAP_FULL); }
void notif_prefs_set_silent(bool on)    { fset(F_SILENT, on); }
void notif_prefs_set_dnd(bool on)       { fset(F_DND, on); }
void notif_prefs_set_dnd_sleep(bool on) { fset(F_DND_SLEEP, on); }
void notif_prefs_set_privacy(bool on)   { fset(F_PRIVACY, on); }
void notif_prefs_set_indicator(bool on) { fset(F_INDICATOR, on); }
void notif_prefs_set_tap_full(bool on)  { fset(F_TAP_FULL, on); }

bool notif_prefs_in_sleep_window(void)
{
    time_t now = time(NULL);
    if (now < 1700000000) return false;   /* saat ayarlı değil */
    bool en; uint8_t on_h, off_h, br;
    power_service_night_get(&en, &on_h, &off_h, &br);   /* gece penceresi (varsayılan 21–07); "en" parlaklık sınırı içindir */
    (void)en; (void)br;
    struct tm t; localtime_r(&now, &t);
    const int h = t.tm_hour;
    if (on_h == off_h) return false;
    return on_h > off_h ? (h >= on_h || h < off_h) : (h >= on_h && h < off_h);
}

/* Uyku penceresinde kullanıcı DND'yi kapattıysa bu pencere için atla (Apple: zamanlanmış Focus elle kapatılınca bir
 * sonraki zamana kadar kapalı). Yalnız RAM; pencere bitince sıfırlanır. */
static volatile bool s_sleep_skip = false;

bool notif_prefs_dnd_active(void)
{
    if (fget(F_DND)) return true;
    if (!fget(F_DND_SLEEP)) return false;
    const bool win = notif_prefs_in_sleep_window();
    if (!win) { s_sleep_skip = false; return false; }
    return !s_sleep_skip;
}

void notif_prefs_toggle_dnd(void)
{
    if (notif_prefs_dnd_active()) {
        fset(F_DND, false);
        if (fget(F_DND_SLEEP) && notif_prefs_in_sleep_window()) s_sleep_skip = true;
    } else {
        s_sleep_skip = false;
        fset(F_DND, true);
    }
}

/* ─── Uygulamalar ───────────────────────────────────────────────────────────── */

static int find_app(const char* id)
{
    for (size_t i = 0; i < s_napps; i++) if (strncmp(s_apps[i].id, id, sizeof s_apps[i].id - 1) == 0) return (int)i;
    return -1;
}

np_app_mode_t notif_prefs_app_mode(const char* app_id)
{
    if (!app_id || !app_id[0] || !s_lock) return NP_APP_ALLOW;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int i = find_app(app_id);
    const np_app_mode_t m = i >= 0 ? (np_app_mode_t)s_apps[i].mode : NP_APP_ALLOW;
    xSemaphoreGive(s_lock);
    return m;
}

/* listenin başına ekle (en son görülen önde); doluysa "Allow"daki en eskiyi düşür, hepsi özelse en eskiyi */
static int insert_front_locked(const char* id, uint8_t cat)
{
    if (s_napps >= NP_APPS_MAX) {
        int drop = (int)NP_APPS_MAX - 1;
        for (int k = (int)NP_APPS_MAX - 1; k >= 0; k--) if (s_apps[k].mode == NP_APP_ALLOW) { drop = k; break; }
        memmove(&s_apps[drop], &s_apps[drop + 1], (NP_APPS_MAX - 1 - drop) * sizeof(np_app_t));
        s_napps = NP_APPS_MAX - 1;
    }
    memmove(&s_apps[1], &s_apps[0], s_napps * sizeof(np_app_t));
    memset(&s_apps[0], 0, sizeof(np_app_t));
    snprintf(s_apps[0].id, sizeof s_apps[0].id, "%s", id);
    s_apps[0].cat = cat; s_apps[0].mode = NP_APP_ALLOW;
    s_napps++;
    return 0;
}

void notif_prefs_set_app_mode(const char* app_id, np_app_mode_t m)
{
    if (!app_id || !app_id[0] || !s_lock || m > NP_APP_OFF) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int i = find_app(app_id);
    if (i < 0) i = insert_front_locked(app_id, 0);
    const bool changed = s_apps[i].mode != (uint8_t)m;
    s_apps[i].mode = (uint8_t)m;
    xSemaphoreGive(s_lock);
    if (changed) save_apps();   /* UI / komut görevinden: doğrudan */
}

void notif_prefs_note_app(const char* app_id, uint8_t category)
{
    if (!app_id || !app_id[0] || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool added = false;
    if (find_app(app_id) < 0) { insert_front_locked(app_id, category); added = true; }
    xSemaphoreGive(s_lock);
    if (added) { ESP_LOGI(TAG, "yeni uygulama: %s", app_id); request_save_apps(); }
}

size_t notif_prefs_app_count(void) { return s_napps; }

bool notif_prefs_app_at(size_t i, char* app_id, size_t n, uint8_t* category, np_app_mode_t* mode)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool ok = i < s_napps;
    if (ok) {
        if (app_id && n) snprintf(app_id, n, "%s", s_apps[i].id);
        if (category) *category = s_apps[i].cat;
        if (mode) *mode = (np_app_mode_t)s_apps[i].mode;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

const char* notif_prefs_mode_name(np_app_mode_t m)
{
    switch (m) {
        case NP_APP_CENTER: return "Center";
        case NP_APP_OFF:    return "Off";
        default:            return "Allow";
    }
}

/* ─── Teslim kararı ─────────────────────────────────────────────────────────── */

np_delivery_t notif_prefs_delivery(const notification_entry_t* n)
{
    np_delivery_t d = {};
    if (!n || !n->alert || !n->title[0]) return d;   /* eski / sessiz teslim / içeriksiz taslak: yalnız liste */
    if (n->category == NOTIF_CAT_INCOMING_CALL) return d;   /* arama: call_screen (notif_prefs_call_allowed) */
    if (notif_prefs_app_mode(n->app_id) != NP_APP_ALLOW) return d;   /* Center: yalnız Bildirim Merkezi */
    if (notif_prefs_dnd_active()) return d;                          /* DND: bant / uyandırma / titreşim yok */
    d.banner   = true;
    d.wake     = true;
    d.haptic   = !notif_prefs_silent();
    d.privacy  = notif_prefs_privacy();
    d.tap_full = notif_prefs_tap_full() || d.privacy;   /* gizlilikte ayrıntı her zaman dokununca */
    return d;
}

bool notif_prefs_call_allowed(const notification_entry_t* n)
{
    if (notif_prefs_dnd_active()) return false;
    return !n || notif_prefs_app_mode(n->app_id) == NP_APP_ALLOW;
}

bool notif_prefs_call_haptic(void) { return !notif_prefs_silent(); }

/* ─── Seri komut ────────────────────────────────────────────────────────────── */

static int parse_onoff(const char* s)
{
    if (!s) return -1;
    if (!strcasecmp(s, "on") || !strcasecmp(s, "ac") || !strcmp(s, "1")) return 1;
    if (!strcasecmp(s, "off") || !strcasecmp(s, "kapat") || !strcmp(s, "0")) return 0;
    return -1;
}

void notif_prefs_cmd(const char* args, void (*emit)(const char* line))
{
    static char b[160];   /* komut görevinin yığını dar */
    char buf[96]; snprintf(buf, sizeof buf, "%s", args ? args : "");
    char* save = NULL;
    const char* a = strtok_r(buf, " \t", &save);
    const char* v = a ? strtok_r(NULL, " \t", &save) : NULL;

    if (a && !strcasecmp(a, "uygulama")) {
        const char* m = v ? strtok_r(NULL, " \t", &save) : NULL;
        np_app_mode_t mode;
        if (m && !strcasecmp(m, "izin")) mode = NP_APP_ALLOW;
        else if (m && !strcasecmp(m, "merkez")) mode = NP_APP_CENTER;
        else if (m && !strcasecmp(m, "kapali")) mode = NP_APP_OFF;
        else { emit("[cmd] ERR: bildirim uygulama <paket|no> izin|merkez|kapali"); return; }
        char id[64] = {};
        if (v[0] >= '0' && v[0] <= '9' && strlen(v) <= 2) {   /* listedeki sıra numarası */
            if (!notif_prefs_app_at((size_t)atoi(v), id, sizeof id, NULL, NULL)) { emit("[cmd] ERR: boyle numara yok"); return; }
        } else snprintf(id, sizeof id, "%s", v);
        notif_prefs_set_app_mode(id, mode);
        snprintf(b, sizeof b, "[cmd] OK: %s -> %s", id, notif_prefs_mode_name(mode)); emit(b);
        return;
    }
    if (a) {
        const int on = parse_onoff(v);
        void (*set)(bool) = NULL;
        if      (!strcasecmp(a, "sessiz"))   set = notif_prefs_set_silent;
        else if (!strcasecmp(a, "rahatsiz")) set = notif_prefs_set_dnd;
        else if (!strcasecmp(a, "uyku"))     set = notif_prefs_set_dnd_sleep;
        else if (!strcasecmp(a, "gizlilik")) set = notif_prefs_set_privacy;
        else if (!strcasecmp(a, "gosterge")) set = notif_prefs_set_indicator;
        else if (!strcasecmp(a, "dokun"))    set = notif_prefs_set_tap_full;
        if (!set || on < 0) {
            emit("[cmd] ERR: bildirim [sessiz|rahatsiz|uyku|gizlilik|gosterge|dokun on|off] | uygulama <paket|no> izin|merkez|kapali");
            return;
        }
        set(on != 0);
    }
    snprintf(b, sizeof b, "[cmd] bildirim: sessiz=%d rahatsiz=%d uyku=%d (uyku penceresi=%d, DND etkin=%d) gizlilik=%d gosterge=%d dokun=%d",
             notif_prefs_silent(), notif_prefs_dnd(), notif_prefs_dnd_sleep(), notif_prefs_in_sleep_window(),
             notif_prefs_dnd_active(), notif_prefs_privacy(), notif_prefs_indicator(), notif_prefs_tap_full());
    emit(b);
    size_t unread = 0, total = notification_store_count();
    unread = notification_store_unread_count();
    snprintf(b, sizeof b, "[cmd] merkez: %u bildirim, %u okunmamis", (unsigned)total, (unsigned)unread); emit(b);
    for (size_t i = 0; i < notif_prefs_app_count(); i++) {
        char id[64]; np_app_mode_t m;
        if (!notif_prefs_app_at(i, id, sizeof id, NULL, &m)) break;
        snprintf(b, sizeof b, "[cmd]  %u %-6s %s", (unsigned)i, notif_prefs_mode_name(m), id); emit(b);
    }
    emit("[cmd] OK: bildirim");
}
