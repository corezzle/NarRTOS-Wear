#!/usr/bin/env python3
"""Konum (Location) uygulaması simgesi üretici (2026-12-07).

Material Symbols Rounded TTF'si depoda / makinede yok (tools/ikon_uret.py onu ister), bu yüzden "location_on"
biçimindeki iğne (pin) simgesi yordamsal çizilir: 24 birimlik Material ızgarasında daire (merkez 12,9; r 7) + iki
kübik Bezier ile sivri uç (12,22) + ortada delik (r 2,5). Geometri Material Icons "location_on" yolunun
(Apache 2.0) sayılarıdır; yazı tipi kullanılmaz. 8×8 alt örnekleme ile kenar yumuşatma, LVGL 9 A8 çıktı.

Kullanım: python3 tools/pin_ikon_uret.py   → src/assets/location_icon.c / location_icon.h
Ek bağımlılık yok (yalnız standart kütüphane).
"""
import math, os

EM = 68           # diğer menü simgeleriyle aynı (app_icon_* 68x68)
SS = 8            # alt örnekleme
OUT = os.path.join(os.path.dirname(__file__), "..", "src", "assets")


def bezier(p0, p1, p2, p3, n=48):
    out = []
    for i in range(1, n + 1):
        t = i / n
        a, b, c, d = (1 - t) ** 3, 3 * (1 - t) ** 2 * t, 3 * (1 - t) * t * t, t ** 3
        out.append((a * p0[0] + b * p1[0] + c * p2[0] + d * p3[0], a * p0[1] + b * p1[1] + c * p2[1] + d * p3[1]))
    return out


# Dış çizgi (24 birim): üst yarım daire (5,9) → (12,2) → (19,9), sağ Bezier (19,9) → (12,22), sol Bezier → (5,9)
poly = []
for i in range(0, 97):
    a = math.pi + math.pi * i / 96          # 180° → 360° (y aşağı: üst yarı)
    poly.append((12 + 7 * math.cos(a), 9 + 7 * math.sin(a)))
poly += bezier((19, 9), (19, 14.25), (12, 22), (12, 22))
poly += bezier((12, 22), (12, 22), (5, 14.25), (5, 9))


def inside(x, y):
    c = False
    n = len(poly)
    j = n - 1
    for i in range(n):
        xi, yi = poly[i]
        xj, yj = poly[j]
        if (yi > y) != (yj > y) and x < (xj - xi) * (y - yi) / (yj - yi) + xi:
            c = not c
        j = i
    if c and (x - 12) ** 2 + (y - 9) ** 2 < 2.5 ** 2:
        c = False
    return c


px = bytearray()
for Y in range(EM):
    for X in range(EM):
        hit = 0
        for sy in range(SS):
            for sx in range(SS):
                x = (X + (sx + 0.5) / SS) * 24.0 / EM
                y = (Y + (sy + 0.5) / SS) * 24.0 / EM
                hit += inside(x, y)
        px.append(round(255 * hit / (SS * SS)))

with open(os.path.join(OUT, "location_icon.c"), "w") as f:
    f.write("/* Otomatik üretildi: tools/pin_ikon_uret.py — yordamsal iğne simgesi (Material \"location_on\" geometrisi). */\n")
    f.write('#include "location_icon.h"\n\nstatic const uint8_t app_icon_location_map[] = {\n')
    for i in range(0, len(px), 16):
        f.write("  " + ", ".join("0x%02x" % v for v in px[i:i + 16]) + ",\n")
    f.write("};\n\nconst lv_image_dsc_t app_icon_location = {\n")
    f.write("  .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .flags = 0, .w = %d, .h = %d, .stride = %d },\n" % (EM, EM, EM))
    f.write("  .data_size = %d,\n  .data = app_icon_location_map,\n};\n" % (EM * EM))
with open(os.path.join(OUT, "location_icon.h"), "w") as f:
    f.write('#pragma once\n#include "lvgl.h"\n/* Konum simgesi (tools/pin_ikon_uret.py) */\n')
    f.write("extern const lv_image_dsc_t app_icon_location;   /* A8 %dx%d, location_on biçimi */\n" % (EM, EM))
print("yazildi: location_icon.c / .h (%dx%d)" % (EM, EM))
