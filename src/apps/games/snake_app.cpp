/**
 * @file snake_app.cpp
 * @brief Klasik yılan oyunu, tek renkli eski LCD görünümü (2026-12-06). Sıfırdan yazıldı; başka bir ürünün kodu,
 *        görseli ya da yazı tipi kullanılmadı. Yazı: game_kit'in kendi 5×7 piksel fontu. Simge: snake_icon.c
 *        (tools/snake_ikon_uret.py).
 *
 * ── Araştırma / kaynaklar ───────────────────────────────────────────────────────────────────────────────────────
 *  - Türün başlangıcı: Blockade, Gremlin Industries, Kasım 1976 (Lane Hauck); iki oyunculu, iz bırakan ok; çok sayıda
 *    taklidi "snake" oyunları adını aldı.  https://en.wikipedia.org/wiki/Blockade_(video_game)
 *    https://en.wikipedia.org/wiki/Snake_(video_game_genre)  (Blockade'ı Lane Hauck + Ago Kiss'e verir)
 *  - Cep telefonu Snake'i: Taneli Armanto programladı, tek renkli bir telefonda 1997.
 *    https://www.itsnicethat.com/features/taneli-armanto-the-history-of-snake-design-legacies-230221
 *    ÇELİŞKİLİ: Wikipedia aynı oyun için 1998 yazıyor (https://en.wikipedia.org/wiki/Snake_(1998_video_game)).
 *  - Kurallar (tür sayfası): her yem yılanı uzatır; duvara / kendine çarpınca biter; bazı sürümler yılan uzadıkça
 *    hızlanır. "Duvarsız" (kenardan sarma) kip türde yaygın bir varyant; DOĞRULANMADI: ilk hangi sürümde çıktığı.
 *    Bonus yem, puan çarpanı, hız eğrisi bu uygulamanın kendi seçimi (kaynağa dayanmıyor).
 *  - Çarpmadan önce kısa tolerans: Armanto, oyuncuların kenarda dönerken çarptığını görüp çarpmadan önce küçük bir
 *    gecikme eklemiş (itsnicethat makalesi). Burada: çarpacak hamle bir adım bekletilir; o adımda dönüş girilirse
 *    yılan kurtulur ("grace" adımı).
 *  - Dokunmatik kontrol: tek dokunuşlu mobil oyun incelemesi yön gerektiren eylemler için kaydırmayı, anlık
 *    eylemler için dokunmayı öneriyor (https://arxiv.org/pdf/2106.14505); ekranı sol / sağ yarıya bölüp dokunuşu
 *    yarıya göre yorumlamak mobil oyunlarda yerleşik bir kalıp
 *    (https://www.gamedeveloper.com/design/it-came-from-the-consoles). Kaydırma-mı-dokunma-mı belirsizliği kontrol
 *    hatalarının ana kaynağı (https://cursa.app/en/page/touch-controls-for-mobile-games-input-patterns-and-feedback):
 *    gk_input kaydırmayı ~40 px'te, dokunmayı ≤14 px / <350 ms ile ayırır. Snake için kaydırma ile göreli dokunmayı
 *    doğrudan karşılaştıran bir çalışma BULUNAMADI; ikisi birlikte sunuldu.
 *
 * ── Kontrol ─────────────────────────────────────────────────────────────────────────────────────────────────────
 *  Kaydırma (4 yön, mutlak; kendi içine geri dönüş yok sayılır) + sol / sağ yarıya dokunma (saat yönü tersine / saat
 *  yönünde göreli dönüş, tek elle). Adım başına 2 dönüşe kadar kuyruk (hızlı çift kaydırma kaybolmaz). Üst tuş kısa
 *  basış = duraklat / sürdür; alt tuş her zaman genel çıkış. Oyun sürerken genel "geri" kaydırması kilitli.
 *
 * ── Güç (docs/guc-kurallari.md §2) ──────────────────────────────────────────────────────────────────────────────
 *  Zamanlayıcı yalnız RUN / DYING durumunda çalışır; başlık, duraklatma, oyun bitti ve on_pause'da durur. Giriş LVGL
 *  dokunma olayıyla işlenir (yoklama yok). Adım başına yalnız değişen hücreler (yeni baş, eski baş, kuyruk, yem /
 *  bonus) ve gerekirse skor şeridi kirli bildirilir: ~3-5 × 14×14 px alan; tam ekran yalnız ekran değişiminde.
 *  gk_keepalive() yalnız RUN'da. Ekran kapanıp açılırsa (adım arası > 1 sn) oyun kendiliğinden duraklar.
 *  Rekor NVS'e yalnız oyun bittiğinde ve yalnız rekor kırıldıysa yazılır.
 *  Not: açık renkli LCD zemini AMOLED'de koyu zeminden fazla çeker (istenen görünüm); yalnız uygulama açıkken.
 */
#include "game_kit.h"
#include "game_icons.h"
#include "../../core/app_manager.h"
#include "../../services/ui_service.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <stdio.h>
#include <string.h>

static const char* TAG = "Snake";

/* ── Yerleşim (410×502, panel köşe R≈112) ─────────────────────────────────── */
#define PANEL_IN    8                   /* siyah çerçeve kalınlığı */
#define PANEL_R     104                 /* ekran köşesiyle eş merkezli (112 - 8) */
#define CELL        14                  /* 12 px nokta + 2 px aralık */
#define DOT         12
#define COLS        24
#define ROWS        26
#define NCELL       (COLS * ROWS)
#define FX          ((GK_W - COLS * CELL) / 2)   /* 37 */
#define FY          84
#define FW          (COLS * CELL)
#define FH          (ROWS * CELL)
#define HUD_Y       50
#define HUD_H       24
#define BONUS_BAR_X 155
#define BONUS_BAR_W 90

/* başlık ekranı düğmeleri */
#define BTN_X       60
#define BTN_W       290
#define BTN_H       70
#define BTN1_Y      220
#define BTN2_Y      305
/* oyun bitti ekranı düğmeleri */
#define OBTN_X      80
#define OBTN_W      250
#define OBTN_H      50
#define OBTN1_Y     345
#define OBTN2_Y     405
/* duraklatma kutusu */
#define PAUSE_X     85
#define PAUSE_Y     200
#define PAUSE_W     240
#define PAUSE_H     100

/* ── Oyun ayarları ────────────────────────────────────────────────────────── */
#define START_LEN     4
#define SPEED_BASE    24                /* hamle/sn × 4 : 24 → 6/sn */
#define SPEED_CAP     56                /* 56 → 14/sn (32 yemde) */
#define BONUS_EVERY   5                 /* her 5 yemde bir bonus */
#define BONUS_MS      5000
#define DIE_BLINKS    6                 /* sön / yan × 3 */
#define DIE_STEP_MS   150
#define OVER_GUARD_MS 600               /* oyun bitti ekranında kazara dokunmayı yut */

typedef enum { ST_TITLE, ST_RUN, ST_PAUSED, ST_DYING, ST_OVER } st_t;
typedef enum { C_EMPTY = 0, C_BODY, C_FOOD, C_BONUS } cell_t;
enum { MODE_CLASSIC = 0, MODE_WRAP = 1 };

static const int8_t DX[4] = {0, 1, 0, -1};   /* 0 yukarı, 1 sağ, 2 aşağı, 3 sol */
static const int8_t DY[4] = {-1, 0, 1, 0};

static gk_fb_t     s_fb;
static gk_input_t  s_in;
static lv_timer_t* s_timer = NULL;
static bool        s_ready = false;

static uint16_t C_BLACK, C_PANEL, C_OFF, C_ON;

static st_t     s_st = ST_TITLE;
static int      s_mode = MODE_CLASSIC;
static uint8_t  s_occ[NCELL];           /* cell_t */
static uint16_t s_body[NCELL];          /* halka tampon: s_body[s_head] baş, geriye doğru s_len hücre */
static int      s_head = 0, s_len = 0;
static int      s_dir = 1;
static int      s_q[2], s_qn = 0;       /* dönüş kuyruğu */
static int      s_grow = 0;
static bool     s_grace = false;
static int      s_food = -1;
static int      s_bonus = -1;
static int      s_bonus_ms = 0;
static bool     s_bonus_vis = false;
static uint32_t s_foods = 0, s_score = 0;
static uint32_t s_best[2] = {0, 0};
static bool     s_new_best = false;
static int      s_die_step = 0;
static int64_t  s_last_us = 0, s_over_us = 0;
static uint32_t s_hud_score = 0xFFFFFFFF;
static int      s_hud_bar = -2;

static const char* best_ns(int m) { return m == MODE_WRAP ? "snake_w" : "snake_c"; }
static int tail_idx(void) { return (s_head - s_len + 1 + NCELL) % NCELL; }
static uint32_t speed4(void) { const uint32_t sp = SPEED_BASE + s_foods; return sp > SPEED_CAP ? SPEED_CAP : sp; }
static int interval_ms(void) { return (int)(4000 / speed4()); }
static uint32_t food_pts(void) { const uint32_t sp = speed4(); return 1 + (sp >= 40) + (sp >= SPEED_CAP); }

/* ── Çizim yardımcıları ───────────────────────────────────────────────────── */
static void frame(int x, int y, int w, int h, int t, uint16_t c)
{
    gk_rect(&s_fb, x, y, w, t, c);
    gk_rect(&s_fb, x, y + h - t, w, t, c);
    gk_rect(&s_fb, x, y, t, h, c);
    gk_rect(&s_fb, x + w - t, y, t, h, c);
}

static void text_center(int y, const char* s, int scale, uint16_t c)
{
    gk_text(&s_fb, (GK_W - gk_text_width(s, scale)) / 2, y, s, scale, c);
}

/* Bir LCD noktası (14 px ızgara hücresi), sol üst köşe piksel konumu. head_dir ≥ 0: baş (göz çizilir). */
static void dot_at(int px, int py, cell_t k, int head_dir)
{
    const int x = px + 1, y = py + 1;
    switch (k) {
    case C_EMPTY:
        gk_rect(&s_fb, x, y, DOT, DOT, C_OFF);
        break;
    case C_BODY:
        gk_rect(&s_fb, x, y, DOT, DOT, C_ON);
        if (head_dir >= 0) {                     /* göz: gidiş yönünde önde, solda */
            static const int8_t EX[4] = {2, 7, 7, 2}, EY[4] = {2, 2, 7, 7};
            gk_rect(&s_fb, x + EX[head_dir], y + EY[head_dir], 3, 3, C_OFF);
        }
        break;
    case C_FOOD:                                 /* küçük elmas */
        gk_rect(&s_fb, x, y, DOT, DOT, C_OFF);
        for (int r = 0; r < 4; r++) {
            const int w = 2 + 2 * r;
            gk_rect(&s_fb, x + 6 - w / 2, y + 2 + r, w, 1, C_ON);
            gk_rect(&s_fb, x + 6 - w / 2, y + 9 - r, w, 1, C_ON);
        }
        break;
    case C_BONUS:                                /* hedef: halka + orta nokta */
        gk_rect(&s_fb, x, y, DOT, DOT, C_OFF);
        frame(x, y, DOT, DOT, 2, C_ON);
        gk_rect(&s_fb, x + 4, y + 4, 4, 4, C_ON);
        break;
    }
}

static void cell_draw(int idx, bool dirty)
{
    const int px = FX + (idx % COLS) * CELL, py = FY + (idx / COLS) * CELL;
    cell_t k = (cell_t)s_occ[idx];
    if (k == C_BONUS && !s_bonus_vis) k = C_EMPTY;
    const int hd = (k == C_BODY && s_len > 0 && idx == s_body[s_head]) ? s_dir : -1;
    dot_at(px, py, k, hd);
    if (dirty) gk_dirty(&s_fb, px, py, CELL, CELL);
}

/* Piksel dikdörtgeninin altındaki hücreleri yeniden çizer (duraklatma kutusunu silmek için). */
static void cells_redraw_rect(int x, int y, int w, int h)
{
    int c0 = (x - FX) / CELL, c1 = (x + w - 1 - FX) / CELL;
    int r0 = (y - FY) / CELL, r1 = (y + h - 1 - FY) / CELL;
    if (c0 < 0) c0 = 0;
    if (r0 < 0) r0 = 0;
    if (c1 >= COLS) c1 = COLS - 1;
    if (r1 >= ROWS) r1 = ROWS - 1;
    gk_rect(&s_fb, x, y, w, h, C_PANEL);         /* noktalar arası 2 px aralıklar da temizlensin */
    for (int r = r0; r <= r1; r++)
        for (int c = c0; c <= c1; c++) cell_draw(r * COLS + c, false);
    gk_dirty(&s_fb, x, y, w, h);
}

static void panel_clear(void)
{
    gk_clear(&s_fb, C_BLACK);
    gk_round_rect(&s_fb, PANEL_IN, PANEL_IN, GK_W - 2 * PANEL_IN, GK_H - 2 * PANEL_IN, PANEL_R, C_PANEL);
}

/* Skor şeridi: yalnız skor ya da bonus çubuğu değiştiyse çizilir. */
static void hud_draw(bool force)
{
    const int bar = s_bonus >= 0 ? (BONUS_BAR_W - 4) * s_bonus_ms / BONUS_MS : -1;
    if (!force && s_score == s_hud_score && bar == s_hud_bar) return;
    s_hud_score = s_score; s_hud_bar = bar;
    gk_rect(&s_fb, FX, HUD_Y, FW, HUD_H, C_PANEL);
    char b[16];
    snprintf(b, sizeof b, "%04lu", (unsigned long)(s_score > 9999 ? 9999 : s_score));
    gk_text(&s_fb, FX, HUD_Y, b, 3, C_ON);
    const uint32_t best = s_best[s_mode] > 9999 ? 9999 : s_best[s_mode];
    snprintf(b, sizeof b, "HI %04lu", (unsigned long)best);
    gk_text(&s_fb, FX + FW - gk_text_width(b, 3), HUD_Y, b, 3, C_ON);
    if (bar >= 0) {                              /* bonus kalan süre çubuğu */
        frame(BONUS_BAR_X, HUD_Y + 6, BONUS_BAR_W, 10, 1, C_ON);
        gk_rect(&s_fb, BONUS_BAR_X + 2, HUD_Y + 8, bar, 6, C_ON);
    }
    gk_dirty(&s_fb, FX, HUD_Y, FW, HUD_H);
}

static void field_draw_all(void)
{
    panel_clear();
    const int bx = FX - 4, by = FY - 4, bw = FW + 8, bh = FH + 8;
    if (s_mode == MODE_CLASSIC) {
        frame(bx, by, bw, bh, 2, C_ON);
    } else {                                     /* duvarsız: kesikli çerçeve */
        for (int i = 0; i < bw; i += 8) {
            const int l = i + 4 <= bw ? 4 : bw - i;
            gk_rect(&s_fb, bx + i, by, l, 2, C_ON);
            gk_rect(&s_fb, bx + i, by + bh - 2, l, 2, C_ON);
        }
        for (int j = 0; j < bh; j += 8) {
            const int l = j + 4 <= bh ? 4 : bh - j;
            gk_rect(&s_fb, bx, by + j, 2, l, C_ON);
            gk_rect(&s_fb, bx + bw - 2, by + j, 2, l, C_ON);
        }
    }
    for (int i = 0; i < NCELL; i++) cell_draw(i, false);
    hud_draw(true);
    gk_dirty_all(&s_fb);
}

/* ── Başlık / oyun bitti / duraklatma ekranları ───────────────────────────── */
static void button(int x, int y, int w, int h, const char* label, const char* sub)
{
    frame(x, y, w, h, 3, C_ON);
    const int ly = sub ? y + 14 : y + (h - 21) / 2;
    gk_text(&s_fb, x + (w - gk_text_width(label, 3)) / 2, ly, label, 3, C_ON);
    if (sub) gk_text(&s_fb, x + (w - gk_text_width(sub, 2)) / 2, y + 44, sub, 2, C_ON);
}

static void title_draw(void)
{
    panel_clear();
    gk_text_dots(&s_fb, (GK_W - gk_text_width("SNAKE", 9)) / 2, 70, "SNAKE", 9, 8, C_ON, C_OFF);

    /* küçük piksel yılan, oyun ızgarasıyla aynı noktalar (B gövde, H baş, F yem) */
    static const char* const ART[] = {
        "BBBBBB....BBBBB....",
        ".....B....B...B....",
        ".....BBBBBB...BBH.F",
    };
    const int ax = (GK_W - 19 * CELL) / 2, ay = 152;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 19; c++) {
            const char ch = ART[r][c];
            const cell_t k = ch == 'F' ? C_FOOD : (ch == 'B' || ch == 'H') ? C_BODY : C_EMPTY;
            dot_at(ax + c * CELL, ay + r * CELL, k, ch == 'H' ? 1 : -1);
        }

    char b[24];
    snprintf(b, sizeof b, "BEST %lu", (unsigned long)s_best[MODE_CLASSIC]);
    button(BTN_X, BTN1_Y, BTN_W, BTN_H, "CLASSIC", b);
    snprintf(b, sizeof b, "BEST %lu", (unsigned long)s_best[MODE_WRAP]);
    button(BTN_X, BTN2_Y, BTN_W, BTN_H, "NO WALLS", b);

    text_center(394, "SWIPE TO TURN", 2, C_ON);
    text_center(414, "OR TAP LEFT/RIGHT", 2, C_ON);
    text_center(434, "TOP BUTTON: PAUSE", 2, C_ON);
    gk_dirty_all(&s_fb);
}

static void over_draw(void)
{
    panel_clear();
    const int lx = (GK_W - gk_text_width("GAME", 9)) / 2;
    gk_text_dots(&s_fb, lx, 70, "GAME", 9, 8, C_ON, C_OFF);
    gk_text_dots(&s_fb, lx, 142, "OVER", 9, 8, C_ON, C_OFF);
    text_center(218, s_mode == MODE_WRAP ? "NO WALLS" : "CLASSIC", 2, C_ON);
    char b[24];
    snprintf(b, sizeof b, "SCORE %lu", (unsigned long)s_score);
    text_center(244, b, 3, C_ON);
    snprintf(b, sizeof b, "BEST %lu", (unsigned long)s_best[s_mode]);
    text_center(278, b, 3, C_ON);
    if (s_new_best) text_center(312, "NEW BEST!", 3, C_ON);
    button(OBTN_X, OBTN1_Y, OBTN_W, OBTN_H, "AGAIN", NULL);
    button(OBTN_X, OBTN2_Y, OBTN_W, OBTN_H, "MENU", NULL);
    gk_dirty_all(&s_fb);
}

static void pause_overlay_draw(void)
{
    gk_rect(&s_fb, PAUSE_X, PAUSE_Y, PAUSE_W, PAUSE_H, C_PANEL);
    frame(PAUSE_X, PAUSE_Y, PAUSE_W, PAUSE_H, 3, C_ON);
    text_center(PAUSE_Y + 20, "PAUSED", 4, C_ON);
    text_center(PAUSE_Y + 68, "TAP TO RESUME", 2, C_ON);
    gk_dirty(&s_fb, PAUSE_X, PAUSE_Y, PAUSE_W, PAUSE_H);
}

/* ── Durum geçişleri ──────────────────────────────────────────────────────── */
static void timer_run(int period_ms)
{
    if (!s_timer) return;
    lv_timer_set_period(s_timer, (uint32_t)period_ms);
    lv_timer_reset(s_timer);
    lv_timer_resume(s_timer);
}

static void timer_stop(void) { if (s_timer) lv_timer_pause(s_timer); }

static int random_empty(void)
{
    const int free_n = NCELL - s_len - (s_food >= 0) - (s_bonus >= 0);
    if (free_n <= 0) return -1;
    for (int t = 0; t < 32; t++) {               /* önce rastgele dene (yılan kısayken hemen bulur) */
        const int i = (int)(gk_rand() % NCELL);
        if (s_occ[i] == C_EMPTY) return i;
    }
    int k = (int)(gk_rand() % (uint32_t)free_n); /* uzun yılan: boşlar arasından k'ıncısı */
    for (int i = 0; i < NCELL; i++)
        if (s_occ[i] == C_EMPTY && k-- == 0) return i;
    return -1;
}

static void game_start(int mode)
{
    s_mode = mode;
    memset(s_occ, 0, sizeof s_occ);
    s_len = 0; s_head = -1; s_dir = 1; s_qn = 0; s_grow = 0; s_grace = false;
    s_food = s_bonus = -1; s_bonus_ms = 0; s_bonus_vis = false;
    s_foods = 0; s_score = 0; s_new_best = false;
    const int y = ROWS / 2, x0 = COLS / 2 - START_LEN;
    for (int i = 0; i < START_LEN; i++) {        /* ortada, sağa giden 4 hücre */
        const int idx = y * COLS + x0 + i;
        s_head = (s_head + 1) % NCELL;
        s_body[s_head] = (uint16_t)idx;
        s_occ[idx] = C_BODY;
        s_len++;
    }
    s_food = random_empty();
    if (s_food >= 0) s_occ[s_food] = C_FOOD;
    field_draw_all();
    s_st = ST_RUN;
    s_last_us = esp_timer_get_time();
    ui_service_lock_swipe(true);
    timer_run(interval_ms());
    ESP_LOGI(TAG, "basla kip=%s", mode == MODE_WRAP ? "duvarsiz" : "klasik");
}

static void go_pause(void)
{
    if (s_st != ST_RUN) return;
    s_st = ST_PAUSED;
    s_qn = 0;
    timer_stop();
    ui_service_lock_swipe(false);
    pause_overlay_draw();
}

static void go_resume(void)
{
    if (s_st != ST_PAUSED) return;
    cells_redraw_rect(PAUSE_X, PAUSE_Y, PAUSE_W, PAUSE_H);
    s_st = ST_RUN;
    s_last_us = esp_timer_get_time();
    ui_service_lock_swipe(true);
    timer_run(interval_ms());
}

static void go_title(void)
{
    s_st = ST_TITLE;
    timer_stop();
    ui_service_lock_swipe(false);
    title_draw();
}

static void go_over(void)
{
    s_st = ST_OVER;
    timer_stop();
    ui_service_lock_swipe(false);
    if (s_score > s_best[s_mode]) {              /* flash yazımı yalnız rekorda */
        s_best[s_mode] = s_score;
        s_new_best = true;
        gk_best_save(best_ns(s_mode), s_score);
    }
    s_over_us = esp_timer_get_time();
    over_draw();
    ESP_LOGI(TAG, "bitti kip=%d skor=%lu yem=%lu uzunluk=%d en iyi=%lu", s_mode, (unsigned long)s_score,
             (unsigned long)s_foods, s_len, (unsigned long)s_best[s_mode]);
}

static void go_die(void)
{
    s_st = ST_DYING;
    s_die_step = 0;
    gk_vibrate(40);
    timer_run(DIE_STEP_MS);
    ESP_LOGI(TAG, "carpti");
}

/* Ölüm: yılan 3 kez söner / yanar, sonra oyun bitti ekranı (son "yan" karesi bir adım görünür). */
static void die_step(void)
{
    if (s_die_step >= DIE_BLINKS) { go_over(); return; }
    const bool show = (s_die_step & 1) != 0;
    for (int i = 0; i < s_len; i++) {
        const int idx = s_body[(s_head - i + NCELL) % NCELL];
        if (show) cell_draw(idx, false);
        else dot_at(FX + (idx % COLS) * CELL, FY + (idx / COLS) * CELL, C_EMPTY, -1);
    }
    gk_dirty(&s_fb, FX, FY, FW, FH);
    s_die_step++;
}

/* ── Oyun adımı ───────────────────────────────────────────────────────────── */
static void enqueue_dir(int d)
{
    const int last = s_qn ? s_q[s_qn - 1] : s_dir;
    if (d == last || d == ((last + 2) & 3) || s_qn >= 2) return;
    s_q[s_qn++] = d;
}

static void enqueue_turn(bool cw)
{
    const int last = s_qn ? s_q[s_qn - 1] : s_dir;
    enqueue_dir(cw ? (last + 1) & 3 : (last + 3) & 3);
}

static void bonus_tick(int dt_ms)
{
    if (s_bonus < 0) return;
    s_bonus_ms -= dt_ms;
    if (s_bonus_ms <= 0) {
        if (s_occ[s_bonus] == C_BONUS) { s_occ[s_bonus] = C_EMPTY; cell_draw(s_bonus, true); }
        s_bonus = -1; s_bonus_ms = 0;
        return;
    }
    /* yanıp söner; son 1,5 sn'de iki kat hızlı */
    const bool vis = ((s_bonus_ms / (s_bonus_ms < 1500 ? 125 : 250)) & 1) == 0;
    if (vis != s_bonus_vis) { s_bonus_vis = vis; cell_draw(s_bonus, true); }
}

static void step(int dt_ms)
{
    if (s_qn) { s_dir = s_q[0]; s_q[0] = s_q[1]; s_qn--; }

    const int h = s_body[s_head];
    int nx = h % COLS + DX[s_dir], ny = h / COLS + DY[s_dir];
    bool hit = false;
    if (s_mode == MODE_WRAP) {
        nx = (nx + COLS) % COLS; ny = (ny + ROWS) % ROWS;
    } else if (nx < 0 || nx >= COLS || ny < 0 || ny >= ROWS) {
        hit = true;
    }
    const int n = ny * COLS + nx;
    /* kuyruğun şimdiki hücresi bu adımda boşalır (büyümüyorsa): oraya girmek serbest */
    if (!hit && s_occ[n] == C_BODY && !(n == s_body[tail_idx()] && s_grow == 0)) hit = true;
    if (hit) {
        if (!s_grace) { s_grace = true; return; }   /* bir adım tolerans: dönüş için son şans */
        go_die();
        return;
    }
    s_grace = false;

    if (s_grow > 0) s_grow--;
    else {                                       /* kuyruk ilerler */
        const int t = s_body[tail_idx()];
        s_occ[t] = C_EMPTY;
        s_len--;
        cell_draw(t, true);
    }
    const cell_t got = (cell_t)s_occ[n];
    s_head = (s_head + 1) % NCELL;
    s_body[s_head] = (uint16_t)n;
    s_occ[n] = C_BODY;
    s_len++;
    cell_draw(h, true);                          /* eski baş gövde olur (göz silinir) */
    cell_draw(n, true);

    if (got == C_FOOD) {
        s_score += food_pts();
        s_foods++;
        s_grow++;
        s_food = random_empty();
        if (s_food < 0) { go_over(); return; }   /* alan doldu: oyun kazanıldı */
        s_occ[s_food] = C_FOOD;
        cell_draw(s_food, true);
        if (s_foods % BONUS_EVERY == 0 && s_bonus < 0) {
            s_bonus = random_empty();
            if (s_bonus >= 0) {
                s_occ[s_bonus] = C_BONUS; s_bonus_ms = BONUS_MS + dt_ms; s_bonus_vis = false;
            }
        }
        if (s_timer) lv_timer_set_period(s_timer, (uint32_t)interval_ms());
    } else if (got == C_BONUS) {
        s_score += 5 * food_pts() + (uint32_t)(s_bonus_ms / 500);
        s_bonus = -1; s_bonus_ms = 0;
        gk_vibrate(15);
    }
    bonus_tick(dt_ms);
    hud_draw(false);
}

static void tick_cb(lv_timer_t*)
{
    if (s_st == ST_DYING) { die_step(); return; }
    if (s_st != ST_RUN) { timer_stop(); return; }
    const int64_t now = esp_timer_get_time();
    const int64_t gap = now - s_last_us;
    s_last_us = now;
    if (gap > 1000000) { go_pause(); return; }  /* ekran kapanıp açıldı: oyuncu hazır değil */
    if (gk_overlay_visible()) { go_pause(); return; }   /* üstte perde/bant: kilidi bırak, perde kapanabilsin */
    gk_keepalive();
    step((int)(gap / 1000));
}

/* ── Giriş (LVGL olayıyla, gk_input'un kendi geri çağrısından hemen sonra) ─── */
static bool in_box(const lv_point_t* p, int x, int y, int w, int h)
{
    return p->x >= x - 8 && p->x < x + w + 8 && p->y >= y - 8 && p->y < y + h + 8;
}

static void input_cb(lv_event_t*)
{
    const gk_swipe_t sw = gk_input_take_swipe(&s_in);
    const bool tap = gk_input_take_tap(&s_in);
    gk_input_take_press(&s_in);
    gk_input_take_release(&s_in);
    const lv_point_t p = s_in.p;

    switch (s_st) {
    case ST_RUN:
        switch (sw) {
        case GK_SWIPE_UP:    enqueue_dir(0); break;
        case GK_SWIPE_RIGHT: enqueue_dir(1); break;
        case GK_SWIPE_DOWN:  enqueue_dir(2); break;
        case GK_SWIPE_LEFT:  enqueue_dir(3); break;
        default: break;
        }
        if (tap) enqueue_turn(p.x >= GK_W / 2);   /* sağ yarı: saat yönünde, sol yarı: tersine */
        break;
    case ST_PAUSED:
        if (tap) go_resume();
        break;
    case ST_TITLE:
        if (!tap) break;
        if (in_box(&p, BTN_X, BTN1_Y, BTN_W, BTN_H)) game_start(MODE_CLASSIC);
        else if (in_box(&p, BTN_X, BTN2_Y, BTN_W, BTN_H)) game_start(MODE_WRAP);
        break;
    case ST_OVER:
        if (!tap || esp_timer_get_time() - s_over_us < OVER_GUARD_MS * 1000LL) break;
        if (in_box(&p, OBTN_X, OBTN1_Y, OBTN_W, OBTN_H)) game_start(s_mode);
        else if (in_box(&p, OBTN_X, OBTN2_Y, OBTN_W, OBTN_H)) go_title();
        break;
    default: break;
    }
}

/* ── Yaşam döngüsü ────────────────────────────────────────────────────────── */
static void on_start(lv_obj_t* screen)
{
    C_BLACK = gk_rgb(0, 0, 0);
    C_PANEL = gk_rgb(0xA4, 0xB4, 0x8E);          /* soluk yeşil-gri LCD */
    C_OFF   = gk_rgb(0x99, 0xAA, 0x83);          /* sönük nokta (hafif ızgara) */
    C_ON    = gk_rgb(0x22, 0x2C, 0x1C);          /* yanık nokta */

    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    s_ready = gk_fb_create(&s_fb, screen);
    if (!s_ready) {
        ESP_LOGE(TAG, "PSRAM tampon ayrilamadi");
        lv_obj_t* l = lv_label_create(screen);
        lv_label_set_text(l, "Out of memory");
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_center(l);
        app_manager_enable_gestures(screen);
        return;
    }
    gk_input_attach(&s_in, s_fb.img);
    lv_obj_add_event_cb(s_fb.img, input_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_fb.img, input_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_fb.img, input_cb, LV_EVENT_PRESS_LOST, NULL);

    s_best[MODE_CLASSIC] = gk_best_load(best_ns(MODE_CLASSIC));
    s_best[MODE_WRAP]    = gk_best_load(best_ns(MODE_WRAP));
    s_timer = lv_timer_create(tick_cb, 1000, NULL);
    lv_timer_pause(s_timer);
    go_title();
    app_manager_enable_gestures(screen);
    ESP_LOGI(TAG, "basladi (en iyi klasik %lu, duvarsiz %lu)", (unsigned long)s_best[0], (unsigned long)s_best[1]);
}

static void on_resume(void)
{
    /* Zamanlayıcı kendiliğinden başlamaz: oyun duraklatılmış bekler, dokunuşla sürer. */
}

static void on_pause(void)
{
    if (s_st == ST_RUN) go_pause();
    else if (s_st == ST_DYING) go_over();
    timer_stop();
    ui_service_lock_swipe(false);
}

static void on_stop(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    ui_service_lock_swipe(false);
    if (s_ready) gk_fb_destroy(&s_fb);
    s_ready = false;
    s_st = ST_TITLE;
}

static bool on_event(const os_event_t* e)
{
    if (!e || e->type != EVENT_BTN_TOP || e->data != 0) return false;
    switch (s_st) {
    case ST_RUN:    go_pause();  return true;
    case ST_PAUSED: go_resume(); return true;
    case ST_DYING:  return true;
    default:        return false;   /* başlık / oyun bitti: üst tuş normal "geri" */
    }
}

static const app_interface_t s_iface = {
    .on_start = on_start, .on_resume = on_resume, .on_pause = on_pause,
    .on_stop = on_stop, .on_event = on_event, .name = "snake",
};
const app_interface_t* snake_app_get_interface(void) { return &s_iface; }
