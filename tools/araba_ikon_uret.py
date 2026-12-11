#!/usr/bin/env python3
"""Sürüş (Driving) spor simgesi üretici (2026-12-07).

Material Symbols Rounded TTF'si depoda / makinede yok (tools/ikon_uret.py onu ister), bu yüzden "directions_car"
biçimindeki araba yordamsal çizilir (tools/pin_ikon_uret.py ile aynı yöntem). Geometri Material Icons "directions_car"
yolunun (Apache 2.0) 24 birimlik ızgaradaki sayılarıdır; yazı tipi kullanılmaz:
  gövde: üstte (5,08..18,92; y 5) → altta (3..21; y 12) yamuk + (3..21; y 12..19) dikdörtgen, köşeler r 1
  tekerlek ayakları: (3..6) ve (18..21), y 19..21, alt köşeler r 1
  delikler: ön cam (5,11)-(6,5,6,5)-(17,5,6,5)-(19,11); farlar (6,5 / 17,5; 14,5) r 1,5
8×8 alt örnekleme ile kenar yumuşatma, LVGL 9 A8 çıktı (68×68, diğer app_icon_* ile aynı em).

Kullanım: python3 tools/araba_ikon_uret.py   → src/assets/car_icon.c / car_icon.h
Ek bağımlılık yok (yalnız standart kütüphane).
"""
import os

EM = 68
SS = 8
OUT = os.path.join(os.path.dirname(__file__), "..", "src", "assets")


def in_poly(poly, x, y):
    c = False
    j = len(poly) - 1
    for i in range(len(poly)):
        xi, yi = poly[i]
        xj, yj = poly[j]
        if (yi > y) != (yj > y) and x < (xj - xi) * (y - yi) / (yj - yi) + xi:
            c = not c
        j = i
    return c


def in_rrect(x, y, x0, y0, x1, y1, r):
    """Yuvarlatılmış dikdörtgen (r: köşe yarıçapı)."""
    if x < x0 or x > x1 or y < y0 or y > y1:
        return False
    cx = min(max(x, x0 + r), x1 - r)
    cy = min(max(y, y0 + r), y1 - r)
    return (x - cx) ** 2 + (y - cy) ** 2 <= r * r


BODY_TOP = [(5.08, 5.0), (18.92, 5.0), (21.0, 12.2), (3.0, 12.2)]
WIND = [(5.0, 11.0), (6.5, 6.5), (17.5, 6.5), (19.0, 11.0)]


def inside(x, y):
    on = (in_poly(BODY_TOP, x, y) and in_rrect(x, y, 2.0, 5.0, 22.0, 13.0, 0.0)) or \
         in_rrect(x, y, 3.0, 11.0, 21.0, 19.5, 0.0) or \
         in_rrect(x, y, 3.0, 17.0, 6.0, 21.0, 1.0) or in_rrect(x, y, 18.0, 17.0, 21.0, 21.0, 1.0)
    if not on:
        return False
    if in_poly(WIND, x, y):
        return False
    for cx in (6.5, 17.5):
        if (x - cx) ** 2 + (y - 14.5) ** 2 < 1.5 ** 2:
            return False
    return True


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

with open(os.path.join(OUT, "car_icon.c"), "w") as f:
    f.write("/* Otomatik üretildi: tools/araba_ikon_uret.py — yordamsal araba simgesi (Material \"directions_car\" geometrisi). */\n")
    f.write('#include "car_icon.h"\n\nstatic const uint8_t app_icon_car_map[] = {\n')
    for i in range(0, len(px), 16):
        f.write("  " + ", ".join("0x%02x" % v for v in px[i:i + 16]) + ",\n")
    f.write("};\n\nconst lv_image_dsc_t app_icon_car = {\n")
    f.write("  .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .flags = 0, .w = %d, .h = %d, .stride = %d },\n" % (EM, EM, EM))
    f.write("  .data_size = %d,\n  .data = app_icon_car_map,\n};\n" % (EM * EM))
with open(os.path.join(OUT, "car_icon.h"), "w") as f:
    f.write('#pragma once\n#include "lvgl.h"\n/* Sürüş simgesi (tools/araba_ikon_uret.py) */\n')
    f.write("extern const lv_image_dsc_t app_icon_car;   /* A8 %dx%d, directions_car biçimi */\n" % (EM, EM))
print("yazildi: car_icon.c / .h (%dx%d)" % (EM, EM))
