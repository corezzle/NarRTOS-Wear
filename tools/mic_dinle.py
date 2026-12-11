#!/usr/bin/env python3
"""
mic_dinle.py: kartın mikrofonunu CANLI dinletir; istenirse aynı anda KAYDEDER (2026-11-14).

Kullanım (pyserial gerekir: ~/.platformio/penv/bin/python):
    tools/mic_dinle.py                       yalnız canlı dinleme
    tools/mic_dinle.py --kaydet              dinle + kaydet (Ctrl+C ile bitir; kayıt kaybolmaz)
    tools/mic_dinle.py --kaydet --kalp       kulağa kalp süzgeçli ses, kayda SAF ses
    tools/mic_dinle.py --kaydet --sure 30    30 sn sonra kendiliğinden biter
    tools/mic_dinle.py --kaydet --kedi       kedi boynu: kulağa 70-500 Hz (mırlama altı kesilir), nabız 100-300/dk
Çıktı (--kaydet): ~/Desktop/NAR-kayitlar/YYYY-MM-DD_HH-MM-SS_canli.mp3 (48 kHz, 24 bit kaynak, 320 kbit/s);
ham WAV de yanına (_canli.wav) yazılır. --kalp ile ayrıca _canli_temiz.mp3 (tools/mic_temiz.py).

Kart yazılımı değişmez: `mic raw <=300 3 24 0` art arda gönderilir (her 300 sn'de ~1 sn kesinti; kayıtta sessizlik
olarak kalır). Kayda giden ses hiç işlenmez; süzgeç ve otomatik kazanç yalnız dinlenen sese uygulanır. Ses Mac'in
SEÇİLİ çıkışına gider (Denetim Merkezi > Ses): AirPods seçiliyse oradan çalar. Hoparlörde ötme olur: kulaklık kullanın.
Açılışta kartın kontrol listesi bitene kadar (~28 sn) beklenir. Aynı anda başka kayıt aracı ÇALIŞTIRILMAZ.
"""
import argparse, array, glob, math, os, signal, struct, subprocess, sys, time, wave

FS = 48000

def nabiz(z, g0=35, g1=171):
    """100 Hz zarftan nabız: tek darbeler %97'de kırpılır, 5 örnek yumuşatılır, g0-g1 gecikme otokorelasyonu
    (insan 35-171 = 35-171/dk; kedi 20-60 = 100-300/dk)."""
    e = list(z); s = sorted(e); ust = s[int(len(s) * 0.97)]; e = [min(v, ust) for v in e]
    e = [sum(e[max(0, i - 2):i + 3]) / len(e[max(0, i - 2):i + 3]) for i in range(len(e))]
    m = sum(e) / len(e); e = [v - m for v in e]; n = len(e); r0 = sum(v * v for v in e) or 1.0
    en, eni = -1.0, 0
    for g in range(g0, g1 + 1):
        r = sum(e[i] * e[i + g] for i in range(n - g)) / r0
        if r > en: en, eni = r, g
    yari = sum(e[i] * e[i + eni // 2] for i in range(n - eni // 2)) / r0
    if en > 0.6 and yari > 0.5 and eni // 2 >= g0: en, eni = yari, eni // 2   # yarı periyot daha güçlüyse hızlı olan
    if eni <= g0 + 1 or eni >= g1 - 1: return f"nabız belirsiz (aralık sınırında, r={en:.2f})"   # kedi boynunda mırlama 300/dk'ye yapışıyordu
    return (f"NABIZ {6000 / eni:3.0f}/dk (r={en:.2f})" if en >= 0.4 else f"nabız belirsiz (r={en:.2f})")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kalp", action="store_true"); ap.add_argument("--kaydet", action="store_true")
    ap.add_argument("--kedi", action="store_true", help="kedi boynu: mırlama altı kesilir, nabız 100-300/dk aranır")
    ap.add_argument("--sure", type=int, default=1800); ap.add_argument("--kanal", type=int, default=3)
    a = ap.parse_args()
    def _dur(*x): raise KeyboardInterrupt()
    signal.signal(signal.SIGTERM, _dur); signal.signal(signal.SIGINT, _dur)   # arka planda başlatılınca SIGINT yok sayılıyordu
    import serial
    t = time.time()
    while time.time() - t < 60 and not glob.glob("/dev/cu.usbmodem*"): time.sleep(0.2)
    g = glob.glob("/dev/cu.usbmodem*")
    if not g: print("USB portu yok"); sys.exit(2)
    p = serial.Serial(); p.port = g[0]; p.baudrate = 115200; p.timeout = 0.02; p.dtr = False; p.rts = False; p.open()
    b = b""; t = time.time()
    while time.time() - t < 25:
        b += p.read(8192)
        if b"CmdSvc" in b: break
    else: print("kart açılmadı"); sys.exit(2)
    print("kart açıldı, kontrol listesi bekleniyor (~28 sn)...", flush=True)
    t = time.time(); son = None; ac = b""
    while time.time() - t < 45:
        ac += p.read(65536)
        if son is None and b"CHECKLIST" in ac: son = time.time()
        if son and time.time() - son > 4: break
    for l in ac.decode("latin1").splitlines():
        if "Mik ADC ES7210" in l and "cevap yok" in l:
            print("ES7210 CEVAP VERMIYOR: kartı çıkarıp takın."); sys.exit(4)

    ad = os.path.expanduser(f"~/Desktop/NAR-kayitlar/{time.strftime('%Y-%m-%d_%H-%M-%S')}_canli")
    wv = None
    if a.kaydet:
        os.makedirs(os.path.dirname(ad), exist_ok=True)
        wv = wave.open(ad + ".wav", "wb"); wv.setnchannels(1); wv.setsampwidth(3); wv.setframerate(FS)
    oyn = subprocess.Popen(["ffplay", "-nodisp", "-loglevel", "quiet", "-fflags", "nobuffer", "-flags", "low_delay",
                            "-probesize", "32", "-analyzeduration", "0", "-f", "s16le", "-ar", str(FS), "-ch_layout", "mono", "-i", "-"],
                           stdin=subprocess.PIPE)
    os.set_blocking(oyn.stdin.fileno(), False)   # ses çıkışı takılırsa (AirPods koptu) kayıt durmasın; dinleme parçası atlanır
    ses_atlandi = 0
    print(f"CANLI{' + KAYIT' if a.kaydet else ''}: başladı {time.strftime('%T')}. Bitirmek için Ctrl+C."
          + (" (KEDİ: 70-500 Hz, nabız 100-300/dk)" if a.kedi else (" (kulakta kalp süzgeci)" if a.kalp else "")), flush=True)
    # 2026-11-14: dinleme yolu: 35 Hz alt kesim (gümbürtü), kazanç en fazla x30, yavaş geri dönüş (pompalama azalır).
    if a.kedi: a.kalp = True   # kedi = kalp süzgeci + mırlama kesimi
    ALT = 70 if a.kedi else 35; UST = 500 if a.kedi else 400   # kedi: mırlama ~25 Hz ve ilk katları altta kalır
    dc = 1 - 2 * math.pi * ALT / FS; y = 0.0; x1 = 0.0; y2 = 0.0; x2 = 0.0
    KAZANC_EN = 30.0; GERI = 0.999993
    # Canlı nabız: 20 Hz DC + 150 Hz alçak geçiren (2 kat) zarfı, 100 Hz'e indirilir; son 15 sn otokorelasyon.
    nb_lp = 1 - math.exp(-2 * math.pi * (250 if a.kedi else 150) / FS); n1 = n2 = 0.0; nb_y = 0.0; nb_x = 0.0
    nb_dc = 1 - 2 * math.pi * (60 if a.kedi else 20) / FS; G0, G1 = (20, 60) if a.kedi else (35, 171)
    zarf = []; nb_top = 0.0; nb_say = 0; nabiz_yazi = "nabız: bekleniyor"
    lp = 1 - math.exp(-2 * math.pi * UST / FS); l1 = l2 = 0.0
    tepe = 1000.0; bitis = time.time() + a.sure; son_yaz = time.time(); n_ornek = 0; kayip = 0; t_bas = time.time()
    try:
        while time.time() < bitis:
            sure = int(min(300, max(5, bitis - time.time())))
            p.reset_input_buffer(); p.write(f"mic raw {sure} {a.kanal} 24 0\r\n".encode())
            raw = bytearray(); t0 = time.time(); bitti = False; bek = None; son_veri = time.time()
            while not bitti and time.time() - t0 < sure + 15:
                d = p.read(16384)
                if d: raw += d; son_veri = time.time()
                elif time.time() - son_veri > 6:
                    print(f"  {time.strftime('%T')} UYARI: kart 6 sn veri göndermedi, akış yeniden başlatılıyor", flush=True); break
                while True:
                    i = raw.find(b"NARA")
                    if i < 0:
                        if b"raw bitti" in raw or b"ERR: mic raw" in raw: bitti = True
                        if len(raw) > 4: del raw[:-4]
                        break
                    if i + 16 > len(raw): del raw[:i]; break
                    seq, ln, ov, top = struct.unpack_from("<IHHI", raw, i + 4)
                    if ln > 960 or ln % 3: del raw[:i + 4]; continue
                    if i + 16 + ln > len(raw): del raw[:i]; break
                    v = bytes(raw[i + 16:i + 16 + ln]); del raw[:i + 16 + ln]
                    if sum(v) != top: continue
                    if bek is not None and seq > bek:
                        kayip += seq - bek
                        if wv: wv.writeframes(bytes(960 * (seq - bek)))
                    bek = seq + 1
                    if wv: wv.writeframes(v)
                    n_ornek += ln // 3
                    h = bytearray(ln // 3 * 2); h[0::2] = v[1::3]; h[1::2] = v[2::3]   # 24 -> 16 bit (dinleme)
                    s = array.array("h"); s.frombytes(h); o = array.array("h", bytes(len(h)))
                    for x in s:
                        nb_y = nb_dc * (nb_y + x - nb_x); nb_x = x; n1 += nb_lp * (nb_y - n1); n2 += nb_lp * (n1 - n2)
                        nb_top += abs(n2); nb_say += 1
                        if nb_say == 480: zarf.append(nb_top / 480); nb_top = 0.0; nb_say = 0
                    if len(zarf) > 1500: del zarf[:-1500]
                    for k, x in enumerate(s):
                        y = dc * (y + x - x1); x1 = x; y2 = dc * (y2 + y - x2); x2 = y; z = y2
                        if a.kalp: l1 += lp * (z - l1); l2 += lp * (l1 - l2); z = l2
                        az = abs(z); tepe = az if az > tepe else tepe * GERI
                        q = int(z * min(KAZANC_EN, 20000.0 / max(tepe, 1.0))); o[k] = 32767 if q > 32767 else (-32768 if q < -32768 else q)
                    try: oyn.stdin.write(o.tobytes()); oyn.stdin.flush()
                    except (BlockingIOError, BrokenPipeError): ses_atlandi += 1
                    if time.time() - son_yaz > 5:
                        if len(zarf) >= 800: nabiz_yazi = nabiz(zarf, G0, G1)
                        print(f"  {time.strftime('%T')} {n_ornek / FS:6.1f} sn  {nabiz_yazi}   seviye {int(tepe)}/32767  kayıp {kayip}"
                              + (f"  (ses çıkışı takıldı: {ses_atlandi} parça)" if ses_atlandi else ""), flush=True); son_yaz = time.time()
    except (KeyboardInterrupt, BrokenPipeError):
        pass
    finally:
        try: oyn.stdin.close()
        except Exception: pass
        oyn.terminate(); p.close()
        print(f"durdu: {n_ornek / FS:.1f} sn, kayıp çerçeve {kayip}", flush=True)
        if wv:
            wv.close()
            if n_ornek < FS: print("kayıt çok kısa, dosya yazılmadı"); return
            np = "/opt/homebrew/bin/python3"
            kod = ("import sys,wave,numpy as n\nf=wave.open(sys.argv[1]);d=f.readframes(f.getnframes())\n"
                   "a=n.frombuffer(d,dtype=n.uint8).reshape(-1,3).astype(n.int32);r=a[:,0]|a[:,1]<<8|a[:,2]<<16;r=n.where(r>=1<<23,r-(1<<24),r).astype(n.float64)\n"
                   "r=r[48000:] if len(r)>96000 else r\nfrom numpy.fft import rfft,irfft,rfftfreq\nS=rfft(r);S[rfftfreq(len(r),1/48000)<20]=0;r=irfft(S,len(r))\n"
                   "r=r*(8388607*0.891/max(1,abs(r).max()));b=n.round(r).astype(n.int32)\no=n.zeros((len(b),3),dtype=n.uint8);o[:,0]=b&255;o[:,1]=(b>>8)&255;o[:,2]=(b>>16)&255\n"
                   "w=wave.open(sys.argv[2],'wb');w.setnchannels(1);w.setsampwidth(3);w.setframerate(48000);w.writeframes(o.tobytes());w.close()\n")
            norm = ad + "_norm.wav"
            subprocess.run([np, "-c", kod, ad + ".wav", norm])
            subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", norm, "-ac", "1", "-c:a", "libmp3lame", "-b:a", "320k", ad + ".mp3"])
            print(f"dosya: {ad}.mp3"); print(f"wav: {ad}.wav")
            if a.kalp:
                ok = subprocess.run([np, os.path.join(os.path.dirname(os.path.abspath(__file__)), "mic_temiz.py"), norm, ad + "_temiz.wav"]).returncode == 0
                if ok and subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", ad + "_temiz.wav", "-ac", "1", "-c:a", "libmp3lame", "-b:a", "320k", ad + "_temiz.mp3"]).returncode == 0:
                    print(f"temiz: {ad}_temiz.mp3"); os.remove(ad + "_temiz.wav")
            os.remove(norm)

if __name__ == "__main__":
    main()
