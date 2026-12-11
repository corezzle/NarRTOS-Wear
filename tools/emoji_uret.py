#!/usr/bin/env python3
"""Bildirim emojileri üretici (2026-12-06).

Google Noto Emoji PNG'lerini (github.com/googlefonts/noto-emoji, 2D/png/72; görseller README'ye göre Apache-2.0,
depo kökü LICENSE OFL-1.1 — ikisi de üründe gömülü kullanıma izin verir; metinler third_party/noto-emoji/ altında)
ImageMagick ile BOYxBOY'a küçültür ve LVGL 9 ARGB8888 görüntü dizilerine çevirir. Pillow gerekmez.

Kullanım: python3 tools/emoji_uret.py <png klasörü> <kod noktası listesi (satır başına hex)> [boy=32]
Çıktı: src/assets/emoji_noto.c / emoji_noto.h  (emoji_noto_get(cp) ikili arama)
"""
import os, subprocess, sys

PNG_DIR, LIST = sys.argv[1], sys.argv[2]
SIZE = int(sys.argv[3]) if len(sys.argv) > 3 else 32
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "assets")

cps = sorted({int(l.strip(), 16) for l in open(LIST) if l.strip()})
items = []
for cp in cps:
    f = os.path.join(PNG_DIR, "emoji_u%x.png" % cp)
    if not os.path.exists(f):
        print("yok:", hex(cp)); continue
    raw = subprocess.run(["magick", f, "-filter", "Lanczos", "-resize", "%dx%d" % (SIZE, SIZE), "-background", "none",
                          "-gravity", "center", "-extent", "%dx%d" % (SIZE, SIZE), "-depth", "8", "rgba:-"],
                         check=True, capture_output=True).stdout
    assert len(raw) == SIZE * SIZE * 4, (hex(cp), len(raw))
    bgra = bytearray()
    for i in range(0, len(raw), 4):
        r, g, b, a = raw[i], raw[i + 1], raw[i + 2], raw[i + 3]
        bgra += bytes((b, g, r, a))        # LVGL ARGB8888 bellekte B,G,R,A
    items.append((cp, bytes(bgra)))

with open(os.path.join(OUT, "emoji_noto.c"), "w") as o:
    o.write("/* Otomatik üretildi: tools/emoji_uret.py — Google Noto Emoji (github.com/googlefonts/noto-emoji),\n"
            " * lisans: third_party/noto-emoji/. %d emoji, %dx%d ARGB8888. */\n" % (len(items), SIZE, SIZE))
    o.write('#include "emoji_noto.h"\n\n')
    for cp, data in items:
        o.write("static const uint8_t e_%x_map[] = {\n" % cp)
        for i in range(0, len(data), 24):
            o.write("    " + ",".join("0x%02x" % x for x in data[i:i + 24]) + ",\n")
        o.write("};\n")
        o.write("static const lv_image_dsc_t e_%x = { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888,"
                " .flags = 0, .w = %d, .h = %d, .stride = %d }, .data_size = %d, .data = e_%x_map };\n"
                % (cp, SIZE, SIZE, SIZE * 4, len(data), cp))
    o.write("\nstatic const struct { uint32_t cp; const lv_image_dsc_t* img; } k_emoji[] = {\n")
    for cp, _ in items:
        o.write("    { 0x%x, &e_%x },\n" % (cp, cp))
    o.write("};\n\n")
    o.write("const lv_image_dsc_t* emoji_noto_get(uint32_t cp)\n{\n"
            "    int lo = 0, hi = (int)(sizeof k_emoji / sizeof k_emoji[0]) - 1;\n"
            "    while (lo <= hi) { const int m = (lo + hi) / 2;\n"
            "        if (k_emoji[m].cp == cp) return k_emoji[m].img;\n"
            "        if (k_emoji[m].cp < cp) lo = m + 1; else hi = m - 1; }\n"
            "    return NULL;\n}\n")
with open(os.path.join(OUT, "emoji_noto.h"), "w") as o:
    o.write("#pragma once\n/* Otomatik üretildi: tools/emoji_uret.py. Noto Emoji, %dx%d ARGB8888, %d adet. */\n" % (SIZE, SIZE, len(items)))
    o.write("#include <lvgl.h>\n#include <stdint.h>\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n")
    o.write("#define EMOJI_NOTO_SIZE %d\n" % SIZE)
    o.write("const lv_image_dsc_t* emoji_noto_get(uint32_t cp);   /* yoksa NULL */\n")
    o.write("#ifdef __cplusplus\n}\n#endif\n")
print("tamam: %d emoji, %d bayt veri" % (len(items), sum(len(d) for _, d in items)))
