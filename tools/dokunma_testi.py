"""Kadran dokunma / geçiş çakışma testi (gerçek dokunma hattından sentetik dokunuşlar).

Kullanım:
    python3 tools/dokunma_testi.py                 # 8 kadranın hepsi (~12 dk)
    python3 tools/dokunma_testi.py --kadran 3-6    # yalnız Modular..Readiness
    python3 tools/dokunma_testi.py --kadran 0,2,6
Saat USB'de olmalı; port açılışı saati yeniden başlatmaz.

Her kadranda: yatay/dikey kaydırma, üst kenar (kontrol merkezi / bildirim perdesi), uzun basış (seçici),
göstergelere dokunma, titrek dokunuş, gösterge üstünden başlayan kaydırma (uygulama açmamalı).
Ekran kapalıyken ilk dokunuş yalnız uyandırır (doğru davranış); bu yüzden her hareketten önce "wake".

2026-12-06: üst kenar y=55/75'ten başlayan kontrol merkezi / bildirim jestleri eklendi (elle kullanım).
2026-12-07 watchOS 10+ düzeni: kadranda üst kenardan aşağı TÜM GENİŞLİKTE bildirim perdesi (sol yarı artık kontrol
merkezi değil); kontrol merkezi alt tuşla (`tus alt`, 2026-12-08; üst tuş = geri). Perdeler kapatma yönünde sürüklenince parmağı
izler (bildirim perdesi yukarı; kontrol merkezi 2026-12-07'den beri alttan girer, AŞAĞI): kısa / yavaş çekiş geri
yaylanır, uzun ya da hızlı çekiş kapatır. Sonda bir kez perde_testi() (7 adım).
2026-12-06 sağlamlaştırma (uzun koşuda seri okuma boş dönüyordu, saat sağlamdı):
- port ÖZEL açılır + kilit dosyası: aynı anda ikinci bir süreç (arta kalan test, kom.py, nar_ekran.py) portu okuyamaz
- her komuttan önce giriş tamponu boşaltılır; cevap beklenen kalıp gelene kadar okunur (sabit pencere değil)
- cevap gelmezse port bir kez yeniden açılır; yine yoksa adım BAĞLANTI sayılır (HATA değil);
  üst üste 3 bağlantı kaybında test durur ve o ana kadarki sonucu yazar
- çıkış kodu: 0 = hepsi geçti, 1 = davranış hatası var, 2 = bağlantı yüzünden yarım kaldı
"""
import argparse, fcntl, glob, os, re, signal, sys, tempfile, time

import serial

ap = argparse.ArgumentParser()
ap.add_argument("--kadran", default="0-7", help="ör. 3-7 ya da 0,2,7")
ap.add_argument("--port", default=None)
args = ap.parse_args()

def kadranlar(spec):
    out = []
    for part in spec.split(","):
        if "-" in part:
            a, b = part.split("-"); out += list(range(int(a), int(b) + 1))
        elif part.strip():
            out.append(int(part))
    return [k for k in out if 0 <= k <= 7]   # 2026-12-08: 7 = Location (varsayılan kadran) da test edilir

FACES = kadranlar(args.kadran)

# ── tek kullanım kilidi ────────────────────────────────────────────────────
_lock = open(os.path.join(tempfile.gettempdir(), "nar_seri_test.lock"), "w")
try:
    fcntl.flock(_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
except OSError:
    sys.exit("baska bir dokunma testi calisiyor (kilit alinamadi)")

PORT = args.port or (glob.glob("/dev/cu.usbmodem*") or [None])[0]
if not PORT:
    sys.exit("saat bulunamadi (/dev/cu.usbmodem* yok)")

p = None

def ac():
    """Saati yeniden başlatmadan aç (DTR/RTS hilesi), portu özel kilitle."""
    global p
    s = serial.Serial(); s.port = PORT; s.baudrate = 115200; s.timeout = 0.1; s.exclusive = True
    s.dsrdtr = True; s.rts = False
    s.open(); time.sleep(0.05); s.dtr = False; s.dsrdtr = False; time.sleep(0.3)
    s.reset_input_buffer()
    p = s

def kapat(signum, frame):
    """Durdurulunca portu bırak (arta kalan süreç portu tutmasın)."""
    try:
        if p and p.is_open: p.close()
    finally:
        sys.exit(130)

signal.signal(signal.SIGINT, kapat)
signal.signal(signal.SIGTERM, kapat)

try:
    ac()
except serial.SerialException as e:
    sys.exit(f"port acilamadi ({e}); baska bir program portu tutuyor olabilir")

def strip(b): return re.sub(r"\x1b\[[0-9;]*m", "", b.decode(errors="replace"))

def cmd(c, w=1.0, bekle=None):
    """Komut gönder; w sn boyunca (bekle kalıbı verilirse o gelince) okunanı döndür."""
    try:
        p.reset_input_buffer()
        if c.startswith(("tap", "drag")):   # ekran kapalıysa ilk dokunuş yalnız uyandırır: önce uyandır
            p.write(b"wake\n"); time.sleep(0.35); p.reset_input_buffer()
        p.write((c + "\n").encode()); t = time.time(); buf = b""
        while time.time() - t < w:
            buf += p.read(8192)
            if bekle and re.search(bekle, strip(buf)): break
        return strip(buf)
    except (serial.SerialException, OSError):
        return ""

ardisik_kopma = 0

def current():
    """Önde olan uygulama; cevap yoksa portu bir kez yeniden açıp tekrar dener, yine yoksa '?'."""
    global ardisik_kopma
    for deneme in range(2):
        m = re.search(r"current=(\w+)", cmd("app current", 2.5, r"current=\w+"))
        if m:
            ardisik_kopma = 0
            return m.group(1)
        try:
            p.close()
        except Exception:
            pass
        time.sleep(0.5)
        try:
            ac()
        except serial.SerialException:
            time.sleep(1.0)
    ardisik_kopma += 1
    return "?"

def home(face):
    cmd("perde kapat", 0.4)   # 2026-12-07: açık kalan perde / kadran seçici sonraki adımları bozmasın
    for _ in range(4):
        if current() in ("watchface", "?"): break
        cmd("app back", 0.9)
    if current() not in ("watchface", "?"): cmd("app launch watchface", 1.2)
    cmd("kadran %d" % face, 1.0, r"OK: kadran")

# Kadran 3..7 = Modular çeşit 0..4; HIT tablolarından (merkez, beklenen uygulama)
HITS = {
    3: [((102, 92), "weather"), ((205, 92), "weather"), ((308, 92), "health"), ((205, 306), "health"),
        ((102, 424), "health"), ((205, 424), "health")],
    4: [((205, 92), "health"), ((298, 100), "health"), ((112, 410), "alarm"), ((205, 418), "weather"),
        ((298, 410), "notifications")],
    5: [((205, 84), "health"), ((253, 312), "weather"), ((112, 420), "health"), ((205, 420), "weather"),
        ((298, 420), "weather")],
    6: [((205, 259), "health"), ((103, 390), "health"), ((206, 390), "health"), ((309, 390), "weather")],
    7: [((130, 92), "location"), ((73, 418), "health"), ((205, 418), "health"), ((337, 418), "weather")],
}
NAMES = {0: "Analog", 1: "Digital", 2: "Activity", 3: "Modular", 4: "Ultra", 5: "Golden", 6: "Readiness", 7: "Location"}
fails = []; kopuk = []; total = 0

class Koptu(Exception):
    pass

def check(face, test, got, ok, extra=""):
    global total
    total += 1
    if "?" in str(got):
        tag = "BAGLANTI"; kopuk.append(f"{NAMES[face]} {test}")
    else:
        tag = "OK " if ok else "HATA"
    line = f"[{tag}] {NAMES[face]:9s} {test:38s} -> {got} {extra}"
    print(line, flush=True)
    if tag == "HATA": fails.append(line)
    if ardisik_kopma >= 3:
        raise Koptu()

def kadran_testi(face):
    home(face)
    # yatay kaydırmalar (ekran ortasından)
    cmd("drag 120 250 300 250 250", 1.4); a = current()
    check(face, "saga kaydir (orta)", a, a in ("launcher", "watchface", "card")); home(face)
    cmd("drag 300 250 120 250 250", 1.4); b = current()
    check(face, "sola kaydir (orta)", b, b in ("launcher", "watchface", "card"))   # 2026-12-06: sola = kartvizit
    home(face)   # 2026-12-07: eskiden yorumun içinde kalmıştı → sonraki dikey adım kartvizitte koşuyordu
    check(face, "iki yonden biri menuyu aciyor", f"{a}/{b}", "launcher" in (a, b))
    # dikey (orta): hicbir sey acilmamali
    s = cmd("drag 205 330 205 150 250", 1.4); c = current()
    check(face, "yukari kaydir (orta) bos", c, c == "watchface" and "cc=1" not in s); home(face)
    s = cmd("drag 205 150 205 330 250", 1.4); c = current()
    check(face, "asagi kaydir (orta) bos", c, c == "watchface"); home(face)
    # ust kenar (2026-12-07 watchOS 10+): tum genislik -> bildirim perdesi; uygulama acmamali
    s = cmd("drag 100 12 100 220 300", 1.6)
    nc = "NotifCtr: acildi" in s
    c = current()
    check(face, "ust kenar sol asagi (bildirim)", c, c == "watchface" and nc, "(log: %s)" % ("bildirim" if nc else "-"))
    cmd("drag 205 420 205 60 250", 1.2); home(face)
    s = cmd("drag 320 12 320 220 300", 1.6); c = current()
    check(face, "ust kenar sag asagi (bildirim)", c, c == "watchface")
    cmd("drag 205 420 205 60 250", 1.2); home(face)
    # 2026-12-06: elle kullanıma benzer üst kenar jestleri. Gerçek parmak çerçeveden kayarak girer, ilk örnek y=50-80'e
    # düşer; eski test y=12'den başladığı için bant 40 px iken kontrol merkezi elle açılmıyordu ama test geçiyordu.
    for y0 in (35, 50):   # bant 64 px (ui_service TOP_EDGE_PX); ilk örnek ~5-10 px aşağıda okunabiliyor
        s = cmd(f"drag 100 {y0} 100 260 300", 1.6)
        acik = "NotifCtr: acildi" in s and "ControlCenter: acildi" not in s
        c = current()
        check(face, f"ust kenar sol y={y0} -> bildirim", c, c == "watchface" and acik, "(log: %s)" % ("bildirim" if acik else "-"))
        cmd("drag 205 420 205 60 250", 1.2); home(face)
    s = cmd("drag 320 50 320 260 300", 1.6); c = current()
    check(face, "ust kenar sag y=50 -> bildirim", c, c == "watchface" and "NotifCtr: acildi" in s)
    cmd("drag 205 420 205 60 250", 1.2); home(face)
    # uzun basis ortada -> kadran secici
    s = cmd("tap 205 250 900", 3.5, r"kadran secici acildi")   # 2026-12-06: seçici ~0,7 sn'de açılıyor; 2 sn sınırdaydı
    sel = "kadran secici acildi" in s
    check(face, "uzun basis orta -> secici", current(), sel)
    if sel: cmd("tap 205 251 80", 1.6)
    home(face)

    for (x, y), app in HITS.get(face, []):
        t = f"({x},{y})"
        # bildirimler bu derlemede uygulama değil, kadranın üstüne inen perde (NotifCtr) olarak açılır
        def opened(out, c): return ("NotifCtr: acildi" in out) if app == "notifications" else (c == app)
        def close_sheet():
            if app == "notifications": cmd("drag 205 420 205 60 250", 1.2)
        o = cmd(f"tap {x} {y} 80", 1.6); c = current()
        check(face, f"dokun {t} -> {app}", c, opened(o, c)); close_sheet(); home(face)
        o = cmd(f"drag {x} {y} {x+7} {y+6} 160", 1.6); c = current()
        check(face, f"titrek dokunus {t} -> {app}", c, opened(o, c)); close_sheet(); home(face)
        for dx in (170, -170):
            x1 = max(5, min(405, x + dx))
            cmd(f"drag {x} {y} {x1} {y} 250", 1.5); c = current()
            check(face, f"yatay kaydir {t} {'+' if dx>0 else '-'} (uyg. acmamali)", c, c != app); home(face)
        y1 = max(5, y - 150) if y > 200 else y + 150
        o = cmd(f"drag {x} {y} {x} {y1} 250", 1.5); c = current()
        cc = "ControlCenter: acildi" in o or "NotifCtr: acildi" in o
        check(face, f"dikey kaydir {t} (uyg./CC acmamali)", c, c == "watchface" and not cc, "(CC/bildirim acildi)" if cc else "")
        if cc: cmd("drag 205 420 205 60 250", 1.2)   # açık kalıp sonrakileri bozmasın
        home(face)
        s = cmd(f"tap {x} {y} 900", 3.5, r"kadran secici acildi"); c = current()
        sel = "kadran secici acildi" in s
        check(face, f"uzun basis {t} -> secici, uyg. yok", c, sel and c == "watchface")
        if sel: cmd("tap 205 251 80", 1.6)
        home(face)

def perde_testi():
    """2026-12-07 watchOS 10+: yan tuş = kontrol merkezi (alttan girer, aşağı çekişle kapanır); bildirim perdesi alttan
    yukarı parmakla kapanır; uygulamada üst kenar boş."""
    face = FACES[0]
    home(face)
    s = cmd("tus alt", 1.6, r"ControlCenter: acildi")
    check(face, "yan tus kisa -> kontrol merk.", current(), "ControlCenter: acildi" in s)
    s = cmd("tus alt", 1.6, r"ControlCenter: kapandi")
    check(face, "yan tus tekrar -> kontrol merk. kapanir", current(), "ControlCenter: kapandi" in s)
    cmd("tus alt", 1.6, r"ControlCenter: acildi")
    s = cmd("drag 205 80 205 120 700", 1.8, r"perde birakildi")   # kısa ve yavaş: geri yaylanmalı
    check(face, "CC kisa asagi cekis -> geri yaylanir", current(), "birakildi: CC" in s and "geri" in s and "kapandi" not in s)
    s = cmd("drag 205 80 205 320 300", 1.8, r"ControlCenter: kapandi")
    check(face, "CC uzun asagi cekis -> kapanir", current(), "ControlCenter: kapandi" in s)
    home(face)
    cmd("drag 205 30 205 260 300", 1.6, r"NotifCtr: acildi")
    s = cmd("drag 205 470 205 415 700", 1.8, r"perde birakildi")
    check(face, "bildirim kisa yukari cekis -> geri yaylanir", current(), "birakildi: bildirim" in s and "geri" in s)
    s = cmd("drag 205 470 205 200 300", 1.8, r"NotifCtr: kapandi")
    check(face, "bildirim uzun yukari cekis -> kapanir", current(), "NotifCtr: kapandi" in s)
    home(face)
    # 2026-12-08: Ayarlar son açık alt sayfadan devam eder; App View sayfasında bu sürükleme "List View" satırında
    # bitip menüyü Liste'ye çeviriyordu → önce üst tuş (geri: alt sayfadan ana listeye ya da uygulamadan çıkış)
    cmd("app launch settings", 1.5)
    cmd("tus ust", 1.2)
    cmd("app launch settings", 1.5)
    s = cmd("drag 205 30 205 260 300", 1.6)
    c = current()
    check(face, "uygulamada ust kenar -> perde yok", c, "NotifCtr: acildi" not in s and "ControlCenter: acildi" not in s)
    home(face)

yarim = False
try:
    for face in FACES:
        kadran_testi(face)
    if FACES:
        perde_testi()
except Koptu:
    yarim = True
    print("\nBAGLANTI KOPTU: ust uste 3 cevapsiz adim; test durduruldu (saat icin `info` ile kontrol edin).")
finally:
    try:
        p.close()
    except Exception:
        pass

print(f"\nTOPLAM {total} adim, {len(fails)} hata, {len(kopuk)} baglanti kaybi" + (" (YARIM)" if yarim else ""))
for f in fails: print(f)
sys.exit(2 if (yarim or kopuk) else (1 if fails else 0))
