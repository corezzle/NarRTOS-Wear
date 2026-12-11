#!/usr/bin/env python3
"""
nabiz_bul.py: kayıttan nabız bulur (numpy gerekir). Boyun gibi, nabzın DAR bir bantta ve zayıf geldiği yerler içindir;
göğüs kayıtlarında da çalışır. Kartın ölçümünün (nabiz_alg / nabiz_ref) yerine geçmez: kayıt sonrası inceleme aracıdır.

Kullanım: python3 tools/nabiz_bul.py <kayit.wav> [insan|kopek|kedi] [--temiz <onek>] [--ses <cikis.wav>] [--resim <cikis.png>]
    --temiz  YALNIZ NABZIN SESİ ("saf atım"): nefes, hışırtı, tıkırtı ve vuruş aralarındaki uğultu çıkarılır; kayıttaki
             nabız sesi kalır (ses eklenmez). <onek>.wav yazılır; ses çok kalınsa (çoğu hoparlör vermez) perdesi
             yükseltilmiş kopya da: <onek>_duyulur.wav. Kayıtta izlenebilir bir atım yoksa dosya üretilmez.
    --ses    nabız BULUNURSA: yalnız nabzın geldiği bant, vuruş araları kısılmış (dinlemek için; kulaklık gerekir).
             Tahminde üretilmez: vuruşların yeri güvenilir değildir, gürültüden vuruş sesi yapılmaz.
    --resim  nabzın geldiği banttaki ses düzeyi; bulunan vuruşlar üstte kırmızı çizgiyle işaretli, altta saniye çentikleri

Neden ayrı bir araç: mic_temiz.py sesi üç geniş banda böler (20-60, 60-150, 150-400 Hz). 24 Kasım 2026 kaydında boyundaki
nabız yalnız 45-70 Hz'te, enerjinin %4'ü kadar bir yerde duruyordu; 20-40 Hz'teki uğultuyla aynı parçaya düştüğü için
görünmüyordu. Burada ses İNCE bantlara bölünür ve nabız hangi bantlardaysa oradan okunur.

Yöntem:
  1. Ses 2 kHz'e indirilir; 20-400 Hz arası 13 ince banda bölünür; her bandın ses düzeyi (zarf, 200 Hz) çıkarılır.
  2. Her bantta düzeyin kendini tekrarladığı aralık aranır (otokorelasyon; gerçek yerel tepe; türün nabız aralığında).
  3. Aynı aralığı (±%6) veren bantlar bir araya getirilir; ritmi en güçlü grup seçilir. Seçilen bantların düzeyleri
     ritim güçleriyle ağırlıklanıp toplanır (birleşik düzey).
  4. Birleşik düzeyde vuruşlar tek tek bulunur; aralıkların ne kadar düzenli olduğuna ve kaydın farklı bölümlerinin aynı
     hızı verip vermediğine bakılır.
  5. Karar: BULUNDU (ölçüm) ya da TAHMIN (güven çok düşük). Önce kaydın tamamına bakılır (yukarıdaki adımlar). Kaydın tamamı
     sonuç vermezse kayıt 8 saniyelik BÖLÜMLERLE izlenir (saf_atim): nabız kayıt içinde hızlanıp yavaşladığında ya da tıkırtı
     karıştığında tek bir aralık bütün kayda uymaz ama atımlar bölüm bölüm izlenebilir. İzleme ancak ritim kaydın en az
     %75'inde güvenle izlendiyse, yeterli atım varsa ve atım sayımı bölümlerin hızıyla uyuşuyorsa "bulundu" sayılır.
     Bulunan nabzın yanına güven derecesi ("yüksek", "orta") YAZILMAZ (24 Kasım 2026 kararı: "orta" kötü ölçüm diye
     okunuyor). Sonucun ne kadar güçlü olduğu "dayanak" satırındaki sayılardan görülür.
     Her kayıt bir sayı verir (24 Kasım 2026 kararı: "belirsiz" diye sonuç yok). Araç emin değilse (ritim zayıf, vuruşlar
     düzensiz, ya da ritim yalnız ince bantlarda: nefes olabilir) elindeki en iyi adayı TAHMİN diye yazar ve nedenini
     söyler. TAHMİN ölçüm değildir: rastgele gürültü de zayıf bir "ritim" gösterir, başlık havada dururken bile bir sayı
     çıkar. O gecenin nabız bulunamayan altı boyun kaydında tahminler 63, 59, 85, 101, 106 ve 164 idi (aynı gece göğüsten
     ölçülen nabız 63-73): ikisi doğruya yakın, dördü yanlış.
     Sayı yalnız kayıtta tekrar eden hiçbir aralık yoksa (ses yok) verilmez.

Sınırlar: eşikler 23-24 Kasım 2026 gecesi tek kişiden alınan kayıtlarla (göğüs + boyun) ve eski insan göğüs kayıtlarıyla
seçildi; referans cihazla doğrulanmadı. Hayvanda tek kayıt var (24 Kasım 2026, kedi, boyun: 219/dk; o kayıt ritim() içindeki
yarıya düşme hatasını gösterdi ve düzeltildi). Dakikada 35-40 civarı düzenli tekrarlayan başka bir
ses (ör. hızlı düzenli nefes) nabız sanılabilir; tür verilirse arama o türün aralığına daralır.
"""
import math, struct, sys, wave, zlib
import numpy as np

HZ = 2000                     # hesap hızı
Z_HZ = 200                    # düzey (zarf) hızı
SINIR = (20, 30, 40, 50, 60, 70, 85, 100, 125, 150, 200, 250, 300, 400)    # ince bant sınırları (Hz)
TUR_ARALIK = {"insan": (0.30, 1.71), "kopek": (0.24, 1.50), "kedi": (0.20, 0.60)}   # vuruş aralığı (sn); nabiz_ref.PROFIL ile aynı
GENEL_ARALIK = (0.20, 1.71)
CUKUR, TEPE_ORAN = 0.10, 0.80
CUKUR_FARK = 0.15             # benzerlik CUKUR'a inmeden gelen tepe, önceki en düşük noktadan en az bu kadar yükselmişse sayılır
BANT_R = 0.20                 # bir bandın gruba girebilmesi için en az ritim gücü
GRUP_YAKIN = 0.06             # aynı grupta sayılmak için aralık farkı
TEK_BANT_R = 0.40             # tek bantlık grup ancak bu kadar güçlüyse kabul edilir
PEN_SN, PEN_YAKIN = 8.0, 0.08
V_ESIK, V_UST_P = 0.35, 97    # vuruş eşiği: ortanca + V_ESIK × (P97 − ortanca)
V_MIN_ARA = 0.70              # iki vuruş arası en az: aralığın bu katı (göğüste "lub" ve "dub" tek vuruş sayılsın)
DUZEN_YAKIN = 0.20            # düzenli aralık: ortancaya ±%20
# karar eşikleri
# Nabzın "bulundu" sayılması için en az. (24 Kasım 2026'ya kadar bunun üstünde bir de "yüksek güven" basamağı vardı:
# r 0,40 / düzen 0,80 / pencere 0,60. Derece artık yazılmadığı için kaldırıldı; BULUNDU kümesi değişmedi.)
KABUL = dict(r=0.30, duzen=0.65, pencere=0.50)
ADAY = dict(r=0.22)
UYUM = 0.08                   # otokorelasyon hızı ile vuruş sayımı hızı bu kadar yakın olmalı
SES_ORAN = 0.5                # nabız sesine yalnız ritim gücü en iyi bandın yarısına ulaşan bantlar girer (zayıf bant uğultu taşır)
# Nabız ve kalp sesi kalın seslerdir: ritim YALNIZ ince bantlarda görülüyorsa (nefes gibi) sayı verilmez. Kedide kalp daha incedir.
KALIN_UST = {"kedi": 250}; KALIN_UST_GENEL = 150


def oku(yol):
    with wave.open(yol) as f:
        fs, w, k, n = f.getframerate(), f.getsampwidth(), f.getnchannels(), f.getnframes(); d = f.readframes(n)
    if w == 3:
        a = np.frombuffer(d, dtype=np.uint8).reshape(-1, 3).astype(np.int32)
        v = a[:, 0] | a[:, 1] << 8 | a[:, 2] << 16; v = np.where(v >= 1 << 23, v - (1 << 24), v) / 2 ** 23
    elif w == 2: v = np.frombuffer(d, dtype=np.int16) / 2 ** 15
    else: raise SystemExit("yalnız 16 ya da 24 bit WAV okunur")
    return (v.reshape(-1, k)[:, 0] if k > 1 else v), fs

def yaz(yol, x, fs):
    b = np.round(np.clip(x, -1, 1) * (2 ** 23 - 1)).astype(np.int32)
    o = np.zeros((len(b), 3), dtype=np.uint8); o[:, 0] = b & 255; o[:, 1] = (b >> 8) & 255; o[:, 2] = (b >> 16) & 255
    with wave.open(yol, "wb") as f:
        f.setnchannels(1); f.setsampwidth(3); f.setframerate(fs); f.writeframes(o.tobytes())

def hiz_degistir(v, eski, yeni):
    """Örnekleme hızını tayfı kırparak / sıfırla doldurarak değiştirir (dosyanın tamamı elde olduğu için)."""
    n = len(v); m = int(round(n * yeni / float(eski))); S = np.fft.rfft(v); T = np.zeros(m // 2 + 1, dtype=complex)
    k = min(len(S), len(T)); T[:k] = S[:k]
    return np.fft.irfft(T, m) * (m / float(n))

def zarf(S, n, lo, hi):
    """Tayfı verilmiş 2 kHz sesin lo-hi Hz bandındaki düzeyi (200 Hz, 25 ms düzleştirilmiş)."""
    f = np.fft.rfftfreq(n, 1.0 / HZ); T = S.copy(); T[(f < lo) | (f >= hi)] = 0
    e = np.abs(np.fft.irfft(T, n)); L = HZ // Z_HZ; e = e[:n // L * L].reshape(-1, L).mean(1)
    return np.convolve(e, np.ones(5) / 5.0, "same")

def ritim(e, aralik):
    """Düzeyin kendini tekrarladığı aralık: (düzey örneği cinsinden T, kesirli; r). Bulunamazsa (0, 0)."""
    z = e - e.mean(); n = len(z); pay = float(np.dot(z, z))
    l0 = int(round(aralik[0] * Z_HZ)); l1 = min(int(round(aralik[1] * Z_HZ)), n // 2)
    if pay <= 0 or l1 <= l0 + 2: return 0.0, 0.0
    ac = np.correlate(z, z, "full")[n - 1:n + l1 + 3] / pay
    sm = np.convolve(ac, np.ones(5) / 5.0, "same"); sm[:2] = ac[:2]
    cukur = next((l for l in range(1, l1) if sm[l] <= CUKUR), 0)      # vuruş dar bir tepedir: önce benzerlik düşmeli
    # Düzey kayıt içinde yavaşça değişiyorsa (gürültülü başlangıç, hareket) benzerlik bir "kaide"nin üstünde kalır ve iki vuruş
    # arasında CUKUR'un altına inmez; ilk tepe atlanıp İKİ KATI aralık seçilirdi (24 Kasım 2026 kedi kaydı: 218 yerine 109/dk).
    # Bu yüzden, benzerlik CUKUR'a inmeden ÖNCE gelen ve kendinden önceki en düşük noktadan en az CUKUR_FARK yükselen gerçek bir
    # tepe varsa arama o en düşük noktadan başlar. Kaidenin CUKUR'u aşan kısmı r'den düşülür: kaide ritim gücü sayılmaz.
    kaide = 0.0
    for i in range(max(l0, 2), cukur if cukur else l1 + 1):
        if sm[i] > sm[i - 1] and sm[i] >= sm[i + 1]:
            k = int(np.argmin(sm[1:i])) + 1
            if sm[i] - sm[k] >= CUKUR_FARK: cukur, kaide = k, max(float(sm[k]) - CUKUR, 0.0); break
    if not cukur: return 0.0, 0.0
    bas = max(l0, cukur); enb = float(sm[bas:l1 + 1].max())
    if enb <= 0: return 0.0, 0.0
    for i in range(bas, l1 + 1):                                      # en kısa aralıklı, en yükseğin %80'ine ulaşan GERÇEK tepe
        if sm[i] > sm[i - 1] and sm[i] >= sm[i + 1] and sm[i] >= TEPE_ORAN * enb:
            d = sm[i - 1] - 2 * sm[i] + sm[i + 1]
            return i + (0.5 * (sm[i - 1] - sm[i + 1]) / d if d < 0 else 0.0), float(sm[i]) - kaide
    return 0.0, 0.0

def pencere_uyumu(e, aralik, T):
    """Kaydın bölümleri (8 sn, yarı yarıya örtüşen) aynı aralığı veriyor mu: (uyan, toplam)."""
    n = len(e); W = int(min(PEN_SN * Z_HZ, max(4 * aralik[1] * Z_HZ, n // 2)))
    if n < W + W // 2: return 0, 0
    uyan = top = 0
    for k in range(0, n - W + 1, W // 2):
        Tw, rw = ritim(e[k:k + W], aralik); top += 1
        if Tw > 0 and abs(Tw - T) <= PEN_YAKIN * T: uyan += 1
    return uyan, top

def vuruslar(c, T):
    """Birleşik düzeyde vuruş tepeleri (düzey örneği). Birbirine yakın iki tepeden (göğüste "lub" ve "dub") ÖNCE gelen
    kalır; yalnız sonraki iki kattan yüksekse o alınır. Böylece her vuruşta aynı ses sayılır, aralıklar şaşmaz."""
    md = float(np.median(c)); es = md + V_ESIK * (float(np.percentile(c, V_UST_P)) - md); ara = V_MIN_ARA * T; tp = []
    for i in range(1, len(c) - 1):
        if c[i] > es and c[i] >= c[i - 1] and c[i] > c[i + 1]:
            if tp and i - tp[-1] < ara:
                if c[i] - md > 2.0 * (c[tp[-1]] - md): tp[-1] = i
            else: tp.append(i)
    return tp

def bul(v, fs, tur=None):
    """Kayıttan nabız. Dönüş: sözlük (durum BULUNDU | TAHMIN | YOK, nabiz, guven ölçüm | tahmin, r, duzen, vurus anları, bantlar, tablo ...)."""
    aralik = TUR_ARALIK.get(tur, GENEL_ARALIK)
    x = hiz_degistir(v[int(0.5 * fs):], fs, HZ); n = len(x); S = np.fft.rfft(x)
    tablo = []
    for lo, hi in zip(SINIR[:-1], SINIR[1:]):
        e = zarf(S, n, lo, hi); ek = np.minimum(e, np.percentile(e, 98))          # tek tük darbe ritmi bozmasın
        T, r = ritim(ek, aralik); tablo.append(dict(lo=lo, hi=hi, T=T, r=r, e=ek))
    s = dict(durum="YOK", nabiz=None, guven=None, neden="", r=0.0, duzen=0.0, vurus=[], bantlar=[], tablo=tablo, sure=n / float(HZ),
             aralik=aralik, pencere=(0, 0), x=x, S=S, c=None, T=0.0, aday=None, kalin=True, ses_bant=[], nabiz_vurus=0.0)
    def tahmin(neden):
        """Emin olunamadı: en iyi aday yine sayı olarak verilir, ama TAHMİN diye (güven çok düşük). Aday yoksa durum YOK kalır."""
        if s["aday"]: s.update(durum="TAHMIN", nabiz=int(round(s["aday"][0])), guven="tahmin", neden=neden, r=s["aday"][1])
        return s
    aday = [b for b in tablo if b["T"] > 0 and b["r"] >= BANT_R]
    if not aday:
        en = max(tablo, key=lambda b: b["r"]); s["aday"] = (60.0 * Z_HZ / en["T"], en["r"]) if en["T"] > 0 else None
        return tahmin(f"hiçbir bantta yeterince güçlü bir ritim yok (en güçlüsü {en['lo']}-{en['hi']} Hz, r={en['r']:.2f}; eşik {BANT_R:.2f})")
    grup, puan = [], 0.0
    for t in aday:                                                                 # aynı aralığı veren bantlar
        g = [b for b in aday if abs(b["T"] - t["T"]) <= GRUP_YAKIN * t["T"]]; p = sum(b["r"] for b in g)
        if p > puan: grup, puan = g, p
    c = np.zeros(len(grup[0]["e"]))
    for b in grup:
        e = b["e"]; yayilim = float(np.percentile(e, 90) - np.percentile(e, 10)) or 1.0
        c += b["r"] * (e - np.median(e)) / yayilim
    T, r = ritim(c, aralik)
    enr = max(b["r"] for b in grup)                                                # dinleme için: ritmi güçlü taşıyan bantlar
    s.update(bantlar=[(b["lo"], b["hi"]) for b in grup], ses_bant=[(b["lo"], b["hi"]) for b in grup if b["r"] >= SES_ORAN * enr],
             c=c, T=T, r=r, aday=(60.0 * Z_HZ / T, r) if T > 0 else None)
    if T <= 0:                                                                      # bantlar birleşince ortak ritim çıkmadı
        en = max(grup, key=lambda b: b["r"]); s["aday"] = (60.0 * Z_HZ / en["T"], en["r"])
        return tahmin(f"bantlar birleştirilince ortak bir ritim çıkmadı; sayı en güçlü bandın ({en['lo']}-{en['hi']} Hz) hızıdır")
    if len(grup) < 2 and grup[0]["r"] < TEK_BANT_R:
        return tahmin(f"ritim tek bir dar bantta ve zayıf ({grup[0]['lo']}-{grup[0]['hi']} Hz, r={grup[0]['r']:.2f}; eşik {TEK_BANT_R:.2f})")
    tp = vuruslar(c, T); d = np.diff(tp) / float(Z_HZ)
    duzen = float(np.mean(np.abs(d - np.median(d)) <= DUZEN_YAKIN * np.median(d))) if len(d) >= 3 else 0.0
    nabiz_ac = 60.0 * Z_HZ / T; nabiz_v = 60.0 / float(np.median(d)) if len(d) >= 3 else 0.0
    uyan, top = pencere_uyumu(c, aralik, T); pen = uyan / float(top) if top else 0.0
    s.update(vurus=[t / float(Z_HZ) + 0.5 for t in tp], duzen=duzen, pencere=(uyan, top), nabiz_vurus=nabiz_v)
    tutar = nabiz_v > 0 and abs(nabiz_v - nabiz_ac) <= UYUM * nabiz_ac
    s["kalin"] = any(b["hi"] <= KALIN_UST.get(tur, KALIN_UST_GENEL) for b in grup)
    if not s["kalin"]:                                                              # yalnız ince bantlarda ritim: nefes olabilir
        return tahmin("ritim yalnız ince bantlarda görülüyor; nabız kalın bir sestir, bu nefes olabilir")
    def gecer(k): return r >= k["r"] and duzen >= k["duzen"] and (top == 0 or pen >= k["pencere"]) and tutar
    if gecer(KABUL): s.update(durum="BULUNDU", guven="ölçüm", nabiz=int(round(nabiz_ac)))
    else:
        eksik = ([f"ritim zayıf (r={r:.2f}; gereken {KABUL['r']:.2f})"] if r < KABUL["r"] else []) \
            + ([f"düzenli aralık oranı %{100 * duzen:.0f} (gereken %{100 * KABUL['duzen']:.0f})"] if duzen < KABUL["duzen"] else []) \
            + ([f"kaydın {top} bölümünden yalnız {uyan} tanesi aynı hızı veriyor"] if top and pen < KABUL["pencere"] else []) \
            + ([f"vuruş sayımı başka hız veriyor ({nabiz_v:.0f}/dk)" if nabiz_v > 0 else "tek tek vuruş sayılamadı"] if not tutar else [])
        return tahmin("; ".join(eksik) or "vuruşlar yeterince düzenli değil")
    return s

def nabiz_sesi(s, fs, n_cikis):
    """Yalnız nabzın geldiği bant; vuruş araları kısılmış (-20 dB). Dönüş: fs hızında ses."""
    x, S, c = s["x"], s["S"], s["c"]; n = len(x); f = np.fft.rfftfreq(n, 1.0 / HZ)
    kenar = np.zeros(len(f))
    for lo, hi in s["ses_bant"]: kenar = np.maximum(kenar, np.clip((f - (lo - 3)) / 3.0, 0, 1) * np.clip(((hi + 3) - f) / 3.0, 0, 1))
    y = np.fft.irfft(S * kenar, n)
    md = float(np.median(c)); ust = float(np.percentile(c, V_UST_P)) - md
    u = np.clip((c - (md + 0.10 * ust)) / (0.35 * ust if ust > 0 else 1.0), 0, 1); u = u * u * (3 - 2 * u)
    w = np.hanning(13); u = np.convolve(u, w / w.sum(), "same")                    # 60 ms yumuşatma
    g = 0.10 + 0.90 * u; L = HZ // Z_HZ
    G = np.interp(np.arange(n) / float(L), np.arange(len(g)) + 0.5, g); y = y * G
    o = hiz_degistir(y, HZ, fs); o = np.concatenate([np.zeros(int(0.5 * fs)), o])[:n_cikis]
    o = np.tanh(o * 1.2 / max(float(np.percentile(np.abs(o), 99.9)), 1e-9))
    return o * 0.891 / max(float(np.abs(o).max()), 1e-12)

# ── yalnız nabzın sesi ("saf atım", --temiz; 24 Kasım 2026) ─────────────────────────────────────────────────────────────
# Kayıttan nefesi, hışırtıyı, tıkırtıyı ve vuruş aralarındaki uğultuyu çıkarır; geriye kayıttaki nabız sesinin kendisi kalır
# (hiçbir ses eklenmez, yalnız süzülür ve kısılır). bul() ile aynı bantları ve ritim ölçüsünü kullanır ama kaydı PENCERE
# PENCERE inceler: nabız kayıt içinde hızlanıp yavaşlasa da (24 Kasım 11:42 boyun kaydı: 80 → 71/dk) izlenir.
# Ritim güvenle izlenemeyen yerde araya dokunulmaz, ses yalnız kısılır; hiç izlenemiyorsa dosya üretilmez: gürültüden vuruş
# sesi yapılmaz. Sınırlar: tek kişinin göğüs ve boyun kayıtlarıyla ayarlandı; hayvan kaydıyla denenmedi.
T_PEN_SN = 8.0                # yerel ritim penceresi (sn); 1 sn adım
T_R0, T_R1 = 0.18, 0.35       # güven: tıkırtısız birleşik düzeyin ritim gücü bu ikisi arasında 0 → 1
T_UYUM = 0.08                 # bir pencerenin aralığı komşu pencerelerin ortancasına bu kadar yakın olmalı
T_BANT_ORAN = 0.40            # bant, geçerli pencerelerin en az bu kadarında nabzı taşıyorsa seçilir
T_TIK_UST = 0.50              # pencerenin bundan fazlası tıkırtı / nefes ise o pencerede ritim ölçülmez
T_GUVENLI_AZ = 0.30           # ritim kaydın en az bu kadarında güvenle izlenmeli; yoksa dosya üretilmez (kalpsiz yapay seslerde en çok %12 çıktı)
TIK_BANT, TIK_K, TIK_GEN = (500, 900), 6.0, 8     # tıkırtı / nefes anı: bu bandın düzeyi > K × P35; ±GEN × 5 ms genişletilir
TIK_KAZANC = 0.15             # vuruşa denk gelmeyen tıkırtının kalın bantta bıraktığı darbeye uygulanan kazanç
DARBE_K, DARBE_HEDEF = 2.5, 2.0   # darbe (dokunma, hareket): bant düzeyi > K × P97 → HEDEF × ortancaya indirilir
ARA_DB, ZAYIF_DB = 18.0, 10.0     # vuruş arası kısma (tam güvende); ritim izlenemeyen yerde genel kısma
SIKI = 40.0                   # vuruş izlemede aralık cezası: SIKI × ln²(aralık / yerel aralık)
KALIP_N = 64                  # vuruş kalıbının çözünürlüğü (bir vuruş aralığı kaç noktaya bölünür)
DUYULUR_ALT, DUYULUR_HEDEF, KAYDIR_UST = 110.0, 170.0, 160.0   # ses bundan kalınsa perdesi yükseltilmiş kopya da üretilir

def _rampa(a): return 0.5 - 0.5 * np.cos(np.pi * np.clip(a, 0, 1))
def _yumusat(a, k=17): w = np.hanning(k); return np.convolve(a, w / w.sum(), "same")
def _oran(e): return (e - np.median(e)) / (float(np.percentile(e, 90) - np.percentile(e, 10)) or 1.0)
def _tiksiz_ritim(e, tik, aralik):
    """Tıkırtı / nefes anları sayılmadan ritim. O anlar pencerenin (kalan kısmının) ortalamasıyla doldurulur: ritim ölçüsüne
    ne artı ne eksi katkı verirler (sabit bir değerle doldurmak düzenli nefeste sahte ritim üretiyordu). Pencerenin yarısından
    fazlası tıkırtı / nefes ise ölçüm yapılmaz."""
    if tik.mean() > T_TIK_UST or tik.all(): return 0.0, 0.0
    return ritim(np.where(tik, e[~tik].mean(), e), aralik)

def saf_atim(v, fs, tur=None):
    """Yalnız nabzın sesi. Dönüş: dict(ok=False, neden) ya da dict(ok=True, y (2 kHz ses), bant (lo, hi), vurus (sn),
    hiz (baş, son /dk), guvenli (ritmin güvenle izlendiği süre oranı), zayif [(baş sn, son sn)], merkez (Hz))."""
    aralik = TUR_ARALIK.get(tur, GENEL_ARALIK)
    x = hiz_degistir(v, fs, HZ); n = len(x); S0 = np.fft.rfft(x); f = np.fft.rfftfreq(n, 1.0 / HZ); L = HZ // Z_HZ
    eh = zarf(S0, n, *TIK_BANT); m = len(eh); t = np.arange(m); PEN = int(T_PEN_SN * Z_HZ); bas = np.arange(0, m - PEN + 1, Z_HZ)
    if len(bas) < 3: return dict(ok=False, neden="kayıt çok kısa (en az 10 saniye gerekir)")
    buyut = lambda a: np.interp(np.arange(n) / float(L), np.arange(len(a)) + 0.5, a)
    tik = np.convolve((eh > TIK_K * np.percentile(eh, 35)).astype(float), np.ones(2 * TIK_GEN + 1), "same") > 0
    # 1) bant bant, pencere pencere ritim. Düzeyden tıkırtı anları çıkarılır: ritim kalın nabız dalgasından gelmeli.
    bantlar = list(zip(SINIR[:-1], SINIR[1:])); TR = np.zeros((len(bantlar), len(bas), 2))
    for k, (lo, hi) in enumerate(bantlar):
        e = zarf(S0, n, lo, hi); e = np.minimum(e, np.percentile(e, 98))
        for w, b in enumerate(bas): TR[k, w] = _tiksiz_ritim(e[b:b + PEN], tik[b:b + PEN], aralik)
    # 2) her pencerede aynı aralığı veren bant grubu (bul() ile aynı kurallar)
    Tp = np.zeros(len(bas)); uye = np.zeros((len(bantlar), len(bas)), bool); kalin = KALIN_UST.get(tur, KALIN_UST_GENEL)
    for w in range(len(bas)):
        aday = [k for k in range(len(bantlar)) if TR[k, w, 0] > 0 and TR[k, w, 1] >= BANT_R]; grup, puan = [], 0.0
        for k in aday:
            q = [j for j in aday if abs(TR[j, w, 0] - TR[k, w, 0]) <= GRUP_YAKIN * TR[k, w, 0]]; p = sum(TR[j, w, 1] for j in q)
            if p > puan: grup, puan = q, p
        if not grup or (len(grup) < 2 and TR[grup[0], w, 1] < TEK_BANT_R) or not any(bantlar[j][1] <= kalin for j in grup): continue
        Tp[w] = sum(TR[j, w, 0] * TR[j, w, 1] for j in grup) / puan; uye[grup, w] = True
    # 3) pencereler birbirini tutmalı (aralık yavaş değişir)
    var = np.where(Tp > 0)[0]
    if len(var) < 3: return dict(ok=False, neden="kayıtta izlenebilir düzenli bir atım yok")
    med = np.array([np.median(Tp[var[np.argsort(np.abs(var - w))[:5]]]) for w in range(len(bas))])
    gecerli = (Tp > 0) & (np.abs(Tp - med) <= T_UYUM * med)
    if gecerli.sum() < 3: return dict(ok=False, neden="kayıtta izlenebilir düzenli bir atım yok (bölümler birbirini tutmuyor)")
    # 4) nabzı taşıyan bantlar; aradaki boşluk doldurulur (tek parça süzgeç)
    pay = uye[:, gecerli].mean(1); sec = np.where(pay >= T_BANT_ORAN)[0]
    if len(sec) == 0: sec = np.array([int(np.argmax(pay))])
    secili = bantlar[int(sec.min()):int(sec.max()) + 1]; lo, hi = secili[0][0], secili[-1][1]
    # 5) süzme (yumuşak kenarlar: çınlamasın) ve darbeleri indirme
    y = np.fft.irfft(S0 * _rampa((f - (lo - 5.0)) / 6.0) * _rampa(((hi + 10.0) - f) / 10.0), n)
    e0 = zarf(np.fft.rfft(y), n, 0, HZ); md = float(np.median(e0))
    darbe = np.convolve((e0 > DARBE_K * np.percentile(e0, 97)).astype(float), np.ones(21), "same") > 0
    ez = np.maximum(np.convolve(e0, np.ones(21) / 21.0, "same"), e0)
    y = y * buyut(_yumusat(np.where(darbe, np.minimum(1.0, DARBE_HEDEF * md / np.maximum(ez, 1e-30)), 1.0))); S = np.fft.rfft(y)
    # 6) birleşik düzey; yerel aralık ve güven (tıkırtısız düzeyden, 3. adımdaki izle uyuşan pencerelerde)
    c = sum(_oran(np.minimum(e, np.percentile(e, 98))) for e in (zarf(S, n, a, b) for a, b in secili))
    Tw, rw = np.array([_tiksiz_ritim(c[b:b + PEN], tik[b:b + PEN], aralik) for b in bas]).T
    iyi = (Tw > 0) & (rw >= T_R0) & (np.abs(Tw - med) <= T_UYUM * med)
    if not iyi.any(): return dict(ok=False, neden="kayıtta izlenebilir düzenli bir atım yok (ritim çok zayıf)")
    orta = bas + PEN // 2; Tloc = np.interp(t, orta, np.where(iyi, Tw, med))
    g = np.interp(t, orta, np.where(iyi, np.clip((rw - T_R0) / (T_R1 - T_R0), 0, 1), 0.0))
    if (g >= 0.3).mean() < T_GUVENLI_AZ:
        return dict(ok=False, neden=f"atım kaydın yalnız %{100 * (g >= 0.3).mean():.0f} kadarında seçilebildi (en az %{100 * T_GUVENLI_AZ:.0f} gerekir)")
    # 7) vuruş izleme: düzeyi yüksek, aralığı yerel aralığa yakın nokta dizisi (dinamik programlama)
    cz = np.maximum(c, 0); cz = cz / (cz.std() or 1.0); skor = np.zeros(m); once = -np.ones(m, int)
    for i in range(m):
        T = Tloc[i]; a, b = int(i - 1.5 * T), int(i - 0.67 * T)
        if b <= 0: skor[i] = cz[i]; continue
        tt = np.arange(max(a, 0), b + 1); p = skor[tt] - SIKI * np.log((i - tt) / T) ** 2; k = int(np.argmax(p))
        skor[i] = cz[i] + p[k]; once[i] = tt[k]
    i = int(np.argmax(skor[int(m - Tloc[-1]):]) + m - Tloc[-1]); vurus = []
    while i >= 0: vurus.append(i); i = once[i]
    vurus = np.array(vurus[::-1])
    if len(vurus) < 4: return dict(ok=False, neden="kayıtta izlenebilir düzenli bir atım yok")
    # 8) vuruş kalıbı: düzeyin bir vuruş aralığı içindeki ortalama biçimi (boyunda tek "güm"; göğüste "lub" ve "dub").
    #    Kapı bu biçime göre açılır: kayıtta her vuruşta yinelenen ses geçer, yinelenmeyen kısılır.
    ciftler = list(zip(vurus[:-1], vurus[1:])); faz = np.arange(KALIP_N) / float(KALIP_N)
    ornek = [np.interp(a + (b - a) * faz, t, c) for a, b in ciftler if g[a:b].mean() >= 0.5 and 0.6 * Tloc[a] <= b - a <= 1.5 * Tloc[a]]
    if len(ornek) < 4: ornek = [np.interp(a + (b - a) * faz, t, c) for a, b in ciftler]
    A = np.median(np.array(ornek), 0); A = np.convolve(np.concatenate([A[-2:], A, A[:2]]), np.ones(5) / 5.0, "valid")
    taban, tepe = float(np.percentile(A, 20)), float(A.max())
    kalip = _rampa((A - (taban + 0.12 * (tepe - taban))) / (0.25 * (tepe - taban) or 1.0))
    cek = max(1, int(round(0.06 * KALIP_N))); kalip[:cek + 1] = 1.0; kalip[-cek:] = 1.0     # vuruşun kendisi (±%6 aralık) hep açık
    kalip = np.convolve(np.concatenate([kalip[-1:], kalip, kalip[:1]]), np.ones(3) / 3.0, "valid"); kx = np.append(kalip, kalip[0])
    wv = np.zeros(m)
    for a, b in ciftler: wv[a:b] = np.interp((np.arange(a, b) - a) / float(b - a) * KALIP_N, np.arange(KALIP_N + 1), kx)
    a, b = int(vurus[0]), int(vurus[-1])
    wv[:a] = np.interp((1.0 - ((a - np.arange(a)) / Tloc[0]) % 1.0) % 1.0 * KALIP_N, np.arange(KALIP_N + 1), kx)
    wv[b:] = np.interp(((np.arange(b, m) - b) / Tloc[-1]) % 1.0 * KALIP_N, np.arange(KALIP_N + 1), kx)
    # 9) kazanç: vuruş araları güven ölçüsünde kısılır; vuruşa denk gelmeyen tıkırtı darbesi kısılır; ritim yoksa genel kısma
    derin = 1.0 - 10 ** (-ARA_DB / 20.0); zay = 10 ** (-ZAYIF_DB / 20.0)
    G = (1.0 - derin * g * (1.0 - wv)) * (zay + (1.0 - zay) * np.clip(g / 0.3, 0, 1))
    G = G * _yumusat(np.where(tik & ((wv < 0.5) | (g < 0.3)), TIK_KAZANC, 1.0))
    y2 = y * buyut(G)
    dus = np.diff(np.concatenate([[0], (g < 0.3).astype(int), [0]]))
    zayif = [(a_ / float(Z_HZ), b_ / float(Z_HZ)) for a_, b_ in zip(np.where(dus == 1)[0], np.where(dus == -1)[0]) if b_ - a_ >= Z_HZ]
    P = np.abs(np.fft.rfft(y2)) ** 2
    # izlemenin ölçütleri (olc() sayıyı bunlara dayandırabilir): ritmin güvenildiği yerlerdeki atım aralıkları
    ar = np.array([(b - a, Tloc[a]) for a, b in ciftler if g[a:b].min() >= 0.3], dtype=float).reshape(-1, 2)
    duzen = float(np.mean(np.abs(ar[:, 0] - ar[:, 1]) <= DUZEN_YAKIN * ar[:, 1])) if len(ar) else 0.0
    gi = np.where(g >= 0.3)[0]                                     # hız, ritmin güvenildiği ilk ve son andan okunur
    return dict(ok=True, y=y2, bant=(lo, hi), vurus=[k / float(Z_HZ) for k in vurus], hiz=(60.0 * Z_HZ / Tloc[gi[0]], 60.0 * Z_HZ / Tloc[gi[-1]]),
                guvenli=float((g >= 0.3).mean()), zayif=zayif, merkez=float((P * f).sum() / (P.sum() or 1.0)),
                aralik_say=int(len(ar)), duzen=duzen, hiz_ort=(60.0 * Z_HZ / float(np.median(ar[:, 0])) if len(ar) else 0.0),
                hiz_pencere=60.0 * Z_HZ / float(np.median(Tw[iyi])), r_ort=float(np.median(rw[iyi])), pencere=(int(iyi.sum()), int(len(bas))),
                iz=dict(c=c, wv=wv, g=g, tik=tik, G=G, kalip=kalip, vurus=vurus))

# ── sonuç: önce kaydın tamamı (bul), olmazsa bölüm bölüm izleme (saf_atim) ─────────────────────────────────────────────
# 24 Kasım 2026: nabız kayıt içinde değiştiğinde (insan boynu: 80 → 71/dk) kaydın tamamına tek bir aralık uymuyor ve bul()
# emin olamıyordu; oysa atımlar bölüm bölüm izlenebiliyordu. İzleme tek başına yeterli kanıt DEĞİL: eski kayıtların birkaçında
# (boşta duran mikrofon, müzik) kalp olmayan bir ritme de tutundu, ama ritmi sürenin en çok %69'unda güvenle izleyebildi;
# nabzı izlenen iki boyun kaydında %85 ve %89. Bu yüzden izleme ancak aşağıdaki şartların hepsiyle "bulundu" sayılır:
# güvenli süre, yeterli atım, düzen (KABUL), ritim gücü (KABUL) ve atım sayımı ile bölümlerin hızının uyuşması (UYUM).
IZ_GUVENLI = 0.75             # ritim, kaydın en az bu kadarında güvenle izlenmiş olmalı
IZ_ARALIK = 12                # güvenilen yerde en az bu kadar atım aralığı olmalı

def olc(v, fs, tur=None):
    """Kayıttan nabız. Dönüş: bul() sözlüğü + yontem ('butun' | 'izleme') + izleme (saf_atim dönüşü)."""
    s = bul(v, fs, tur); r = saf_atim(v, fs, tur); s.update(izleme=r, yontem="butun")
    if not r["ok"]: return s
    eksik = ([f"atım kaydın yalnız %{100 * r['guvenli']:.0f} kadarında güvenle izlenebildi (ölçüm sayılması için %{100 * IZ_GUVENLI:.0f} gerekir)"] if r["guvenli"] < IZ_GUVENLI else []) \
        + ([f"güvenilen yerde yalnız {r['aralik_say']} atım aralığı var"] if r["aralik_say"] < IZ_ARALIK else []) \
        + ([f"düzenli aralık oranı %{100 * r['duzen']:.0f} (gereken %{100 * KABUL['duzen']:.0f})"] if r["aralik_say"] and r["duzen"] < KABUL["duzen"] else []) \
        + ([f"ritim zayıf (r={r['r_ort']:.2f}; gereken {KABUL['r']:.2f})"] if r["r_ort"] < KABUL["r"] else []) \
        + ([f"atım sayımı ({r['hiz_ort']:.0f}/dk) ile bölümlerin hızı ({r['hiz_pencere']:.0f}/dk) uyuşmuyor"]
           if r["aralik_say"] and abs(r["hiz_ort"] - r["hiz_pencere"]) > UYUM * r["hiz_pencere"] else [])
    if s["durum"] == "BULUNDU":                                    # kaydın tamamı zaten buldu: izleme güçlü biçimde başka hız diyorsa güvenme
        if not eksik and abs(r["hiz_ort"] - s["nabiz"]) > UYUM * s["nabiz"]:
            s.update(durum="TAHMIN", guven="tahmin", neden=f"iki inceleme uyuşmuyor: kaydın tamamı {s['nabiz']}/dk, bölüm bölüm izleme {r['hiz_ort']:.0f}/dk diyor")
        return s
    if not eksik: s.update(durum="BULUNDU", guven="ölçüm", nabiz=int(round(r["hiz_ort"])), yontem="izleme", neden="")
    else: s.update(durum="TAHMIN", guven="tahmin", nabiz=int(round(r["hiz_pencere"])), yontem="izleme", neden="; ".join(eksik))   # tahmin: bölümlerin ortak hızı
    return s

def perde_kaydir(y, hz):
    """2 kHz sesin bütün frekanslarını hz kadar yukarı taşır (vuruşların yeri ve gücü değişmez; ses tonlu duyulur)."""
    n = len(y); X = np.fft.fft(y); h = np.zeros(n); h[0] = 1; h[1:(n + 1) // 2] = 2
    if n % 2 == 0: h[n // 2] = 1
    return np.real(np.fft.ifft(X * h) * np.exp(2j * np.pi * hz * np.arange(n) / float(HZ)))

def ses_yaz(yol, y, fs, n_cikis):
    """2 kHz sesi fs hızında, düzeyi yükseltilmiş olarak yazar (en yüksek tepeler yumuşakça sınırlanır)."""
    o = hiz_degistir(y, HZ, fs)[:n_cikis]; o = np.tanh(o * 1.2 / max(float(np.percentile(np.abs(o), 99.9)), 1e-9))
    yaz(yol, o * 0.891 / max(float(np.abs(o).max()), 1e-12), fs)

def resim_yaz(yol, s, W=1600, H=220):
    """Birleşik düzey (mavi); bulunan vuruşlar üstte kırmızı, saniyeler altta gri çentik. Yazı yok (yazı tipi gerekmesin)."""
    c = s["c"]; img = np.full((H, W, 3), 255, np.uint8); n = len(c)
    y = np.clip((c - np.percentile(c, 2)) / max(float(np.percentile(c, 99.7) - np.percentile(c, 2)), 1e-12), 0, 1)
    xs = np.linspace(0, n - 1, W * 2).astype(int); py = (H - 22 - y[xs] * (H - 60)).astype(int); px = np.arange(W * 2) // 2
    for i in range(1, len(px)):
        a, b = sorted((py[i - 1], py[i])); img[a:b + 1, px[i]] = (20, 90, 160)
    for t in s["vurus"]:
        k = int((t - 0.5) * Z_HZ / float(n) * (W - 1)); img[4:26, max(0, k - 1):k + 2] = (215, 40, 40)
    for sn in range(int(s["sure"]) + 1):
        k = int(sn * Z_HZ / float(n) * (W - 1))
        if k < W: img[H - 16:H - (2 if sn % 5 == 0 else 8), k] = (120, 120, 120)
    ham = b"".join(b"\x00" + img[r].tobytes() for r in range(H))
    def parca(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    with open(yol, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + parca(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)) + parca(b"IDAT", zlib.compress(ham, 6)) + parca(b"IEND", b""))

def rapor(s, yol, tur):
    print(f"nabiz_bul: {yol.split('/')[-1]}  ({s['sure']:.0f} sn, tür {tur or 'verilmedi'}, aranan {60 / s['aralik'][1]:.0f}-{60 / s['aralik'][0]:.0f}/dk)")
    bant = ", ".join(f"{a}-{b}" for a, b in s["bantlar"]) + " Hz" if s["bantlar"] else "-"
    iz = s.get("izleme") if s.get("yontem") == "izleme" else None  # sayı bölüm bölüm izlemeden geldiyse
    if iz: bant = f"{iz['bant'][0]}-{iz['bant'][1]} Hz"
    if s["durum"] == "BULUNDU" and iz:
        print(f"  SONUÇ: NABIZ {s['nabiz']}/dk")
        print(f"  dayanak: kayıt bölüm bölüm izlendi: {len(iz['vurus'])} atım; hız başta {iz['hiz'][0]:.0f}, sonda {iz['hiz'][1]:.0f} /dk; "
              f"ritmin güvenle izlendiği süre %{100 * iz['guvenli']:.0f}; düzenli aralık oranı %{100 * iz['duzen']:.0f}; ritim gücü r={iz['r_ort']:.2f}")
        print(f"  nabzın geldiği bantlar: {bant}")
    elif s["durum"] == "BULUNDU":
        d = np.diff(s["vurus"]); uy, top = s["pencere"]
        print(f"  SONUÇ: NABIZ {s['nabiz']}/dk")
        print(f"  dayanak: {len(s['vurus'])} vuruş bulundu; aralık ortancası {np.median(d):.2f} sn ({s['nabiz_vurus']:.0f}/dk), düzenli aralık oranı %{100 * s['duzen']:.0f}; "
              f"ritim gücü r={s['r']:.2f}" + (f"; kaydın {top} bölümünden {uy} tanesi aynı hızı veriyor" if top else ""))
        print(f"  nabzın geldiği bantlar: {bant}")
    elif s["durum"] == "TAHMIN":
        print(f"  SONUÇ: TAHMİN {s['nabiz']}/dk  (güven çok düşük)")
        print(f"  neden tahmin: {s['neden']}.")
        print("  Bu sayı ölçüm değildir, yanlış olabilir: araç emin olamadı, elindeki en iyi adayı yazdı. Yeri ya da teması değiştirip yeniden kaydedin.")
        if s["bantlar"]: print(f"  ritmin görüldüğü bantlar: {bant}")
    else:
        print("  SONUÇ: NABIZ HESAPLANAMADI. Kayıtta tekrar eden hiçbir aralık yok (ses yok ya da neredeyse sessiz).")
    print("  bant bant (Hz: nabız/dk, ritim gücü r): " + "  ".join(f"{b['lo']}-{b['hi']}: " + (f"{60.0 * Z_HZ / b['T']:.0f}, {b['r']:.2f}" if b["T"] > 0 else "-") for b in s["tablo"]))
    r_, duzen_, vurus_, pen_ = (iz["r_ort"], iz["duzen"], len(iz["vurus"]), iz["pencere"]) if iz else (s["r"], s["duzen"], len(s["vurus"]), s["pencere"])
    print(f"nabiz_bul sonuc: durum={s['durum']} nabiz={s['nabiz'] if s['nabiz'] else ''} guven={s['guven'] or ''} r={r_:.2f} duzen={duzen_:.2f} "
          f"vurus={vurus_} pencere={pen_[0]}/{pen_[1]} bant={bant.replace(' ', '').replace(',', '+')} yontem={s.get('yontem', 'butun')}")

def main():
    arg = sys.argv[1:]; yol = None; tur = None; ses = None; resim = None; temiz = None; i = 0
    while i < len(arg):
        a = arg[i]
        if a == "--ses": ses = arg[i + 1]; i += 1
        elif a == "--temiz": temiz = arg[i + 1]; i += 1
        elif a == "--resim": resim = arg[i + 1]; i += 1
        elif a in TUR_ARALIK: tur = a
        elif yol is None: yol = a
        else: print(f"anlaşılmayan seçenek: {a}"); sys.exit(1)
        i += 1
    if not yol: print(__doc__); sys.exit(1)
    v, fs = oku(yol)
    if len(v) < 6 * fs: print("kayıt çok kısa (en az 6 saniye gerekir)"); sys.exit(2)
    s = olc(v, fs, tur); r = s["izleme"]; rapor(s, yol, tur)
    izden = dict(c=r["iz"]["c"], vurus=[t + 0.5 for t in r["vurus"]], sure=s["sure"]) if r["ok"] else None   # resim için: izlenen atımlar
    if s["durum"] == "BULUNDU":
        if ses and s["yontem"] == "butun":
            yaz(ses, nabiz_sesi(s, fs, len(v)), fs)
            print(f"  nabız sesi ({', '.join(f'{a}-{b}' for a, b in s['ses_bant'])} Hz, vuruş araları kısılmış): {ses}")
        if resim: resim_yaz(resim, izden if s["yontem"] == "izleme" else s); print(f"  resim: {resim}")
    else:
        if ses and s["durum"] == "TAHMIN": print("  nabız sesi üretilmedi: tahminde vuruşların yeri güvenilir değil (gürültüden vuruş sesi yapılmaz).")
        if resim and (izden or s["c"] is not None): resim_yaz(resim, izden or s); print(f"  resim (tahmin; vuruş işaretleri güvenilir değil): {resim}")
    if temiz:
        if not r["ok"]: print(f"  yalnız nabız sesi üretilmedi: {r['neden']}. Gürültüden atım sesi yapılmaz."); return
        d = np.diff(r["vurus"])
        print(f"  yalnız nabız sesi: {len(r['vurus'])} atım izlendi (ortalama {60 / np.median(d):.0f}/dk; başta {r['hiz'][0]:.0f}, sonda {r['hiz'][1]:.0f}); "
              f"ses {r['bant'][0]}-{r['bant'][1]} Hz; ritmin güvenle izlendiği süre %{100 * r['guvenli']:.0f}")
        if r["zayif"]: print("  atımın seçilemediği, kısık bırakılan yerler: " + ", ".join(f"{a:.0f}-{b:.0f} sn" for a, b in r["zayif"]))
        ses_yaz(temiz + ".wav", r["y"], fs, len(v))
        if r["merkez"] < DUYULUR_ALT:
            kay = min(KAYDIR_UST, DUYULUR_HEDEF - r["merkez"]); ses_yaz(temiz + "_duyulur.wav", perde_kaydir(r["y"], kay), fs, len(v))
            print(f"  ses çok kalın (ağırlığı {r['merkez']:.0f} Hz; çoğu hoparlör vermez): perdesi {kay:.0f} Hz yükseltilmiş kopyası da yazıldı")

if __name__ == "__main__":
    main()
