/**
 * @file gallery_app.cpp
 * @brief Photos — Apple Watch Fotoğraflar düzeni (2026-12-06 yeniden yazıldı).
 *
 * Kaynak: Apple Watch User Guide "View photos on Apple Watch" (watchOS 10/11 ve güncel):
 *  - ana ekran: albüm adı + fotoğraflar ızgarada; fotoğrafa dokununca açılır,
 *  - "Swipe left or right to see other photos", "Double-tap to fill the screen or see the entire image",
 *  - fotoğrafta Action menüsü: Share ve "Create Face" (kadran yap); saatte silme yok,
 *  - fotoğraflar yalnız iPhone'dan gelir (bizde: telefon sayfası, Card'ın ortak telefon bağlantısı).
 * Bizde Digital Crown yok: yakınlaştırma çift dokunuşla 2x, ızgaraya dönüş üst tuş / aşağı kaydırma / sol üst geri.
 *
 * Saat derlemesinde 'gallery' (hazır görsel paketi) bölümü yok: yalnız telefondan gelen kadran fotoğrafları
 * (FACE_UPLOAD_MAX_SLOTS, 410×502 RGB565, PSRAM) gösterilir.
 * Güç: ekran kapalıyken iş yok; küçük resimler yalnız uygulama açılınca (PSRAM'den, ~12 × 16 bin piksel) üretilir.
 */
#include "gallery_app.h"
#include "../card/card_app.h"
#include "../../core/app_manager.h"
#include "../../services/face_upload_service.h"
#include "../../services/gallery_service.h"
#include "../../services/ui_service.h"
#include "../../services/notif_visual.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <stdio.h>

static const char* TAG = "Gallery";

/* ── Ölçüler (410×502; 1 pt ≈ 2 px) ─────────────────────────────────────────── */
#define G_COLS      3
#define G_TILE      128                                      /* kare küçük resim */
#define G_GAP       4
#define G_GRID_W    (G_COLS * G_TILE + (G_COLS - 1) * G_GAP) /* 392 */
#define G_RADIUS    10
#define G_TOP_PAD   34                                       /* başlık, köşe eğrisinin altında */
#define G_BTN_H     88                                       /* HIG 44 pt dokunma hedefi */
#define G_SWIPE_PX  60                                       /* tam ekranda sayfa değiştirme eşiği */
#define G_DOWN_PX   90                                       /* aşağı kaydırma = ızgaraya dön */
#define G_TAP_PX    12
#define G_DTAP_MS   260
#define G_CHROME_MS 3000
#define G_ZOOM      512                                      /* 256 = 1x */

/* ── Küçük resimler: 410×502'nin ortasından kare kırpma, PSRAM ──────────────── */
static uint16_t*      s_sq_raw[FACE_UPLOAD_MAX_SLOTS] = {};
static lv_image_dsc_t s_sq_dsc[FACE_UPLOAD_MAX_SLOTS];

static void thumbs_free(void)
{
    for (int i = 0; i < FACE_UPLOAD_MAX_SLOTS; i++) {
        if (s_sq_raw[i]) { heap_caps_free(s_sq_raw[i]); s_sq_raw[i] = NULL; }
    }
}

/* 2026-12-07 (akıcılık): kutucuğun yuvarlak köşesi eskiden clip_corner ile kesiliyordu. LVGL 9.2'de clip_corner,
 * çocukları üst ve alt köşe şeritleri için ARGB8888 ara katmana çizip maskeler (lv_refr.c refr_obj) → ızgarada
 * kaydırırken her kutucuk her karede 2 katman + maske. Köşe artık küçük resme bir kez işlenir: yarıçap dışındaki
 * pikseller 4x4 alt örneklemeli kaplama oranıyla siyaha (ekran zemini) karıştırılır; kenar yumuşaklığı aynı.
 * LVGL 9.2 belgesi (Styles > clip_corner): "clip_corner ... might be slow" — önceden işlenmiş görüntü önerilir. */
static void thumb_round_corners(uint16_t* px)
{
    const int R = G_RADIUS;
    for (int y = 0; y < R; y++) {
        for (int x = 0; x < R; x++) {
            int in = 0;   /* 16 alt örnekten çember içinde kalan (merkez: R, R) */
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    /* alt örnek merkezi x + (sx + 0,5) / 4, 1/8 piksel biriminde tamsayı */
                    const int dx = 8 * R - (8 * x + 2 * sx + 1), dy = 8 * R - (8 * y + 2 * sy + 1);
                    if (dx * dx + dy * dy <= 64 * R * R) in++;
                }
            if (in == 16) continue;
            const uint32_t a = (uint32_t)in * 255 / 16;
            const int xs[2] = { x, G_TILE - 1 - x }, ys[2] = { y, G_TILE - 1 - y };
            for (int j = 0; j < 2; j++)
                for (int i = 0; i < 2; i++) {
                    uint16_t* p = &px[ys[j] * G_TILE + xs[i]];
                    const uint32_t r = ((*p >> 11) & 0x1F) * a / 255, g = ((*p >> 5) & 0x3F) * a / 255,
                                   b = (*p & 0x1F) * a / 255;
                    *p = (uint16_t)((r << 11) | (g << 5) | b);
                }
        }
    }
}

static const lv_image_dsc_t* thumb_for(int slot, const uint16_t* src)
{
    if (slot < 0 || slot >= FACE_UPLOAD_MAX_SLOTS || !src) return NULL;
    if (!s_sq_raw[slot]) {
        uint16_t* dst = (uint16_t*)heap_caps_malloc(G_TILE * G_TILE * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!dst) return NULL;
        /* genişlik sığdırılır (410 → 128), yükseklikte ortadaki 410 satır alınır */
        const int y0 = (FACE_UPLOAD_H - FACE_UPLOAD_W) / 2;
        for (int y = 0; y < G_TILE; y++) {
            const uint16_t* srow = src + (size_t)(y0 + y * FACE_UPLOAD_W / G_TILE) * FACE_UPLOAD_W;
            uint16_t* drow = dst + y * G_TILE;
            for (int x = 0; x < G_TILE; x++) drow[x] = srow[x * FACE_UPLOAD_W / G_TILE];
        }
        thumb_round_corners(dst);
        s_sq_raw[slot] = dst;
        lv_image_dsc_t* d = &s_sq_dsc[slot];
        d->header.magic  = LV_IMAGE_HEADER_MAGIC;
        d->header.cf     = LV_COLOR_FORMAT_RGB565;
        d->header.flags  = 0;
        d->header.w      = G_TILE;
        d->header.h      = G_TILE;
        d->header.stride = (uint16_t)lv_draw_buf_width_to_stride(G_TILE, LV_COLOR_FORMAT_RGB565);
        d->data_size     = G_TILE * G_TILE * 2;
        d->data          = (const uint8_t*)dst;
    }
    return &s_sq_dsc[slot];
}

/* ── Durum ─────────────────────────────────────────────────────────────────── */
static lv_obj_t* s_list     = NULL;   /* ana ekran içeriği (başlık + ızgara + düğme) dikey kayar */
static lv_obj_t* s_full     = NULL;   /* tam ekran katmanı */
static lv_obj_t* s_full_img = NULL;
static lv_obj_t* s_chrome   = NULL;   /* geri, sayaç, Create Face */
static lv_obj_t* s_counter  = NULL;
static lv_obj_t* s_face_btn = NULL;

static int  s_order[FACE_UPLOAD_MAX_SLOTS];
static int  s_count = 0;
static int  s_cur = -1;               /* tam ekrandaki sıra; -1 = ızgara */
static bool s_pick_mode = false;      /* kadran düzenleyiciden "fotoğraf seç" */
static lv_image_dsc_t s_full_dsc;

static bool        s_zoomed = false;
static int32_t     s_zx = 0, s_zy = 0;
static lv_point_t  s_p0, s_plast;
static bool        s_moved = false;
static int64_t     s_last_tap_us = 0;
static lv_point_t  s_last_tap_pt;
static lv_timer_t* s_tap_timer = NULL;
static lv_timer_t* s_chrome_timer = NULL;

static bool       s_tile_tap_ok = true;
static lv_point_t s_tile_p0;

/* ── Tam ekran ─────────────────────────────────────────────────────────────── */
static void timers_cancel(void)
{
    if (s_tap_timer)    { lv_timer_delete(s_tap_timer);    s_tap_timer = NULL; }
    if (s_chrome_timer) { lv_timer_delete(s_chrome_timer); s_chrome_timer = NULL; }
}

static void chrome_show(bool show)
{
    if (!s_chrome) return;
    if (s_chrome_timer) { lv_timer_delete(s_chrome_timer); s_chrome_timer = NULL; }
    if (show) {
        lv_obj_remove_flag(s_chrome, LV_OBJ_FLAG_HIDDEN);
        s_chrome_timer = lv_timer_create([](lv_timer_t*) { s_chrome_timer = NULL; chrome_show(false); },
                                         G_CHROME_MS, NULL);
        lv_timer_set_repeat_count(s_chrome_timer, 1);
    } else {
        lv_obj_add_flag(s_chrome, LV_OBJ_FLAG_HIDDEN);
    }
}

static void zoom_apply(void)
{
    if (!s_full_img) return;
    lv_image_set_scale(s_full_img, s_zoomed ? G_ZOOM : 256);
    lv_obj_set_pos(s_full_img, s_zoomed ? s_zx : 0, s_zoomed ? s_zy : 0);
}

static void zoom_clamp(void)
{
    const int32_t mx = (LV_HOR_RES * G_ZOOM / 256 - LV_HOR_RES) / 2;
    const int32_t my = (LV_VER_RES * G_ZOOM / 256 - LV_VER_RES) / 2;
    s_zx = LV_CLAMP(-mx, s_zx, mx);
    s_zy = LV_CLAMP(-my, s_zy, my);
}

static void slide_exec(void* o, int32_t v) { lv_obj_set_style_translate_x((lv_obj_t*)o, v, 0); }

static void show_index(int idx, int from_dir)
{
    if (idx < 0 || idx >= s_count || !s_full_img) return;
    const face_upload_slot_t* u = face_upload_get_slot(s_order[idx]);
    if (!u || !u->buf || !u->valid) return;
    s_full_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_full_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
    s_full_dsc.header.flags  = 0;
    s_full_dsc.header.w      = FACE_UPLOAD_W;
    s_full_dsc.header.h      = FACE_UPLOAD_H;
    s_full_dsc.header.stride = (uint16_t)lv_draw_buf_width_to_stride(FACE_UPLOAD_W, LV_COLOR_FORMAT_RGB565);
    s_full_dsc.data_size     = FACE_UPLOAD_BUF_BYTES;
    s_full_dsc.data          = (const uint8_t*)u->buf;
    s_cur = idx;
    s_zoomed = false;
    s_zx = s_zy = 0;
    lv_image_set_src(s_full_img, &s_full_dsc);
    zoom_apply();
    lv_label_set_text_fmt(s_counter, "%d of %d", idx + 1, s_count);
    lv_anim_delete(s_full_img, slide_exec);
    if (from_dir) {   /* yeni fotoğraf kaydırma yönünden gelir */
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_full_img);
        lv_anim_set_values(&a, from_dir * 140, 0);
        lv_anim_set_duration(&a, 160);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&a, slide_exec);
        lv_anim_start(&a);
    } else {
        lv_obj_set_style_translate_x(s_full_img, 0, 0);
    }
}

static void open_full(int idx)
{
    if (!s_full) return;
    lv_obj_remove_flag(s_full, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_HIDDEN);
    ui_service_lock_swipe(true);   /* yatay kaydırma burada fotoğraf değiştirir, genel "geri" değil */
    show_index(idx, 0);
    chrome_show(true);
    ESP_LOGI(TAG, "foto %d/%d", idx + 1, s_count);
}

static void close_full(void)
{
    timers_cancel();
    if (s_cur >= 0) ui_service_lock_swipe(false);
    s_cur = -1;
    s_zoomed = false;
    if (s_full) lv_obj_add_flag(s_full, LV_OBJ_FLAG_HIDDEN);
    if (s_list) lv_obj_remove_flag(s_list, LV_OBJ_FLAG_HIDDEN);
}

static void tap_timer_cb(lv_timer_t*)
{
    s_tap_timer = NULL;
    if (s_chrome) chrome_show(lv_obj_has_flag(s_chrome, LV_OBJ_FLAG_HIDDEN));
}

static void handle_tap(lv_point_t pt)
{
    const int64_t now = esp_timer_get_time();
    const bool dbl = s_last_tap_us && now - s_last_tap_us < G_DTAP_MS * 1000LL &&
                     LV_ABS(pt.x - s_last_tap_pt.x) < 40 && LV_ABS(pt.y - s_last_tap_pt.y) < 40;
    if (s_tap_timer) { lv_timer_delete(s_tap_timer); s_tap_timer = NULL; }
    if (dbl) {   /* çift dokunuş: dokunulan noktada 2x / geri sığdır */
        s_last_tap_us = 0;
        s_zoomed = !s_zoomed;
        if (s_zoomed) {
            s_zx = (LV_HOR_RES / 2 - pt.x) * (G_ZOOM - 256) / 256;
            s_zy = (LV_VER_RES / 2 - pt.y) * (G_ZOOM - 256) / 256;
            zoom_clamp();
            chrome_show(false);
        }
        zoom_apply();
        return;
    }
    s_last_tap_us = now;
    s_last_tap_pt = pt;
    /* tek dokunuş: kontrolleri göster/gizle (çift dokunuş penceresi kadar beklenir) */
    s_tap_timer = lv_timer_create(tap_timer_cb, G_DTAP_MS, NULL);
    lv_timer_set_repeat_count(s_tap_timer, 1);
}

static void full_pressed(lv_event_t*)
{
    lv_indev_t* in = lv_indev_active();
    if (!in) return;
    lv_indev_get_point(in, &s_p0);
    s_plast = s_p0;
    s_moved = false;
}

static void full_pressing(lv_event_t*)
{
    lv_indev_t* in = lv_indev_active();
    if (!in) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    if (LV_ABS(p.x - s_p0.x) > G_TAP_PX || LV_ABS(p.y - s_p0.y) > G_TAP_PX) s_moved = true;
    if (s_zoomed) {
        s_zx += p.x - s_plast.x;
        s_zy += p.y - s_plast.y;
        zoom_clamp();
        lv_obj_set_pos(s_full_img, s_zx, s_zy);
    } else if (s_moved && LV_ABS(p.x - s_p0.x) > LV_ABS(p.y - s_p0.y)) {
        lv_obj_set_style_translate_x(s_full_img, (p.x - s_p0.x) / 2, 0);   /* parmağı izleyen ön izleme */
    }
    s_plast = p;
}

static void full_released(lv_event_t*)
{
    const int32_t dx = s_plast.x - s_p0.x;
    const int32_t dy = s_plast.y - s_p0.y;
    if (!s_moved) { handle_tap(s_plast); return; }
    if (s_zoomed) return;
    lv_obj_set_style_translate_x(s_full_img, 0, 0);
    if (LV_ABS(dx) > G_SWIPE_PX && LV_ABS(dx) > LV_ABS(dy)) {
        const int next = s_cur + (dx < 0 ? 1 : -1);
        if (next >= 0 && next < s_count) show_index(next, dx < 0 ? 1 : -1);
    } else if (dy > G_DOWN_PX && dy > LV_ABS(dx)) {
        close_full();
    }
}

static void launch_face_async(void*) { app_manager_launch(APP_ID_WATCHFACE); }

static void face_btn_cb(lv_event_t*)
{
    if (s_cur < 0) return;
    const int slot = s_order[s_cur];
    ESP_LOGI(TAG, "Create Face: slot %d", slot);
    gallery_service_set_pending_pick(slot);   /* kadran devam edince seçiciye ekler ve o kadrana geçer */
    close_full();
    lv_async_call(launch_face_async, NULL);
}

/* ── Izgara ────────────────────────────────────────────────────────────────── */
static void tile_pressed(lv_event_t*)
{
    s_tile_tap_ok = true;
    lv_indev_t* in = lv_indev_active();
    if (in) lv_indev_get_point(in, &s_tile_p0);
}

static void tile_pressing(lv_event_t*)
{
    lv_indev_t* in = lv_indev_active();
    if (!in || !s_tile_tap_ok) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    if (LV_ABS(p.x - s_tile_p0.x) > G_TAP_PX || LV_ABS(p.y - s_tile_p0.y) > G_TAP_PX) s_tile_tap_ok = false;
}

static void tile_clicked(lv_event_t* e)
{
    if (!s_tile_tap_ok) return;
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_count) return;
    if (s_pick_mode) {
        gallery_service_set_pending_pick(s_order[idx]);
        s_pick_mode = false;
        app_manager_back();
        return;
    }
    open_full(idx);
}

static void open_portal_async(void*) { card_app_request_portal(); app_manager_launch(APP_ID_CARD); }
static void add_cb(lv_event_t*) { lv_async_call(open_portal_async, NULL); }

static lv_obj_t* label(lv_obj_t* parent, const char* txt, const lv_font_t* f, lv_color_t c)
{
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, c, 0);
    return l;
}

static void build_grid(void)
{
    if (!s_list) return;
    lv_obj_clean(s_list);
    gallery_service_sync_uploaded();
    thumbs_free();   /* yuva yeni fotoğrafla değişmiş olabilir; 12 × 128² kopya birkaç ms */

    s_count = 0;
    const int n = gallery_service_uploaded_count();
    for (int i = 0; i < n && s_count < FACE_UPLOAD_MAX_SLOTS; i++) {
        const int slot = gallery_service_uploaded_slot_at(i);
        const face_upload_slot_t* u = face_upload_get_slot(slot);
        if (u && u->buf && u->valid) s_order[s_count++] = slot;
    }

    const lv_color_t grey = lv_color_make(0x8E, 0x8E, 0x93);
    lv_obj_t* t = label(s_list, s_pick_mode ? "Choose Photo" : "Photos", notif_font(NF_HEADLINE), lv_color_white());
    lv_obj_set_style_pad_top(t, G_TOP_PAD, 0);
    if (s_count) {
        char b[24];
        if (s_count == 1) snprintf(b, sizeof b, "1 Photo");
        else              snprintf(b, sizeof b, "%d Photos", s_count);
        label(s_list, b, notif_font(NF_FOOTNOTE), grey);
    }

    if (!s_count) {   /* boş durum */
        lv_obj_t* ic = label(s_list, LV_SYMBOL_IMAGE, &lv_font_montserrat_48, grey);
        lv_obj_set_style_pad_top(ic, 40, 0);
        lv_obj_t* h = label(s_list, "No Photos", notif_font(NF_HEADLINE), lv_color_white());
        lv_obj_set_style_pad_top(h, 12, 0);
        lv_obj_t* d = label(s_list, "Add photos from your iPhone.", notif_font(NF_FOOTNOTE), grey);
        lv_obj_set_style_text_align(d, LV_TEXT_ALIGN_CENTER, 0);
    } else {
        lv_obj_t* grid = lv_obj_create(s_list);
        lv_obj_remove_style_all(grid);
        lv_obj_set_size(grid, G_GRID_W, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_style_pad_column(grid, G_GAP, 0);
        lv_obj_set_style_pad_row(grid, G_GAP, 0);
        lv_obj_set_style_pad_top(grid, 14, 0);
        lv_obj_remove_flag(grid, LV_OBJ_FLAG_SCROLLABLE);
        for (int i = 0; i < s_count; i++) {
            const face_upload_slot_t* u = face_upload_get_slot(s_order[i]);
            lv_obj_t* tile = lv_obj_create(grid);
            lv_obj_remove_style_all(tile);
            lv_obj_set_size(tile, G_TILE, G_TILE);
            lv_obj_set_style_radius(tile, G_RADIUS, 0);   /* köşe küçük resme işlendi (thumb_round_corners); clip_corner yok */
            lv_obj_set_style_bg_color(tile, lv_color_make(0x1C, 0x1C, 0x1E), 0);
            lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
            lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(tile, tile_pressed,  LV_EVENT_PRESSED,  NULL);
            lv_obj_add_event_cb(tile, tile_pressing, LV_EVENT_PRESSING, NULL);
            lv_obj_add_event_cb(tile, tile_clicked,  LV_EVENT_CLICKED,  (void*)(intptr_t)i);
            const lv_image_dsc_t* th = thumb_for(s_order[i], (const uint16_t*)u->buf);
            if (th) {
                lv_obj_t* img = lv_image_create(tile);
                lv_image_set_src(img, th);
                lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);
            }
        }
    }

    if (!s_pick_mode) {
        lv_obj_t* b = lv_button_create(s_list);
        lv_obj_set_size(b, G_GRID_W - 40, G_BTN_H);
        lv_obj_set_style_margin_top(b, 22, 0);
        lv_obj_set_style_radius(b, G_BTN_H / 2, 0);
        lv_obj_set_style_bg_color(b, lv_color_make(0x26, 0x26, 0x28), 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(b, 12, 0);
        label(b, LV_SYMBOL_PLUS, &lv_font_montserrat_24, lv_color_make(0x0A, 0x84, 0xFF));
        label(b, "Add from iPhone", notif_font(NF_BODY), lv_color_white());
        lv_obj_add_event_cb(b, add_cb, LV_EVENT_CLICKED, NULL);
    }
    app_manager_enable_gestures(s_list);
    lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
}

/* ── Yaşam döngüsü ─────────────────────────────────────────────────────────── */
static void list_scroll_begin(lv_event_t*) { s_tile_tap_ok = false; }
static void back_cb(lv_event_t*) { close_full(); }

static void on_start(lv_obj_t* screen)
{
    s_pick_mode = gallery_service_consume_pick_mode_request();
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    s_list = lv_obj_create(screen);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_size(s_list, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_bottom(s_list, 96, 0);   /* son satır alt köşe eğrisinin üstünde kalsın */
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_add_event_cb(s_list, list_scroll_begin, LV_EVENT_SCROLL_BEGIN, NULL);

    /* tam ekran katmanı */
    s_full = lv_obj_create(screen);
    lv_obj_remove_style_all(s_full);
    lv_obj_set_size(s_full, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(s_full, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_full, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_full, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_full, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_full, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_full, full_pressed,  LV_EVENT_PRESSED,  NULL);
    lv_obj_add_event_cb(s_full, full_pressing, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_full, full_released, LV_EVENT_RELEASED, NULL);
    s_full_img = lv_image_create(s_full);
    lv_obj_remove_flag(s_full_img, LV_OBJ_FLAG_CLICKABLE);

    s_chrome = lv_obj_create(s_full);
    lv_obj_remove_style_all(s_chrome);
    lv_obj_set_size(s_chrome, LV_HOR_RES, LV_VER_RES);
    lv_obj_remove_flag(s_chrome, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_chrome, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* back = lv_button_create(s_chrome);   /* sol üst geri: köşe eğrisinin içinde, 44 pt hedef */
    lv_obj_set_size(back, 64, 64);
    lv_obj_set_pos(back, 44, 30);
    lv_obj_set_ext_click_area(back, 14);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_60, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_center(label(back, LV_SYMBOL_LEFT, &lv_font_montserrat_24, lv_color_white()));
    lv_obj_add_event_cb(back, back_cb, LV_EVENT_CLICKED, NULL);

    s_counter = label(s_chrome, "", notif_font(NF_FOOTNOTE), lv_color_white());
    lv_obj_set_style_bg_color(s_counter, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_counter, LV_OPA_60, 0);
    lv_obj_set_style_radius(s_counter, 16, 0);
    lv_obj_set_style_pad_hor(s_counter, 14, 0);
    lv_obj_set_style_pad_ver(s_counter, 4, 0);
    lv_obj_align(s_counter, LV_ALIGN_TOP_MID, 0, 44);

    s_face_btn = lv_button_create(s_chrome);
    lv_obj_set_size(s_face_btn, 260, G_BTN_H);
    lv_obj_align(s_face_btn, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_set_style_radius(s_face_btn, G_BTN_H / 2, 0);
    lv_obj_set_style_bg_color(s_face_btn, lv_color_make(0x26, 0x26, 0x28), 0);
    lv_obj_set_style_bg_opa(s_face_btn, LV_OPA_90, 0);
    lv_obj_set_style_shadow_width(s_face_btn, 0, 0);
    lv_obj_center(label(s_face_btn, "Create Face", notif_font(NF_BODY), lv_color_white()));
    lv_obj_add_event_cb(s_face_btn, face_btn_cb, LV_EVENT_CLICKED, NULL);

    build_grid();
}

static void on_resume(void)
{
    s_pick_mode = gallery_service_consume_pick_mode_request();
    close_full();
    build_grid();   /* telefon sayfasından yeni fotoğraf gelmiş olabilir */
}

static void on_pause(void)
{
    close_full();   /* kaydırma kilidi başka uygulamaya taşınmasın */
}

static void on_stop(void)
{
    close_full();
    thumbs_free();
    s_list = s_full = s_full_img = s_chrome = s_counter = s_face_btn = NULL;
    s_count = 0;
    s_pick_mode = false;
}

static bool on_event(const os_event_t* ev)
{
    /* üst tuş: tam ekrandan ızgaraya (Apple'da taç ile uzaklaştırma); ızgarada varsayılan geri */
    if (ev->type == EVENT_BTN_TOP && ev->data == 0 && s_cur >= 0) { close_full(); return true; }
    return false;
}

static const app_interface_t s_iface = {
    .on_start  = on_start,
    .on_resume = on_resume,
    .on_pause  = on_pause,
    .on_stop   = on_stop,
    .on_event  = on_event,
    .name      = "Gallery",
};

const app_interface_t* gallery_app_get_interface(void) { return &s_iface; }
