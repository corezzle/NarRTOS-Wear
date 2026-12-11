#!/usr/bin/env python3
"""
nar_teshis.py: NAR-ESP32S3 donanım teşhisi (2026-11-14). Çağıran: tools/nar_teshis.sh

Flash'a ve eFuse'a hiçbir şey yazmaz. Yalnız çevre birimi register'larına yazar (GPIO/IO_MUX); kart
çıkarılıp takılınca hepsi silinir. Esptool stub yüklenmez (bu SiP'te stub sorunlu): ROM ile konuşulur.

1. Uygulama aşaması (kart açıksa): açılış kontrol listesindeki I2C/ES7210 satırları ve `get temp`.
2. ROM aşaması (kart indirme kipine alınır, uygulama çalışmaz):
   a. SDA (GPIO15) / SCL (GPIO14) seviyesi: serbest, iç pull-up, iç pull-down.
   b. Sürme testi: bacak en düşük akımla (~5 mA) 1'e ve 0'a sürülür, geri okunur. 1'e sürülürken 0 okunuyorsa
      hat GND'ye kısa ya da bir yonga tarafından tutuluyor (veya ped bozuk).
   c. Hat kurtarma: SCL'ye 9 darbe + STOP.
   d. I2C taraması (yalnız hat boştaysa): bilinen adresler, açık-drenaj bit-bang, yazılımdan bağımsız.
      PMIC cevap verirse durum register'ları okunur.
Kullanım: tools/nar_teshis.sh [--hizli]   (--hizli: uygulama aşaması atlanır)
"""
import glob, os, sys, time

D = os.path.expanduser("~/.platformio/packages/tool-esptoolpy")
sys.path.insert(0, D)

SDA, SCL = 15, 14
IOMUX = {14: 0x6000903C, 15: 0x60009040}
GPIO_OUT_W1TC, GPIO_EN_W1TS, GPIO_EN_W1TC, GPIO_OUT_W1TS = 0x6000400C, 0x60004024, 0x60004028, 0x60004008
GPIO_IN = 0x6000403C
OUT_SEL = lambda n: 0x60004554 + 4 * n
# IO_MUX alanları: FUN_WPD bit7, FUN_WPU bit8, FUN_IE bit9, FUN_DRV bit10-11 (0 = ~5 mA), MCU_SEL bit12-14 (1 = GPIO)
IE, WPU, WPD, GPIO_FN = 0x200, 0x100, 0x080, 0x1000
ADRESLER = [(0x40, "ES7210 mikrofon ADC"), (0x18, "ES8311 hoparlör kodek"), (0x34, "AXP2101 PMIC"),
            (0x68, "ICM42670 IMU (1,8 V)"), (0x51, "PCF85063 RTC"), (0x15, "CST820 dokunmatik"), (0x38, "FT3168 dokunmatik")]
ANAHTAR = ("ES7210", "ES8311", "I2C", "PMIC", "AXP", "IMU", "RTC", "Mik", "cevap yok", "HATA", "FAIL", "brownout", "rst:")

def port_bekle(sn=60):
    t = time.time()
    while time.time() - t < sn:
        g = glob.glob("/dev/cu.usbmodem*")
        if g: return g[0]
        time.sleep(0.2)
    return None

def baslik(s): print(f"\n=== {s} ===", flush=True)

def uygulama_asamasi(port):
    import serial
    baslik("1. Uygulama (açılış listesi, sıcaklık)")
    p = serial.Serial(); p.port = port; p.baudrate = 115200; p.timeout = 0.05; p.dtr = False; p.rts = False
    try: p.open()
    except Exception as e: print("port açılamadı:", e); return
    b = b""; t = time.time(); son = None
    while time.time() - t < 45:
        try: b += p.read(65536)
        except Exception as e: print("USB koptu:", e); return
        if son is None and b"CHECKLIST" in b: son = time.time()
        if son and time.time() - son > 4: break
        if not b and time.time() - t > 6: break          # kart çoktan açık ve sessiz: liste kaçtı
    import re
    s = re.sub(r"\x1b\[[0-9;]*m", "", b.decode("utf-8", "replace"))
    if not s.strip(): print("açılış görülmedi (kart önceden açıktı). Açılış listesi için kartı çıkarıp takıp yeniden çalıştırın.")
    else:
        satir = [l.strip() for l in s.splitlines() if any(k in l for k in ANAHTAR)]
        for l in satir[:40]: print("  ", l[:150])
        if not satir: print("  ilgili satır yok")
    try:
        p.reset_input_buffer(); p.write(b"get temp\r\n"); t = time.time(); c = b""
        while time.time() - t < 3:
            c += p.read(4096)
            if b"sicaklik" in c and b"\n" in c[c.find(b"sicaklik"):]: break
        for l in c.decode("latin1").splitlines():
            if "sicaklik" in l: print("  ", l[l.find("[cmd]"):].strip()[:150])
    except Exception as e: print("sıcaklık okunamadı:", e)
    p.close()

class Pin:
    def __init__(s, esp): s.e = esp
    def r(s, a): return s.e.read_reg(a)
    def w(s, a, v): s.e.write_reg(a, v)
    def oku(s): v = s.r(GPIO_IN); return (v >> SDA) & 1, (v >> SCL) & 1
    def mux(s, n, v): s.w(IOMUX[n], v)
    # açık-drenaj: çıkış verisi 0, "0" = çıkış açık, "1" = çıkış kapalı (dış pull-up çeker)
    def od_kur(s):
        for n in (SDA, SCL):
            s.w(OUT_SEL(n), 0x100); s.w(GPIO_EN_W1TC, 1 << n); s.w(GPIO_OUT_W1TC, 1 << n); s.mux(n, GPIO_FN | IE)
    def dus(s, n): s.w(GPIO_EN_W1TS, 1 << n)
    def birak(s, n): s.w(GPIO_EN_W1TC, 1 << n)
    def scl_birak(s):
        s.birak(SCL)
        for _ in range(20):
            if s.oku()[1]: return True
        return False                                       # saat uzatma ya da takılı SCL
    def bitir(s):
        s.w(GPIO_EN_W1TC, (1 << SDA) | (1 << SCL))
        for n in (SDA, SCL): s.mux(n, IE)

def i2c_bayt(pin, b):
    for i in range(7, -1, -1):
        (pin.birak if (b >> i) & 1 else pin.dus)(SDA)
        if not pin.scl_birak(): return None
        pin.dus(SCL)
    pin.birak(SDA)
    if not pin.scl_birak(): return None
    ack = pin.oku()[0] == 0
    pin.dus(SCL)
    return ack

def i2c_oku_bayt(pin, son):
    v = 0; pin.birak(SDA)
    for _ in range(8):
        pin.scl_birak(); v = (v << 1) | pin.oku()[0]; pin.dus(SCL)
    (pin.birak if son else pin.dus)(SDA); pin.scl_birak(); pin.dus(SCL); pin.birak(SDA)
    return v

def basla(pin): pin.birak(SDA); pin.scl_birak(); pin.dus(SDA); pin.dus(SCL)
def dur(pin): pin.dus(SDA); pin.scl_birak(); pin.birak(SDA)

def reg_oku(pin, adr, reg):
    basla(pin)
    if not i2c_bayt(pin, adr << 1): dur(pin); return None
    i2c_bayt(pin, reg); basla(pin)
    if not i2c_bayt(pin, (adr << 1) | 1): dur(pin); return None
    v = i2c_oku_bayt(pin, True); dur(pin); return v

def rom_asamasi(port):
    import esptool
    baslik("2. ROM (indirme kipi, uygulama çalışmıyor)")
    try: esp = esptool.detect_chip(port, 115200, "default_reset", False, 7)
    except Exception as e: print("ROM'a bağlanılamadı:", e); return 3
    print(f"  yonga {esp.get_chip_description()}, MAC {':'.join(f'{x:02x}' for x in esp.read_mac())}")
    pin = Pin(esp); sonuc = {}
    try:
        baslik("2a. Hat seviyeleri (1 = yüksek)")
        for ad, ek in (("serbest", 0), ("iç pull-up", WPU), ("iç pull-down", WPD)):
            pin.mux(SDA, IE | ek); pin.mux(SCL, IE | ek); time.sleep(0.01)
            sda, scl = pin.oku(); sonuc[ad] = (sda, scl); print(f"  {ad:13s} SDA={sda}  SCL={scl}")
        pin.mux(SDA, IE); pin.mux(SCL, IE)

        baslik("2b. Sürme testi (~5 mA, kısa süre)")
        bozuk = {}
        for n, ad in ((SDA, "SDA"), (SCL, "SCL")):
            pin.w(OUT_SEL(n), 0x100); pin.mux(n, GPIO_FN | IE)
            pin.w(GPIO_OUT_W1TS, 1 << n); pin.w(GPIO_EN_W1TS, 1 << n); bir = (pin.r(GPIO_IN) >> n) & 1
            pin.w(GPIO_OUT_W1TC, 1 << n); sifir = (pin.r(GPIO_IN) >> n) & 1
            pin.w(GPIO_EN_W1TC, 1 << n); pin.mux(n, IE)
            durum = "sağlam" if (bir, sifir) == (1, 0) else ("1 sürülemiyor: hat GND'ye kısa / bir yonga tutuyor / ped bozuk" if bir == 0
                     else "0 sürülemiyor: hat besleme rayına kısa / ped bozuk")
            bozuk[ad] = (bir, sifir) != (1, 0)
            print(f"  {ad}: 1 sürülünce {bir}, 0 sürülünce {sifir} → {durum}")

        baslik("2c. Hat kurtarma (SCL 9 darbe + STOP)")
        pin.od_kur()
        if bozuk["SCL"]: print("  atlandı: SCL sürülemiyor")
        else:
            for _ in range(9):
                pin.dus(SCL); pin.scl_birak()
                if pin.oku()[0]: break
            dur(pin); sda, scl = pin.oku(); print(f"  sonrası SDA={sda} SCL={scl} → {'hat boş' if (sda, scl) == (1, 1) else 'hat hâlâ tutuluyor'}")

        baslik("2d. I2C taraması (bit-bang, yazılımdan bağımsız)")
        sda, scl = pin.oku()
        if (sda, scl) != (1, 1): print(f"  atlandı: hat boş değil (SDA={sda} SCL={scl})")
        else:
            for adr, ad in ADRESLER:
                basla(pin); a = i2c_bayt(pin, adr << 1); dur(pin)
                print(f"  0x{adr:02X} {ad:24s} {'VAR' if a else ('SCL takıldı' if a is None else 'yok')}")
            v0, v1 = reg_oku(pin, 0x34, 0x00), reg_oku(pin, 0x34, 0x01)
            if v0 is not None:
                print(f"  PMIC durum0 0x00=0x{v0:02X} (VBUS {'var' if v0 & 0x20 else 'yok'}, pil {'var' if v0 & 0x08 else 'yok'}), durum1 0x01=0x{(v1 or 0):02X}")
                for reg, ad in ((0x20, "açılış nedeni"), (0x21, "KAPANIŞ nedeni"), (0x18, "şarj/gösterge"), (0x16, "VBUS akım limiti"), (0x22, "kapanma ayarı"), (0x90, "LDO açık bitleri"), (0x80, "DCDC açık bitleri"), (0x48, "IRQ0"), (0x49, "IRQ1"), (0x4A, "IRQ2")):
                    v = reg_oku(pin, 0x34, reg); print(f"  PMIC 0x{reg:02X} {ad}: " + ("okunamadı" if v is None else f"0x{v:02X}"))
    finally:
        try: pin.bitir()
        except Exception: pass

    baslik("Özet")
    s = sonuc.get("iç pull-up", (1, 1)); d = sonuc.get("iç pull-down", (0, 0))
    if bozuk.get("SCL"): print("  SCL ARIZALI: ESP 1'e sürerken bile 0. Ölçün: enerjisizken SCL-GND direnci, enerjiliyken SCL gerilimi (~0,6 V ise beslemesiz yonga diyotu, önce 1,8 V IMU sökülür).")
    if bozuk.get("SDA"): print("  SDA ARIZALI: sürülen seviye geri okunmuyor. Ölçün: SDA-GND / SDA-3V3 direnci.")
    if not bozuk.get("SCL") and not bozuk.get("SDA"):
        print("  SDA/SCL pedleri sağlam." + (" Dış pull-up'lar çalışıyor." if d == (1, 1) else f" Dış pull-up eksik ya da rayı kapalı (pull-down ile SDA={d[0]} SCL={d[1]})."))
    try: esp.hard_reset(); print("  kart yeniden başlatıldı (uygulama).")
    except Exception: print("  kartı BOOT'a basmadan çıkarıp takın.")
    return 1 if (bozuk.get("SCL") or bozuk.get("SDA")) else 0

def main():
    port = port_bekle()
    if not port: print("USB portu yok: kablo/port değiştirin (yalnız şarj kabloları veri taşımaz)."); sys.exit(2)
    print(f"port {port}  ({time.strftime('%F %T')})")
    if "--hizli" not in sys.argv: uygulama_asamasi(port)
    port = port_bekle(10) or port
    sys.exit(rom_asamasi(port))

if __name__ == "__main__":
    main()
