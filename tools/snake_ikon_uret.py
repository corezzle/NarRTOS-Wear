#!/usr/bin/env python3
"""Snake oyunu launcher simgesi üretir (2026-12-06): 70×70 LVGL 9 ARGB8888, saydam zemin.

Çizim: 8×8 hücrelik ızgarada (hücre 8 px, nokta 7 px, 1 px aralık) kıvrılmış koyu "LCD noktası" yılan + kırmızı
yem. Yılanın birbirine komşu hücreleri arasındaki aralık doldurulur (küçük boyutta gövde tek parça okunsun).
Tamamen özgün piksel sanatı; dış görsel / font kullanılmaz. Pillow gerekmez.

Kullanım:  python3 tools/snake_ikon_uret.py   →  src/apps/games/snake_icon.c
"""
import os

W = H = 70
CELL, DOT = 8, 7
OFF = (W - 8 * CELL) // 2 + 1   # 8×8 ızgara ortada (64 px + kenar)

# Yılan yolu (satır, sütun): kuyruk → baş. Dıştan içe kıvrılmış sarmal; baş aşağı bakar, yem altında.
PATH = [(4, 2), (3, 2), (2, 2), (2, 3), (2, 4), (2, 5), (3, 5), (4, 5), (5, 5), (6, 5),
        (6, 4), (6, 3), (6, 2), (6, 1), (6, 0), (5, 0), (4, 0), (3, 0), (2, 0), (1, 0), (0, 0),
        (0, 1), (0, 2), (0, 3), (0, 4), (0, 5), (0, 6), (0, 7),
        (1, 7), (2, 7), (3, 7), (4, 7), (5, 7)]
FOOD = (7, 7)

BODY = (0x22, 0x33, 0x1A)
SHINE = (0x3E, 0x58, 0x2C)       # noktanın üst-sol parıltısı (LCD noktası hissi)
EYE = (0xE8, 0xF2, 0xCC)
TONGUE = (0xE0, 0x3A, 0x30)
FOOD_C = (0xE8, 0x3A, 0x30)
FOOD_HI = (0xFF, 0xA8, 0x98)
LEAF = (0x3C, 0x8C, 0x2A)

px = [[None] * W for _ in range(H)]   # None = saydam, yoksa (r, g, b)


def rect(x, y, w, h, c):
    for j in range(max(0, y), min(H, y + h)):
        for i in range(max(0, x), min(W, x + w)):
            px[j][i] = c


def cell_xy(r, c):
    return OFF + c * CELL, OFF + r * CELL


# gövde noktaları + komşu hücreler arası köprü
for k, (r, c) in enumerate(PATH):
    x, y = cell_xy(r, c)
    rect(x, y, DOT, DOT, BODY)
    if k:
        pr, pc = PATH[k - 1]
        assert abs(pr - r) + abs(pc - c) == 1, "yol kopuk"
        px0, py0 = cell_xy(pr, pc)
        rect(min(x, px0), min(y, py0), DOT + abs(x - px0), DOT + abs(y - py0), BODY)
for (r, c) in PATH[:-1]:                     # parıltı (baş hariç)
    x, y = cell_xy(r, c)
    rect(x + 1, y + 1, 2, 1, SHINE)

# baş: aşağı bakan, iki göz, dil
hx, hy = cell_xy(*PATH[-1])
rect(hx + 1, hy + 4, 2, 2, EYE)
rect(hx + 4, hy + 4, 2, 2, EYE)
rect(hx + 3, hy + DOT, 1, 3, TONGUE)

# yem: köşeleri kırpılmış kırmızı nokta, parıltı, yaprak
fx, fy = cell_xy(*FOOD)
rect(fx + 1, fy, DOT - 2, DOT, FOOD_C)
rect(fx, fy + 1, DOT, DOT - 2, FOOD_C)
rect(fx + 1, fy + 1, 2, 2, FOOD_HI)
rect(fx + 4, fy - 2, 2, 2, LEAF)

out = []
for row in px:
    for p in row:
        if p is None:
            out += [0, 0, 0, 0]
        else:
            r, g, b = p
            out += [b, g, r, 0xFF]           # LVGL ARGB8888 bellekte B, G, R, A

lines = []
for i in range(0, len(out), 16):
    lines.append("  " + ", ".join("0x%02X" % v for v in out[i:i + 16]) + ",")

src = """/* Otomatik üretildi: tools/snake_ikon_uret.py — özgün piksel sanatı (kıvrılmış LCD yılanı + yem). Elle düzenlenmez. */
#include <lvgl.h>
#include "game_icons.h"

static const uint8_t game_icon_snake_map[] = {
%s
};

const lv_image_dsc_t game_icon_snake = {
  .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .flags = 0, .w = %d, .h = %d, .stride = %d },
  .data_size = %d,
  .data = game_icon_snake_map,
};
""" % ("\n".join(lines), W, H, W * 4, len(out))

dst = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "apps", "games", "snake_icon.c")
with open(dst, "w", encoding="utf-8") as f:
    f.write(src)

# önizleme (terminal): # gövde, o yem, . saydam
if __name__ == "__main__":
    for j in range(0, H, 2):
        print("".join("." if px[j][i] is None else ("o" if px[j][i] in (FOOD_C, FOOD_HI) else "#")
                      for i in range(0, W, 1)))
    print("yazildi:", os.path.normpath(dst), len(out), "bayt")
