#!/usr/bin/env python3
"""nar_ekran.py — saatten ekran görüntüsü al (komut: "ekran"), PNG yaz.

Kullanım: ~/.platformio/penv/bin/python tools/nar_ekran.py cikti.png ["kadran 4"]
İkinci argüman verilirse önce o komut gönderilir (ör. kadran seçimi), 1,5 sn beklenir.
RGB565 little-endian; Pillow gerekmez (zlib ile PNG).
"""
import base64, glob, struct, sys, time, zlib
import serial

def png(path, w, h, rgb):
    def ch(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    raw = b''.join(b'\x00' + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
                           + ch(b'IDAT', zlib.compress(raw, 6)) + ch(b'IEND', b''))

def main():
    out = sys.argv[1] if len(sys.argv) > 1 else 'ekran.png'
    # yeniden başlatmadan bağlan (DTR/RTS darbesi USB-JTAG'da reset üretir; nar_crash.sh kalıbı)
    p = serial.Serial(); p.port = glob.glob('/dev/cu.usbmodem*')[0]; p.baudrate = 115200; p.timeout = 0.3
    p.dsrdtr = True; p.rts = False; p.open(); time.sleep(0.05); p.dtr = False; p.dsrdtr = False
    time.sleep(0.4); p.read(200000)
    if len(sys.argv) > 2:
        p.write((sys.argv[2] + '\n').encode()); time.sleep(1.5); p.read(200000)
    p.write(b'ekran\n')
    buf = b''; t0 = time.time()
    while time.time() - t0 < 40:
        buf += p.read(65536)
        if b'@SON' in buf: break
    lines = buf.decode(errors='replace').splitlines()
    hdr = [l for l in lines if l.startswith('@EKRAN')]
    if not hdr: sys.exit('ekran basligi yok')
    _, w, h, stride = hdr[-1].split(); w, h, stride = int(w), int(h), int(stride)
    i = lines.index(hdr[-1])
    data = b''
    for l in lines[i + 1:]:
        if l.startswith('@SON'): break
        if l.startswith('@'): data += base64.b64decode(l[1:])
    if len(data) < stride * h: sys.exit('eksik veri: %d / %d' % (len(data), stride * h))
    rgb = bytearray(w * h * 3)
    for y in range(h):
        for x in range(w):
            v = data[y * stride + 2 * x] | (data[y * stride + 2 * x + 1] << 8)
            o = (y * w + x) * 3
            rgb[o] = ((v >> 11) & 31) * 255 // 31; rgb[o + 1] = ((v >> 5) & 63) * 255 // 63; rgb[o + 2] = (v & 31) * 255 // 31
    png(out, w, h, bytes(rgb)); print(out, w, h)

main()
