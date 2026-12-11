#pragma once
/**
 * @file game_kit.h
 * @brief Oyunlar için ortak küçük motor (2026-12-06): yazılım piksel tamponu, piksel sanatı karakterler, 5×7 piksel
 *        yazı, dokunma / kaydırma / bilek eğimi girişi, ekranı açık tutma, rekor kaydı.
 *
 * Çizim: oyun kendi RGB565 tamponuna (PSRAM) çizer; tampon tek bir lv_image olarak ekrandadır. Değişen alan
 * gk_dirty() ile bildirilir, LVGL yalnız o alanı panele gönderir (yılan gibi az değişen oyunlarda ucuz). Kayan
 * oyunlarda gk_dirty_all() LVGL'e tam kare çizdirir: cihazda ölçülen ~55 ms/kare (görüntü çizimi ~43 + aktarım ~12),
 * ~12 kare/sn. Tam kare oyunlar bunun yerine gk_present() kullanır (aşağıda): kare doğrudan panele, ~12 ms.
 *
 * Güç (docs/guc-kurallari.md): oyunlar yalnız ekran açıkken çalışır. Uygulama duraklayınca (on_pause) zamanlayıcı
 * durdurulur; ekran kapanınca LVGL zaten çalışmaz. gk_keepalive() oyun sürerken ekranın kararmasını önler —
 * yalnız oyun durumu RUN iken çağrılmalı (menüde / oyun bitti ekranında ekran normal süresinde kapanır).
 */
#include <lvgl.h>
#include <stdint.h>
#include <stdbool.h>

#define GK_W 410
#define GK_H 502

/* ── Piksel tamponu ─────────────────────────────────────────────────────────── */
typedef struct {
    uint16_t*      px;    /* w*h RGB565 (LVGL'in yerel sırası) */
    int            w, h;
    lv_obj_t*      img;   /* tamponu gösteren lv_image */
    lv_image_dsc_t dsc;
    bool           direct;   /* son kare doğrudan aktarımla gösterildi (gk_present); LVGL yoluna dönerken tam yenileme */
} gk_fb_t;

bool gk_fb_create(gk_fb_t* fb, lv_obj_t* parent);     /* tam ekran, (0,0) */
void gk_fb_destroy(gk_fb_t* fb);                       /* PSRAM'i bırakır; img üst nesneyle silinir */
void gk_dirty(gk_fb_t* fb, int x, int y, int w, int h);
void gk_dirty_all(gk_fb_t* fb);

/* ── Doğrudan aktarım (2026-12-07) ─────────────────────────────────────────── *
 * Tam kare oyunlarda LVGL'in lv_image'ı kendi tamponuna yeniden çizmesi (~43 ms) atlanır: kare doğrudan panele
 * gönderilir (co5300_push_frame, ~12 ms). Yalnız şu koşullarda: oyunun ekranı etkin ekran, geçiş animasyonu yok,
 * görüntü tam ekran / opak / dönüşümsüz, üstünde görünür hiçbir nesne yok (lv_layer_top / lv_layer_sys: bildirim
 * bandı, kontrol merkezi, arama ekranı, güç menüsü, düşme uyarısı, uyanma çerçevesi...). Aksi hâlde ya da aktarım
 * hata verirse gk_dirty_all() / gk_dirty() (LVGL yolu). Doğrudan kipten LVGL yoluna dönülen ilk karede görüntünün
 * tamamı bir kez geçersiz kılınır. lv_image aynı tamponu gösterdiği için LVGL'in sonradan çizdiği her bölge (kaplama
 * açılıp kapanınca, ekran geçişi, ekran görüntüsü / lv_snapshot) en son kareyle tutarlıdır.
 * Dönüş: true = doğrudan gönderildi. Çağıran LVGL kilidini tutmalı (oyun zamanlayıcısı zaten öyle). */
bool gk_present(gk_fb_t* fb);
bool gk_present_area(gk_fb_t* fb, int x, int y, int w, int h);

typedef struct {
    uint32_t direct;      /* doğrudan gönderilen kare */
    uint32_t fallback;    /* LVGL yoluna düşen kare */
    uint64_t sum_us;      /* doğrudan aktarım süresi toplamı */
    uint32_t max_us;
} gk_present_stats_t;
void gk_present_stats_take(gk_present_stats_t* out);   /* okununca sıfırlanır */

static inline uint16_t gk_rgb(uint8_t r, uint8_t g, uint8_t b) { return lv_color_to_u16(lv_color_make(r, g, b)); }

void gk_clear(gk_fb_t* fb, uint16_t c);
void gk_rect(gk_fb_t* fb, int x, int y, int w, int h, uint16_t c);           /* kırpılır */
void gk_rect_dither(gk_fb_t* fb, int x, int y, int w, int h, uint16_t c1, uint16_t c2, int cell);  /* dama deseni */
void gk_vgrad(gk_fb_t* fb, int x, int y, int w, int h, uint16_t top, uint16_t bot);   /* dikey geçiş */
/* Köşeleri yuvarlatılmış dolu dikdörtgen (piksel kenarlı, kenar yumuşatma yok). r ≤ min(w,h)/2. */
void gk_round_rect(gk_fb_t* fb, int x, int y, int w, int h, int r, uint16_t c);

/* ── Piksel sanatı ──────────────────────────────────────────────────────────── *
 * Karakter dizisinden derlenir: her satır bir dize, '.' ya da ' ' saydam, diğer karakterler `keys` içindeki sıraya
 * göre `colors` renklerine eşlenir. Örnek:
 *   static const char* HERO[] = { "..rr..", ".rRRr.", ... };
 *   gk_sprite_t s; gk_sprite_make(&s, HERO, 8, "rRk", (uint16_t[]){c1, c2, c3});
 * Çizim tamsayı ölçekle (piksel sanatı keskin kalır), yatay aynalama destekli. */
typedef struct {
    uint8_t   w, h;
    uint8_t*  idx;        /* w*h; 0 = saydam, 1..n = pal[i-1] */
    uint16_t  pal[16];
    uint8_t   npal;
} gk_sprite_t;

bool gk_sprite_make(gk_sprite_t* s, const char* const* rows, int nrows, const char* keys, const uint16_t* colors);
void gk_sprite_free(gk_sprite_t* s);
void gk_blit(gk_fb_t* fb, const gk_sprite_t* s, int x, int y, int scale, bool flip_x);
/* Tek renkle (gölge / yanıp sönme / hasar) çizer. */
void gk_blit_tint(gk_fb_t* fb, const gk_sprite_t* s, int x, int y, int scale, bool flip_x, uint16_t c);

/* ── 5×7 piksel yazı (0-9 A-Z boşluk ve : . - ! ? / x +) ──────────────────────── */
int  gk_text(gk_fb_t* fb, int x, int y, const char* s, int scale, uint16_t c);   /* döner: genişlik px */
int  gk_text_width(const char* s, int scale);
/* "LCD noktalı" yazı: her font pikseli `cell` aralıklı `dot`×`dot` kare. off ≥ 0 ise sönük pikseller de o renkle
 * çizilir (eski LCD'lerdeki soluk ızgara). Genişlik = gk_text_width(s, cell). Döner: genişlik px. */
int  gk_text_dots(gk_fb_t* fb, int x, int y, const char* s, int cell, int dot, uint16_t on, int32_t off);

/* ── Giriş ──────────────────────────────────────────────────────────────────── */
typedef enum { GK_SWIPE_NONE = 0, GK_SWIPE_LEFT, GK_SWIPE_RIGHT, GK_SWIPE_UP, GK_SWIPE_DOWN } gk_swipe_t;

typedef struct {
    bool       down;          /* parmak ekranda */
    lv_point_t p0, p;         /* ilk temas, şimdiki nokta (ekran koordinatı) */
    int64_t    t0_us;
    /* olaylar: bir kez okunur (gk_input_take_*) */
    bool       ev_press, ev_tap, ev_release;
    gk_swipe_t ev_swipe;
    bool       swipe_fired;   /* bu dokunuşta kaydırma zaten bildirildi (parmak kalkmadan da tetiklenir) */
} gk_input_t;

/* img nesnesine dokunma olaylarını bağlar. Kaydırma eşiği ~40 px; parmak kalkmadan da algılanır (yılan gibi hızlı
 * dönüşler için). Uygulama genel "geri" kaydırması oyun sürerken ui_service_lock_swipe(true) ile kapatılmalı. */
void gk_input_attach(gk_input_t* in, lv_obj_t* obj);
bool gk_input_take_press(gk_input_t* in);
bool gk_input_take_tap(gk_input_t* in);
bool gk_input_take_release(gk_input_t* in);
gk_swipe_t gk_input_take_swipe(gk_input_t* in);
uint32_t gk_input_held_ms(const gk_input_t* in);

/* Bilek eğimi (g): ekran koordinatına göre x sağa +, y aşağı +. Kart montajına göre işaretler race_app ile aynı. */
bool gk_tilt(float* x, float* y);

/* ── Yardımcılar ────────────────────────────────────────────────────────────── */
bool     gk_overlay_visible(void);              /* üst katmanda görünür kaplama (perde, bant, menü) var mı */
void     gk_keepalive(void);                       /* 3 sn'de bir kullanıcı etkinliği (yalnız oyun sürerken çağır) */
uint32_t gk_best_load(const char* ns);
void     gk_best_save(const char* ns, uint32_t v);
uint32_t gk_rand(void);
void     gk_vibrate(int ms);                       /* kısa titreşim (GPIO18 motoru); 0 = yok */
