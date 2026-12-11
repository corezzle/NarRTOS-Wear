#!/usr/bin/env python3
"""Race oyunu başlatıcı simgesi (2026-12-06): özgün piksel sanatı kırmızı spor araba, önden görünüş.

Çıktı: src/apps/race/race_icon.c — LVGL 9 ARGB8888, 70×70 (app_icon_gallery ile aynı başlık düzeni), saydam zemin.
Pillow yok: çizim karakter ızgarasından, 2× tamsayı ölçek; altta yumuşak gölge (yarı saydam).
Kullanım:  python3 tools/race_ikon_uret.py [--png onizleme.png]   (--png: launcher gradyanı üzerinde önizleme)
"""
import os
import struct
import sys
import zlib

W = H = 70
SC = 2  # sanat pikseli → 2×2 ekran pikseli

# Sol yarı (17 sütun); sağ yarı aynalanır → 34 sütun × 2 = 68 px. Spor araba önden: tavan, ön cam, aynalar,
# kaput ve tavanda beyaz yarış şeridi, farlar, ızgara, sinyal, plaka, lastikler.
HALF = [
    "...........kkkkkk",
    "..........kRhRRRs",
    ".........kRRRRRRs",
    "........kkkkkkkkk",
    ".......kwgwwwwwww",
    "......kwggwwwwwww",
    "..mm.kwggwwwwwwww",
    "..kkkkwggwwwwwwww",
    "...kwwgwwwwwwwwww",
    "..kkkkkkkkkkkkkkk",
    ".kRhhhRRRRRRRRRRs",
    "kRhRRRRRRRRRRRRRs",
    "kRRRRRRRRRRRRRRrs",
    "kkyyyykRRRRRRRRrs",
    "kkYyyykRRRRRRRrrs",
    "kRkkkkkRRRRRRrrrs",
    "kRRRRRRRkmmmmmmmm",
    "krrrrrrrkmkkmkkmk",
    "krrrrorrkmmmmmmmm",
    "kdddddddddddkpppp",
    "ktttttkdddddkpppp",
    "ktttttk.kkkkkkkkk",
    "ktTtTtk..........",
    ".kkkkk...........",
]
PAL = {
    "k": (0x1B, 0x14, 0x20),
    "R": (0xE5, 0x39, 0x35),
    "r": (0xA3, 0x1F, 0x1F),
    "d": (0x6E, 0x12, 0x14),
    "h": (0xFF, 0x8A, 0x80),
    "s": (0xF5, 0xF5, 0xF5),
    "w": (0x1F, 0x2E, 0x4D),
    "g": (0x8F, 0xC2, 0xF0),
    "y": (0xFF, 0xF4, 0xB0),
    "Y": (0xFF, 0xD2, 0x3F),
    "m": (0x4A, 0x4D, 0x57),
    "o": (0xFF, 0xA2, 0x4A),
    "p": (0xF2, 0xF2, 0xF2),
    "t": (0x16, 0x16, 0x1A),
    "T": (0x3A, 0x3A, 0x42),
}
# Launcher gradyanı (launcher_app.cpp Race satırı ile aynı tutulur): önizleme için
GRAD_TOP, GRAD_BOT = (0x3E, 0xE0, 0xC8), (0x0B, 0x7A, 0x8F)


def build():
    rows = [r + r[::-1] for r in HALF]
    assert all(len(r) == 34 for r in rows), [len(r) for r in rows]
    aw, ah = 34 * SC, len(rows) * SC
    ox, oy = (W - aw) // 2, 10
    px = [[(0, 0, 0, 0) for _ in range(W)] for _ in range(H)]
    # gölge: araç altında yassı elips, %35 siyah, kenarları 2 piksellik basamaklı
    cx, cy, rx, ry = W / 2 - 0.5, oy + ah - 1, 31.0, 5.0
    for y in range(H):
        for x in range(W):
            q = ((x - cx) / rx) ** 2 + ((y - cy) / ry) ** 2
            if q <= 1.0:
                a = 90 if q < 0.6 else 50
                px[y][x] = (0, 0, 0, a)
    for j, r in enumerate(rows):
        for i, ch in enumerate(r):
            if ch == ".":
                continue
            c = PAL[ch]
            for dy in range(SC):
                for dx in range(SC):
                    px[oy + j * SC + dy][ox + i * SC + dx] = (c[0], c[1], c[2], 255)
    return px


def c_source(px):
    data = bytearray()
    for row in px:
        for r, g, b, a in row:
            data += bytes([b, g, r, a])  # LVGL ARGB8888 bellek sırası: B G R A
    lines = ["  " + ", ".join("0x%02X" % v for v in data[i:i + 16]) + "," for i in range(0, len(data), 16)]
    return (
        "/* Otomatik üretildi: tools/race_ikon_uret.py — Race simgesi, özgün piksel sanatı (2026-12-06). */\n"
        '#include "../games/game_icons.h"\n\n'
        "static const uint8_t game_icon_race_map[] = {\n" + "\n".join(lines) + "\n};\n\n"
        "const lv_image_dsc_t game_icon_race = {\n"
        "  .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .flags = 0, "
        ".w = %d, .h = %d, .stride = %d },\n"
        "  .data_size = %d,\n"
        "  .data = game_icon_race_map,\n"
        "};\n" % (W, H, W * 4, W * H * 4)
    )


def preview_png(px, path, scale=4):
    """Launcher'daki gibi 102 px gradyan daire üzerinde (simge 70→102 ölçekli değil, 1:1 ortalı) × scale."""
    D = 102
    img = []
    for y in range(D):
        t = y / (D - 1)
        base = tuple(int(GRAD_TOP[k] + (GRAD_BOT[k] - GRAD_TOP[k]) * t) for k in range(3))
        row = []
        for x in range(D):
            inside = (x - 50.5) ** 2 + (y - 50.5) ** 2 <= 51 ** 2
            c = base if inside else (0, 0, 0)
            ix, iy = x - (D - W) // 2, y - (D - H) // 2
            if inside and 0 <= ix < W and 0 <= iy < H:
                r, g, b, a = px[iy][ix]
                c = tuple((c[k] * (255 - a) + (r, g, b)[k] * a) // 255 for k in range(3))
            row.append(c)
        img.append(row)
    raw = bytearray()
    for row in img:
        for _ in range(scale):
            raw.append(0)
            for c in row:
                raw += bytes(c) * scale
    w = h = D * scale

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b""))


if __name__ == "__main__":
    px = build()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out = os.path.join(root, "src", "apps", "race", "race_icon.c")
    with open(out, "w") as f:
        f.write(c_source(px))
    print("yazildi:", out)
    if "--png" in sys.argv:
        p = sys.argv[sys.argv.index("--png") + 1]
        preview_png(px, p)
        print("onizleme:", p)
