"""
pmic_dump.py: AXP2101'in (I2C 0x34) 0x00-0xFF register'larini SALT OKUR (2026-11-20).

Kart indirme kipine alinir (uygulama calismaz), I2C GPIO15 (SDA) / GPIO14 (SCL) uzerinden acik-drenaj
bit-bang ile okunur. Flash'a, eFuse'a ve PMIC'e HICBIR SEY YAZILMAZ; yalniz ESP'nin GPIO/IO_MUX
register'lari kullanilir, kart yeniden baslayinca silinir. Ayni pinleri kullanan Waveshare
ESP32-S3-Touch-AMOLED-2.06 kartinda da calisir (fabrika varsayilanlarini karsilastirmak icin).

Kullanim: python3 tools/pmic_dump.py [etiket]   -> ~/Desktop/NAR-kayitlar/teshis/<zaman>_pmic_<etiket>.txt
"""
import glob, os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nar_teshis as nt


def main():
    etiket = sys.argv[1] if len(sys.argv) > 1 else "kart"
    port = nt.port_bekle(30)
    if not port: print("USB portu yok"); sys.exit(2)
    import esptool
    esp = esptool.detect_chip(port, 115200, "default_reset", False, 7)
    mac = ':'.join(f'{x:02x}' for x in esp.read_mac())
    pin = nt.Pin(esp)
    try:
        pin.od_kur()
        sda, scl = pin.oku()
        if (sda, scl) != (1, 1):
            print(f"I2C hatti bos degil (SDA={sda} SCL={scl}); okunamaz"); sys.exit(3)
        satirlar = []
        hata = 0
        for taban in range(0, 256, 16):
            degerler = []
            for r in range(taban, taban + 16):
                v = nt.reg_oku(pin, 0x34, r)
                if v is None: hata += 1
                degerler.append("--" if v is None else f"{v:02X}")
            satirlar.append(f"{taban:02X}: " + " ".join(degerler))
    finally:
        try: pin.bitir()
        except Exception: pass
    baslik = f"AXP2101 dokum  etiket={etiket}  MAC={mac}  {time.strftime('%F %T')}  okunamayan={hata}"
    metin = baslik + "\n" + "\n".join(satirlar) + "\n"
    print(metin)
    d = os.path.expanduser("~/Desktop/NAR-kayitlar/teshis"); os.makedirs(d, exist_ok=True)
    f = os.path.join(d, time.strftime("%Y-%m-%d_%H-%M-%S") + f"_pmic_{etiket}.txt")
    open(f, "w").write(metin); print("kaydedildi:", f)
    try: esp.hard_reset()
    except Exception: pass


if __name__ == "__main__":
    main()
