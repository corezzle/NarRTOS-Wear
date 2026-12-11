/**
 * @file notification_store.cpp
 * @brief Ring-buffer notification store, single-listener model.
 *
 * Implementation notes:
 *   - Ring buffer: head = next write slot. Wrap-around overwrites oldest.
 *   - Iteration: en yeni → en eski, head'den geriye yürür.
 *   - Mutex koruma: BLE task add/remove, UI task read iterate.
 *   - Listener callback BLE task'tan tetiklenebilir — UI must lv_async_call.
 */

#include <esp_attr.h>
#include "../assets/emoji_noto.h"
#include "notification_store.h"
#include "notif_prefs.h"
#include <ctype.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <string.h>
#include <algorithm>

static const char* TAG = "NotifStore";

static SemaphoreHandle_t       s_lock         = NULL;
EXT_RAM_BSS_ATTR static notification_entry_t    s_buf[NOTIF_STORE_CAPACITY];   /* 2026-12-06: 9,7 KB PSRAM'e */
static size_t                  s_count        = 0;   /* doluluk (0..CAPACITY) */
static size_t                  s_head         = 0;   /* sıradaki yazma slot'u */

/* v1.4.70 — multi-listener support. Banner service + Notifications app
 * aynı anda dinler. Slot doluluğu compile-time bound (NOTIF_LISTENERS_MAX). */
typedef struct {
    notif_store_listener_t cb;
    void*                  ud;
} listener_slot_t;

static listener_slot_t s_listeners[NOTIF_LISTENERS_MAX] = {0};

/* ─── Helpers ──────────────────────────────────────────────────────────────── */

static inline size_t idx_logical_to_phys(size_t logical)
{
    /* logical=0 en yeni (head-1), logical=count-1 en eski.
     * Phys index = (head - 1 - logical + CAPACITY) % CAPACITY. */
    return (s_head + NOTIF_STORE_CAPACITY - 1 - logical) % NOTIF_STORE_CAPACITY;
}

/* UID ile fiziksel slot index'i bul. -1 = bulunamadı. */
static int find_phys_by_uid(uint32_t uid)
{
    for (size_t i = 0; i < s_count; i++) {
        size_t p = idx_logical_to_phys(i);
        if (s_buf[p].uid == uid) return (int)p;
    }
    return -1;
}

static void notify_listener(notif_event_type_t evt, uint32_t uid)
{
    /* listener'ları lock dışında çağır → caller stack overflow / re-entry yok.
     * Caller mutex hold etmiyor olmalı — burada açıkça lock release sonrası
     * çağrılıyor (add/remove functions'ta). */
    for (size_t i = 0; i < NOTIF_LISTENERS_MAX; i++) {
        if (s_listeners[i].cb) {
            s_listeners[i].cb(evt, uid, s_listeners[i].ud);
        }
    }
}

/* ─── Init ─────────────────────────────────────────────────────────────────── */

void notification_store_init(void)
{
    if (s_lock) return;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "mutex create fail");
        return;
    }
    s_count = 0;
    s_head  = 0;
    memset(s_buf, 0, sizeof(s_buf));
    notif_prefs_init();   /* 2026-12-07: bildirim tercihleri (NVS) — açılışta tek görev */
    ESP_LOGI(TAG, "init OK (capacity=%d)", NOTIF_STORE_CAPACITY);
}

/* ─── Add / Modify ─────────────────────────────────────────────────────────── */


/* 2026-12-05: bildirim metni yazı tipine uydurulur. notif_font_* yalnız ASCII + Latin-1 + Türkçe (Ğğ İı Şş)
 * içeriyor; emoji ve diğer simgeler ekranda boş kalıyordu. Yaygın emojiler metin karşılığına çevrilir,
 * görünmez birleştiriciler / ten rengi / varyasyon seçicileri atılır, tanınmayan emoji silinir, başka
 * alfabe karakterleri '?' olur. */
static const struct { uint32_t cp; const char* txt; } k_emoji[] = {
    {0x2764, "<3"}, {0x1F9E1, "<3"}, {0x1F49B, "<3"}, {0x1F49A, "<3"}, {0x1F499, "<3"}, {0x1F49C, "<3"},
    {0x1F5A4, "<3"}, {0x1F90D, "<3"}, {0x1F495, "<3"}, {0x1F496, "<3"}, {0x1F497, "<3"}, {0x1F498, "<3"},
    {0x1F49D, "<3"}, {0x1F49E, "<3"}, {0x1F493, "<3"}, {0x1F60D, "<3"}, {0x1F970, "<3"}, {0x1F618, ":*"},
    {0x1F617, ":*"}, {0x1F619, ":*"}, {0x1F61A, ":*"}, {0x1F48B, ":*"},
    {0x1F600, ":D"}, {0x1F603, ":D"}, {0x1F604, ":D"}, {0x1F601, ":D"}, {0x1F606, "xD"}, {0x1F605, ":')"},
    {0x1F602, ":'D"}, {0x1F923, ":'D"}, {0x1F642, ":)"}, {0x1F60A, ":)"}, {0x263A, ":)"}, {0x1F607, "O:)"},
    {0x1F609, ";)"}, {0x1F60B, ":P"}, {0x1F61B, ":P"}, {0x1F61C, ";P"}, {0x1F61D, "xP"}, {0x1F60E, "B)"},
    {0x1F914, ":/"}, {0x1F610, ":|"}, {0x1F611, ":|"}, {0x1F612, ":/"}, {0x1F644, ":/"}, {0x1F60F, ";)"},
    {0x1F614, ":("}, {0x1F61E, ":("}, {0x1F641, ":("}, {0x2639, ":("}, {0x1F622, ":'("}, {0x1F62D, ":'("},
    {0x1F621, ">:("}, {0x1F620, ">:("}, {0x1F92C, ">:("}, {0x1F62E, ":O"}, {0x1F632, ":O"}, {0x1F631, ":O"},
    {0x1F633, ":$"}, {0x1F97A, ":("}, {0x1F634, "zzz"}, {0x1F92A, ";P"}, {0x1F917, "*sarilma*"},
    {0x1F44D, "(y)"}, {0x1F44E, "(n)"}, {0x1F44C, "ok"}, {0x270C, "V"}, {0x1F44F, "*alkis*"},
    {0x1F64F, "*dua*"}, {0x1F64C, "\\o/"}, {0x1F4AA, "*guc*"}, {0x1F44B, "*el*"}, {0x1F525, "*ates*"},
    {0x2728, "*"}, {0x2B50, "*"}, {0x1F31F, "*"}, {0x1F389, "*kutlama*"}, {0x1F382, "*pasta*"},
    {0x1F381, "*hediye*"}, {0x1F339, "@>-"}, {0x1F338, "*cicek*"}, {0x2705, "[v]"}, {0x2714, "v"},
    {0x274C, "[x]"}, {0x2716, "x"}, {0x26A0, "!"}, {0x2757, "!"}, {0x2753, "?"}, {0x1F4AF, "100"},
    {0x1F440, "o.o"}, {0x1F937, "-\\_(o_o)_/-"}, {0x1F926, "*facepalm*"}, {0x1F4F7, "[foto]"},
    {0x1F4F8, "[foto]"}, {0x1F3A4, "[ses]"}, {0x1F4CE, "[ek]"}, {0x1F4CD, "[konum]"}, {0x1F4DE, "[tel]"},
    {0x260E, "[tel]"}, {0x1F4F9, "[video]"}, {0x1F3B5, "~"}, {0x1F3B6, "~~"},
};

static bool font_has(uint32_t cp)
{
    return (cp >= 32 && cp <= 126) || (cp >= 160 && cp <= 255) || cp == 286 || cp == 287 ||
           cp == 304 || cp == 305 || cp == 350 || cp == 351;
}

static void sanitize_text(char* s, size_t cap)
{
    if (!s || !cap) return;
    static char out[300]; size_t o = 0;   /* NimBLE host görevinde çağrılır (yığın dar); store kilidi altında, tek kullanıcı */
    const unsigned char* p = (const unsigned char*)s;
    while (*p && o + 1 < sizeof out) {
        uint32_t cp; int n;
        if (*p < 0x80)              { cp = *p; n = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; n = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; n = 3; }
        else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; n = 4; }
        else { p++; continue; }
        int ok = 1;
        for (int i = 1; i < n; i++) { if ((p[i] & 0xC0) != 0x80) { ok = 0; break; } cp = (cp << 6) | (p[i] & 0x3F); }
        if (!ok) { p++; continue; }
        const unsigned char* seg = p; p += n;
        if (cp == 0xFE0F || cp == 0xFE0E || cp == 0x200D || cp == 0x20E3 || (cp >= 0x1F3FB && cp <= 0x1F3FF)) continue;
        /* 2026-12-06: gömülü Noto Emoji görseli olan emoji olduğu gibi kalır (bildirim yazı tiplerine yedek imgfont) */
        if (font_has(cp) || cp == '\n' || emoji_noto_get(cp)) {
            if (o + n < sizeof out) { memcpy(out + o, seg, n); o += n; }
            continue;
        }
        const char* rep = NULL;
        for (size_t i = 0; i < sizeof(k_emoji) / sizeof(k_emoji[0]); i++) if (k_emoji[i].cp == cp) { rep = k_emoji[i].txt; break; }
        const bool emoji = (cp >= 0x1F000) || (cp >= 0x2190 && cp <= 0x2BFF) || (cp >= 0x2000 && cp <= 0x206F);
        if (!rep) {
            if (cp == 0x2018 || cp == 0x2019) rep = "'";
            else if (cp == 0x201C || cp == 0x201D) rep = "\"";
            else if (cp == 0x2013 || cp == 0x2014) rep = "-";
            else if (cp == 0x2026) rep = "...";
            else if (emoji) rep = "";
            else rep = "?";
        }
        size_t l = strlen(rep);
        if (l && o > 0 && out[o - 1] != ' ' && isalnum((unsigned char)rep[0]) == 0 && o + 1 < sizeof out) { /* yapışık emoji ayrılsın */ }
        if (o + l < sizeof out) { memcpy(out + o, rep, l); o += l; }
    }
    out[o] = 0;
    /* hedef sığmazsa UTF-8 dizisini bölmeden kes */
    size_t len = strlen(out);
    if (len >= cap) { len = cap - 1; while (len > 0 && ((unsigned char)out[len] & 0xC0) == 0x80) len--; }
    memcpy(s, out, len); s[len] = 0;
}

void notification_store_add(const notification_entry_t* entry, bool is_modify)
{
    if (!s_lock || !entry) return;

    notif_event_type_t event;
    uint32_t           uid = entry->uid;

    /* 2026-12-07 Apple "Notifications Off": bu uygulamanın bildirimi saate hiç gelmez. ANCS'de paket adı içerikle
     * (MODIFY) gelir; varsa taslak silinir. Uygulama "görülen" listesine yine girer (Ayarlar'dan geri açılabilsin). */
    if (entry->app_id[0]) {
        notif_prefs_note_app(entry->app_id, (uint8_t)entry->category);
        if (notif_prefs_app_mode(entry->app_id) == NP_APP_OFF) {
            ESP_LOGI(TAG, "uid=%lu app=%s kapali (Notifications Off), alinmadi", (unsigned long)uid, entry->app_id);
            notification_store_remove(uid);
            return;
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* Existing UID var mı? → modify path */
    int existing = find_phys_by_uid(uid);
    notification_entry_t* dst;
    if (existing >= 0) {
        const bool unread = s_buf[existing].unread;   /* okunmamışlık MODIFY'da korunur */
        s_buf[existing] = *entry;
        dst = &s_buf[existing];
        dst->unread = unread;
        event = NOTIF_EVENT_MODIFIED;
    } else {
        /* Yeni entry — head slot'a yaz, head ilerlet, count cap'le */
        s_buf[s_head] = *entry;
        dst = &s_buf[s_head];
        dst->unread = !entry->pre_existing;   /* bastırılan (Center / DND) bildirim de okunmamış girer */
        s_head = (s_head + 1) % NOTIF_STORE_CAPACITY;
        if (s_count < NOTIF_STORE_CAPACITY) s_count++;
        event = NOTIF_EVENT_ADDED;
    }

    /* is_modify flag caller'ın hint'i; existing check ile zaten doğru olay
     * çıkar ama log + edge case için referans olarak tutuyoruz. */
    (void)is_modify;
    sanitize_text(dst->title, sizeof dst->title);
    sanitize_text(dst->subtitle, sizeof dst->subtitle);
    sanitize_text(dst->message, sizeof dst->message);

    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "%s uid=%lu app=%s title=\"%s\"",
             event == NOTIF_EVENT_ADDED ? "ADD" : "MOD",
             (unsigned long)uid, entry->app_id, entry->title);

    notify_listener(event, uid);
}

/* ─── Remove ───────────────────────────────────────────────────────────────── */

void notification_store_remove(uint32_t uid)
{
    if (!s_lock) return;

    bool found = false;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    int phys = find_phys_by_uid(uid);
    if (phys >= 0) {
        /* 2026-12-05: eskiden yığında 20 girişlik geçici dizi (~9,6 KB) vardı; NimBLE host görevinin yığını
         * 8 KB, telefonda bildirim silinince taşıyordu. Artık yerinde: halka doluyken en eskisi s_head'de
         * (döndürülüp slot 0'a alınır), değilken 0..s_count-1 zaten eskiden yeniye sıralı. Silinen giriş
         * memmove ile kapatılır. */
        if (s_count == NOTIF_STORE_CAPACITY && s_head != 0) {
            std::rotate(s_buf, s_buf + s_head, s_buf + NOTIF_STORE_CAPACITY);
            phys = (phys + NOTIF_STORE_CAPACITY - (int)s_head) % NOTIF_STORE_CAPACITY;
        }
        size_t tail = s_count - 1 - (size_t)phys;
        if (tail) memmove(&s_buf[phys], &s_buf[phys + 1], tail * sizeof(s_buf[0]));
        s_count--;
        s_head = s_count;
        memset(&s_buf[s_count], 0, (NOTIF_STORE_CAPACITY - s_count) * sizeof(s_buf[0]));
        found = true;
    }

    xSemaphoreGive(s_lock);

    if (found) {
        ESP_LOGI(TAG, "REMOVE uid=%lu", (unsigned long)uid);
        notify_listener(NOTIF_EVENT_REMOVED, uid);
    }
}

/* ─── Clear ────────────────────────────────────────────────────────────────── */

void notification_store_clear(void)
{
    if (!s_lock) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_count = 0;
    s_head  = 0;
    memset(s_buf, 0, sizeof(s_buf));
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "CLEAR all notifications");
    notify_listener(NOTIF_EVENT_CLEARED, 0);
}

/* ─── Read API ─────────────────────────────────────────────────────────────── */

size_t notification_store_count(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t c = s_count;
    xSemaphoreGive(s_lock);
    return c;
}

const notification_entry_t* notification_store_at(size_t idx)
{
    if (!s_lock) return NULL;
    /* No lock around the returned pointer — caller'a snapshot uyarısı header'da.
     * UI tek frame'de okuyup bitirir, race window ihmal edilebilir küçüklükte.
     * Eğer paranoid olursak: read-copy-update yapılabilir (yeni alloc döndür). */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx >= s_count) {
        xSemaphoreGive(s_lock);
        return NULL;
    }
    size_t phys = idx_logical_to_phys(idx);
    const notification_entry_t* p = &s_buf[phys];
    xSemaphoreGive(s_lock);
    return p;
}

size_t notification_store_unread_count(void)
{
    if (!s_lock) return 0;
    size_t n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < s_count; i++) if (s_buf[idx_logical_to_phys(i)].unread) n++;
    xSemaphoreGive(s_lock);
    return n;
}

void notification_store_mark_all_read(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < s_count; i++) s_buf[idx_logical_to_phys(i)].unread = false;
    xSemaphoreGive(s_lock);
}

void notification_store_mark_read(uint32_t uid)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int p = find_phys_by_uid(uid);
    if (p >= 0) s_buf[p].unread = false;
    xSemaphoreGive(s_lock);
}

const notification_entry_t* notification_store_get(uint32_t uid)
{
    if (!s_lock) return NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int phys = find_phys_by_uid(uid);
    const notification_entry_t* p = (phys >= 0) ? &s_buf[phys] : NULL;
    xSemaphoreGive(s_lock);
    return p;
}

void notification_store_add_listener(notif_store_listener_t cb, void* user_data)
{
    if (!cb) return;
    /* Duplicate check */
    for (size_t i = 0; i < NOTIF_LISTENERS_MAX; i++) {
        if (s_listeners[i].cb == cb && s_listeners[i].ud == user_data) return;
    }
    /* Boş slot bul */
    for (size_t i = 0; i < NOTIF_LISTENERS_MAX; i++) {
        if (!s_listeners[i].cb) {
            s_listeners[i].cb = cb;
            s_listeners[i].ud = user_data;
            return;
        }
    }
    ESP_LOGW(TAG, "add_listener: slots full (max %d)", NOTIF_LISTENERS_MAX);
}

void notification_store_remove_listener(notif_store_listener_t cb, void* user_data)
{
    for (size_t i = 0; i < NOTIF_LISTENERS_MAX; i++) {
        if (s_listeners[i].cb == cb && s_listeners[i].ud == user_data) {
            s_listeners[i].cb = NULL;
            s_listeners[i].ud = NULL;
            return;
        }
    }
}

/* Backward compat — eski single-listener API. */
void notification_store_set_listener(notif_store_listener_t cb, void* user_data)
{
    notification_store_add_listener(cb, user_data);
}
