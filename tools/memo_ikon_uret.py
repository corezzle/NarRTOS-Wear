#!/usr/bin/env python3
"""Voice Memos ikonları (2026-12-09). tools/ikon_uret.py ile aynı çizim (Material Symbols Rounded, Apache 2.0),
yalnız ayrı dosyaya yazar ki app_icons.c yeniden üretilmesin.
Kullanım: python3 tools/memo_ikon_uret.py <MaterialSymbolsRounded[...].ttf> <codepoints>
Çıktı: src/assets/memo_icons.c / memo_icons.h"""
import os, subprocess, sys, tempfile
FONT, CPFILE = sys.argv[1], sys.argv[2]
OUT_DIR = os.path.join(os.path.dirname(__file__), "..", "src", "assets")
EM_RENDER = 480
ICONS = [("app_icon_mic", "mic", 68), ("memo_icon_mic", "mic", 56), ("memo_icon_stop", "stop", 56),
         ("memo_icon_play", "play_arrow", 40), ("memo_icon_phone", "phonelink_ring", 40)]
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
    assert len(raw) == em * em
    return raw
c = ['/* Otomatik üretildi: tools/memo_ikon_uret.py — Material Symbols Rounded (Google, Apache License 2.0). */',
     '#include "memo_icons.h"', ""]
h = ["#pragma once", '#include "lvgl.h"']
for name, glyph, em in ICONS:
    d = render_alpha(glyph, em)
    c.append("static const uint8_t %s_map[] = {\n%s\n};" % (name, "\n".join("  " + ", ".join("0x%02X" % b for b in d[i:i+16]) + "," for i in range(0, len(d), 16))))
    c.append("const lv_image_dsc_t %s = {\n  .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .flags = 0, .w = %d, .h = %d, .stride = %d },\n  .data_size = %d,\n  .data = %s_map,\n};\n" % (name, em, em, em, em * em, name))
    h.append("extern const lv_image_dsc_t %s;   /* A8 %dx%d, %s */" % (name, em, em, glyph))
open(os.path.join(OUT_DIR, "memo_icons.c"), "w").write("\n".join(c))
open(os.path.join(OUT_DIR, "memo_icons.h"), "w").write("\n".join(h) + "\n")
print("tamam")
