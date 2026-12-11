/**
 * @file platform_app.cpp
 * @brief Nar Quest (2026-12-06): özgün, yandan kayan platform oyunu. Kahraman "Nar": küçük, yuvarlak bir nar (kırmızı
 *        gövde, altın taç biçimli çanak, iki nokta göz, minik bacaklar). Nar tanesi (yakut tohum) toplanır, bölüm
 *        sonundaki taş kemerli portala ulaşılır. Düşmanlar: huysuz böcek (üstüne basılır), dikenli kirpi (basılamaz),
 *        vızıldayan arı (sinüs yolunda uçar, üstüne basılır). Karakterler, karolar, bölümler, adlar bu depoda özgün
 *        olarak çizildi / tasarlandı; herhangi bir ticari oyunun karakteri, düzeni ya da görseli kullanılmadı.
 *
 * Kontroller (dokunmatik tek nokta, CST820: "koş" ve "zıpla" aynı anda basılamaz):
 *   - Bileği sağa / sola eğ = koş (analog; ölü bölge + yumuşatma, race_app gibi). Eğim sıfırı her bölüm girişinde
 *     ve duraklatmadan dönüşte o anki duruşa ayarlanır.
 *   - Ekranın herhangi bir yerine dokun = zıpla; basılı tutma süresi yüksekliği belirler (erken bırakınca kesilir).
 *   - Üst tuş kısa basış = duraklat / devam; duraklatma ekranında Resume / Quit. Üstte ortadaki "II" alanı da duraklatır.
 *   - Alt tuş: genel çıkış (app_manager).
 *
 * Oyun hissi — kaynaklar:
 *   [1] Kyle Pittman, "Math for Game Programmers: Building a Better Jump", GDC 2016.
 *       https://gdcvault.com/play/1023559/Math-for-Game-Programmers-Building (oturum sayfası doğrulandı; formüller
 *       slaytlardan: g = 2h / t_h², v0 = 2h / t_h — sayfada formül yok, slayt metni burada doğrulanamadı, "doğrulanacak").
 *       Kullanım: istenen yükseklik (JUMP_H) ve tepeye varış süresinden (JUMP_T) yerçekimi ve ilk hız türetilir; düşerken
 *       daha ağır yerçekimi (G_FALL_K); erken bırakmada yerçekimi ağırlaşır + yukarı hız kesilir (değişken yükseklik);
 *       konum güncellemesi sabit ivmede kesin parabol veren hız-Verlet biçiminde (y += v·dt + ½·g·dt²).
 *   [2] Maddy Thorson, "Celeste & Forgiveness", 2020. https://maddymakesgames.com/articles/celeste_and_forgiveness/
 *       (doğrulandı): coyote time (kenardan düştükten kısa süre sonra da zıplanabilir), jump buffering (yere değmeden
 *       kısa süre önce basılan zıplama inişte uygulanır), tepe noktasında yarım yerçekimi (tuş basılıyken), baş köşe
 *       düzeltmesi (kafa karo köşesine birkaç piksel değince yana kaydırılır). Makalede süre sayısı YOK ("a short time");
 *       buradaki 90 ms / 100 ms ve 8 px oyun topluluğunda yaygın değerlerdir, kaynağı yok: "oyun testinde ayarlanacak".
 *   Diğer tüm katsayılar (koşu hızı, ivmeler, eğim eşikleri) tasarım tercihidir: "oyun testinde ayarlanacak".
 *
 * Döngü: lv_timer (TICK_MS) içinde sabit adımlı mantık (30 Hz, birikimli; en çok MAX_STEPS adım yakalanır), çizim
 * mantıktan ayrı. Her karede tüm ekran yeniden kurulur (kayan dünya): gökyüzü satır dolgusu, parallax bulut (1/4) ve
 * tepe (1/2) şeritleri (PSRAM, periyot 512, satır kopyası), karolar (önceden 4× ölçeklenmiş, saydamsız karolar satır
 * memcpy), karakterler (pişmiş, anahtar renk saydam). Kare kurma süresi esp_timer ile ölçülür, 5 sn'de bir loglanır.
 *
 * Güç (docs/guc-kurallari.md §2): yeni görev yok; ekran kapalıyken LVGL çalışmaz, zamanlayıcı da çalışmaz. Menü,
 * duraklatma ve oyun bitti ekranları durağandır: bir kez çizilir ve zamanlayıcı DURDURULUR (ekran normal süresinde
 * kararır). gk_keepalive() yalnız oynanırken (giriş / koşu / ölüm / bölüm sonu) çağrılır. IMU (I²C) karede en çok bir
 * kez okunur ve yalnız oynanırken. Ekran açılınca uzun boşluk görülürse oyun kendiliğinden duraklar.
 *
 * Bellek: kare tamponu 412 KB (game_kit, PSRAM), arka plan şeritleri ~368 KB (PSRAM; uygulama arka plana geçince
 * bırakılır, gerekince yeniden üretilir), pişmiş karo / karakterler ~60 KB (PSRAM), bölüm haritası ≤ 2 KB (PSRAM).
 * Bölümler flash'ta sabit karakter dizileri. İç RAM: yalnız birkaç yüz baytlık durum.
 */
#include "game_kit.h"
#include "game_kit_tiles.h"
#include "game_icons.h"
#include "../../core/app_manager.h"
#include "../../services/ui_service.h"

#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static const char* TAG = "NarQuest";

/* ── Ölçüler ─────────────────────────────────────────────────────────────────── */
#define TS        32                      /* karo (8×8 sanat × 4) */
#define SC        4                       /* dünya sanatı ölçeği */
#define ROWS      15
#define WORLD_Y0  (GK_H - ROWS * TS)      /* 22: dünyanın ekrandaki üst kenarı (üstü gökyüzü) */
#define TICK_MS   30                      /* zamanlayıcı yoklaması; mantık STEP_US ile ilerler */
#define STEP_US   33333                   /* 30 Hz sabit mantık adımı */
#define DT        (1.0f / 30.0f)
#define MAX_STEPS 3
#define AWAY_US   400000                  /* bu kadar kare gelmediyse (ekran kapandı vb.) oyun duraklar */
#define CAM_L     170                     /* kamera ölü bölgesi: oyuncu merkezi ekranda [CAM_L, CAM_R] */
#define CAM_R     240

/* ── Zıplama ve koşu (bkz. dosya başı [1] [2]; sayılar "oyun testinde ayarlanacak") ────────────────────── */
#define JUMP_H     104.0f                 /* tam basılı zıplama yüksekliği, px (3,25 karo) */
#define JUMP_T     0.38f                  /* tepeye varış, s */
#define G_UP       (2.0f * JUMP_H / (JUMP_T * JUMP_T))   /* [1] g = 2h/t² ≈ 1440 px/s² */
#define V_JUMP     (2.0f * JUMP_H / JUMP_T)              /* [1] v0 = 2h/t ≈ 547 px/s */
#define G_FALL     (G_UP * 1.7f)          /* [1] düşerken / erken bırakınca ağır yerçekimi */
#define V_CUT      (V_JUMP * 0.45f)       /* erken bırakmada yukarı hız tavanı */
#define APEX_VY    60.0f                  /* [2] |vy| bunun altındayken (tuş basılı) yarım yerçekimi */
#define V_FALL_MAX 690.0f                 /* 23 px/adım < 32 px karo: tünelleme yok */
#define V_BOUNCE   (V_JUMP * 0.75f)       /* düşmana basınca sekme */
#define COYOTE_S   0.09f                  /* [2] */
#define BUFFER_S   0.10f                  /* [2] */
#define CORNER_PX  8                      /* [2] baş köşe düzeltmesi */
#define RUN_V      190.0f                 /* px/s */
#define ACC_GROUND 1100.0f
#define ACC_AIR    700.0f
#define STEER_DEAD 0.06f                  /* g; race_app 0.03 — burada duruş için biraz geniş */
#define STEER_FULL 0.30f                  /* g; bu eğimde tam hız */

/* Oyuncu çarpışma kutusu (sanat 9×10 → 36×40; taç hariç) */
#define PW 22
#define PH 32
#define P_OX (-7)
#define P_OY (-8)

/* ── Karolar ─────────────────────────────────────────────────────────────────── */
enum { T_EMPTY = 0, T_TOP, T_DIRT, T_STONE, T_PLAT, T_SPIKE, T_SEED, T_GRASS, T_FLOWER, T_COUNT };
static inline bool t_solid(uint8_t t)  { return t == T_TOP || t == T_DIRT || t == T_STONE; }
static inline bool t_opaque(uint8_t t) { return t == T_TOP || t == T_DIRT || t == T_STONE; }

/* ── Bölümler (flash) ────────────────────────────────────────────────────────── *
 * '#' zemin (üstü boşsa çimenli), 'B' taş blok, '=' tek yönlü platform (alttan geçilir), '^' diken, 'o' nar tanesi,
 * ',' çimen, '*' çiçek (süs), 'P' başlangıç, 'E' böcek, 'H' kirpi, 'Z' arı, 'F' portal (sol alt hücresi; 2×3 karo).
 * Diziler karalama üreteciyle yazıldı, sonra elle gözden geçirildi. */
static const char* const LV1[ROWS] = {
    "................................................................................................",
    "................................................................................................",
    "................................................................................................",
    "................................................................................................",
    "................................................................................................",
    "................................................................................................",
    "................................................................................................",
    ".....................................oo...............................ooo.......................",
    "...........................oooo..........................oooooo...Z...BBB.......................",
    ".............ooo.....oooo..====.......B..........................................oooo...........",
    "......oooo...........................BB....................==...................................",
    ".,P.,*...*.,..B.,.E*.....,....,*.E,.BBB.....B*,E....^..,......*.,...,....*,..H.,......*,..F..,*.",
    "######################..#################..###############....####################..############",
    "######################..#################..###############....####################..############",
    "######################..#################..###############....####################..############",
};
static const char* const LV2[ROWS] = {
    "................................................................................................................",
    "................................................................................................................",
    "................................................................................................................",
    "................................................................................................................",
    "................................................................................................................",
    "................................................................................................................",
    "................................................................................................................",
    "..................................ooooo.......Z.....oooooooo.................Z...................Z..............",
    "................oooooo....ooo.....=====..............................................oooo.......................",
    ".................,.E*,......................ooooo....,E.B*H....ooo..........ooo.......,E........===.............",
    ".....ooooo......######...............E..............########...===..BB...............####.*.....................",
    ".,P.,.*.,.E.*^^.######.......,.E.,#####*,*.,......,.########,.*....,BB...E.,...*,B.H.########,......,.E*,.F..*,.",
    "##########################...################...###############...##########...#################...#############",
    "##########################...################...###############...##########...#################...#############",
    "##########################...################...###############...##########...#################...#############",
};
static const char* const LV3[ROWS] = {
    "................................................................................................................................",
    "................................................................................................................................",
    "................................................................................................................................",
    "................................................................................................................................",
    "................................................................................................................................",
    "............................................................Z...................................................................",
    ".....................................................................Z.........Z..............Z.................................",
    ".........................Z...........................Z....ooooo........................ooo......................................",
    "..................oooo..oooo.............oo.......................oooo......................oooo................................",
    "............ooo....,E*...................==.........ooo....,..*...............ooo.......E...............ooo.....................",
    ".....oooo.........####...==.........^^....................#####....==................E*###...==.................................",
    ".,P*,..,.E*.....,*####........,.######*,....,E*^^.......,*#####,.*....,..^*E,......,######,......,^^,E*....*,.E,B.*H,.B.F...*,..",
    "############...#########....############....########...###########....########...###########....########...#####################",
    "############...#########....############....########...###########....########...###########....########...#####################",
    "############...#########....############....########...###########....########...###########....########...#####################",
};

typedef struct { const char* name; int w; const char* const* rows; } level_def_t;
static const level_def_t LEVELS[] = {
    {"SUNNY ORCHARD", 96,  LV1},
    {"SUNSET HILLS",  112, LV2},
    {"MOONLIT GROVE", 128, LV3},
};
#define N_LEVELS ((int)(sizeof LEVELS / sizeof LEVELS[0]))

/* ── Temalar (bölüm başına renk; koyu gökler AMOLED'de ucuz) ─────────────────── */
typedef struct {
    uint32_t sky_top, sky_bot, far, far_rim, near, near_rim, cloud, cloud_sh;
    uint32_t grass, grass_d, dirt, dirt_d, speck;
    uint8_t  kind;   /* 0 gündüz, 1 gün batımı, 2 gece */
} theme_t;
static const theme_t THEMES[] = {
    {0x2E64B8, 0x9ED8F5, 0x5DAE7A, 0x7CC994, 0x2F8050, 0x4AA065, 0xF4FAFF, 0xC6DDF0,
     0x5CC84A, 0x3A9A36, 0x9A6038, 0x7A4628, 0xB88A5C, 0},
    {0x2B1A52, 0xF7A35C, 0x9A4E78, 0xC06A8E, 0x5E2E5E, 0x7E4278, 0xFFC6A0, 0xE89080,
     0x7AB648, 0x4E8A34, 0x8A5040, 0x6A3A30, 0xA87060, 1},
    {0x04061A, 0x1C2A5E, 0x1E3A56, 0x2C5272, 0x0F2238, 0x1A3550, 0x3A4A7A, 0x2A3866,
     0x3E8A5A, 0x2A6040, 0x5A4058, 0x42304A, 0x7A6080, 2},
};

static inline uint16_t C(uint32_t rgb) { return gk_rgb((uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb); }

/* ── Piksel sanatı (özgün; '.' saydam) ───────────────────────────────────────── */
/* Nar: 9×10, sağa bakar. Satır 9 bacaklar, poza göre değişir. */
#define NAR_BODY \
    "..y.y.y..", \
    "..yYYYy..", \
    ".RRRRRRR.", \
    "RrpprrrrR", \
    "RpwrkrkrR", \
    "RprrkrkrR", \
    "RrrrrrrdR", \
    ".RrrrrdR.", \
    "..RRRRR.."
static const char* const NAR_IDLE[] = { NAR_BODY, "..k...k.." };
static const char* const NAR_RUN1[] = { NAR_BODY, ".k....k.." };
static const char* const NAR_RUN2[] = { NAR_BODY, "...k.k..." };
static const char* const NAR_JUMP[] = { NAR_BODY, ".k.....k." };
static const char* const NAR_DEAD[] = {
    "..y.y.y..", "..yYYYy..", ".RRRRRRR.", "RrpprrrrR", "RpwrrrrrR",
    "RprkkrkkR", "RrrrrrrdR", ".RrrrrdR.", "..RRRRR..", ".k.....k.",
};
static const char     NAR_KEYS[] = "yYRrdpwk";
static const uint32_t NAR_COLS[] = {0xFFC83D, 0xC88A12, 0x8E1030, 0xE8344E, 0xB81E3C, 0xFF8FA0, 0xFFFFFF, 0x1A0A10};

/* Böcek: 8×7, sola bakar */
static const char* const BEETLE1[] = {
    "....bbb.", "..bbbBBb", ".kkbbbBb", "hwkbbbbb", "hhhbbbbb", ".hhbbbb.", ".k.k..k.",
};
static const char* const BEETLE2[] = {
    "....bbb.", "..bbbBBb", ".kkbbbBb", "hwkbbbbb", "hhhbbbbb", ".hhbbbb.", "..k.k.k.",
};
static const char* const BEETLE_FLAT[] = { "..bBBb..", "hwbbbbbb", ".k.k.k.." };
static const char     BEETLE_KEYS[] = "bBhwk";
static const uint32_t BEETLE_COLS[] = {0x7A3FB0, 0xC08AF0, 0x3A2250, 0xFFFFFF, 0x120818};

/* Kirpi: 9×7, sola bakar */
static const char* const HOG1[] = {
    "...s.s.s.", "..sSsSsSs", ".sSsSsSsS", "hkhSsSsSs", "khhhSsSsS", ".hhhhhhh.", "..k...k..",
};
static const char* const HOG2[] = {
    "...s.s.s.", "..sSsSsSs", ".sSsSsSsS", "hkhSsSsSs", "khhhSsSsS", ".hhhhhhh.", "...k...k.",
};
static const char     HOG_KEYS[] = "sShk";
static const uint32_t HOG_COLS[] = {0xE8D8B8, 0x6A4A2A, 0xE8B890, 0x1A0A10};

/* Arı: 8×6, sola bakar */
static const char* const BEE1[] = { "...ww...", "..wWWw..", ".yykyky.", "yeykykyS", ".yykyky.", "........" };
static const char* const BEE2[] = { "........", ".wwWWww.", ".yykyky.", "yeykykyS", ".yykyky.", "........" };
static const char     BEE_KEYS[] = "wWykeS";
static const uint32_t BEE_COLS[] = {0xE8F6FF, 0xA8D8F0, 0xFFD23F, 0x2A1A08, 0x000000, 0x5A3A10};

/* Nar tanesi (yakut tohum): 8×8, iki kare (parıltı) */
static const char* const SEED_A[] = {
    "........", "...rr...", "..rwrr..", ".rwrrRr.", ".rrrRRr.", "..rRRr..", "...rr...", "........",
};
static const char* const SEED_B[] = {
    "........", "...pp...", "..pwpr..", ".pwprRr.", ".rprRRr.", "..rRRr..", "...rr...", "........",
};
static const char     SEED_KEYS[] = "rRwp";
static const uint32_t SEED_COLS[] = {0xFF3355, 0xA0102A, 0xFFFFFF, 0xFF8FA8};

/* Kalp (HUD): 7×6 */
static const char* const HEART[] = { ".rr.rr.", "rwrrrrr", "rrrrrrr", ".rrrrr.", "..rrr..", "...r..." };
static const char     HEART_KEYS[] = "rw";
static const uint32_t HEART_COLS[] = {0xFF4D6A, 0xFFFFFF};

/* Karolar: 8×8. Zemin renkleri temadan (g G d D s). */
static const char* const TILE_TOP[] = {
    "gggggggg", "gGggggGg", "GdGgGdGG", "dddddddd", "ddDdddsd", "dddddDdd", "dsdddddd", "ddddDddd",
};
static const char* const TILE_DIRT[] = {
    "ddDddddd", "ddddddsd", "dddDdddd", "dsdddddD", "dddddddd", "ddDdsddd", "dddddddd", "dddddDdd",
};
static const char     GROUND_KEYS[] = "gGdDs";
static const char* const TILE_STONE[] = {
    "lllllllm", "lmmmmmmn", "lmmmmmmn", "lmmnmmmn", "lmmmmmmn", "lmmmmnmn", "lmmmmmmn", "mnnnnnnn",
};
static const char     STONE_KEYS[] = "lmn";
static const uint32_t STONE_COLS[] = {0xB8B0C8, 0x8A82A0, 0x5A5470};
static const char* const TILE_PLAT[] = {
    "wwwwwwww", "WwwwWwww", "WWWWWWWW", ".W....W.", "........", "........", "........", "........",
};
static const char     PLAT_KEYS[] = "wW";
static const uint32_t PLAT_COLS[] = {0xE0A060, 0x8A5530};
static const char* const TILE_SPIKE[] = {
    "........", "........", "..l...l.", "..l...l.", ".lLm.lLm", ".lLm.lLm", "lLLmlLLm", "mmmmmmmm",
};
static const char     SPIKE_KEYS[] = "lLm";
static const uint32_t SPIKE_COLS[] = {0xF0F0F8, 0xA8A8B8, 0x5A5A6A};
static const char* const TILE_GRASS[] = {
    "........", "........", "........", "........", "....g...", ".g..g.g.", ".gg.gGg.", "gGg.GGgg",
};
static const char* const TILE_FLOWER[] = {
    "........", "...p....", "..pyp...", "...p....", "...g....", ".g.g....", "..gg.g..", "...gg...",
};
static const char     DECO_KEYS[] = "gGpy";

/* Portal kemeri: 16×24 (64×96 px), içi saydam; iç girdap ayrıca çizilir */
#define ARCH_MID "oLm..........mLo"
static const char* const ARCH[] = {
    "....oooooooo....", "..ooLLLLLLLLoo..", ".oLLmmmmmmmmLLo.", ".oLm........mLo.",
    ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID,
    ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID, ARCH_MID,
    "oLLm........mLLo", "oooo........oooo",
};
static const char     ARCH_KEYS[] = "oLm";
static const uint32_t ARCH_COLS[] = {0x2A2440, 0x9A90B8, 0x5E5680};
#define ARCH_IN_X 12            /* girdap: kemer içinde x 12..52, y 12..96 */
#define ARCH_IN_W 40
#define ARCH_IN_Y 12
#define ARCH_IN_H 84

#define NROWS(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ── Arka plan şeritleri ─────────────────────────────────────────────────────── */
#define BG_P   512                /* periyot (px) */
#define CL_Y0  40                 /* bulut / yıldız bandı: 1/4 hızda */
#define CL_Y1  200
#define HL_Y0  230                /* tepe bandı: 1/2 hızda */
#define HL_Y1  410                /* altı koyu taban: çukurlar karanlık görünsün */

/* ── Durum ──────────────────────────────────────────────────────────────────── */
typedef enum { ST_TITLE, ST_INTRO, ST_RUN, ST_DYING, ST_CLEAR, ST_PAUSE, ST_OVER } st_t;
static inline bool playing(st_t s) { return s == ST_INTRO || s == ST_RUN || s == ST_DYING || s == ST_CLEAR; }

typedef enum { E_NONE = 0, E_BEETLE, E_HOG, E_BEE } etype_t;
typedef struct {
    uint8_t type, state;          /* state: 0 canlı, 1 ezildi / düşüyor, 2 yok */
    int8_t  dir;                  /* -1 sola, +1 sağa */
    float   x, y, x0, y0, t, vy, dt;
} ent_t;
#define MAX_ENT 32

typedef struct { float x, y, vx, vy, life; uint16_t c; uint8_t sz; } part_t;
#define MAX_PART 48
typedef struct { float x, y, life; char s[8]; uint16_t c; } popup_t;
#define MAX_POP 4

static gk_fb_t     s_fb;
static gk_input_t  s_in;
static lv_timer_t* s_timer = NULL;
static st_t        s_state = ST_TITLE, s_pause_from = ST_RUN;
static float       s_state_t = 0;
static int64_t     s_last_us = 0, s_acc_us = 0, s_over_us = 0;
static uint32_t    s_frame = 0;

/* oyun */
static int      s_level = 0, s_lives = 3, s_theme = -1;
static uint32_t s_score = 0, s_score_lvl0 = 0, s_best = 0;
static int      s_seeds = 0, s_seeds_lvl0 = 0, s_life_at = 50;   /* s_life_at: sonraki ek can eşiği (ölünce geri alınmaz) */
static bool     s_new_best = false, s_win = false;

/* harita (PSRAM) */
static uint8_t* s_map = NULL;
static int      s_lw = 0;
static int      s_portal_c = 0, s_portal_r = 0;
EXT_RAM_BSS_ATTR static ent_t   s_ent[MAX_ENT];     /* iç RAM kıt: PSRAM (~1,3 KB) */
static int      s_nent = 0;
EXT_RAM_BSS_ATTR static part_t  s_part[MAX_PART];   /* PSRAM (~1,2 KB) */
EXT_RAM_BSS_ATTR static popup_t s_pop[MAX_POP];

/* oyuncu */
static float s_px, s_py, s_vx, s_vy, s_coyote, s_buf, s_anim;
static bool  s_ground, s_jumping, s_visible;
static int   s_face = 1;
static float s_cam = 0;

/* eğim */
static float s_tilt_f = 0, s_tilt0 = 0, s_steer = 0;

/* grafik */
static uint16_t   s_sky[GK_H];
static uint16_t*  s_cloud = NULL;      /* BG_P × (CL_Y1-CL_Y0) */
static uint16_t*  s_hill = NULL;       /* BG_P × (HL_Y1-HL_Y0) */
static uint16_t   s_hill_base = 0;
static int        s_bg_theme = -1;     /* şeritlerin üretildiği tema */
static gk_baked_t s_tile[T_COUNT], s_seed_b;
static gk_baked_t s_nar[5][2];         /* poz (idle, run1, run2, jump, dead) × yön (0 sağ, 1 sol) */
static gk_baked_t s_beetle[2][2], s_beetle_flat[2], s_hog[2][2], s_bee[2][2];
static gk_baked_t s_heart, s_arch, s_nar_big;
static int        s_tiles_theme = -1;
static bool       s_gfx_ok = false;

/* ölçüm */
static int64_t  s_perf_t0 = 0, s_perf_sum = 0, s_perf_max = 0, s_logic_sum = 0;
static uint32_t s_perf_n = 0;

/* renkler */
static uint16_t COL_WHITE, COL_SHADOW, COL_GOLD, COL_TEAL, COL_TEAL_D, COL_GRAY, COL_PINK;

/* ═══ Grafik hazırlığı ═══════════════════════════════════════════════════════ */
static void pal(uint16_t* out, const uint32_t* rgb, int n) { for (int i = 0; i < n; i++) out[i] = C(rgb[i]); }

static bool bake(gk_baked_t* b, const char* const* rows, int n, const char* keys, const uint32_t* rgb, int sc, bool flip)
{
    uint16_t p[16];
    const int nk = (int)strlen(keys);
    pal(p, rgb, nk > 16 ? 16 : nk);
    return gk_bake_art(b, rows, n, keys, p, sc, flip);
}

/* Tema bağımsız karakterler: bir kez */
static bool gfx_static_init(void)
{
    if (s_gfx_ok) return true;
    bool ok = true;
    const char* const* nar[5] = {NAR_IDLE, NAR_RUN1, NAR_RUN2, NAR_JUMP, NAR_DEAD};
    for (int p = 0; p < 5; p++)
        for (int d = 0; d < 2; d++) ok &= bake(&s_nar[p][d], nar[p], 10, NAR_KEYS, NAR_COLS, SC, d == 1);
    for (int d = 0; d < 2; d++) {
        /* sanat sola bakar: d=0 (sağa) aynalı */
        ok &= bake(&s_beetle[0][d], BEETLE1, NROWS(BEETLE1), BEETLE_KEYS, BEETLE_COLS, SC, d == 0);
        ok &= bake(&s_beetle[1][d], BEETLE2, NROWS(BEETLE2), BEETLE_KEYS, BEETLE_COLS, SC, d == 0);
        ok &= bake(&s_beetle_flat[d], BEETLE_FLAT, NROWS(BEETLE_FLAT), BEETLE_KEYS, BEETLE_COLS, SC, d == 0);
        ok &= bake(&s_hog[0][d], HOG1, NROWS(HOG1), HOG_KEYS, HOG_COLS, SC, d == 0);
        ok &= bake(&s_hog[1][d], HOG2, NROWS(HOG2), HOG_KEYS, HOG_COLS, SC, d == 0);
        ok &= bake(&s_bee[0][d], BEE1, NROWS(BEE1), BEE_KEYS, BEE_COLS, SC, d == 0);
        ok &= bake(&s_bee[1][d], BEE2, NROWS(BEE2), BEE_KEYS, BEE_COLS, SC, d == 0);
    }
    ok &= bake(&s_heart, HEART, NROWS(HEART), HEART_KEYS, HEART_COLS, 3, false);
    ok &= bake(&s_arch, ARCH, NROWS(ARCH), ARCH_KEYS, ARCH_COLS, SC, false);
    ok &= bake(&s_nar_big, NAR_JUMP, 10, NAR_KEYS, NAR_COLS, 9, false);
    ok &= bake(&s_tile[T_STONE], TILE_STONE, 8, STONE_KEYS, STONE_COLS, SC, false);
    ok &= bake(&s_tile[T_PLAT], TILE_PLAT, 8, PLAT_KEYS, PLAT_COLS, SC, false);
    ok &= bake(&s_tile[T_SPIKE], TILE_SPIKE, 8, SPIKE_KEYS, SPIKE_COLS, SC, false);
    ok &= bake(&s_tile[T_SEED], SEED_A, 8, SEED_KEYS, SEED_COLS, SC, false);
    ok &= bake(&s_seed_b, SEED_B, 8, SEED_KEYS, SEED_COLS, SC, false);
    s_gfx_ok = ok;
    return ok;
}

/* Temaya bağlı karolar (zemin, süs) */
static void gfx_theme_tiles(int th)
{
    if (s_tiles_theme == th) return;
    const theme_t* t = &THEMES[th];
    const uint32_t g[5] = {t->grass, t->grass_d, t->dirt, t->dirt_d, t->speck};
    const uint32_t deco[4] = {t->grass, t->grass_d, 0xFF7AB8, 0xFFE066};
    const int ids[4] = {T_TOP, T_DIRT, T_GRASS, T_FLOWER};
    for (int i = 0; i < 4; i++) gk_baked_free(&s_tile[ids[i]]);
    bake(&s_tile[T_TOP], TILE_TOP, 8, GROUND_KEYS, g, SC, false);
    bake(&s_tile[T_DIRT], TILE_DIRT, 8, GROUND_KEYS, g, SC, false);
    bake(&s_tile[T_GRASS], TILE_GRASS, 8, DECO_KEYS, deco, SC, false);
    bake(&s_tile[T_FLOWER], TILE_FLOWER, 8, DECO_KEYS, deco, SC, false);
    s_tiles_theme = th;
}

static uint16_t mix(uint32_t a, uint32_t b, int num, int den)
{
    const int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    const int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    return gk_rgb((uint8_t)(ar + (br - ar) * num / den), (uint8_t)(ag + (bg - ag) * num / den),
                  (uint8_t)(ab + (bb - ab) * num / den));
}

/* Periyodik mesafe (şerit sarması) */
static inline int wrapd(int d) { d %= BG_P; if (d < -BG_P / 2) d += BG_P; if (d > BG_P / 2) d -= BG_P; return d; }

static void bg_free(void)
{
    if (s_cloud) { heap_caps_free(s_cloud); s_cloud = NULL; }
    if (s_hill)  { heap_caps_free(s_hill);  s_hill = NULL; }
    s_bg_theme = -1;
}

/* Gökyüzü, bulut / yıldız ve tepe şeritleri. Piksel sanatı görünümü için 4 px bloklara nicelenir. */
static bool bg_build(int th)
{
    if (s_bg_theme == th && s_cloud && s_hill) return true;
    const theme_t* t = &THEMES[th];
    const int ch = CL_Y1 - CL_Y0, hh = HL_Y1 - HL_Y0;
    if (!s_cloud) s_cloud = (uint16_t*)heap_caps_malloc((size_t)BG_P * ch * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_hill)  s_hill  = (uint16_t*)heap_caps_malloc((size_t)BG_P * hh * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_cloud || !s_hill) { bg_free(); return false; }

    for (int y = 0; y < GK_H; y++) {
        const int yq = y & ~3;
        s_sky[y] = yq >= HL_Y1 ? C(t->sky_bot) : mix(t->sky_top, t->sky_bot, yq, HL_Y1);
    }
    /* bulut / yıldız bandı */
    static const int16_t CLOUDS[][3] = { {60, 70, 10}, {230, 120, 8}, {400, 85, 9} };   /* cx, cy, ölçek/10 */
    const uint16_t ccol = C(t->cloud), csh = C(t->cloud_sh);
    for (int y = 0; y < ch; y++) {
        uint16_t* row = s_cloud + (size_t)y * BG_P;
        const int yy = ((y + CL_Y0) & ~3) + 2;
        for (int x = 0; x < BG_P; x++) {
            const int xx = (x & ~3) + 2;
            uint16_t c = s_sky[y + CL_Y0];
            if (t->kind == 2) {   /* gece: ay (hilal gölgesi) + yıldızlar */
                const int mx = wrapd(xx - 300), my = yy - 90;
                if (mx * mx + my * my <= 24 * 24) {
                    const int sx = mx + 10, sy = my - 6;
                    c = (sx * sx + sy * sy <= 20 * 20) ? s_sky[y + CL_Y0] : C(0xF0F0D8);
                } else {
                    const uint32_t h = (uint32_t)(x >> 2) * 73856093u ^ (uint32_t)((y + CL_Y0) >> 2) * 19349663u;
                    if ((h % 97u) == 0) c = (h & 256) ? C(0xFFFFFF) : C(0xFFE8A0);
                }
            } else {
                if (t->kind == 0) {   /* gündüz: küçük güneş */
                    const int mx = wrapd(xx - 470), my = yy - 130;
                    if (mx * mx + my * my <= 18 * 18) c = C(0xFFE27A);
                }
                for (int k = 0; k < 3; k++) {
                    const int dx = wrapd(xx - CLOUDS[k][0]), dy = yy - CLOUDS[k][1], s10 = CLOUDS[k][2];
                    /* üç daire + düz taban */
                    const int r1 = 22 * s10 / 10, r2 = 16 * s10 / 10;
                    const int ox = 22 * s10 / 10;
                    const bool in = (dx * dx + (dy + 4) * (dy + 4) <= r1 * r1) ||
                                    ((dx + ox) * (dx + ox) + (dy - 6) * (dy - 6) <= r2 * r2) ||
                                    ((dx - ox) * (dx - ox) + (dy - 6) * (dy - 6) <= r2 * r2) ||
                                    (dy >= 2 && dy <= 6 + r2 && dx * dx <= (ox + r2 / 2) * (ox + r2 / 2) && dy <= 14 * s10 / 10);
                    if (in) { c = dy > 8 * s10 / 10 ? csh : ccol; break; }
                }
            }
            row[x] = c;
        }
    }
    /* tepe bandı: iki katman, üst kenarda açık şerit */
    const uint16_t far = C(t->far), far_rim = C(t->far_rim), nearc = C(t->near), near_rim = C(t->near_rim);
    const float k2 = 6.2831853f / BG_P;
    for (int x = 0; x < BG_P; x++) {
        const int xq = (x & ~3) + 2;
        int tf = (int)(292.0f + 30.0f * sinf(k2 * 2 * xq) + 16.0f * sinf(k2 * 5 * xq + 1.0f));
        int tn = (int)(352.0f + 24.0f * sinf(k2 * 3 * xq + 2.0f) + 10.0f * sinf(k2 * 7 * xq));
        tf &= ~3; tn &= ~3;
        for (int y = 0; y < hh; y++) {
            const int Y = y + HL_Y0;
            uint16_t c = s_sky[Y];
            if (t->kind == 1) {   /* gün batımı: tepelerin ardında büyük güneş */
                const int mx = wrapd(xq - 256), my = ((Y & ~3) + 2) - 300;
                if (mx * mx + my * my <= 46 * 46) c = C(0xFFD080);
            }
            if (Y >= tn)      c = Y < tn + 4 ? near_rim : nearc;
            else if (Y >= tf) c = Y < tf + 4 ? far_rim : far;
            s_hill[(size_t)y * BG_P + x] = c;
        }
    }
    s_hill_base = (uint16_t)((nearc >> 1) & 0x7BEF);
    s_bg_theme = th;
    return true;
}

/* ═══ Bölüm ═══════════════════════════════════════════════════════════════ */
static inline uint8_t tile_at(int c, int r)
{
    if (c < 0 || c >= s_lw || r < 0 || r >= ROWS) return T_EMPTY;
    return s_map[r * s_lw + c];
}
static inline int fl(float v) { return (int)floorf(v / TS); }

static void load_level(int n)
{
    const level_def_t* L = &LEVELS[n];
    s_level = n;
    if (s_map) { heap_caps_free(s_map); s_map = NULL; }
    s_lw = L->w;
    s_map = (uint8_t*)heap_caps_calloc((size_t)ROWS * s_lw, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_nent = 0;
    memset(s_part, 0, sizeof s_part);
    memset(s_pop, 0, sizeof s_pop);
    s_px = 2 * TS; s_py = 11 * TS + TS - PH;
    if (!s_map) { ESP_LOGE(TAG, "harita icin PSRAM yok"); return; }
    for (int r = 0; r < ROWS; r++) {
        const char* row = L->rows[r];
        for (int c = 0; c < s_lw; c++) {
            uint8_t t = T_EMPTY;
            switch (row[c]) {
            case '#': t = (r > 0 && L->rows[r - 1][c] == '#') ? T_DIRT : T_TOP; break;
            case 'B': t = T_STONE; break;
            case '=': t = T_PLAT; break;
            case '^': t = T_SPIKE; break;
            case 'o': t = T_SEED; break;
            case ',': t = T_GRASS; break;
            case '*': t = T_FLOWER; break;
            case 'P': s_px = c * TS + (TS - PW) / 2.0f; s_py = (r + 1) * TS - PH; break;
            case 'F': s_portal_c = c; s_portal_r = r; break;
            case 'E': case 'H': case 'Z':
                if (s_nent < MAX_ENT) {
                    ent_t* e = &s_ent[s_nent++];
                    memset(e, 0, sizeof *e);
                    e->dir = -1;
                    if (row[c] == 'E')      { e->type = E_BEETLE; e->x = c * TS + 3; e->y = (r + 1) * TS - 22; }
                    else if (row[c] == 'H') { e->type = E_HOG;    e->x = c * TS + 2; e->y = (r + 1) * TS - 20; }
                    else                    { e->type = E_BEE;    e->x = c * TS + 4; e->y = r * TS + 8; }
                    e->x0 = e->x; e->y0 = e->y;
                    e->t = (float)(c % 7);   /* arıların evresi farklı olsun */
                }
                break;
            default: break;
            }
            s_map[r * s_lw + c] = t;
        }
    }
    s_vx = s_vy = 0; s_coyote = s_buf = 0; s_anim = 0;
    s_ground = false; s_jumping = false; s_visible = true; s_face = 1;
    s_cam = 0;
    s_theme = n % (int)(sizeof THEMES / sizeof THEMES[0]);
    gfx_theme_tiles(s_theme);
}

/* ═══ Eğim ═══════════════════════════════════════════════════════════════════ */
static void tilt_read(void)
{
    float x;
    if (!gk_tilt(&x, NULL)) return;          /* I²C: karede en çok bir kez */
    s_tilt_f += (x - s_tilt_f) * 0.45f;      /* race_app ile aynı yumuşatma */
    float d = s_tilt_f - s_tilt0;
    if (d > STEER_DEAD) d -= STEER_DEAD; else if (d < -STEER_DEAD) d += STEER_DEAD; else d = 0;
    d /= (STEER_FULL - STEER_DEAD);
    s_steer = d > 1 ? 1 : (d < -1 ? -1 : d);
}
static void tilt_zero(void)
{
    float x;
    if (gk_tilt(&x, NULL)) s_tilt_f = x;
    s_tilt0 = s_tilt_f;
    s_steer = 0;
}

/* ═══ Efektler ═══════════════════════════════════════════════════════════════ */
static void burst(float x, float y, int n, uint16_t c, float sp)
{
    for (int k = 0; k < n; k++) {
        for (int i = 0; i < MAX_PART; i++) {
            part_t* p = &s_part[i];
            if (p->life > 0) continue;
            const float a = (float)(gk_rand() % 628) / 100.0f, v = sp * (0.4f + (float)(gk_rand() % 60) / 100.0f);
            p->x = x; p->y = y; p->vx = cosf(a) * v; p->vy = sinf(a) * v - sp * 0.5f;
            p->life = 0.5f + (float)(gk_rand() % 30) / 100.0f; p->c = c; p->sz = (uint8_t)(4 + (gk_rand() & 1) * 4);
            break;
        }
    }
}

static void popup(float x, float y, const char* s, uint16_t c)
{
    int best = 0;
    for (int i = 0; i < MAX_POP; i++) if (s_pop[i].life < s_pop[best].life) best = i;
    popup_t* p = &s_pop[best];
    p->x = x; p->y = y; p->life = 0.9f; p->c = c;
    snprintf(p->s, sizeof p->s, "%s", s);
}

static void fx_step(void)
{
    for (int i = 0; i < MAX_PART; i++) {
        part_t* p = &s_part[i];
        if (p->life <= 0) continue;
        p->x += p->vx * DT; p->y += p->vy * DT; p->vy += 900.0f * DT; p->life -= DT;
    }
    for (int i = 0; i < MAX_POP; i++) if (s_pop[i].life > 0) { s_pop[i].y -= 40.0f * DT; s_pop[i].life -= DT; }
}

static void add_score(uint32_t v, float x, float y)
{
    s_score += v;
    char b[8]; snprintf(b, sizeof b, "+%lu", (unsigned long)v);
    popup(x, y, b, COL_WHITE);
}

/* ═══ Oyuncu fiziği ══════════════════════════════════════════════════════════ */
static void move_x(float dx)
{
    s_px += dx;
    const int r0 = fl(s_py), r1 = fl(s_py + PH - 1);
    if (dx > 0) {
        const int c = fl(s_px + PW - 1);
        for (int r = r0; r <= r1; r++) if (t_solid(tile_at(c, r))) { s_px = (float)(c * TS - PW); s_vx = 0; break; }
    } else if (dx < 0) {
        const int c = fl(s_px);
        for (int r = r0; r <= r1; r++) if (t_solid(tile_at(c, r))) { s_px = (float)((c + 1) * TS); s_vx = 0; break; }
    }
    if (s_px < 0) { s_px = 0; s_vx = 0; }
    const float maxx = (float)(s_lw * TS - PW);
    if (s_px > maxx) { s_px = maxx; s_vx = 0; }
}

static void move_y(float dy)
{
    const float prev_bottom = s_py + PH;
    s_py += dy;
    s_ground = false;
    const int c0 = fl(s_px), c1 = fl(s_px + PW - 1);
    if (dy > 0) {
        const int r = fl(s_py + PH - 1);
        for (int c = c0; c <= c1; c++) {
            const uint8_t t = tile_at(c, r);
            if (t_solid(t) || (t == T_PLAT && prev_bottom <= r * TS + 0.5f)) {
                s_py = (float)(r * TS - PH); s_vy = 0; s_ground = true; break;
            }
        }
    } else if (dy < 0) {
        const int r = fl(s_py);
        const bool bl = t_solid(tile_at(c0, r)), br = t_solid(tile_at(c1, r));
        if (bl || br) {
            /* [2] baş köşe düzeltmesi: yalnız bir köşe takıldıysa ve taşma ≤ CORNER_PX ise yana kaydır */
            const float over_l = (float)((c0 + 1) * TS) - s_px;          /* sol karodan çıkmak için sağa */
            const float over_r = (s_px + PW) - (float)(c1 * TS);         /* sağ karodan çıkmak için sola */
            if (bl && !br && c0 != c1 && over_l <= CORNER_PX && !t_solid(tile_at(c0 + 1, r))) s_px += over_l;
            else if (br && !bl && c0 != c1 && over_r <= CORNER_PX && !t_solid(tile_at(c1 - 1, r))) s_px -= over_r;
            else { s_py = (float)((r + 1) * TS); s_vy = 0; }
        }
    }
}

static void player_die(bool pop)
{
    s_state = ST_DYING; s_state_t = 0;
    s_vx = 0;
    s_vy = pop ? -V_JUMP * 0.7f : 0;
    s_visible = pop;
    if (pop) gk_vibrate(30);
    ESP_LOGI(TAG, "can kaybi (bolum %d, kalan %d)", s_level + 1, s_lives - 1);
}

static void tiles_touch(void)
{
    const int c0 = fl(s_px + 3), c1 = fl(s_px + PW - 4), r0 = fl(s_py + 2), r1 = fl(s_py + PH - 1);
    for (int r = r0; r <= r1; r++)
        for (int c = c0; c <= c1; c++) {
            const uint8_t t = tile_at(c, r);
            if (t == T_SEED) {
                s_map[r * s_lw + c] = T_EMPTY;
                s_score += 10; s_seeds++;
                burst(c * TS + 16.0f, r * TS + 16.0f, 5, COL_PINK, 120.0f);
                if (s_seeds >= s_life_at) {   /* eşik ölümde sıfırlanmaz: aynı tohumları yeniden toplayarak can üretilemez */
                    s_life_at += 50;
                    if (s_lives < 9) { s_lives++; popup(s_px, s_py - 10, "+LIFE", COL_GOLD); }
                }
            } else if (t == T_SPIKE && s_py + PH > r * TS + 14) {
                player_die(true);
                return;
            }
        }
}

/* ═══ Düşmanlar ═════════════════════════════════════════════════════════════ */
static void ent_box(const ent_t* e, float* w, float* h)
{
    switch (e->type) {
    case E_BEETLE: *w = 26; *h = 22; break;
    case E_HOG:    *w = 28; *h = 20; break;
    default:       *w = 24; *h = 16; break;
    }
}

static void ent_step(ent_t* e)
{
    float w, h; ent_box(e, &w, &h);
    if (e->state == 1) {                         /* ezildi (böcek) ya da düşüyor (arı) */
        e->dt += DT;
        if (e->type == E_BEE) { e->vy += G_FALL * DT; e->y += e->vy * DT; if (e->y > ROWS * TS) e->state = 2; }
        else if (e->dt > 0.5f) e->state = 2;
        return;
    }
    e->t += DT;
    if (e->type == E_BEE) {
        e->x += e->dir * 40.0f * DT;
        if (e->x > e->x0 + 56) e->dir = -1;
        if (e->x < e->x0 - 56) e->dir = 1;
        e->y = e->y0 + 22.0f * sinf(e->t * 2.8f);
        return;
    }
    /* yürüyen: duvar, diken ya da kenar → dön */
    const float sp = e->type == E_BEETLE ? 42.0f : 30.0f;
    const float nx = e->x + e->dir * sp * DT;
    const int cf = fl(e->dir > 0 ? nx + w - 1 : nx);
    const int rm = fl(e->y + h * 0.5f), rb = fl(e->y + h + 1);
    const uint8_t tm = tile_at(cf, rm), tb = tile_at(cf, rb);
    if (cf < 0 || cf >= s_lw || t_solid(tm) || tm == T_SPIKE || !(t_solid(tb) || tb == T_PLAT)) e->dir = (int8_t)-e->dir;
    else e->x = nx;
}

static void ents_update(void)
{
    const float lo = s_cam - 96, hi = s_cam + GK_W + 96;
    for (int i = 0; i < s_nent; i++) {
        ent_t* e = &s_ent[i];
        if (e->state == 2) continue;
        if (e->x < lo || e->x > hi) continue;    /* görüş dışında donar */
        ent_step(e);
        if (e->state != 0 || s_state != ST_RUN) continue;
        float w, h; ent_box(e, &w, &h);
        if (s_px < e->x + w && s_px + PW > e->x && s_py < e->y + h && s_py + PH > e->y) {
            const float prev_bottom = s_py + PH - s_vy * DT;
            const bool stompable = e->type != E_HOG;
            if (stompable && s_vy > 0 && prev_bottom <= e->y + 10) {
                e->state = 1; e->dt = 0; e->vy = 0;
                s_vy = -V_BOUNCE; s_jumping = true; s_ground = false;
                add_score(e->type == E_BEE ? 150 : 100, e->x, e->y - 10);
                burst(e->x + w / 2, e->y + h / 2, 6, COL_WHITE, 140.0f);
                gk_vibrate(30);
            } else {
                player_die(true);
                return;
            }
        }
    }
}

/* ═══ Durum geçişleri ═══════════════════════════════════════════════════════ */
static void render_frame(void);
static void draw_title(void);
static void draw_pause(void);
static void draw_over(void);

static void drain_input(void)
{
    gk_input_take_press(&s_in); gk_input_take_tap(&s_in); gk_input_take_release(&s_in); gk_input_take_swipe(&s_in);
}

static void timer_run(bool on)
{
    if (!s_timer) return;
    if (on) { s_last_us = esp_timer_get_time(); s_acc_us = 0; lv_timer_resume(s_timer); }
    else lv_timer_pause(s_timer);
}

static void enter_intro(void)
{
    s_state = ST_INTRO; s_state_t = 0;
    bg_build(s_theme);
    tilt_zero();
}

static void start_game(void)
{
    s_lives = 3; s_score = 0; s_seeds = 0; s_life_at = 50; s_win = false; s_new_best = false;
    load_level(0);
    s_score_lvl0 = 0; s_seeds_lvl0 = 0;
    enter_intro();
    drain_input();
    ui_service_lock_swipe(true);   /* oyun sürerken yatay kaydırma "geri" sayılmasın */
    timer_run(true);
    ESP_LOGI(TAG, "oyun basladi");
}

static void game_over(bool win)
{
    s_state = ST_OVER; s_win = win;
    ui_service_lock_swipe(false);
    s_new_best = s_score > s_best;
    if (s_new_best) { s_best = s_score; gk_best_save("platform", s_best); }
    s_over_us = esp_timer_get_time();
    s_visible = false;
    render_frame();                /* son sahne şeritsiz (bölüm sonu yazısı olmadan), üstüne karartılmış sonuç */
    draw_over();
    timer_run(false);
    ESP_LOGI(TAG, "oyun bitti (%s) skor=%lu en iyi=%lu", win ? "kazandi" : "can bitti",
             (unsigned long)s_score, (unsigned long)s_best);
}

static void enter_pause(void)
{
    if (!playing(s_state)) return;
    s_pause_from = s_state;
    s_state = ST_PAUSE;
    ui_service_lock_swipe(false);
    draw_pause();
    timer_run(false);
}

static void resume_game(void)
{
    if (s_state != ST_PAUSE) return;
    s_state = s_pause_from;
    bg_build(s_theme);
    tilt_zero();                   /* duruş değişmiş olabilir */
    drain_input();
    ui_service_lock_swipe(true);
    render_frame();
    gk_dirty_all(&s_fb);           /* duraklatma ekranından dönüş: LVGL yolu, sonraki karelerde doğrudan aktarım */
    timer_run(true);
}

static void quit_to_title(void)
{
    if (s_score > s_best) { s_best = s_score; gk_best_save("platform", s_best); }
    s_state = ST_TITLE;
    ui_service_lock_swipe(false);
    load_level(0);
    draw_title();
    timer_run(false);
}

/* ═══ Mantık adımı (30 Hz) ═══════════════════════════════════════════════════ */
static void step_run(void)
{
    /* giriş */
    if (gk_input_take_press(&s_in)) {
        const lv_point_t p = s_in.p0;
        if (p.y < 40 && p.x > 165 && p.x < 245) { enter_pause(); return; }   /* üst ortadaki "II" */
        s_buf = BUFFER_S;                                                    /* [2] zıplama tamponu */
    }
    gk_input_take_tap(&s_in); gk_input_take_release(&s_in); gk_input_take_swipe(&s_in);
    const bool held = s_in.down;

    /* yatay: eğim → hedef hız, ivmeyle yaklaş */
    const float target = s_steer * RUN_V, acc = (s_ground ? ACC_GROUND : ACC_AIR) * DT;
    if (s_vx < target) s_vx = fminf(s_vx + acc, target); else s_vx = fmaxf(s_vx - acc, target);
    if (s_vx > 8) s_face = 1; else if (s_vx < -8) s_face = -1;
    move_x(s_vx * DT);

    /* zıplama: coyote + tampon [2], Pittman ilk hızı [1] */
    s_coyote = s_ground ? COYOTE_S : s_coyote - DT;
    if (s_buf > 0) s_buf -= DT;
    if (s_buf > 0 && s_coyote > 0) {
        s_vy = -V_JUMP; s_jumping = true; s_buf = 0; s_coyote = 0; s_ground = false;
    }
    if (s_jumping && !held && s_vy < -V_CUT) s_vy = -V_CUT;   /* değişken yükseklik: erken bırakınca kes */
    if (s_vy >= 0) s_jumping = false;
    float g = (s_vy < 0 && s_jumping && held) ? G_UP : G_FALL;
    if (held && fabsf(s_vy) < APEX_VY) g *= 0.5f;             /* [2] tepe noktasında yarım yerçekimi */
    const float dy = s_vy * DT + 0.5f * g * DT * DT;          /* [1] hız-Verlet: sabit g'de kesin parabol */
    s_vy += g * DT;
    if (s_vy > V_FALL_MAX) s_vy = V_FALL_MAX;
    move_y(dy);

    s_anim += fabsf(s_vx) * DT;
    tiles_touch();
    if (s_state != ST_RUN) return;
    ents_update();
    if (s_state != ST_RUN) return;

    /* çukur */
    if (s_py > ROWS * TS + 8) { player_die(false); return; }

    /* portal: iç girdaba değince */
    const float gx = s_portal_c * TS + ARCH_IN_X, gy = (s_portal_r - 2) * TS + ARCH_IN_Y;
    if (s_px + PW > gx + 8 && s_px < gx + ARCH_IN_W - 8 && s_py + PH > gy && s_py < gy + ARCH_IN_H) {
        s_state = ST_CLEAR; s_state_t = 0;
        s_vx = 0;
        s_score += 1000;
        popup(gx, gy - 20, "+1000", COL_GOLD);
        burst(gx + ARCH_IN_W / 2, gy + 40, 24, COL_TEAL, 220.0f);
        burst(gx + ARCH_IN_W / 2, gy + 40, 12, COL_GOLD, 180.0f);
        ESP_LOGI(TAG, "bolum %d tamam skor=%lu", s_level + 1, (unsigned long)s_score);
    }
}

static void camera_follow(void)
{
    const float cx = s_px + PW / 2.0f - s_cam;
    if (cx < CAM_L) s_cam = s_px + PW / 2.0f - CAM_L;
    if (cx > CAM_R) s_cam = s_px + PW / 2.0f - CAM_R;
    const float maxc = (float)(s_lw * TS - GK_W);
    if (s_cam > maxc) s_cam = maxc;
    if (s_cam < 0) s_cam = 0;
}

static void step(void)
{
    s_frame++;
    s_state_t += DT;
    fx_step();
    switch (s_state) {
    case ST_INTRO:
        drain_input();
        if (s_state_t > (s_level == 0 ? 2.4f : 1.6f)) { s_state = ST_RUN; s_state_t = 0; s_tilt0 = s_tilt_f; }
        break;
    case ST_RUN:
        step_run();
        break;
    case ST_DYING:
        drain_input();
        if (s_visible) { s_vy += G_UP * DT; s_py += s_vy * DT; }
        if (s_state_t > (s_visible ? 1.4f : 0.9f)) {
            s_lives--;
            if (s_lives <= 0) { game_over(false); return; }
            s_score = s_score_lvl0; s_seeds = s_seeds_lvl0;
            load_level(s_level);
            enter_intro();
        }
        break;
    case ST_CLEAR:
        drain_input();
        if (s_state_t > 0.3f && s_visible) {
            s_visible = false;
            burst(s_px + PW / 2.0f, s_py + PH / 2.0f, 10, COL_PINK, 160.0f);
        }
        if (s_state_t > 2.6f) {
            if (s_level + 1 >= N_LEVELS) { game_over(true); return; }
            load_level(s_level + 1);
            s_score_lvl0 = s_score; s_seeds_lvl0 = s_seeds;
            enter_intro();
        }
        break;
    default: break;
    }
    if (s_state == ST_RUN || s_state == ST_INTRO) camera_follow();
    if (s_state == ST_DYING || s_state == ST_CLEAR) ents_update();   /* dünya akmaya devam eder */
}

/* ═══ Çizim ═════════════════════════════════════════════════════════════════ */
static inline void bg_span(uint16_t* d, int y, int x0, int n, int cam)
{
    if (y >= CL_Y0 && y < CL_Y1 && s_cloud)
        gk_copy_wrap(d, s_cloud + (size_t)(y - CL_Y0) * BG_P, BG_P, cam / 4 + x0, n);
    else if (y >= HL_Y0 && y < HL_Y1 && s_hill)
        gk_copy_wrap(d, s_hill + (size_t)(y - HL_Y0) * BG_P, BG_P, cam / 2 + x0, n);
    else if (y >= HL_Y1)
        gk_fill16(d, s_hill_base, n);
    else
        gk_fill16(d, s_sky[y], n);
}

/* Arka plan + karolar, satır satır (önbellek dostu, her piksel bir kez yazılır; süs karoları üstüne). */
static void draw_world(int cam)
{
    uint16_t* fb = s_fb.px;
    const gk_baked_t* seed = (s_frame / 8) & 1 ? &s_seed_b : &s_tile[T_SEED];
    for (int y = 0; y < GK_H; y++) {
        uint16_t* row = fb + (size_t)y * GK_W;
        if (y < WORLD_Y0 || !s_map) { bg_span(row, y, 0, GK_W, cam); continue; }
        const int r = (y - WORLD_Y0) / TS, ty = (y - WORLD_Y0) % TS;
        const uint8_t* mrow = s_map + r * s_lw;
        int c = cam / TS, sx = c * TS - cam, run0 = -1;
        for (; sx < GK_W; c++, sx += TS) {
            const uint8_t t = (c >= 0 && c < s_lw) ? mrow[c] : (uint8_t)T_EMPTY;
            const int x0 = sx < 0 ? 0 : sx, x1 = sx + TS > GK_W ? GK_W : sx + TS;
            const gk_baked_t* b = t == T_SEED ? seed : &s_tile[t];
            if (t == T_EMPTY || !b->px) { if (run0 < 0) run0 = x0; continue; }
            if (run0 >= 0) { bg_span(row + run0, y, run0, x0 - run0, cam); run0 = -1; }
            const uint16_t* src = b->px + ty * TS + (x0 - sx);
            if (t_opaque(t)) {
                memcpy(row + x0, src, (size_t)(x1 - x0) * 2);
            } else {
                bg_span(row + x0, y, x0, x1 - x0, cam);
                uint16_t* d = row + x0;
                for (int i = 0; i < x1 - x0; i++) if (src[i] != GK_KEY) d[i] = src[i];
            }
        }
        if (run0 >= 0) bg_span(row + run0, y, run0, GK_W - run0, cam);
    }
}

static void draw_portal(int cam)
{
    const int x = s_portal_c * TS - cam, y = (s_portal_r - 2) * TS + WORLD_Y0;
    if (x > GK_W || x + 64 < 0) return;
    const uint16_t cols[4] = {COL_TEAL, C(0x7FF3FF), COL_TEAL_D, C(0xE4F0EE)};
    for (int j = 0; j < ARCH_IN_H; j += 4) {
        const int ph = (int)(s_frame / 2);
        gk_rect(&s_fb, x + ARCH_IN_X, y + ARCH_IN_Y + j, ARCH_IN_W / 2, 4, cols[((j >> 3) + ph) & 3]);
        gk_rect(&s_fb, x + ARCH_IN_X + ARCH_IN_W / 2, y + ARCH_IN_Y + j, ARCH_IN_W / 2, 4, cols[((j >> 3) + ph + 2) & 3]);
    }
    gk_draw_baked(&s_fb, &s_arch, x, y);
}

static void draw_ents(int cam)
{
    const int fr = (int)(s_frame / 6) & 1;
    for (int i = 0; i < s_nent; i++) {
        const ent_t* e = &s_ent[i];
        if (e->state == 2) continue;
        const int x = (int)e->x - cam, y = (int)e->y + WORLD_Y0;
        if (x < -48 || x > GK_W + 8) continue;
        const int d = e->dir > 0 ? 0 : 1;      /* [.][0] sağa, [.][1] sola */
        switch (e->type) {
        case E_BEETLE:
            if (e->state == 1) gk_draw_baked(&s_fb, &s_beetle_flat[d], x - 3, y + 22 - 12);
            else gk_draw_baked(&s_fb, &s_beetle[fr][d], x - 3, y - 6);
            break;
        case E_HOG: gk_draw_baked(&s_fb, &s_hog[fr][d], x - 4, y - 8); break;
        case E_BEE:
            if (e->state == 1) gk_draw_baked_tint(&s_fb, &s_bee[0][d], x - 4, y - 4, C(0x806020));
            else gk_draw_baked(&s_fb, &s_bee[(s_frame / 2) & 1][d], x - 4, y - 4);
            break;
        default: break;
        }
    }
}

static void draw_player(int cam)
{
    if (!s_visible) return;
    int pose = 0;
    if (s_state == ST_DYING) pose = 4;
    else if (!s_ground) pose = 3;
    else if (fabsf(s_vx) > 20) pose = 1 + ((int)(s_anim / 14.0f) & 1);
    const gk_baked_t* b = &s_nar[pose][s_face > 0 ? 0 : 1];
    gk_draw_baked(&s_fb, b, (int)s_px + P_OX - cam, (int)s_py + P_OY + WORLD_Y0);
}

static void draw_fx(int cam)
{
    for (int i = 0; i < MAX_PART; i++) {
        const part_t* p = &s_part[i];
        if (p->life <= 0) continue;
        gk_rect(&s_fb, (int)p->x - cam, (int)p->y + WORLD_Y0, p->sz, p->sz, p->c);
    }
    for (int i = 0; i < MAX_POP; i++) {
        const popup_t* p = &s_pop[i];
        if (p->life <= 0) continue;
        const int x = (int)p->x - cam, y = (int)p->y + WORLD_Y0;
        gk_text(&s_fb, x + 2, y + 2, p->s, 2, COL_SHADOW);
        gk_text(&s_fb, x, y, p->s, 2, p->c);
    }
}

static void text_sh(int x, int y, const char* s, int sc, uint16_t c)
{
    const int o = sc >= 3 ? 3 : 2;
    gk_text(&s_fb, x + o, y + o, s, sc, COL_SHADOW);
    gk_text(&s_fb, x, y, s, sc, c);
}
static void text_c(int y, const char* s, int sc, uint16_t c) { text_sh((GK_W - gk_text_width(s, sc)) / 2, y, s, sc, c); }

/* HUD: köşe eğrisinin (DISP_CORNER_R) dışında, üst bantta */
static void draw_hud(void)
{
    char b[16];
    gk_rect(&s_fb, 196, 10, 6, 18, COL_WHITE);                 /* "II" duraklat */
    gk_rect(&s_fb, 208, 10, 6, 18, COL_WHITE);
    gk_draw_baked(&s_fb, &s_heart, 62, 38);
    snprintf(b, sizeof b, "x%d", s_lives);
    text_sh(88, 38, b, 3, COL_WHITE);
    snprintf(b, sizeof b, "%06lu", (unsigned long)(s_score % 1000000));
    text_c(38, b, 3, COL_WHITE);
    snprintf(b, sizeof b, "L%d", s_level + 1);
    text_sh(348 - gk_text_width(b, 3), 38, b, 3, COL_GOLD);
}

static void banner(int y, int h) { gk_darken(&s_fb, 0, y, GK_W, h, 2); }

static void render_frame(void)
{
    if (!s_fb.px) return;
    const int cam = (int)s_cam;
    draw_world(cam);
    draw_portal(cam);
    draw_ents(cam);
    draw_player(cam);
    draw_fx(cam);
    draw_hud();
    char b[24];
    if (s_state == ST_INTRO) {
        banner(170, s_level == 0 ? 170 : 120);
        snprintf(b, sizeof b, "LEVEL %d", s_level + 1);
        text_c(186, b, 5, COL_GOLD);
        text_c(236, LEVELS[s_level].name, 3, COL_WHITE);
        if (s_level == 0) {
            text_c(282, "TILT TO RUN", 2, COL_TEAL);
            text_c(304, "TAP TO JUMP - HOLD FOR HIGHER", 2, COL_TEAL);
        }
    } else if (s_state == ST_CLEAR && s_state_t > 0.4f) {
        banner(190, 100);
        text_c(206, "LEVEL CLEAR!", 4, COL_GOLD);
        snprintf(b, sizeof b, "SEEDS %d", s_seeds - s_seeds_lvl0);
        text_c(254, b, 3, COL_WHITE);
    }
    /* 2026-12-07: burada geçersiz kılınmaz. Oyun turunda tick_cb gk_present() ile doğrudan gönderir; diğer çağıranlar
     * (game_over → draw_over, resume_game) kendisi gk_dirty_all() çağırır. */
}

/* ── Durağan ekranlar (bir kez çizilir, zamanlayıcı durur) ─────────────────── */
static void btn(int y, const char* s, uint16_t bg, uint16_t fg)
{
    const int x = 95, w = 220, h = 80;
    gk_rect(&s_fb, x + 4, y, w - 8, h, bg);                    /* köşeleri kesik dikdörtgen (piksel sanatı) */
    gk_rect(&s_fb, x, y + 4, w, h - 8, bg);
    text_sh((GK_W - gk_text_width(s, 4)) / 2, y + (h - 28) / 2, s, 4, fg);
}
#define BTN1_Y 210
#define BTN2_Y 310

static void draw_title(void)
{
    if (!s_fb.px) return;
    bg_build(0);
    s_theme = 0; s_cam = 0;
    uint8_t* map = s_map;                       /* yalnız gökyüzü + tepeler; zemin aşağıda sade çizilir */
    s_map = NULL;
    draw_world(0);
    s_map = map;
    for (int c = 0; c * TS < GK_W; c++) {
        gk_draw_baked_opaque(&s_fb, &s_tile[T_TOP], c * TS, WORLD_Y0 + 12 * TS);
        gk_draw_baked_opaque(&s_fb, &s_tile[T_DIRT], c * TS, WORLD_Y0 + 13 * TS);
        gk_draw_baked_opaque(&s_fb, &s_tile[T_DIRT], c * TS, WORLD_Y0 + 14 * TS);
        if (c % 3 != 1) gk_draw_baked(&s_fb, &s_tile[c % 4 == 2 ? T_FLOWER : T_GRASS], c * TS, WORLD_Y0 + 11 * TS);
    }
    gk_darken(&s_fb, 0, 0, GK_W, WORLD_Y0 + 11 * TS, 1);
    text_c(66, "NAR QUEST", 6, COL_GOLD);
    gk_draw_baked(&s_fb, &s_nar_big, (GK_W - s_nar_big.w) / 2, 124);
    text_c(244, "TAP TO START", 3, COL_WHITE);
    char b[24]; snprintf(b, sizeof b, "BEST %06lu", (unsigned long)s_best);
    text_c(284, b, 3, COL_GOLD);
    text_c(330, "TILT TO RUN - TAP TO JUMP", 2, COL_TEAL);
    text_c(352, "TOP BUTTON: PAUSE", 2, COL_TEAL);
    gk_dirty_all(&s_fb);
}

static void draw_pause(void)
{
    if (!s_fb.px) return;
    gk_darken(&s_fb, 0, 0, GK_W, GK_H, 1);
    text_c(130, "PAUSED", 5, COL_WHITE);
    btn(BTN1_Y, "RESUME", COL_TEAL_D, COL_WHITE);
    btn(BTN2_Y, "QUIT", COL_GRAY, COL_WHITE);
    gk_dirty_all(&s_fb);
}

static void draw_over(void)
{
    if (!s_fb.px) return;
    gk_darken(&s_fb, 0, 0, GK_W, GK_H, 2);
    char b[24];
    text_c(110, s_win ? "YOU WIN!" : "GAME OVER", 5, s_win ? COL_GOLD : COL_WHITE);
    if (s_win) gk_draw_baked(&s_fb, &s_nar[3][0], (GK_W - 36) / 2, 166);
    snprintf(b, sizeof b, "SCORE %06lu", (unsigned long)s_score);
    text_c(226, b, 3, COL_WHITE);
    snprintf(b, sizeof b, "BEST  %06lu", (unsigned long)s_best);
    text_c(262, b, 3, COL_GOLD);
    snprintf(b, sizeof b, "SEEDS %d", s_seeds);
    text_c(298, b, 3, COL_PINK);
    if (s_new_best) text_c(340, "NEW BEST!", 3, COL_TEAL);
    text_c(392, "TAP TO PLAY AGAIN", 2, COL_WHITE);
    gk_dirty_all(&s_fb);
}

/* ═══ Zamanlayıcı ve olaylar ══════════════════════════════════════════════════ */
/* 2026-12-07: bir sonraki tur, birikim bir mantık adımına ulaşınca (TICK_MS sabit yoklamada adımsız boş turlar
 * kare kaçırıyordu). Kare (kurma + aktarım) adım süresinden uzunsa zamanlayıcı zaten gecikmiştir, hemen çalışır. */
static void schedule_next(lv_timer_t* t)
{
    const int64_t rem = STEP_US - s_acc_us;
    uint32_t ms = rem <= 1000 ? 1u : (uint32_t)((rem + 999) / 1000);
    if (ms > TICK_MS) ms = TICK_MS;
    lv_timer_set_period(t, ms);
}

static void tick_cb(lv_timer_t* t)
{
    if (!playing(s_state)) { timer_run(false); return; }
    const int64_t now = esp_timer_get_time();
    int64_t el = now - s_last_us;
    s_last_us = now;
    if (el > AWAY_US) { enter_pause(); return; }   /* ekran kapandı / LVGL durdu: kullanıcı yokken oynama */
    if (gk_overlay_visible()) { enter_pause(); return; }   /* üstte perde/bant: kilidi bırak, perde kapanabilsin */
    s_acc_us += el;
    tilt_read();                                    /* karede bir IMU okuması */
    int steps = 0;
    const int64_t t0 = esp_timer_get_time();
    while (s_acc_us >= STEP_US && steps < MAX_STEPS && playing(s_state)) { step(); s_acc_us -= STEP_US; steps++; }
    if (s_acc_us > STEP_US) s_acc_us = 0;          /* çok geride: yakalamaya çalışma */
    if (!playing(s_state)) return;                  /* oyun bitti / duraklatıldı: ekranı kendisi çizdi */
    gk_keepalive();
    schedule_next(t);
    if (!steps) return;
    const int64_t t1 = esp_timer_get_time();
    render_frame();
    const int64_t t2 = esp_timer_get_time();
    gk_present(&s_fb);                              /* doğrudan panele; kaplama varsa LVGL yolu */
    s_logic_sum += t1 - t0;
    s_perf_sum += t2 - t1;
    if (t2 - t1 > s_perf_max) s_perf_max = t2 - t1;
    s_perf_n++;
    if (now - s_perf_t0 > 5000000) {
        gk_present_stats_t ps; gk_present_stats_take(&ps);
        if (s_perf_n)
            ESP_LOGI(TAG, "kare kurma ort %lld us, en cok %lld us, mantik ort %lld us, %lu kare / %lld ms | "
                          "aktarim ort %lu us, en cok %lu us, dogrudan %lu, LVGL %lu",
                     (long long)(s_perf_sum / s_perf_n), (long long)s_perf_max, (long long)(s_logic_sum / s_perf_n),
                     (unsigned long)s_perf_n, (long long)((now - s_perf_t0) / 1000),
                     (unsigned long)(ps.direct ? ps.sum_us / ps.direct : 0), (unsigned long)ps.max_us,
                     (unsigned long)ps.direct, (unsigned long)ps.fallback);
        s_perf_t0 = now; s_perf_sum = 0; s_perf_max = 0; s_logic_sum = 0; s_perf_n = 0;
    }
}

/* Menülerde zamanlayıcı durur; dokunuşlar doğrudan burada işlenir (gk_input bayraklarından sonra çağrılır). */
static void menu_cb(lv_event_t* e)
{
    (void)e;
    if (playing(s_state)) return;
    if (!gk_input_take_tap(&s_in)) return;
    const lv_point_t p = s_in.p;
    drain_input();
    switch (s_state) {
    case ST_TITLE: start_game(); break;
    case ST_OVER:
        if (esp_timer_get_time() - s_over_us > 700000) start_game();   /* ölürken basılan dokunuş yeniden başlatmasın */
        break;
    case ST_PAUSE:
        if (p.x >= 95 && p.x < 315) {
            if (p.y >= BTN1_Y && p.y < BTN1_Y + 80) resume_game();
            else if (p.y >= BTN2_Y && p.y < BTN2_Y + 80) quit_to_title();
        }
        break;
    default: break;
    }
}

/* ═══ Yaşam döngüsü ═════════════════════════════════════════════════════════ */
static void free_all(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    bg_free();
    if (s_map) { heap_caps_free(s_map); s_map = NULL; }
    for (int i = 0; i < T_COUNT; i++) gk_baked_free(&s_tile[i]);
    gk_baked_free(&s_seed_b);
    for (int p = 0; p < 5; p++) for (int d = 0; d < 2; d++) gk_baked_free(&s_nar[p][d]);
    for (int d = 0; d < 2; d++) {
        for (int f = 0; f < 2; f++) { gk_baked_free(&s_beetle[f][d]); gk_baked_free(&s_hog[f][d]); gk_baked_free(&s_bee[f][d]); }
        gk_baked_free(&s_beetle_flat[d]);
    }
    gk_baked_free(&s_heart); gk_baked_free(&s_arch); gk_baked_free(&s_nar_big);
    s_gfx_ok = false; s_tiles_theme = -1;
    if (s_fb.px) gk_fb_destroy(&s_fb);
}

static void on_start(lv_obj_t* screen)
{
    free_all();   /* ekran yeniden kurulursa eski kaynaklar kalmasın */
    COL_WHITE = C(0xFFFFFF); COL_SHADOW = C(0x0A0818); COL_GOLD = C(0xFFC83D); COL_TEAL = C(0x00CAD7);
    COL_TEAL_D = C(0x00808C); COL_GRAY = C(0x3A3A48); COL_PINK = C(0xFF8FA8);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    s_best = gk_best_load("platform");
    if (!gk_fb_create(&s_fb, screen) || !gfx_static_init()) {
        ESP_LOGE(TAG, "PSRAM ayrilamadi");
        lv_obj_t* l = lv_label_create(screen);
        lv_label_set_text(l, "Not enough memory");
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_center(l);
        return;
    }
    gk_input_attach(&s_in, s_fb.img);
    lv_obj_add_event_cb(s_fb.img, menu_cb, LV_EVENT_RELEASED, NULL);
    s_timer = lv_timer_create(tick_cb, TICK_MS, NULL);
    lv_timer_pause(s_timer);
    s_perf_t0 = esp_timer_get_time();
    s_state = ST_TITLE;
    load_level(0);
    draw_title();
    app_manager_enable_gestures(screen);
    ESP_LOGI(TAG, "basladi (en iyi %lu)", (unsigned long)s_best);
}

static void on_resume(void)
{
    /* menüler durağan (zamanlayıcı durur); oynanırken arka plana geçildiyse on_pause oyunu duraklatmıştı */
}

static void on_pause(void)
{
    if (playing(s_state)) enter_pause();
    timer_run(false);
    ui_service_lock_swipe(false);
    bg_free();   /* ~368 KB PSRAM: arka plandayken tutulmaz, dönüşte yeniden üretilir */
}

static void on_stop(void)
{
    free_all();
    s_state = ST_TITLE;
    ui_service_lock_swipe(false);
}

static bool on_event(const os_event_t* ev)
{
    if (!ev || ev->type != EVENT_BTN_TOP || ev->data != 0) return false;   /* uzun basış: varsayılan */
    if (playing(s_state)) { enter_pause(); return true; }
    if (s_state == ST_PAUSE) { resume_game(); return true; }
    return false;                                                           /* menüde: geri */
}

static const app_interface_t s_iface = {
    .on_start = on_start, .on_resume = on_resume, .on_pause = on_pause,
    .on_stop = on_stop, .on_event = on_event, .name = "platform",
};
const app_interface_t* platform_app_get_interface(void) { return &s_iface; }
