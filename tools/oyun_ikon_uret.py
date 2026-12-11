#!/usr/bin/env python3
"""Nar Quest başlatıcı simgesi üretici (2026-12-06).

Özgün piksel sanatı: kahraman Nar (küçük, yuvarlak nar; altın taç biçimli çanak, iki nokta göz, minik bacaklar)
zıplarken, solda hız çizgileri, sol üstte bir nar tanesi. 14×14 karakter dizisi 5× büyütülür → 70×70 LVGL 9
ARGB8888 (bellek sırası B, G, R, A; galeri simgesiyle aynı). Sanat dışı pikseller alfa 0 (başlatıcı simgeyi gök
mavisi daire üstüne çizer). Pillow gerekmez.

Kullanım: python3 tools/oyun_ikon_uret.py [--onizleme cikti.png]
Çıktı: src/apps/games/platform_icon.c
"""
import os
import struct
import sys
import zlib

SCALE = 5

# '.' saydam. Satırlar eşit uzunlukta olmalı (aşağıda denetlenir).
ART = [
    "..............",
    "......y.yy.y..",
    ".r.....yYYy...",
    "rwr...RRRRRR..",
    ".R...RpprrrrR.",
    "....RpwrrkrkrR",
    "lll.RprrrkrkrR",
    "....RrrrrrrrrR",
    ".lllRrrrrrrrdR",
    ".....RrrrrddR.",
    "lll...RRRRRR..",
    ".......k..k...",
    "......k....k..",
    "..............",
]

# (R, G, B, A)
PAL = {
    "y": (0xFF, 0xC8, 0x3D, 255),   # taç (altın)
    "Y": (0xC8, 0x8A, 0x12, 255),   # taç gölgesi
    "R": (0x8E, 0x10, 0x30, 255),   # gövde dış çizgisi
    "r": (0xE8, 0x34, 0x4E, 255),   # gövde (nar kırmızısı)
    "d": (0xB8, 0x1E, 0x3C, 255),   # alt gölge
    "p": (0xFF, 0x8F, 0xA0, 255),   # parlama
    "w": (0xFF, 0xFF, 0xFF, 255),   # parlak nokta
    "k": (0x1A, 0x0A, 0x10, 255),   # göz / bacak
    "l": (0xFF, 0xFF, 0xFF, 150),   # hız çizgisi (yarı saydam)
}


def build():
    w = len(ART[0])
    for i, row in enumerate(ART):
        assert len(row) == w, f"satir {i} uzunlugu {len(row)} != {w}"
        for ch in row:
            assert ch == "." or ch in PAL, f"bilinmeyen renk anahtari {ch!r}"
    W, H = w * SCALE, len(ART) * SCALE
    px = []
    for y in range(H):
        row = ART[y // SCALE]
        for x in range(W):
            ch = row[x // SCALE]
            px.append(PAL[ch] if ch != "." else (0, 0, 0, 0))
    return W, H, px


def write_c(W, H, px, path):
    data = bytearray()
    for (r, g, b, a) in px:
        data += bytes((b, g, r, a))
    lines = []
    for i in range(0, len(data), 16):
        lines.append("  " + ", ".join(f"0x{v:02X}" for v in data[i:i + 16]) + ",")
    with open(path, "w") as f:
        f.write("/* Otomatik üretildi: tools/oyun_ikon_uret.py — Nar Quest simgesi, özgün piksel sanatı (2026-12-06). */\n")
        f.write("#include <lvgl.h>\n\n")
        f.write("static const uint8_t game_icon_platform_map[] = {\n")
        f.write("\n".join(lines) + "\n};\n\n")
        f.write("const lv_image_dsc_t game_icon_platform = {\n")
        f.write(f"  .header = {{ .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .flags = 0, "
                f".w = {W}, .h = {H}, .stride = {W * 4} }},\n")
        f.write(f"  .data_size = {len(data)},\n")
        f.write("  .data = game_icon_platform_map,\n};\n")


def write_png(W, H, px, path, bg=((0x6C, 0xC8, 0xFF), (0x2A, 0x7B, 0xE0))):
    """Önizleme: başlatıcıdaki gibi dikey geçişli daire üstünde (yalnız göz kontrolü için)."""
    pad = 7
    S = W + 2 * pad
    raw = bytearray()
    for y in range(S):
        raw.append(0)
        t = y / (S - 1)
        top, bot = bg
        bgc = tuple(int(top[i] + (bot[i] - top[i]) * t) for i in range(3))
        for x in range(S):
            dx, dy = x - S / 2 + 0.5, y - S / 2 + 0.5
            c = bgc if dx * dx + dy * dy <= (S / 2) ** 2 else (0, 0, 0)
            ix, iy = x - pad, y - pad
            if 0 <= ix < W and 0 <= iy < H:
                r, g, b, a = px[iy * W + ix]
                c = tuple(int(c[i] * (255 - a) / 255 + (r, g, b)[i] * a / 255) for i in range(3))
            raw += bytes(c)

    def chunk(tag, body):
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", S, S, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


if __name__ == "__main__":
    W, H, px = build()
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "apps", "games", "platform_icon.c")
    write_c(W, H, px, os.path.normpath(out))
    if "--onizleme" in sys.argv:
        write_png(W, H, px, sys.argv[sys.argv.index("--onizleme") + 1])
    print(f"{W}x{H} ARGB8888 -> {os.path.normpath(out)}")
