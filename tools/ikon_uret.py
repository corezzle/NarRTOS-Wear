#!/usr/bin/env python3
"""Saat menü ikonları üretici (2026-12-05).

Material Symbols Rounded (Google, Apache 2.0) değişken fontundan dolu (FILL=1, wght=500, opsz=48) simgeleri
HarfBuzz (hb-view) ile çizer, ImageMagick ile kare em kutusuna kırpıp küçültür ve LVGL 9 görüntü dizilerine
(A8 tek renk; galeri için ARGB8888 gökkuşağı) çevirir. Pillow gerekmez.

Kullanım: python3 tools/ikon_uret.py <MaterialSymbolsRounded[...].ttf> <codepoints dosyası>
Çıktı: src/assets/app_icons.c / app_icons.h
"""
import os, subprocess, sys, tempfile

FONT, CPFILE = sys.argv[1], sys.argv[2]
OUT_DIR = os.path.join(os.path.dirname(__file__), "..", "src", "assets")
EM_RENDER = 480          # hb-view çizim boyu; em kutusu çıktıda y=48..528 (480x576 tuval)

ICONS = [  # (C adı, glif adı, em piksel)
    ("app_icon_settings", "settings", 68),
    ("app_icon_health",   "favorite", 68),
    ("app_icon_sun",      "sunny", 50),
    ("app_icon_cloud",    "cloud", 62),
    ("app_icon_walk",     "directions_walk", 68),
    ("app_icon_alarm",    "alarm", 68),
    ("app_icon_bell",     "notifications", 68),
    ("app_icon_race",     "sports_motorsports", 68),
    ("app_icon_apps",     "apps", 68),
    ("app_icon_moon",     "bedtime", 68),
    ("app_icon_call",     "call", 68),          # 2026-12-06 çağrı ekranı
    ("app_icon_call_end", "call_end", 68),
    ("app_icon_run",      "directions_run", 68),   # 2026-12-06 Readiness orta gösterge
    ("app_icon_power",    "power_settings_new", 44),   # 2026-12-06 güç menüsü
    ("app_icon_medical",  "emergency", 44),
    ("app_icon_sos",      "sos", 56),
    ("app_icon_card",     "qr_code", 60),   # 2026-12-06 kartvizit
    # 2026-12-06 bildirim simgeleri (Apple HIG: yuvarlak, sistem ölçekler) — marka logosu değil, genel simge + marka rengi
    ("ni_chat",           "chat", 60),
    ("ni_mail",           "mail", 60),
    ("ni_call",           "call", 60),
    ("ni_calendar",       "calendar_month", 60),
    ("ni_bell",           "notifications", 60),
    ("ni_camera",         "photo_camera", 60),
    ("ni_thumb",          "thumb_up", 60),
    ("ni_send",           "send", 60),
    ("ni_check",          "checklist", 60),
    ("ni_news",           "newspaper", 60),
]
GALLERY = ("app_icon_gallery", "local_florist", 70)   # gökkuşağı, ARGB8888

cp = {}
for line in open(CPFILE):
    p = line.split()
    if len(p) == 2: cp[p[0]] = p[1]

tmp = tempfile.mkdtemp()

def render_alpha(glyph, em):
    png = os.path.join(tmp, glyph + ".png")
    subprocess.check_call(["hb-view", "--font-file=" + FONT, "--variations=FILL=1,wght=500,GRAD=0,opsz=48",
                           "--font-size=%d" % EM_RENDER, "--margin=0", "--background=00000000",
                           "--foreground=FFFFFFFF", "--unicodes=U+" + cp[glyph].upper(), "--output-format=png",
                           "--output-file=" + png])
    raw = subprocess.check_output(["magick", png, "-crop", "%dx%d+0+48" % (EM_RENDER, EM_RENDER), "+repage",
                                   "-alpha", "extract", "-filter", "Lanczos", "-resize", "%dx%d!" % (em, em),
                                   "-depth", "8", "gray:-"])
    assert len(raw) == em * em, (glyph, len(raw))
    return raw

def gallery_argb(glyph, em):
    """Gökkuşağı çiçek: renk = merkeze göre açı (HLS: L 0.55, S 0.85), alfa = glif."""
    import colorsys, math
    a = render_alpha(glyph, em)
    c = (em - 1) / 2.0
    out = bytearray()
    for y in range(em):
        for x in range(em):
            h = (math.atan2(y - c, x - c) / (2 * math.pi)) % 1.0
            r, g, b = (int(v * 255 + 0.5) for v in colorsys.hls_to_rgb(h, 0.55, 0.85))
            out += bytes([b, g, r, a[y * em + x]])     # LVGL ARGB8888 bellek sırası: B G R A
    return bytes(out)

def carr(name, data):
    lines = []
    for i in range(0, len(data), 16):
        lines.append("  " + ", ".join("0x%02X" % b for b in data[i:i + 16]) + ",")
    return "static const uint8_t %s_map[] = {\n%s\n};\n" % (name, "\n".join(lines))

c_parts = ['/* Otomatik üretildi: tools/ikon_uret.py — Material Symbols Rounded (Google, Apache License 2.0). */',
           '#include "app_icons.h"', ""]
h_parts = ["#pragma once", '#include "lvgl.h"',
           "/* Saat menü ikonları (Material Symbols Rounded, Apache 2.0; tools/ikon_uret.py ile üretildi) */"]
for name, glyph, em in ICONS:
    data = render_alpha(glyph, em)
    c_parts.append(carr(name, data))
    c_parts.append("const lv_image_dsc_t %s = {\n  .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, "
                   ".flags = 0, .w = %d, .h = %d, .stride = %d },\n  .data_size = %d,\n  .data = %s_map,\n};\n"
                   % (name, em, em, em, em * em, name))
    h_parts.append("extern const lv_image_dsc_t %s;   /* A8 %dx%d, %s */" % (name, em, em, glyph))
name, glyph, em = GALLERY
data = gallery_argb(glyph, em)
c_parts.append(carr(name, data))
c_parts.append("const lv_image_dsc_t %s = {\n  .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, "
               ".flags = 0, .w = %d, .h = %d, .stride = %d },\n  .data_size = %d,\n  .data = %s_map,\n};\n"
               % (name, em, em, em * 4, em * em * 4, name))
h_parts.append("extern const lv_image_dsc_t %s;   /* ARGB8888 %dx%d, %s gökkuşağı */" % (name, em, em, glyph))
open(os.path.join(OUT_DIR, "app_icons.c"), "w").write("\n".join(c_parts))
open(os.path.join(OUT_DIR, "app_icons.h"), "w").write("\n".join(h_parts) + "\n")
print("tamam:", len(ICONS) + 1, "ikon")
