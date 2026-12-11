#!/usr/bin/env python3
"""konum_aktar.py — bir saatte öğrenilen Wi-Fi oda imzalarını başka saatlere aktarır (2026-12-07).

Aynı model, aynı çip, aynı anten varsayılır (imzalar dBm olarak doğrudan geçer).

Kullanım:
  python3 tools/konum_aktar.py oku  yerler.json [--port /dev/cu.usbmodemXXX]   # saatten dosyaya
  python3 tools/konum_aktar.py yaz  yerler.json [--port /dev/cu.usbmodemYYY]   # dosyadan saate
  python3 tools/konum_aktar.py kopyala --kaynak /dev/cu.usbmodemA --hedef /dev/cu.usbmodemB

Saat komutları: `konum disa` → "[konum] AKTAR <satır>"; `konum ice <satır>` → "[cmd] OK: konum ice ...".
Bağlanırken saat yeniden başlatılmaz (DTR/RTS düşük; nar_ekran.py ile aynı kalıp).
"""
import argparse
import glob
import json
import re
import sys
import time

import serial

ANSI = re.compile(r"\x1b\[[0-9;]*m")


def ac(port):
    if not port:
        p = sorted(glob.glob('/dev/cu.usbmodem*'))
        if not p:
            sys.exit('saat bulunamadi (/dev/cu.usbmodem*)')
        if len(p) > 1:
            sys.exit('birden fazla saat bagli; --port ile secin: ' + ', '.join(p))
        port = p[0]
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 0.1
    s.dsrdtr = True
    s.rts = False
    s.open()
    s.dtr = False
    time.sleep(0.4)
    s.read(500000)
    return s, port


def komut(s, c, bekle=1.5, bitis=None):
    s.write((c + '\n').encode())
    t0, buf = time.time(), b''
    while time.time() - t0 < bekle:
        buf += s.read(65536)
        if bitis and bitis.encode() in buf:
            time.sleep(0.2)
            buf += s.read(65536)
            break
    return ANSI.sub('', buf.decode('utf-8', 'replace')).splitlines()


def oku(port):
    s, port = ac(port)
    satirlar = [l.split('[konum] AKTAR ', 1)[1].strip()
                for l in komut(s, 'konum disa', 6, 'OK: konum disa') if '[konum] AKTAR ' in l]
    s.close()
    print(f'{port}: {len(satirlar)} yer okundu')
    for l in satirlar:
        print('  ', l.split('|', 1)[0], '-', l.count(',') + 1, 'AP')
    return satirlar


def yaz(port, satirlar):
    s, port = ac(port)
    ok = 0
    for l in satirlar:
        cevap = [x for x in komut(s, 'konum ice ' + l, 4, 'konum ice') if 'konum ice' in x]
        durum = cevap[-1] if cevap else '(cevap yok)'
        print('  ', l.split('|', 1)[0], '->', durum)
        ok += 'OK' in durum
    s.close()
    print(f'{port}: {ok}/{len(satirlar)} yer yuklendi')
    return ok == len(satirlar)


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('islem', choices=['oku', 'yaz', 'kopyala'])
    a.add_argument('dosya', nargs='?')
    a.add_argument('--port')
    a.add_argument('--kaynak')
    a.add_argument('--hedef')
    g = a.parse_args()
    if g.islem == 'oku':
        if not g.dosya:
            sys.exit('dosya adi gerekli')
        satirlar = oku(g.port)
        json.dump({'surum': 1, 'zaman': time.strftime('%Y-%m-%d %H:%M:%S'), 'yerler': satirlar},
                  open(g.dosya, 'w'), ensure_ascii=False, indent=1)
        print('yazildi:', g.dosya)
    elif g.islem == 'yaz':
        if not g.dosya:
            sys.exit('dosya adi gerekli')
        sys.exit(0 if yaz(g.port, json.load(open(g.dosya))['yerler']) else 1)
    else:
        if not g.kaynak or not g.hedef:
            sys.exit('--kaynak ve --hedef gerekli')
        sys.exit(0 if yaz(g.hedef, oku(g.kaynak)) else 1)


if __name__ == '__main__':
    main()
