#pragma once
/**
 * @file game_kit_tiles.h
 * @brief game_kit eki (2026-12-06, Nar Quest ile eklendi): kayan oyunlar için hızlı çizim yardımcıları.
 *
 * game_kit'in gk_blit()'i her sanat pikselini gk_rect() ile çizer; az sayıda karakter için yeterli, ama her karede
 * tüm ekranı yeniden kuran (kayan) oyunlarda pahalı. Buradaki "pişmiş" (baked) görüntüler piksel sanatını bir kez
 * tamsayı ölçekte RGB565'e açar (PSRAM); çizim satır kopyasıdır:
 *   - gk_draw_baked_opaque(): saydamsız karo, satır başına bir memcpy (zemin / taş karoları),
 *   - gk_draw_baked():        anahtar renk (GK_KEY) saydam, piksel karşılaştırmalı (karakterler, süs karoları),
 *   - gk_fill16 / gk_copy_wrap: satır doldurma ve periyodik (parallax) şerit kopyası,
 *   - gk_darken: alanı karartma (duraklatma perdesi).
 * Ayrı dosyada tutuldu: game_kit.h/.cpp'deki mevcut imzalar değişmedi, başka oyunlar etkilenmez.
 * Kural: GK_KEY (saf macenta) sanatta renk olarak kullanılmaz.
 */
#include "game_kit.h"

/* Saydamlık anahtarı: saf macenta (RGB565 0xF81F). */
#define GK_KEY ((uint16_t)0xF81F)

typedef struct {
    uint16_t* px;        /* w*h RGB565, saydam = GK_KEY (PSRAM) */
    int       w, h;
    bool      has_key;   /* en az bir saydam piksel var */
} gk_baked_t;

/* gk_sprite_t'yi ölçekleyip açar. flip_x: yatay ayna (sola bakan kopya ayrı pişirilir). */
bool gk_bake(gk_baked_t* b, const gk_sprite_t* s, int scale, bool flip_x);
/* Karakter dizisinden doğrudan (gk_sprite_make + gk_bake + gk_sprite_free). */
bool gk_bake_art(gk_baked_t* b, const char* const* rows, int nrows, const char* keys, const uint16_t* colors,
                 int scale, bool flip_x);
void gk_baked_free(gk_baked_t* b);

void gk_draw_baked(gk_fb_t* fb, const gk_baked_t* b, int x, int y);                /* anahtar saydam, kırpılır */
void gk_draw_baked_opaque(gk_fb_t* fb, const gk_baked_t* b, int x, int y);         /* satır memcpy, kırpılır */
void gk_draw_baked_tint(gk_fb_t* fb, const gk_baked_t* b, int x, int y, uint16_t c);   /* tek renk siluet */

/* n pikseli c ile doldurur (hizalıysa 32 bit yazar). */
void gk_fill16(uint16_t* dst, uint16_t c, int n);
/* Periyodik satırdan n piksel kopyalar: dst[i] = src[(off + i) mod period]. period > 0, off herhangi tamsayı. */
void gk_copy_wrap(uint16_t* dst, const uint16_t* src, int period, int off, int n);
/* Dikdörtgeni karartır: her renk kanalı >> shift (1 = yarı, 2 = çeyrek). */
void gk_darken(gk_fb_t* fb, int x, int y, int w, int h, int shift);
