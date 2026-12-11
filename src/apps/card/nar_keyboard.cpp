/**
 * @file nar_keyboard.cpp
 * @brief Apple Watch boyutlarında QWERTY klavye + küçük tuş düzeltmesi. Bkz. nar_keyboard.h.
 */
#include "nar_keyboard.h"
#include "../../services/ui_service.h"
#include "../../services/power_service.h"
#include <math.h>
#include <string.h>
#include <stdio.h>

#define KW   39          /* tuş genişliği (px) */
#define KH   52          /* tuş yüksekliği */
#define KG   2           /* aralık */
#define Y0   150         /* ilk satır üstü */
#define MAXK 48
#define LAMBDA 0.6f      /* dil modeli ağırlığı (ölçülecek) */
#define ANCHOR 0.30f     /* tuş merkezinden ±%30 içi = kesin bölge (iç %60) */

typedef struct { int16_t x, y, w, h; const char* lab; char ch; uint8_t kind; } key_t;   /* kind: 0 harf 1 boşluk 2 sil 3 mod 4 tamam 5 büyük */
enum { K_CHR = 0, K_SPACE, K_DEL, K_MODE, K_OK, K_SHIFT };

static lv_obj_t*        s_root = NULL, *s_txt = NULL, *s_keys = NULL, *s_bubble = NULL, *s_blab = NULL;
static key_t            s_k[MAXK]; static int s_nk = 0;
static char             s_buf[256]; static size_t s_len = 0, s_max = 0;
static bool             s_sym = false, s_shift = false;
static nar_kb_done_cb_t s_cb = NULL;
static int              s_pressed = -1;
static lv_timer_t*      s_del_rep = NULL;

/* İngilizce harf sıklığı (%, Lewand 2000 tablosu — kaynak bellekten, doğrulanacak) */
static const float k_uni[26] = {8.2f,1.5f,2.8f,4.3f,12.7f,2.2f,2.0f,6.1f,7.0f,0.15f,0.77f,4.0f,2.4f,
                                6.7f,7.5f,1.9f,0.095f,6.0f,6.3f,9.1f,2.8f,0.98f,2.4f,0.15f,2.0f,0.074f};

static float lm_logp(char c)
{
    /* URL kalıpları: bağlamdaki son karakterlere göre beklenen sonraki karakter güçlü artırılır */
    const char* t = s_buf; const size_t n = s_len;
    static const struct { const char* pre; char nxt; } k_pat[] = {
        {"h", 't'}, {"ht", 't'}, {"htt", 'p'}, {"http", 's'}, {"https", ':'}, {":", '/'}, {":/", '/'}, {"w", 'w'}, {"ww", 'w'},
        {"www", '.'}, {".c", 'o'}, {".co", 'm'}, {".o", 'r'}, {".or", 'g'}, {".n", 'e'}, {".ne", 't'}, {"q", 'u'},
    };
    for (size_t i = 0; i < sizeof k_pat / sizeof k_pat[0]; i++) {
        const size_t l = strlen(k_pat[i].pre);
        if (n >= l && !strncmp(t + n - l, k_pat[i].pre, l) && (n == l || t[n - l - 1] == '/' || t[n - l - 1] == '.' || l >= 2 || k_pat[i].pre[0] != 'h'))
            if (c == k_pat[i].nxt) return logf(0.5f);
    }
    if (c >= 'a' && c <= 'z') return logf(k_uni[c - 'a'] / 100.0f);
    return logf(0.01f);
}

static void refresh_text(void)
{
    if (!s_txt) return;
    s_buf[s_len] = 0;
    lv_label_set_text(s_txt, s_len ? s_buf : "");
}

static void add_key(int16_t x, int16_t y, int16_t w, const char* lab, char ch, uint8_t kind)
{
    if (s_nk >= MAXK) return;
    key_t* k = &s_k[s_nk++]; k->x = x; k->y = y; k->w = w; k->h = KH; k->lab = lab; k->ch = ch; k->kind = kind;
    lv_obj_t* o = lv_obj_create(s_keys);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y); lv_obj_set_size(o, w, KH);
    lv_obj_set_style_radius(o, 10, 0);
    lv_obj_set_style_bg_color(o, kind == K_CHR || kind == K_SPACE ? lv_color_make(0x3A, 0x3A, 0x3C) :
                              kind == K_OK ? lv_color_make(0x0A, 0x84, 0xFF) : lv_color_make(0x22, 0x22, 0x24), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_clear_flag(o, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_t* l = lv_label_create(o);
    lv_obj_set_style_text_font(l, kind == K_CHR ? &lv_font_montserrat_24 : &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    char b[4] = {0};
    if (kind == K_CHR && ch >= 'a' && ch <= 'z' && s_shift) { b[0] = (char)(ch - 32); lv_label_set_text(l, b); }
    else lv_label_set_text(l, lab);
    lv_obj_center(l);
}

static void layout(void)
{
    lv_obj_clean(s_keys); s_nk = 0;
    static const char* const L[3] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
    static const char* const S[3] = {"1234567890", "-/:;()&@\"", ".,?!'#%_"};
    const char* const* R = s_sym ? S : L;
    static char labs[3][12][2];
    for (int r = 0; r < 3; r++) {
        const int n = (int)strlen(R[r]);
        const int rw = n * KW + (n - 1) * KG;
        int x = (410 - rw) / 2;
        if (r == 2 && !s_sym) x += 0;
        for (int i = 0; i < n; i++) {
            labs[r][i][0] = R[r][i]; labs[r][i][1] = 0;
            add_key((int16_t)(x + i * (KW + KG)), (int16_t)(Y0 + r * (KH + 4)), KW, labs[r][i], R[r][i], K_CHR);
        }
    }
    /* 3. satırın yanları: büyük harf (harflerde) / sil */
    const int y2 = Y0 + 2 * (KH + 4);
    if (!s_sym) add_key(14, (int16_t)y2, 48, s_shift ? LV_SYMBOL_UP : LV_SYMBOL_UP, 0, K_SHIFT);
    add_key(410 - 14 - 48, (int16_t)y2, 48, LV_SYMBOL_BACKSPACE, 0, K_DEL);
    /* alt satır: 123 / boşluk / . / Done — alt köşe kavisinde kalmasın diye içeride */
    const int y3 = Y0 + 3 * (KH + 4);
    add_key(40, (int16_t)y3, 70, s_sym ? "ABC" : "123", 0, K_MODE);
    add_key(116, (int16_t)y3, 112, "space", ' ', K_SPACE);
    add_key(234, (int16_t)y3, 44, ".", '.', K_CHR);
    add_key(284, (int16_t)y3, 86, "Done", 0, K_OK);
}

/* Bırakılan noktaya en olası tuş: çapa kuralı, sonra dokunma modeli + dil modeli */
static int decode(int px, int py)
{
    int best = -1; float bs = -1e30f;
    for (int i = 0; i < s_nk; i++) {
        const key_t* k = &s_k[i];
        const float cx = k->x + k->w * 0.5f, cy = k->y + k->h * 0.5f;
        const float dx = (px - cx) / (k->w * 0.5f), dy = (py - cy) / (k->h * 0.5f);   /* tuşa göre normal */
        if (fabsf(dx) <= ANCHOR * 2 && fabsf(dy) <= ANCHOR * 2) return i;            /* iç %60: kesin */
        float sc = -0.5f * (dx * dx + dy * dy);                                       /* σ = yarı boyut */
        if (k->kind == K_CHR && k->ch) sc += LAMBDA * lm_logp(k->ch);
        else if (k->kind != K_CHR) { if (fabsf(dx) > 1.0f || fabsf(dy) > 1.0f) continue; } /* işlev tuşları: yalnız içi */
        if (sc > bs) { bs = sc; best = i; }
    }
    /* çok uzak dokunuş (en yakın tuşa > 1,5 tuş) yok sayılır */
    if (best >= 0) {
        const key_t* k = &s_k[best];
        if (fabsf(px - (k->x + k->w * 0.5f)) > k->w * 1.5f || fabsf(py - (k->y + k->h * 0.5f)) > k->h * 1.2f) return -1;
    }
    return best;
}

static void close_kb(bool ok)
{
    nar_kb_done_cb_t cb = s_cb; s_cb = NULL;
    if (s_del_rep) { lv_timer_delete(s_del_rep); s_del_rep = NULL; }
    s_buf[s_len] = 0;
    char out[256]; memcpy(out, s_buf, s_len + 1);
    ui_service_lock_swipe(false);
    if (s_root) { lv_obj_delete_async(s_root); s_root = NULL; }
    s_txt = s_keys = s_bubble = s_blab = NULL;
    if (cb) cb(out, ok);
}

static void del_one(void) { if (s_len) { s_len--; while (s_len && ((unsigned char)s_buf[s_len] & 0xC0) == 0x80) s_len--; refresh_text(); } }
static void del_rep_cb(lv_timer_t*) { del_one(); }

static void press_key(int i)
{
    const key_t* k = &s_k[i];
    switch (k->kind) {
        case K_CHR: case K_SPACE:
            if (s_len < s_max && s_len < sizeof s_buf - 1) {
                char c = k->ch;
                if (s_shift && c >= 'a' && c <= 'z') c = (char)(c - 32);
                s_buf[s_len++] = c; refresh_text();
                if (s_shift) { s_shift = false; layout(); }
            }
            break;
        case K_DEL: del_one(); break;
        case K_MODE: s_sym = !s_sym; layout(); break;
        case K_SHIFT: s_shift = !s_shift; layout(); break;
        case K_OK: close_kb(true); break;
    }
}

static void bubble(int i, bool show)
{
    if (!s_bubble) return;
    if (!show || i < 0 || s_k[i].kind != K_CHR) { lv_obj_add_flag(s_bubble, LV_OBJ_FLAG_HIDDEN); return; }
    char b[2] = { (s_shift && s_k[i].ch >= 'a' && s_k[i].ch <= 'z') ? (char)(s_k[i].ch - 32) : s_k[i].ch, 0 };
    lv_label_set_text(s_blab, b);
    lv_obj_set_pos(s_bubble, s_k[i].x + s_k[i].w / 2 - 32, s_k[i].y - 78);
    lv_obj_remove_flag(s_bubble, LV_OBJ_FLAG_HIDDEN);
}

static void keys_ev(lv_event_t* e)
{
    const lv_event_code_t c = lv_event_get_code(e);
    lv_point_t p; lv_indev_get_point(lv_indev_active(), &p);
    lv_area_t a; lv_obj_get_coords(s_keys, &a);
    const int px = p.x - a.x1, py = p.y - a.y1;
    power_service_user_activity(POWER_WAKE_SRC_TOUCH);
    if (c == LV_EVENT_PRESSED || c == LV_EVENT_PRESSING) {
        const int i = decode(px, py);
        if (i != s_pressed) { s_pressed = i; bubble(i, true); }
        if (c == LV_EVENT_PRESSED && i >= 0 && s_k[i].kind == K_DEL && !s_del_rep) {
            del_one(); s_del_rep = lv_timer_create(del_rep_cb, 120, NULL); lv_timer_pause(s_del_rep);
            lv_timer_set_period(s_del_rep, 120);
        }
    } else if (c == LV_EVENT_LONG_PRESSED) {
        if (s_del_rep) lv_timer_resume(s_del_rep);
    } else if (c == LV_EVENT_RELEASED) {
        bubble(-1, false);
        const int i = decode(px, py);
        const bool was_del = s_del_rep != NULL;
        if (s_del_rep) { lv_timer_delete(s_del_rep); s_del_rep = NULL; }
        s_pressed = -1;
        if (i >= 0 && !(was_del && s_k[i].kind == K_DEL)) {
            if (s_k[i].kind == K_OK || s_k[i].kind == K_MODE || s_k[i].kind == K_SHIFT) {
                const int idx = i; lv_async_call([](void* v) { press_key((int)(intptr_t)v); }, (void*)(intptr_t)idx);   /* yeniden düzen olaydan sonra */
            } else press_key(i);
        }
    }
}

static void cancel_ev(lv_event_t*) { lv_async_call([](void*) { close_kb(false); }, NULL); }

void nar_kb_open(lv_obj_t* parent, const char* title, const char* initial, size_t max_len, nar_kb_done_cb_t cb)
{
    if (s_root) return;
    s_cb = cb; s_max = max_len < sizeof s_buf - 1 ? max_len : sizeof s_buf - 1;
    s_len = initial ? strlen(initial) : 0; if (s_len > s_max) s_len = s_max;
    if (initial) memcpy(s_buf, initial, s_len);
    s_sym = false; s_shift = false;
    ui_service_lock_swipe(true);

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, 410, 502);
    lv_obj_set_style_bg_color(s_root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* cn = lv_label_create(s_root);
    lv_obj_set_style_text_font(cn, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(cn, lv_color_make(0x0A, 0x84, 0xFF), 0);
    lv_label_set_text(cn, "Cancel");
    lv_obj_set_pos(cn, 70, 22);
    lv_obj_add_flag(cn, LV_OBJ_FLAG_CLICKABLE); lv_obj_set_ext_click_area(cn, 20);
    lv_obj_add_event_cb(cn, cancel_ev, LV_EVENT_CLICKED, NULL);
    lv_obj_t* tl = lv_label_create(s_root);
    lv_obj_set_style_text_font(tl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(tl, lv_color_make(0x9A, 0x9A, 0x9F), 0);
    lv_label_set_text(tl, title ? title : "");
    lv_obj_align(tl, LV_ALIGN_TOP_RIGHT, -70, 22);

    lv_obj_t* box = lv_obj_create(s_root);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 370, 74);
    lv_obj_set_pos(box, 20, 56);
    lv_obj_set_style_radius(box, 16, 0);
    lv_obj_set_style_bg_color(box, lv_color_make(0x1C, 0x1C, 0x1E), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    s_txt = lv_label_create(box);
    lv_obj_set_style_text_font(s_txt, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_txt, lv_color_white(), 0);
    lv_obj_set_width(s_txt, 346);
    lv_label_set_long_mode(s_txt, LV_LABEL_LONG_WRAP);
    lv_obj_align(s_txt, LV_ALIGN_BOTTOM_LEFT, 12, -8);   /* uzun metinde son satır görünür */

    s_keys = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_keys);
    lv_obj_set_size(s_keys, 410, 502);
    lv_obj_set_pos(s_keys, 0, 0);
    lv_obj_clear_flag(s_keys, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_keys, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_keys, keys_ev, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_keys, keys_ev, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_keys, keys_ev, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_keys, keys_ev, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_move_background(s_keys);   /* Cancel ve metin kutusu üstte kalsın */
    lv_obj_move_foreground(box); lv_obj_move_foreground(cn);

    s_bubble = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_bubble);
    lv_obj_set_size(s_bubble, 64, 76);
    lv_obj_set_style_radius(s_bubble, 14, 0);
    lv_obj_set_style_bg_color(s_bubble, lv_color_make(0x63, 0x63, 0x66), 0);
    lv_obj_set_style_bg_opa(s_bubble, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_bubble, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    s_blab = lv_label_create(s_bubble);
    lv_obj_set_style_text_font(s_blab, &lv_font_montserrat_40, 0);
    lv_obj_set_style_text_color(s_blab, lv_color_white(), 0);
    lv_obj_center(s_blab);
    lv_obj_add_flag(s_bubble, LV_OBJ_FLAG_HIDDEN);

    layout();
    refresh_text();
}

bool nar_kb_is_open(void) { return s_root != NULL; }
