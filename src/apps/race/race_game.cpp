/**
 * @file race_game.cpp
 * @brief Race: yukarıdan görünüşlü retro piksel sanatı yarış (2026-12-06). Mantık + çizim; kabuk race_app.cpp.
 *
 * Çizim düzeni (her kare, game_kit PSRAM tamponu):
 *   1. Yol + kaldırım + çimen + ağaçlar bir HALKA tamponda (RING_H satır, PSRAM) bir kez üretilir. Yol kaydıkça
 *      üstte yeni 32 satırlık dilimler üretilir (karede en çok ~1 dilim). Desenler dünya satırına (n) bağlı olduğu
 *      için dilim sınırı görünmez; ağaçlar dilim numarasından türeyen sözde rastgele (hash) ile yerleşir.
 *   2. Halka, kaydırma konumuna göre ekrana iki memcpy ile kopyalanır (sarsıntıda satır satır, x kaydırmalı).
 *   3. Üstüne hız çizgileri, altınlar, gölgeli araçlar, patlama, parçacıklar, HUD.
 *   Kare süresi kabukta ölçülür (5 sn ortalaması seri günlüğe).
 *
 * Oyun hissi kaynakları:
 *  - Eğim "ölçekli ölü bölge": eşik çıkarılıp kalan aralık yeniden -1..1'e yayılır, eşikte çıkış sıçramaz.
 *    J. Sutphin, "Doing Thumbstick Dead Zones Right", 2013,
 *    https://www.gamedeveloper.com/disciplines/doing-thumbstick-dead-zones-right
 *    Eşik 0,03 g, tam sapma 0,28 g, yumuşatma 0,45 (eğim) / 0,35 (araba) ve eğim işareti 2026-12-05 kullanıcı
 *    testinden (ölçülmedi, değiştirilmedi).
 *  - Zorluk zamanla yavaş artar (beceri arttıkça zorluk artsın, "akış" bölgesi): J. Chen, "Flow in Games (and
 *    Everything Else)", Commun. ACM 50(4):31-34, 2007, doi:10.1145/1232743.1232769. Artış (6 → 18 px/kare,
 *    ~100 sn) eski sürümden; dengesi kullanıcı testine bağlı (doğrulanacak).
 *  - Çarpma geri bildirimi (ekran sarsıntısı, kısa parlama, patlama, parçacık, kısa titreşim): M. Jonasson &
 *    P. Purho, "Juice It or Lose It", 2012, https://www.youtube.com/watch?v=Fy0aCDmgnxg . Genlik / süreler seçim
 *    (ölçülmedi).
 *
 * Güç: çizim yalnız yarış / çarpma animasyonunda 30 kare/sn; başlangıç, oyun bitti ve duraklama ekranları durağan
 * (yalnız "TAP TO ..." yazısı 500 ms'de bir yanıp söner ve yalnız o alan panele gider). Parlama 2 kare.
 * Tüm piksel sanatı özgün çizimdir.
 */
#include "race_game.h"

#include <esp_heap_caps.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* ── Ölçüler ───────────────────────────────────────────────────────────────── */
#define U          3                          /* piksel sanatı ölçeği: 1 sanat pikseli = 3×3 ekran pikseli */
#define LANES      3
#define LANE_W     94
#define ROAD_W     (LANE_W * LANES)           /* 282 */
#define ROAD_X     64
#define KERB_W     10
#define GRASS_L    (ROAD_X - KERB_W)          /* sol çimen: 0..53 */
#define GRASS_R    (ROAD_X + ROAD_W + KERB_W) /* sağ çimen: 356..409 */
#define RING_H     640                        /* halka satırı: ekran (502) + üretim payı; CHUNK'ın katı */
#define CHUNK      32
#define GEN_MARGIN 16                         /* sarsıntı (±12 px) için ekran üstü / altı pay */
#define PL_W       (18 * U)
#define PL_H       (30 * U)
#define PLAYER_Y   (GK_H - PL_H - 44)         /* 368: altta hız yazısına yer */
#define N_ENEMY    5
#define N_COIN     6
#define N_POP      4
#define N_PART     18
#define EXIT_CX    70                         /* çıkış düğmesi: köşe kavisinin (R=112) içinde kalır */
#define EXIT_CY    64
#define EXIT_R     24
#define EXIT_HIT   40
#define CRASH_MS   1100

/* Eğim (2026-12-05 kullanıcı testi; bkz. dosya başı) */
#define STEER_FULL_G 0.28f
#define STEER_DEAD_G 0.03f

/* Hız: px / referans kare (33,3 ms) */
#define SPEED_START 6.0f
#define SPEED_MAX   18.0f
#define SPEED_RAMP  0.004f

static constexpr uint16_t c565(uint32_t v)
{
    return (uint16_t)(((v >> 8) & 0xF800) | ((v >> 5) & 0x07E0) | ((v >> 3) & 0x001F));
}

/* ── Renkler (AMOLED: koyu zemin) ──────────────────────────────────────────── */
static constexpr uint16_t COL_ASPHALT   = c565(0x383B43);
static constexpr uint16_t COL_ASPHALT_L = c565(0x434751);
static constexpr uint16_t COL_ASPHALT_D = c565(0x2D3036);
static constexpr uint16_t COL_SHOULDER  = c565(0x2A2C32);
static constexpr uint16_t COL_EDGE      = c565(0xD9D6CC);
static constexpr uint16_t COL_DASH      = c565(0xEAE4D2);
static constexpr uint16_t COL_DASH_W    = c565(0xB9B4A6);
static constexpr uint16_t COL_KERB_R    = c565(0xD8342C);
static constexpr uint16_t COL_KERB_RD   = c565(0x941E19);
static constexpr uint16_t COL_KERB_W    = c565(0xECECEC);
static constexpr uint16_t COL_KERB_WD   = c565(0xA9A9A9);
static constexpr uint16_t COL_GRASS     = c565(0x2E6B2B);
static constexpr uint16_t COL_GRASS_D   = c565(0x275C25);
static constexpr uint16_t COL_GRASS_L   = c565(0x367A32);
static constexpr uint16_t COL_GRASS_E   = c565(0x214A1F);   /* kaldırım dibi */
static constexpr uint16_t COL_FLOWER[3] = { c565(0xF4F1E8), c565(0xFFD54A), c565(0xFF86B0) };
static constexpr uint16_t COL_SPEED_RD  = c565(0x9AA0AB);
static constexpr uint16_t COL_SPEED_GR  = c565(0x5FA457);
static constexpr uint16_t COL_WHITE     = c565(0xFFFFFF);
static constexpr uint16_t COL_INK       = c565(0x120C10);   /* yazı dış çizgisi */
static constexpr uint16_t COL_GOLD      = c565(0xFFD23F);
static constexpr uint16_t COL_ORANGE    = c565(0xFF8A1F);
static constexpr uint16_t COL_CYAN      = c565(0x6FE3F0);
static constexpr uint16_t COL_PANEL_BRD = c565(0xFFB020);
static constexpr uint16_t COL_EX_W      = c565(0xFFF6C8);
static constexpr uint16_t COL_EX_Y      = c565(0xFFD23F);
static constexpr uint16_t COL_EX_O      = c565(0xFF8A1F);
static constexpr uint16_t COL_EX_R      = c565(0xE0301E);
static constexpr uint16_t COL_SMOKE_D   = c565(0x453F44);
static constexpr uint16_t COL_SMOKE_L   = c565(0x6A6268);

/* ── Piksel sanatı (özgün) ─────────────────────────────────────────────────── *
 * Hepsi yukarı bakar (aynı yönde akan trafik): üstte farlar, altta stop lambaları. */
static const char* const SPR_PLAYER[] = {   /* spor araba 18×30 */
    ".....kkkkkkkk.....",
    "...kkyyRssRyykk...",
    "..kRRRRRssRRRRRk..",
    "..khRRRRssRRRRrk..",
    "ttkhRRRRssRRRRrktt",
    "ttkhRRRRssRRRRrktt",
    "ttkhRRRRssRRRRrktt",
    "ttkhRRRRssRRRRrktt",
    "ttkhRRRRssRRRRrktt",
    "..khRRRRssRRRRrk..",
    "..kRRkwwwwwwkRRk..",
    "..kRkwgwwwwwwkRk..",
    "..kkwggwwwwwwwkk..",
    ".mkkwgwwwwwwwwkkm.",
    "..kkhRRRssRRRrkk..",
    "..kkhRRRssRRRrkk..",
    "..kkhRRRssRRRrkk..",
    "..kkhRRRssRRRrkk..",
    "..kkhRRRssRRRrkk..",
    "..kkwwwwwwwwwwkk..",
    "..kRkwwwwwwwwkRk..",
    "ttkRRkkkkkkkkRRktt",
    "ttkhRRRRssRRRRrktt",
    "ttkhRRRRssRRRRrktt",
    "ttkhRRRRssRRRRrktt",
    "ttkhRRRRssRRRRrktt",
    "..khRRRRssRRRRrk..",
    "..krrrrrssrrrrrk..",
    "..kLLrrrrrrrrLLk..",
    "...kkkkkkkkkkkk...",
};
static const char     KEYS_PLAYER[] = "kRrhswgytmL";
static const uint32_t PAL_PLAYER[]  = { 0x1B1420, 0xE53935, 0xA31F1F, 0xFF8A80, 0xF5F5F5, 0x1F2E4D, 0x7FB4E8,
                                        0xFFF4B0, 0x141418, 0x9AA0A8, 0xFF1744 };

static const char* const SPR_SEDAN[] = {    /* sedan 16×28 */
    "...kkkkkkkkkk...",
    "..kyyBBBBBByyk..",
    ".kBBBBBBBBBBBBk.",
    "tkhBBBBBBBBBBbkt",
    "tkhBBBBBBBBBBbkt",
    "tkhBBBBBBBBBBbkt",
    "tkhBBBBBBBBBBbkt",
    ".khBBBBBBBBBBbk.",
    ".kBkwwwwwwwwkBk.",
    ".kkwgwwwwwwwwkk.",
    "mkkwggwwwwwwwkkm",
    ".kkBBBBBBBBBBkk.",
    ".kkhBBBBBBBBbkk.",
    ".kkhBBBBBBBBbkk.",
    ".kkhBBBBBBBBbkk.",
    ".kkhBBBBBBBBbkk.",
    ".kkhBBBBBBBBbkk.",
    ".kkhBBBBBBBBbkk.",
    ".kkwwwwwwwwwwkk.",
    ".kBkwwwwwwwwkBk.",
    "tkhBBBBBBBBBBbkt",
    "tkhBBBBBBBBBBbkt",
    "tkhBBBBBBBBBBbkt",
    "tkhBBBBBBBBBBbkt",
    ".khBBBBBBBBBBbk.",
    ".kbbbbbbbbbbbbk.",
    ".kLLbbbbbbbbLLk.",
    "..kkkkkkkkkkkk..",
};
static const char* const SPR_TAXI[] = {     /* taksi 16×28: damalı şerit + tavan lambası */
    "...kkkkkkkkkk...",
    "..kyyBBBBBByyk..",
    ".kBBBBBBBBBBBBk.",
    "tkhBBBBBBBBBBbkt",
    "tkhBBBBBBBBBBbkt",
    "tkhBBBBBBBBBBbkt",
    "tkcCcCcCcCcCcCkt",
    ".kCcCcCcCcCcCck.",
    ".kBkwwwwwwwwkBk.",
    ".kkwgwwwwwwwwkk.",
    "mkkwggwwwwwwwkkm",
    ".kkBBBBBBBBBBkk.",
    ".kkhBBBBBBBBbkk.",
    ".kkhBBkkkkBBbkk.",
    ".kkhBBsksksBbkk.",
    ".kkhBBkkkkBBbkk.",
    ".kkhBBBBBBBBbkk.",
    ".kkhBBBBBBBBbkk.",
    ".kkwwwwwwwwwwkk.",
    ".kBkwwwwwwwwkBk.",
    "tkhBBBBBBBBBBbkt",
    "tkhBBBBBBBBBBbkt",
    "tkcCcCcCcCcCcCkt",
    "tkCcCcCcCcCcCckt",
    ".khBBBBBBBBBBbk.",
    ".kbbbbbbbbbbbbk.",
    ".kLLbbbbbbbbLLk.",
    "..kkkkkkkkkkkk..",
};
static const char KEYS_SEDAN[] = "kBbhwgytmLscC";
static const uint32_t PAL_SEDAN_BLUE[]  = { 0x16131C, 0x2F6FDB, 0x1D47A0, 0x78A6F5, 0x1F2E4D, 0x7FB4E8, 0xFFF4B0,
                                            0x141418, 0x9AA0A8, 0xFF1744, 0xFFF6D5, 0x16131C, 0xF5F5F5 };
static const uint32_t PAL_SEDAN_WHITE[] = { 0x16131C, 0xE4E7EC, 0xA3A9B3, 0xFFFFFF, 0x1F2E4D, 0x7FB4E8, 0xFFF4B0,
                                            0x141418, 0x9AA0A8, 0xFF1744, 0xFFF6D5, 0x16131C, 0xF5F5F5 };
static const uint32_t PAL_SEDAN_GREEN[] = { 0x16131C, 0x22B573, 0x15784A, 0x7BE0A8, 0x1F2E4D, 0x7FB4E8, 0xFFF4B0,
                                            0x141418, 0x9AA0A8, 0xFF1744, 0xFFF6D5, 0x16131C, 0xF5F5F5 };
static const uint32_t PAL_TAXI[]        = { 0x16131C, 0xFFC61A, 0xC99300, 0xFFE27A, 0x1F2E4D, 0x7FB4E8, 0xFFF4B0,
                                            0x141418, 0x9AA0A8, 0xFF1744, 0xFFF6D5, 0x16131C, 0xF5F5F5 };

static const char* const SPR_TRUCK[] = {    /* kamyon 20×44: kabin + kasa */
    "....kkkkkkkkkkkk....",
    "...kyyCCCCCCCCyyk...",
    "..kCCCCCCCCCCCCCCk..",
    ".khwwwwwwwwwwwwwwck.",
    "tkhwggwwwwwwwwwwwckt",
    "tkhCCCCCCCCCCCCCCckt",
    "tkhCCCCCCCCCCCCCCckt",
    "tkhCCCCCCCCCCCCCCckt",
    ".khCCCCCCCCCCCCCCck.",
    "..kkkkkkkkkkkkkkkk..",
    "...kmmmmmmmmmmmmk...",
    "..kkkkkkkkkkkkkkkk..",
    ".khXXXXXXXXXXXXXXxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khxxxxxxxxxxxxxxxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khxxxxxxxxxxxxxxxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khSSSSSSSSSSSSSSxk.",
    ".khSSSSSSSSSSSSSSxk.",
    ".khxxxxxxxxxxxxxxxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khxxxxxxxxxxxxxxxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".khxxxxxxxxxxxxxxxk.",
    ".khXXXXXXXXXXXXXXxk.",
    "tkhXXXXXXXXXXXXXXxkt",
    "tkhXXXXXXXXXXXXXXxkt",
    "tkhxxxxxxxxxxxxxxxkt",
    "tkhXXXXXXXXXXXXXXxkt",
    "tkhXXXXXXXXXXXXXXxkt",
    "tkhXXXXXXXXXXXXXXxkt",
    "tkhxxxxxxxxxxxxxxxkt",
    "tkhXXXXXXXXXXXXXXxkt",
    ".khXXXXXXXXXXXXXXxk.",
    ".khXXXXXXXXXXXXXXxk.",
    ".kLLxxxxxxxxxxxxLLk.",
    "..kkkkkkkkkkkkkkkk..",
};
static const char     KEYS_TRUCK[] = "ktyCchwgmXxSL";
static const uint32_t PAL_TRUCK[]  = { 0x18161C, 0x141418, 0xFFF4B0, 0x2E7DD7, 0x1B4F91, 0xF4F6FA, 0x1F2E4D,
                                       0x7FB4E8, 0x6B7078, 0xD6DAE0, 0xA4AAB4, 0xFF8A1F, 0xFF1744 };

static const char* const SPR_BIKE[] = {     /* motosiklet + sürücü 8×20 */
    "...kk...",
    "...tt...",
    "...tt...",
    "..kyyk..",
    "mkkFFkkm",
    ".kFFFFk.",
    "kAAHHAAk",
    "kAHhHHAk",
    "kAHHHHAk",
    "kAAHHAAk",
    ".kAAAAk.",
    ".kAAAAk.",
    "..kAAk..",
    "..kFFk..",
    "..kFFk..",
    "..kLLk..",
    "...tt...",
    "...tt...",
    "...tt...",
    "...kk...",
};
static const char     KEYS_BIKE[] = "ktymFAHhL";
static const uint32_t PAL_BIKE[]  = { 0x16131C, 0x141418, 0xFFF4B0, 0x9AA0A8, 0x22C55E, 0x7C3AED, 0xFACC15,
                                      0xFFFFFF, 0xFF1744 };

static const char* const SPR_COIN0[] = {
    "..kkkk..",
    ".kyyYYk.",
    "kyYYYYok",
    "kyYoYYok",
    "kyYoYYok",
    "kYYYYYok",
    ".kYoook.",
    "..kkkk..",
};
static const char* const SPR_COIN1[] = {
    "...kk...",
    "..kyok..",
    "..kyok..",
    "..kyok..",
    "..kyok..",
    "..kyok..",
    "..kyok..",
    "...kk...",
};
static const char* const SPR_COIN2[] = {
    "...kk...",
    "...yo...",
    "...yo...",
    "...yo...",
    "...yo...",
    "...yo...",
    "...yo...",
    "...kk...",
};
static const char     KEYS_COIN[] = "kYyo";
static const uint32_t PAL_COIN[]  = { 0x7A4E05, 0xFFC629, 0xFFF1A6, 0xD98E04 };

static const char* const SPR_TREE[] = {     /* ağaç tepesi (yukarıdan) 14×14 */
    ".....kkkk.....",
    "...kkGGGGkk...",
    "..kGGllGGGGk..",
    ".kGGllllGGGGk.",
    ".kGllllGGGGgk.",
    "kGGlllGGGGGggk",
    "kGGGlGGGGgGggk",
    "kGGGGGGGgGGggk",
    "kgGGGGgGGGGggk",
    ".kgGGGGGGGggk.",
    ".kggGGGGGgggk.",
    "..kggGGGgggk..",
    "...kkggggkk...",
    ".....kkkk.....",
};
static const char     KEYS_TREE[]   = "kGgl";
static const uint32_t PAL_TREE[]    = { 0x10301A, 0x2E8B3A, 0x1F6B2A, 0x5DBB4C };
static const uint32_t PAL_TREE_D[]  = { 0x0B2414, 0x1F6E3A, 0x155229, 0x3D9A55 };
static const uint32_t PAL_TREE_A[]  = { 0x3A1E08, 0xE0892A, 0xB0601A, 0xFFC25A };

static const char* const SPR_BUSH[] = {
    "..kkkk..",
    ".kGlGGk.",
    "kGllGGgk",
    "kGGGGggk",
    ".kggggk.",
    "..kkkk..",
};
static const char* const SPR_ROCK[] = {
    ".kkkk.",
    "kwwmmk",
    "kwmmmk",
    "kmmmdk",
    ".kkkk.",
};
static const char     KEYS_ROCK[] = "kwmd";
static const uint32_t PAL_ROCK[]  = { 0x26242A, 0xB9B5B0, 0x8C8883, 0x625F5B };

#define NROWS(a) ((int)(sizeof(a) / sizeof((a)[0])))

enum {
    S_PLAYER = 0, S_SEDAN_B, S_SEDAN_W, S_SEDAN_G, S_TAXI, S_TRUCK, S_BIKE,
    S_COIN0, S_COIN1, S_COIN2, S_TREE, S_TREE_D, S_TREE_A, S_BUSH, S_ROCK, S_COUNT
};

/* Rakip türleri: karakter, çarpışma kutusu içe payı (px) */
typedef struct { uint8_t spr; uint8_t inset_x, inset_y; uint8_t weight; } enemy_type_t;
static const enemy_type_t k_etype[] = {
    { S_SEDAN_B, 6, 6, 18 }, { S_SEDAN_W, 6, 6, 16 }, { S_SEDAN_G, 6, 6, 14 },
    { S_TAXI, 6, 6, 18 },    { S_TRUCK, 6, 6, 16 },   { S_BIKE, 3, 6, 18 },
};
#define N_ETYPE ((int)(sizeof(k_etype) / sizeof(k_etype[0])))

/* ── Durum ─────────────────────────────────────────────────────────────────── */
typedef struct { bool on; uint8_t type; int x; float y; } enemy_t;
typedef struct { bool on; int x; float y; uint8_t ph; } coin_t;
typedef struct { bool on; int x; float y; int ttl; } popup_t;
typedef struct { float x, y, vx, vy; int ttl; uint16_t c; uint8_t sz; } part_t;

static gk_fb_t*    s_fb = NULL;
static uint16_t*   s_ring = NULL;
static gk_sprite_t s_spr[S_COUNT];
static bool        s_ready = false;

static rg_state_t s_state = RG_ST_READY;
static bool     s_redraw = true;         /* durağan ekranı yeniden çiz */
static uint32_t s_blink_ms = 0;
static bool     s_blink_on = true;
static uint32_t s_frame = 0;

static int32_t  s_scroll = 0;            /* yol kaydırması (px, tam) — ekran y'si dünya satırı n = y - s_scroll */
static float    s_scroll_frac = 0;
static int      s_gen_top = 0;           /* üretilmiş en üst dilim */

static float    s_speed = SPEED_START;
static float    s_scoref = 0;
static uint32_t s_best = 0;
static bool     s_new_best = false;
static float    s_spawn_cd = 0, s_coin_cd = 0;
static float    s_px = 0;                /* oyuncu x (sol kenar) */
static float    s_xf = 0, s_x0 = 0;      /* yumuşatılmış eğim, eğim sıfırı */
static bool     s_rezero = true;
static bool     s_press_exit = false;    /* son dokunuş çıkış düğmesinde başladı */

static enemy_t  s_en[N_ENEMY];
static coin_t   s_coin[N_COIN];
static popup_t  s_pop[N_POP];
static part_t   s_part[N_PART];

static uint32_t s_crash_ms = 0;
static float    s_shake = 0;
static int      s_ex_x = 0, s_ex_y = 0;

/* ── Küçük yardımcılar ─────────────────────────────────────────────────────── */
static inline int fdiv(int a, int b) { int q = a / b; if ((a % b) != 0 && ((a < 0) != (b < 0))) q--; return q; }
static inline int fmodi(int a, int b) { int m = a % b; return m < 0 ? m + b : m; }
static inline uint32_t hash2(int a, int b)
{
    uint32_t h = (uint32_t)a * 0x9E3779B1u ^ ((uint32_t)b * 0x85EBCA77u + 0x165667B1u);
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
    return h;
}
static inline int rnd(int n) { return n > 0 ? (int)(gk_rand() % (uint32_t)n) : 0; }

static inline bool clip_rect(const gk_fb_t* fb, int* x, int* y, int* w, int* h)
{
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > fb->w) *w = fb->w - *x;
    if (*y + *h > fb->h) *h = fb->h - *y;
    return *w > 0 && *h > 0;
}

/* Alanı karartır: sh=1 → %50, sh=2 → %25 parlaklık (RGB565 kanal kaydırma, taşmasız) */
static void shade_rect(gk_fb_t* fb, int x, int y, int w, int h, int sh)
{
    if (!clip_rect(fb, &x, &y, &w, &h)) return;
    const uint16_t m = sh >= 2 ? 0x39E7 : 0x7BEF;
    for (int j = 0; j < h; j++) {
        uint16_t* p = fb->px + (size_t)(y + j) * fb->w + x;
        for (int i = 0; i < w; i++) p[i] = (uint16_t)((p[i] >> sh) & m);
    }
}

/* Karakterin gölgesi: opak her piksel altındaki zemini %50 karartır */
static void blit_shadow(gk_fb_t* fb, const gk_sprite_t* s, int x, int y, int sc)
{
    if (!s->idx) return;
    for (int j = 0; j < s->h; j++)
        for (int i = 0; i < s->w; i++)
            if (s->idx[j * s->w + i]) shade_rect(fb, x + i * sc, y + j * sc, sc, sc, 1);
}

static int spr_w(int id) { return s_spr[id].w * U; }
static int spr_h(int id) { return s_spr[id].h * U; }

/* Dış çizgili piksel yazı (okunurluk: her zeminde) */
static void text_o(gk_fb_t* fb, int x, int y, const char* s, int sc, uint16_t c)
{
    const int t = (sc + 1) / 2;
    static const int8_t D[8][2] = { {-1,-1},{0,-1},{1,-1},{-1,0},{1,0},{-1,1},{0,1},{1,1} };
    for (int k = 0; k < 8; k++) gk_text(fb, x + D[k][0] * t, y + D[k][1] * t, s, sc, COL_INK);
    gk_text(fb, x + t, y + t + 1, s, sc, COL_INK);
    gk_text(fb, x, y, s, sc, c);
}
static int text_oc(gk_fb_t* fb, int cx, int y, const char* s, int sc, uint16_t c)
{
    const int x = cx - gk_text_width(s, sc) / 2;
    text_o(fb, x, y, s, sc, c);
    return x;
}

/* Yazıyı 7 yatay şeritte (yazı tipinin her satırı ayrı renk) çizer: piksel sanatı geçiş */
static void text_bands(gk_fb_t* fb, int x, int y, const char* s, int sc, const uint16_t band[7])
{
    for (int r = 0; r < 7; r++) {
        const int y0 = y + r * sc;
        if (y0 < 0 || y0 + sc > fb->h) continue;
        gk_fb_t v = *fb;
        v.px = fb->px + (size_t)y0 * fb->w;
        v.h  = sc;
        gk_text(&v, x, -r * sc, s, sc, band[r]);
    }
}

/* Basamaklı (piksel sanatı) yuvarlak köşeli panel: içi %25'e karartılır, 3 px çerçeve */
static int step_inset(int r, int h)
{
    const int t = r < h - 1 - r ? r : h - 1 - r;
    return t < 3 ? 6 : (t < 6 ? 3 : 0);
}
static void draw_panel(gk_fb_t* fb, int x, int y, int w, int h, uint16_t brd)
{
    for (int r = 3; r < h - 3; r++) {
        const int in = step_inset(r - 3, h - 6);
        shade_rect(fb, x + 3 + in, y + r, w - 6 - 2 * in, 1, 2);
    }
    for (int r = 0; r < h; r++) {
        const int out = step_inset(r, h);
        if (r < 3 || r >= h - 3) { gk_rect(fb, x + out, y + r, w - 2 * out, 1, brd); continue; }
        const int in = step_inset(r - 3, h - 6);
        gk_rect(fb, x + out, y + r, 3 + in - out, 1, brd);
        gk_rect(fb, x + w - 3 - in, y + r, 3 + in - out, 1, brd);
    }
}

/* Damalı bayrak şeridi */
static void draw_checker(gk_fb_t* fb, int x, int y, int w, int cell, int rows)
{
    for (int r = 0; r < rows; r++)
        for (int i = 0; i * cell < w; i++) {
            const int cw = (i + 1) * cell > w ? w - i * cell : cell;
            gk_rect(fb, x + i * cell, y + r * cell, cw, cell, ((i + r) & 1) ? COL_INK : c565(0xF2F2F2));
        }
}

/* ── Halka tampon: yol / kaldırım / çimen / ağaç üretimi ───────────────────── */
static void gen_row(uint16_t* row, int n)
{
    const int cy = fdiv(n, 3);
    /* çimen: 3×3 hücre, üç ton + seyrek çiçek */
    for (int x = 0; x < GK_W; x++) {
        if (x == GRASS_L) { x = GRASS_R - 1; continue; }
        const uint32_t h = hash2(x / 3, cy);
        uint16_t c;
        const uint32_t v = h % 1000;
        if (v < 4)        c = COL_FLOWER[(h >> 12) % 3];
        else if (v < 260) c = COL_GRASS_D;
        else if (v < 400) c = COL_GRASS_L;
        else              c = COL_GRASS;
        row[x] = c;
    }
    for (int x = GRASS_L - 3; x < GRASS_L; x++) row[x] = COL_GRASS_E;
    for (int x = GRASS_R; x < GRASS_R + 3; x++) row[x] = COL_GRASS_E;

    /* kaldırım: 18 satırlık kırmızı / beyaz bloklar, blok altı koyu (kabartma) */
    const int blk = fdiv(n, 18);
    const bool red = blk & 1;
    const bool lip = fmodi(n, 18) >= 15;
    const uint16_t kc = red ? (lip ? COL_KERB_RD : COL_KERB_R) : (lip ? COL_KERB_WD : COL_KERB_W);
    for (int x = GRASS_L; x < ROAD_X; x++) row[x] = kc;
    for (int x = ROAD_X + ROAD_W; x < GRASS_R; x++) row[x] = kc;

    /* asfalt: 3×3 hücre doku */
    for (int x = ROAD_X; x < ROAD_X + ROAD_W; x++) {
        const uint32_t v = hash2(x / 3 + 1000, cy) % 100;
        row[x] = v < 7 ? COL_ASPHALT_L : (v < 14 ? COL_ASPHALT_D : COL_ASPHALT);
    }
    for (int x = ROAD_X; x < ROAD_X + 4; x++) row[x] = COL_SHOULDER;
    for (int x = ROAD_X + ROAD_W - 4; x < ROAD_X + ROAD_W; x++) row[x] = COL_SHOULDER;
    /* kenar çizgileri (sürekli) */
    for (int x = ROAD_X + 6; x < ROAD_X + 9; x++) row[x] = COL_EDGE;
    for (int x = ROAD_X + ROAD_W - 9; x < ROAD_X + ROAD_W - 6; x++) row[x] = COL_EDGE;
    /* şerit çizgileri: 36 px dolu / 36 px boş, aşınmış boya */
    if (fmodi(n, 72) < 36) {
        for (int l = 1; l < LANES; l++) {
            const int x0 = ROAD_X + l * LANE_W - 3;
            for (int x = x0; x < x0 + 6; x++)
                row[x] = (hash2(x / 3 + 2000, cy) % 13 == 0) ? COL_DASH_W : COL_DASH;
        }
    }
}

typedef struct { int8_t spr; int x, y; } scenery_t;   /* y: dilim içi */
static scenery_t scenery_of(int chunk, int side)
{
    scenery_t o = { -1, 0, 0 };
    const uint32_t h = hash2(chunk * 2 + side, 77);
    const uint32_t t = h % 100;
    if      (t < 17) o.spr = S_TREE;
    else if (t < 26) o.spr = S_TREE_D;
    else if (t < 27) o.spr = S_TREE_A;
    else if (t < 40) o.spr = S_BUSH;
    else if (t < 46) o.spr = S_ROCK;
    else return o;
    const int w = spr_w(o.spr);
    const int span = (side == 0 ? GRASS_L - 4 : GK_W - GRASS_R - 4) - w;
    const int off = span > 0 ? (int)((h >> 8) % (uint32_t)(span + 1)) : 0;
    o.x = side == 0 ? off : GRASS_R + 4 + off;
    o.y = (int)((h >> 16) % CHUNK);
    return o;
}

static void gen_chunk(int c)
{
    gk_fb_t v = {};
    v.px = s_ring + (size_t)fmodi(c * CHUNK, RING_H) * GK_W;
    v.w = GK_W; v.h = CHUNK;
    for (int j = 0; j < CHUNK; j++) gen_row(v.px + (size_t)j * GK_W, c * CHUNK + j);
    /* Nesneler yalnız aşağı doğru taşar (en çok 2 dilim): c-2..c dilimlerinin nesneleri bu dilime de çizilir. */
    for (int cc = c - 2; cc <= c; cc++)
        for (int side = 0; side < 2; side++) {
            const scenery_t o = scenery_of(cc, side);
            if (o.spr < 0) continue;
            const int y = (cc - c) * CHUNK + o.y;
            blit_shadow(&v, &s_spr[o.spr], o.x + 4, y + 5, U);
            gk_blit(&v, &s_spr[o.spr], o.x, y, U, false);
        }
}

/* Ekranda (ve payda) görünecek satırların üretildiğinden emin ol; scroll = çizimde kullanılan kaydırma */
static void ensure_gen(int32_t scroll)
{
    const int need = fdiv(-(int)scroll - GEN_MARGIN, CHUNK);
    while (s_gen_top > need) gen_chunk(--s_gen_top);
}

static void bg_copy(int32_t scroll, int dx)
{
    uint16_t* dst = s_fb->px;
    int r = fmodi(-(int)scroll, RING_H);
    int y = 0;
    while (y < GK_H) {
        int run = GK_H - y;
        if (run > RING_H - r) run = RING_H - r;
        if (dx == 0) {
            memcpy(dst + (size_t)y * GK_W, s_ring + (size_t)r * GK_W, (size_t)run * GK_W * 2);
        } else {
            const int a = dx > 0 ? dx : -dx;
            for (int j = 0; j < run; j++) {
                uint16_t* d = dst + (size_t)(y + j) * GK_W;
                const uint16_t* s = s_ring + (size_t)(r + j) * GK_W;
                if (dx > 0) { memcpy(d + a, s, (size_t)(GK_W - a) * 2); for (int i = 0; i < a; i++) d[i] = s[0]; }
                else        { memcpy(d, s + a, (size_t)(GK_W - a) * 2); for (int i = GK_W - a; i < GK_W; i++) d[i] = s[GK_W - 1]; }
            }
        }
        y += run; r = 0;
    }
}

/* ── Oyun nesneleri ────────────────────────────────────────────────────────── */
static int lane_cx(int lane) { return ROAD_X + lane * LANE_W + LANE_W / 2; }
static int lane_of_x(int cx) { int l = (cx - ROAD_X) / LANE_W; return l < 0 ? 0 : (l >= LANES ? LANES - 1 : l); }

static void spawn_enemy(void)
{
    int slot = -1;
    for (int i = 0; i < N_ENEMY; i++) if (!s_en[i].on) { slot = i; break; }
    if (slot < 0) return;
    int w = rnd(100), type = 0;
    for (int t = 0; t < N_ETYPE; t++) { if (w < k_etype[t].weight) { type = t; break; } w -= k_etype[t].weight; }
    const int h = spr_h(k_etype[type].spr);
    /* Adil yerleşim: aynı şeritte üst üste binme yok; ekranın üst yarısında en az bir şerit hep boş kalır. */
    bool band[LANES] = { false, false, false };
    for (int i = 0; i < N_ENEMY; i++)
        if (s_en[i].on && s_en[i].y < GK_H / 2)
            band[lane_of_x(s_en[i].x + spr_w(k_etype[s_en[i].type].spr) / 2)] = true;
    for (int tries = 0; tries < 6; tries++) {
        const int lane = rnd(LANES);
        bool ok = true;
        for (int i = 0; i < N_ENEMY && ok; i++)
            if (s_en[i].on && lane_of_x(s_en[i].x + spr_w(k_etype[s_en[i].type].spr) / 2) == lane &&
                s_en[i].y < 60.0f)
                ok = false;
        if (ok && !band[lane]) {
            int free_lanes = 0;
            for (int l = 0; l < LANES; l++) if (!band[l] && l != lane) free_lanes++;
            if (free_lanes == 0) ok = false;
        }
        if (!ok) continue;
        enemy_t* e = &s_en[slot];
        e->on = true; e->type = (uint8_t)type;
        e->x = lane_cx(lane) - spr_w(k_etype[type].spr) / 2;
        e->y = (float)(-h - 8);
        return;
    }
}

static void spawn_coins(void)
{
    /* Yalnız ekranda hiç rakip olmayan şeride: altın yoldan hızlı akar, öndeki araca yetişmesin */
    bool busy[LANES] = { false, false, false };
    for (int i = 0; i < N_ENEMY; i++)
        if (s_en[i].on) busy[lane_of_x(s_en[i].x + spr_w(k_etype[s_en[i].type].spr) / 2)] = true;
    int lane = rnd(LANES);
    for (int k = 0; k < LANES && busy[lane]; k++) lane = (lane + 1) % LANES;
    if (busy[lane]) return;
    int placed = 0;
    for (int i = 0; i < N_COIN && placed < 3; i++) {
        if (s_coin[i].on) continue;
        s_coin[i].on = true;
        s_coin[i].x = lane_cx(lane) - 4 * U;           /* 8 sanat pikseli × 3 = 24 px: merkez - 12 */
        s_coin[i].y = (float)(-30 - placed * 46);
        s_coin[i].ph = (uint8_t)placed;
        placed++;
    }
}

static void add_popup(int x, int y)
{
    for (int i = 0; i < N_POP; i++)
        if (!s_pop[i].on) { s_pop[i] = { true, x, (float)y, 26 }; return; }
}

static void burst(int x, int y)
{
    static const uint16_t cols[] = { COL_EX_Y, COL_EX_O, COL_EX_W, c565(0xE53935), c565(0x2A2A30) };
    for (int i = 0; i < N_PART; i++) {
        const float a = (float)rnd(628) / 100.0f;
        const float v = 3.0f + (float)rnd(70) / 10.0f;
        s_part[i] = { (float)x, (float)y, cosf(a) * v, sinf(a) * v, 14 + rnd(16),
                      cols[rnd(5)], (uint8_t)(rnd(3) == 0 ? 6 : 3) };
    }
}

static void game_start(void)
{
    memset(s_en, 0, sizeof s_en);
    memset(s_coin, 0, sizeof s_coin);
    memset(s_pop, 0, sizeof s_pop);
    memset(s_part, 0, sizeof s_part);
    s_speed = SPEED_START; s_scoref = 0; s_new_best = false;
    s_spawn_cd = 20; s_coin_cd = 120;
    s_px = (float)(ROAD_X + ROAD_W / 2 - PL_W / 2);
    s_rezero = true;
    s_shake = 0; s_crash_ms = 0;
    s_state = RG_ST_RUN;
}

/* ── Çizim ─────────────────────────────────────────────────────────────────── */
static void draw_exit(gk_fb_t* fb)
{
    for (int dy = -EXIT_R; dy <= EXIT_R; dy++) {
        const int half = (int)sqrtf((float)(EXIT_R * EXIT_R - dy * dy));
        shade_rect(fb, EXIT_CX - half, EXIT_CY + dy, 2 * half + 1, 1, 2);
    }
    for (int dy = -EXIT_R; dy <= EXIT_R; dy++)
        for (int dx = -EXIT_R; dx <= EXIT_R; dx++) {
            const int d2 = dx * dx + dy * dy;
            if (d2 <= EXIT_R * EXIT_R && d2 > (EXIT_R - 3) * (EXIT_R - 3))
                gk_rect(fb, EXIT_CX + dx, EXIT_CY + dy, 1, 1, c565(0x8A8F99));
        }
    gk_text(fb, EXIT_CX - 7, EXIT_CY - 10, "X", 3, COL_WHITE);
}

static void draw_explosion(gk_fb_t* fb, int cx, int cy, int t)
{
    if (t > 28) return;
    const int C = 4;
    const float r = t < 10 ? 10.0f + t * 3.2f : 42.0f + (t - 10) * 1.2f;
    const float hole = t < 13 ? 0.0f : (t - 13) * 3.0f;
    const int n = (int)(r / C) + 2;
    for (int j = -n; j <= n; j++)
        for (int i = -n; i <= n; i++) {
            const float d = sqrtf((float)(i * i + j * j)) * C;
            const uint32_t h = hash2(i * 131 + j, t / 3 + 7);
            const float q = (d + (((float)(h % 100) / 100.0f) - 0.5f) * 12.0f) / r;
            if (q > 1.0f || d < hole) continue;
            uint16_t c;
            if (t < 13) {
                const float core = 0.42f - t * 0.025f;
                c = q < core ? COL_EX_W : q < 0.62f ? COL_EX_Y : q < 0.84f ? COL_EX_O : COL_EX_R;
            } else {
                if ((int)((h >> 8) % 16) < (t - 13)) continue;            /* dağılan duman */
                c = ((h >> 4) % 7 == 0 && t < 20) ? COL_EX_O : (((h >> 6) & 1) ? COL_SMOKE_D : COL_SMOKE_L);
            }
            gk_rect(fb, cx + i * C - C / 2, cy + j * C - C / 2, C, C, c);
        }
}

static void flash(gk_fb_t* fb, int strength)   /* 1: %50 beyaza, 2: %25 */
{
    const size_t n = (size_t)fb->w * fb->h;
    uint16_t* p = fb->px;
    if (strength == 1) for (size_t i = 0; i < n; i++) p[i] = (uint16_t)(p[i] + (((0xFFFF - p[i]) >> 1) & 0x7BEF));
    else               for (size_t i = 0; i < n; i++) p[i] = (uint16_t)(p[i] + (((0xFFFF - p[i]) >> 2) & 0x39E7));
}

static void draw_hud(gk_fb_t* fb)
{
    char b[24];
    snprintf(b, sizeof b, "%lu", (unsigned long)s_scoref);
    text_oc(fb, GK_W / 2, 16, b, 4, COL_WHITE);
    snprintf(b, sizeof b, "BEST %lu", (unsigned long)(s_best > (uint32_t)s_scoref ? s_best : (uint32_t)s_scoref));
    text_oc(fb, GK_W / 2, 52, b, 2, COL_GOLD);
    snprintf(b, sizeof b, "%d KM/H", (int)(s_speed * 12.0f + 0.5f));
    text_oc(fb, GK_W / 2, GK_H - 30, b, 2, s_speed > 14.0f ? COL_ORANGE : COL_CYAN);
}

/* Sahne: zemin + nesneler (dx, dy: sarsıntı) */
static void render_scene(int dx, int dy, bool moving)
{
    gk_fb_t* fb = s_fb;
    const int32_t sc = s_scroll + dy;
    ensure_gen(sc);
    bg_copy(sc, dx);

    /* hız çizgileri: hız arttıkça çoğalan kısa, her kare yeni çizgiler (hareket bulanıklığı izlenimi) */
    if (moving && s_speed > 10.0f) {
        const int cnt = (int)((s_speed - 10.0f) * 0.9f);
        for (int i = 0; i < cnt; i++) {
            const bool grass = rnd(3) == 0;
            int x = grass ? (rnd(2) ? rnd(GRASS_L - 6) : GRASS_R + 3 + rnd(GK_W - GRASS_R - 6))
                          : ROAD_X + 12 + rnd(ROAD_W - 24);
            gk_rect(fb, x, rnd(GK_H), 2, 24 + rnd(40), grass ? COL_SPEED_GR : COL_SPEED_RD);
        }
    }

    /* altınlar (araçların altında) */
    for (int i = 0; i < N_COIN; i++) {
        if (!s_coin[i].on) continue;
        const int ph = (int)((s_frame / 3 + s_coin[i].ph) & 3);
        const int id = ph == 0 ? S_COIN0 : (ph == 2 ? S_COIN2 : S_COIN1);
        const int x = s_coin[i].x + dx, y = (int)s_coin[i].y + dy;
        blit_shadow(fb, &s_spr[S_COIN0], x + 3, y + 4, U);
        gk_blit(fb, &s_spr[id], x, y, U, ph == 3);
    }

    /* rakipler */
    for (int i = 0; i < N_ENEMY; i++) {
        if (!s_en[i].on) continue;
        const gk_sprite_t* s = &s_spr[k_etype[s_en[i].type].spr];
        const int x = s_en[i].x + dx, y = (int)s_en[i].y + dy;
        blit_shadow(fb, s, x + 4, y + 6, U);
        gk_blit(fb, s, x, y, U, false);
    }

    /* oyuncu */
    {
        const int x = (int)s_px + dx, y = PLAYER_Y + dy;
        blit_shadow(fb, &s_spr[S_PLAYER], x + 4, y + 6, U);
        gk_blit(fb, &s_spr[S_PLAYER], x, y, U, false);
        if (moving && s_state == RG_ST_RUN && s_speed > 8.0f) {      /* egzoz alevi titreşimi */
            const int len = 1 + rnd(2);
            const uint16_t c1 = (s_frame & 1) ? COL_EX_Y : COL_EX_O;
            gk_rect(fb, x + 5 * U, y + PL_H, U, U * len, c1);
            gk_rect(fb, x + 12 * U, y + PL_H, U, U * (3 - len), c1);
        }
    }

    if (s_state == RG_ST_CRASH) draw_explosion(fb, s_ex_x + dx, s_ex_y + dy, (int)(s_crash_ms / 33));
    for (int i = 0; i < N_PART; i++)
        if (s_part[i].ttl > 0) gk_rect(fb, (int)s_part[i].x + dx, (int)s_part[i].y + dy, s_part[i].sz, s_part[i].sz, s_part[i].c);
    for (int i = 0; i < N_POP; i++)
        if (s_pop[i].on) text_oc(fb, s_pop[i].x, (int)s_pop[i].y, "+50", 2, COL_GOLD);
}

/* Durağan ekranlarda yanıp sönen satırın yeri */
static int s_blink_y = 0, s_blink_sc = 3;
static const char* s_blink_txt = "";

static void draw_ready_panel(gk_fb_t* fb)
{
    const int px = 40, py = 92, pw = GK_W - 80, ph = 262;
    draw_panel(fb, px, py, pw, ph, COL_PANEL_BRD);
    draw_checker(fb, px + 9, py + 9, pw - 18, 6, 2);
    /* RACE: 7 renk şeridi + kabartma + hız çizgileri */
    static const uint16_t band[7] = { c565(0xFFF3B0), c565(0xFFE066), c565(0xFFC233), c565(0xFF9F1C),
                                      c565(0xFF7A1A), c565(0xF2541B), c565(0xD9381E) };
    const int sc = 10, tw = gk_text_width("RACE", sc);
    const int tx = GK_W / 2 - tw / 2 + 8, ty = py + 36;
    for (int k = 0; k < 8; k++) {
        static const int8_t D[8][2] = { {-1,-1},{0,-1},{1,-1},{-1,0},{1,0},{-1,1},{0,1},{1,1} };
        gk_text(fb, tx + D[k][0] * 3, ty + D[k][1] * 3, "RACE", sc, COL_INK);
        gk_text(fb, tx + 6 + D[k][0] * 3, ty + 6 + D[k][1] * 3, "RACE", sc, COL_INK);
    }
    gk_text(fb, tx + 6, ty + 6, "RACE", sc, c565(0x7A1A0E));
    gk_text(fb, tx + 3, ty + 3, "RACE", sc, c565(0xA8240F));
    text_bands(fb, tx, ty, "RACE", sc, band);
    for (int i = 0; i < 3; i++)                                   /* sola uzanan hız çizgileri */
        gk_rect(fb, tx - 14 - (2 - i) * 6 - 12, ty + 12 + i * 20, 12 + (2 - i) * 6, 6, i == 1 ? COL_ORANGE : COL_GOLD);

    char b[32];
    snprintf(b, sizeof b, "BEST %lu", (unsigned long)s_best);
    text_oc(fb, GK_W / 2, py + 128, b, 3, COL_GOLD);
    text_oc(fb, GK_W / 2, py + 168, "TILT OR DRAG TO STEER", 2, c565(0xC9CED8));
    s_blink_y = py + 206; s_blink_sc = 3; s_blink_txt = "TAP TO START";
    if (s_blink_on) text_oc(fb, GK_W / 2, s_blink_y, s_blink_txt, 3, COL_WHITE);
    draw_checker(fb, px + 9, py + ph - 9 - 12, pw - 18, 6, 2);
}

static void draw_over_panel(gk_fb_t* fb)
{
    const int px = 36, py = 96, pw = GK_W - 72, ph = 262;
    draw_panel(fb, px, py, pw, ph, c565(0xE53935));
    static const uint16_t band[7] = { c565(0xFFD0C8), c565(0xFF9C8C), c565(0xFF6E5A), c565(0xF2483A),
                                      c565(0xE0302A), c565(0xC21E1E), c565(0x9E1414) };
    const int sc = 5, tw = gk_text_width("GAME OVER", sc), tx = GK_W / 2 - tw / 2, ty = py + 22;
    text_o(fb, tx, ty, "GAME OVER", sc, COL_INK);
    text_bands(fb, tx, ty, "GAME OVER", sc, band);
    char b[32];
    text_oc(fb, GK_W / 2, py + 78, "SCORE", 2, c565(0xC9CED8));
    snprintf(b, sizeof b, "%lu", (unsigned long)s_scoref);
    text_oc(fb, GK_W / 2, py + 98, b, 5, COL_WHITE);
    if (s_new_best) text_oc(fb, GK_W / 2, py + 148, "NEW BEST!", 3, COL_GOLD);
    else {
        snprintf(b, sizeof b, "BEST %lu", (unsigned long)s_best);
        text_oc(fb, GK_W / 2, py + 148, b, 3, COL_GOLD);
    }
    s_blink_y = py + 202; s_blink_sc = 3; s_blink_txt = "TAP TO RETRY";
    if (s_blink_on) text_oc(fb, GK_W / 2, s_blink_y, s_blink_txt, 3, COL_WHITE);
}

static void draw_pause_panel(gk_fb_t* fb)
{
    const int px = 50, py = 150, pw = GK_W - 100, ph = 150;
    draw_panel(fb, px, py, pw, ph, COL_CYAN);
    text_oc(fb, GK_W / 2, py + 30, "PAUSED", 6, COL_WHITE);
    s_blink_y = py + 96; s_blink_sc = 3; s_blink_txt = "TAP TO RESUME";
    if (s_blink_on) text_oc(fb, GK_W / 2, s_blink_y, s_blink_txt, 3, COL_GOLD);
}

static void render_static(void)
{
    render_scene(0, 0, false);
    if (s_state == RG_ST_PAUSE) draw_hud(s_fb);
    if (s_state == RG_ST_READY) draw_ready_panel(s_fb);
    else if (s_state == RG_ST_OVER) draw_over_panel(s_fb);
    else if (s_state == RG_ST_PAUSE) draw_pause_panel(s_fb);
    draw_exit(s_fb);
}

/* ── Güncelleme ────────────────────────────────────────────────────────────── */
static bool overlap(int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh)
{
    return ax < bx + bw && ax + aw > bx && ay < by + bh && ay + ah > by;
}

static void crash_at(int ex, int ey, uint32_t* ev)
{
    s_state = RG_ST_CRASH;
    s_crash_ms = 0; s_shake = 12.0f;
    s_ex_x = ex; s_ex_y = ey;
    burst(ex, ey);
    *ev |= RG_EV_CRASH;
    const uint32_t sc = (uint32_t)s_scoref;
    if (sc > s_best) { s_best = sc; s_new_best = true; *ev |= RG_EV_NEWBEST; }
}

static void update_run(const rg_input_t* in, float k, uint32_t* ev)
{
    /* direksiyon: eğim → hedef x (işaret ve katsayılar 2026-12-05 kullanıcı testi) */
    if (in->release) s_rezero = true;                 /* parmak bırakılınca eğim sıfırı yeniden alınır */
    if (in->have_tilt) {
        if (s_rezero) { s_x0 = s_xf = in->tilt_x; s_rezero = false; }
        s_xf += (in->tilt_x - s_xf) * 0.45f;
    }
    float d = s_xf - s_x0;                            /* gk_tilt x: ekranda sağa + */
    if (d > STEER_DEAD_G) d -= STEER_DEAD_G; else if (d < -STEER_DEAD_G) d += STEER_DEAD_G; else d = 0;
    float steer = d / (STEER_FULL_G - STEER_DEAD_G);
    if (steer > 1) steer = 1;
    if (steer < -1) steer = -1;
    const float min_x = ROAD_X + 4, max_x = ROAD_X + ROAD_W - PL_W - 4;
    float target = (min_x + max_x) / 2.0f + steer * (max_x - min_x) / 2.0f;
    const bool touch = in->down && !s_press_exit;
    if (touch) {                                      /* parmak basılıyken parmağı izle */
        target = (float)in->x - PL_W / 2.0f;
        if (target < min_x) target = min_x;
        if (target > max_x) target = max_x;
    }
    s_px += (target - s_px) * (touch ? 0.6f : 0.35f);
    if (fabsf(target - s_px) < 0.6f) s_px = target;

    /* yol */
    const float dist = s_speed * k;
    s_scroll_frac += dist;
    const int whole = (int)s_scroll_frac;
    s_scroll += whole; s_scroll_frac -= (float)whole;

    /* rakip üretimi (aralık eski sürümden: 900 / (3·hız) + 0..19 kare) */
    if ((s_spawn_cd -= k) <= 0) {
        spawn_enemy();
        s_spawn_cd = 900.0f / (s_speed * 3.0f) + (float)rnd(20);
    }
    if ((s_coin_cd -= k) <= 0) {
        spawn_coins();
        s_coin_cd = 110.0f + (float)rnd(120);
    }

    const int pl = (int)s_px + 9, pt = PLAYER_Y + 6, pw = PL_W - 18, ph = PL_H - 12;
    for (int i = 0; i < N_ENEMY; i++) {
        enemy_t* e = &s_en[i];
        if (!e->on) continue;
        e->y += s_speed * 0.75f * k;                  /* rakipler bizden yavaş: ekranda aşağı akar */
        if (e->y > GK_H + 8) { e->on = false; s_scoref += 10; continue; }
        const enemy_type_t* t = &k_etype[e->type];
        const int ew = spr_w(t->spr), eh = spr_h(t->spr);
        const int ex = e->x + t->inset_x, ey = (int)e->y + t->inset_y;
        if (overlap(pl, pt, pw, ph, ex, ey, ew - 2 * t->inset_x, eh - 2 * t->inset_y)) {
            const int cx = ((pl + pw / 2) + (ex + (ew - 2 * t->inset_x) / 2)) / 2;
            const int cy = (pt > ey ? pt : ey) + 6;
            crash_at(cx, cy, ev);
            return;
        }
    }
    for (int i = 0; i < N_COIN; i++) {
        coin_t* c = &s_coin[i];
        if (!c->on) continue;
        c->y += dist;
        if (c->y > GK_H) { c->on = false; continue; }
        if (overlap(pl, pt, pw, ph, c->x, (int)c->y, 8 * U, 8 * U)) {
            c->on = false; s_scoref += 50;
            add_popup(c->x + 12, (int)c->y - 10);
        }
    }
    for (int i = 0; i < N_POP; i++)
        if (s_pop[i].on) { s_pop[i].y -= 1.6f * k; if (--s_pop[i].ttl <= 0) s_pop[i].on = false; }

    s_scoref += k;
    s_speed += SPEED_RAMP * k;
    if (s_speed > SPEED_MAX) s_speed = SPEED_MAX;
}

static void update_crash(float k, uint32_t dt_ms)
{
    s_crash_ms += dt_ms;
    s_shake *= powf(0.84f, k);
    s_speed *= powf(0.80f, k);                        /* yol hızla durur */
    const float dist = s_speed * k;
    s_scroll_frac += dist;
    const int whole = (int)s_scroll_frac;
    s_scroll += whole; s_scroll_frac -= (float)whole;
    for (int i = 0; i < N_PART; i++) {
        part_t* p = &s_part[i];
        if (p->ttl <= 0) continue;
        p->x += p->vx * k; p->y += p->vy * k;
        p->vx *= 0.9f; p->vy *= 0.9f;
        p->ttl--;
    }
    for (int i = 0; i < N_POP; i++)
        if (s_pop[i].on) { s_pop[i].y -= 1.6f * k; if (--s_pop[i].ttl <= 0) s_pop[i].on = false; }
}

/* ── Arayüz ────────────────────────────────────────────────────────────────── */
static bool mk(int id, const char* const* rows, int n, const char* keys, const uint32_t* pal)
{
    uint16_t c[16];
    const int np = (int)strlen(keys);
    for (int i = 0; i < np && i < 16; i++) c[i] = c565(pal[i]);
    return gk_sprite_make(&s_spr[id], rows, n, keys, c);
}

bool rg_init(gk_fb_t* fb, uint32_t best)
{
    s_fb = fb;
    s_best = best;
    memset(s_spr, 0, sizeof s_spr);
    if (!s_ring) s_ring = (uint16_t*)heap_caps_aligned_alloc(64, (size_t)GK_W * RING_H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ring) return false;
    bool ok = true;
    ok &= mk(S_PLAYER,  SPR_PLAYER, NROWS(SPR_PLAYER), KEYS_PLAYER, PAL_PLAYER);
    ok &= mk(S_SEDAN_B, SPR_SEDAN,  NROWS(SPR_SEDAN),  KEYS_SEDAN,  PAL_SEDAN_BLUE);
    ok &= mk(S_SEDAN_W, SPR_SEDAN,  NROWS(SPR_SEDAN),  KEYS_SEDAN,  PAL_SEDAN_WHITE);
    ok &= mk(S_SEDAN_G, SPR_SEDAN,  NROWS(SPR_SEDAN),  KEYS_SEDAN,  PAL_SEDAN_GREEN);
    ok &= mk(S_TAXI,    SPR_TAXI,   NROWS(SPR_TAXI),   KEYS_SEDAN,  PAL_TAXI);
    ok &= mk(S_TRUCK,   SPR_TRUCK,  NROWS(SPR_TRUCK),  KEYS_TRUCK,  PAL_TRUCK);
    ok &= mk(S_BIKE,    SPR_BIKE,   NROWS(SPR_BIKE),   KEYS_BIKE,   PAL_BIKE);
    ok &= mk(S_COIN0,   SPR_COIN0,  NROWS(SPR_COIN0),  KEYS_COIN,   PAL_COIN);
    ok &= mk(S_COIN1,   SPR_COIN1,  NROWS(SPR_COIN1),  KEYS_COIN,   PAL_COIN);
    ok &= mk(S_COIN2,   SPR_COIN2,  NROWS(SPR_COIN2),  KEYS_COIN,   PAL_COIN);
    ok &= mk(S_TREE,    SPR_TREE,   NROWS(SPR_TREE),   KEYS_TREE,   PAL_TREE);
    ok &= mk(S_TREE_D,  SPR_TREE,   NROWS(SPR_TREE),   KEYS_TREE,   PAL_TREE_D);
    ok &= mk(S_TREE_A,  SPR_TREE,   NROWS(SPR_TREE),   KEYS_TREE,   PAL_TREE_A);
    ok &= mk(S_BUSH,    SPR_BUSH,   NROWS(SPR_BUSH),   KEYS_TREE,   PAL_TREE);
    ok &= mk(S_ROCK,    SPR_ROCK,   NROWS(SPR_ROCK),   KEYS_ROCK,   PAL_ROCK);
    if (!ok) { rg_free(); return false; }
    s_ready = true;

    s_scroll = 0; s_scroll_frac = 0;
    s_gen_top = fdiv(GK_H + GEN_MARGIN, CHUNK) + 1;
    game_start();                                     /* nesneleri sıfırla, oyuncu ortada */
    s_state = RG_ST_READY;
    s_blink_on = true; s_blink_ms = 0;
    render_static();
    gk_dirty_all(fb);
    s_redraw = false;
    return true;
}

void rg_free(void)
{
    for (int i = 0; i < S_COUNT; i++) gk_sprite_free(&s_spr[i]);
    if (s_ring) { heap_caps_free(s_ring); s_ring = NULL; }
    s_ready = false;
    s_fb = NULL;
}

void rg_pause(void)
{
    if (s_state == RG_ST_RUN || s_state == RG_ST_CRASH) {
        /* çarpma animasyonundaysa doğrudan "oyun bitti"ye geç (rekor zaten çarpmada işlendi) */
        s_state = s_state == RG_ST_RUN ? RG_ST_PAUSE : RG_ST_OVER;
        s_redraw = true;                              /* ekran kapalı olabilir: çizim bir sonraki turda */
    }
    s_blink_on = true; s_blink_ms = 0;
}

rg_state_t rg_state(void)     { return s_state; }
bool       rg_wants_tilt(void){ return s_state == RG_ST_RUN; }
bool       rg_animating(void) { return s_state == RG_ST_RUN || s_state == RG_ST_CRASH; }
uint32_t   rg_best(void)      { return s_best; }

uint32_t rg_tick(const rg_input_t* in, uint32_t dt_ms)
{
    if (!s_ready || !s_fb || !s_fb->px) return 0;
    uint32_t ev = 0;
    float k = (float)dt_ms / 33.333f;
    if (k < 0.25f) k = 0.25f;
    if (k > 3.0f) k = 3.0f;
    s_frame++;

    if (in->press) {
        const int dx = in->p0.x - EXIT_CX, dy = in->p0.y - EXIT_CY;
        s_press_exit = dx * dx + dy * dy <= EXIT_HIT * EXIT_HIT;
    }
    const bool exit_tap = in->tap && s_press_exit;

    switch (s_state) {
    case RG_ST_READY:
    case RG_ST_OVER:
    case RG_ST_PAUSE: {
        if (exit_tap) { ev |= RG_EV_EXIT; break; }
        if (in->tap) {
            if (s_state == RG_ST_PAUSE) { s_state = RG_ST_RUN; s_rezero = true; }
            else game_start();
            break;                                    /* ilk yarış karesi bir sonraki turda */
        }
        s_blink_ms += dt_ms;
        bool blink = false;
        if (s_blink_ms >= 500) { s_blink_ms = 0; s_blink_on = !s_blink_on; blink = true; }
        if (s_redraw) {
            s_blink_on = true; s_blink_ms = 0;
            render_static();
            gk_dirty_all(s_fb);
            s_redraw = false;
            ev |= RG_EV_FRAME;
        } else if (blink) {
            render_static();
            const int w = gk_text_width(s_blink_txt, s_blink_sc) + 8 * s_blink_sc;
            gk_dirty(s_fb, GK_W / 2 - w / 2, s_blink_y - 2 * s_blink_sc, w, 11 * s_blink_sc);
        }
        break;
    }
    case RG_ST_RUN:
        if (exit_tap) { ev |= RG_EV_EXIT; break; }
        update_run(in, k, &ev);
        render_scene(0, 0, true);
        draw_hud(s_fb);
        draw_exit(s_fb);
        if (s_state == RG_ST_CRASH) flash(s_fb, 1);  /* çarpma karesi: %50 beyaz parlama */
        ev |= RG_EV_FRAME | RG_EV_PRESENT;           /* kabuk gk_present ile gösterir (doğrudan aktarım) */
        break;
    case RG_ST_CRASH: {
        update_crash(k, dt_ms);
        const int a = (int)(s_shake + 0.5f);
        const int dx = a > 0 ? rnd(2 * a + 1) - a : 0, dy = a > 0 ? rnd(2 * a + 1) - a : 0;
        render_scene(dx, dy, true);
        draw_hud(s_fb);
        draw_exit(s_fb);
        const int t = (int)(s_crash_ms / 33);
        if (t <= 1) flash(s_fb, 2);                  /* ikinci kare: %25 parlama, sonra yok */
        ev |= RG_EV_FRAME | RG_EV_PRESENT;
        if (s_crash_ms >= CRASH_MS) { s_state = RG_ST_OVER; s_redraw = true; s_shake = 0; }
        break;
    }
    }
    return ev;
}
