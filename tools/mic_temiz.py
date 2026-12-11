#!/usr/bin/env python3
"""
mic_temiz.py: kalp kaydını dinleme için temizler (numpy gerekir).

Kullanım: python3 tools/mic_temiz.py <giris.wav> <cikis.wav> [guc] [insan|kopek|kedi] [guclu|nefessiz]     (sıra önemli değil)
    guc: vuruş aralarının ne kadar kısılacağı (0 = hiç, 1 = varsayılan, en çok 1.5). TEMIZ_GUC ortam değişkeni de olur.
    tür: verilirse ritim yalnız o türün nabız aralığında aranır (TEMIZ_TUR ortam değişkeni de olur).
    guclu: güçlü temizleme (TEMIZ_KIP=guclu da olur): vuruş araları 24 dB kısılır (guc 1.5) ve 200 Hz'in üstü atılır
        (kedide 300 Hz). Arka plandaki konuşma belirgin azalır; karşılığında vuruşların keskin kısmı ve üfürüm gibi
        ince sesler de gider.
    nefessiz: nefes susturma (TEMIZ_KIP=nefessiz de olur; NefesSusturucu sınıfı). Boyun gibi kalp ritminin bulunamadığı
        yerler içindir: yalnız 40-150 Hz bırakılır ve nefes alınan anlar 22 dB kısılır. KALP ARAMAZ, vuruş aralarını
        kısmaz, nabız vermez; kalan ses kalp olduğu için değil, nefes olmadığı için kalır. Ses 0,2 sn gecikir.

Ne yapar (Temizleyici sınıfı; Corezzle Ölçüm uygulamasındaki src/temiz.js bunun birebir çevirisidir, İKİSİ BİRLİKTE
değişmeli):
  1. Bantlara ayırma: 20 Hz altı ve 400 Hz üstü atılır (çok kalın kıpırtı ve hışırtı gider); kalan ses üç banda
     bölünür: 20-60, 60-150, 150-400 Hz.
  2. Bant seçimi: her bantta ritmin gücüne ve kararlılığına bakılır; ritmi en iyi taşıyan bant "yönetici" olur.
     Vuruşları arka plandan sıyrılmayan (tepe / zemin düşük), yalnız uğultu taşıyan bantlar kısılır (en çok 14 dB).
  3. Vuruş aralarını kısma: yönetici banttaki ses düzeyi vuruş tepelerine yakınken ses olduğu gibi geçer, vuruş
     aralarında kısılır (en çok 16 dB). Kalple AYNI kalınlıktaki sürekli uğultuyu azaltan adım budur.
  4. Ritim desteği: vuruşlar düzenli tekrarlanıyorsa, bir ve iki vuruş önce de yüksek olan anlar öne alınır;
     tekrarlamayan dış sesler (tek darbe, sürtünme) kapıyı tam açamaz. Kapının kapanma süresi ve bu karşılaştırmanın
     hoşgörüsü bulunan vuruş aralığına göre küçülür (kedi gibi hızlı kalpte kapı vuruş aralarında kapanabilsin diye).
  Kısma yalnız kayıtta DÜZENLİ ve KARARLI bir ritim görülüyorsa uygulanır (ritim gücü r ve son 4 saniyedeki
  tahminlerin tutarlılığı; canlıda bu yüzden ilk 6-8 saniye yalnız süzme yapılır). Ritim yoksa ses yalnız 20-400 Hz'e süzülür: düzensiz dış seslerden "vuruş" üretilmez.
  Bunun bedeli: ritmi çok düzensiz bir kalpte temizleme zayıf kalır.

Sınırlar: vuruşla AYNI ANDA ve aynı bantta gelen dış ses ayrılamaz. Üfürüm gibi vuruş arasındaki gerçek sesler de
kısılır ve 400 Hz üstü atılır: tıbbi değerlendirme için ham dosya saklanmalıdır. Hesap 8 kHz'te, yalnız geçmişe
bakarak (canlı dinlemede de aynısı çalışsın diye) yapılır; dosyada ilk saniyeler de temiz olsun diye baştaki 6 sn ön
ısıtmada kullanılır.
"""
import math, os, sys, wave
import numpy as np

HZ = 8000                    # hesap hızı
KES_ALT, KES_UST = 20.0, 400.0
BOLME = (60.0, 150.0)        # bant sınırları: 20-60, 60-150, 150-400 Hz
K_HZ = 200                   # düzey izleme hızı
ONE_BAK = 0.035              # sn: ses bu kadar geciktirilir, kapı vuruştan önce açılabilsin
HALKA_SN = 6.0               # düzey ve ritim için bakılan geçmiş
ZEMIN_P, TEPE_P = 0.30, 0.95
ALT_KAT, UST_ORAN = 1.25, 0.45
DERINLIK_DB = 16.0           # guc = 1 iken vuruş aralarında en çok kısma
ACILIS_MS, KAPANIS_MS = 8.0, 90.0
# Hızlı kalpte (kedi) vuruşlar sık: kapı aralarda kapanabilsin diye kapanış süresi ve ritim hoşgörüsü vuruş aralığıyla küçülür.
KAPANIS_ORAN, KAPANIS_MIN_MS = 0.11, 25.0   # kapanış = vuruş aralığının %11'i (en çok 90, en az 25 ms): 69/dk → 90, 200/dk → 33 ms
PENCERE_ORAN, PENCERE_MIN = 0.07, 3         # hoşgörü = vuruş aralığının ±%7'si (en çok ±40, en az ±15 ms)
R_ALT, R_ARALIK = 0.20, 0.20           # ritim güveni: r 0,20'de 0, 0,40'ta 1
KARAR_N, KARAR_YAKIN = 8, 0.12         # kararlılık: son 8 ritim tahmininden (4 sn) ortancaya ±%12 yakın olanların payı
KARAR_ALT, KARAR_ARALIK = 0.50, 0.375  # kararlılık güveni: pay 0,50'de 0, 0,875'te 1
CUKUR = 0.10                 # ritim tepesi ancak benzerlik önce bunun altına indikten sonra aranır (vuruş dar bir tepedir;
                             # nefes gibi yavaş dalgalanan sesler bu çukuru geç verir ya da hiç vermez)
GEC_MIN, GEC_MAX = 0.20, 1.70          # aranan vuruş aralığı (sn): 35-300/dk (tür bilinmiyorken)
# Tür biliniyorsa aralık daralır (nabiz_ref.PROFIL ile aynı): nefes gibi daha yavaş tekrarlar vuruş sayılmaz.
TUR_ARALIK = {"insan": (0.30, 1.71), "kopek": (0.24, 1.50), "kedi": (0.20, 0.60)}
# Güçlü temizleme: kısma gücü ve üst kesim. Konuşmanın büyük kısmı 200 Hz üstündedir; kedide kalp sesi 300 Hz'e çıktığı için sınır 300.
GUCLU_GUC = 1.5
GUCLU_UST = {"kedi": 300.0}; GUCLU_UST_GENEL = 200.0
TEPE_ORAN = 0.80
PENCERE = 8                  # ritim desteğinde ±40 ms hoşgörü (düzey örneği)
BANT_ALT, BANT_UST, BANT_MIN = 2.5, 4.0, 0.2   # bant ağırlığı: tepe/zemin 2,5'te en az (0,2 = -14 dB), 4'te tam
BANT_GECIS = 1.2             # yönetici bant ancak başka bantın ritim puanı %20 daha yüksekse değişir
BANT_TAU = 0.5               # sn: bant ağırlıklarının yumuşatılması


def biquad(tur, fc, fs, q=0.7071):
    w = 2.0 * math.pi * fc / fs; c = math.cos(w); sn = math.sin(w); al = sn / (2.0 * q); a0 = 1 + al
    if tur == "lp": b0 = (1 - c) / 2 / a0; b1 = (1 - c) / a0
    else:           b0 = (1 + c) / 2 / a0; b1 = -(1 + c) / a0
    return (b0, b1, b0, -2 * c / a0, (1 - al) / a0)


class Zincir:
    """Art arda ikinci derece süzgeçler (örnek örnek)."""
    def __init__(self, katsayilar):
        self.k = list(katsayilar); self.z = [[0.0, 0.0] for _ in self.k]
    def isle(self, v):
        for (b0, b1, b2, a1, a2), z in zip(self.k, self.z):
            y = b0 * v + z[0]; z[0] = b1 * v - a1 * y + z[1]; z[1] = b2 * v - a2 * y; v = y
        return v


class Temizleyici:
    """Örnek örnek çalışır, yalnız geçmişe bakar. isle(dizi) → aynı uzunlukta dizi (ONE_BAK kadar gecikmiş)."""
    def __init__(self, fs=HZ, guc=1.0, tur=None, guclu=False):
        if guclu and guc is None: guc = GUCLU_GUC
        if guc is None: guc = 1.0
        self.fs = fs; self.guc = max(0.0, min(1.5, guc)); b = biquad; self.guclu = bool(guclu)
        self.kes_ust = GUCLU_UST.get(tur, GUCLU_UST_GENEL) if guclu else KES_UST
        self.gec = TUR_ARALIK.get(tur, (GEC_MIN, GEC_MAX))
        self.on = Zincir([b("hp", KES_ALT, fs), b("hp", KES_ALT, fs)])
        self.alcak = Zincir([b("lp", BOLME[0], fs), b("lp", BOLME[0], fs)])
        self.ust = Zincir([b("hp", BOLME[0], fs), b("hp", BOLME[0], fs)])
        self.orta = Zincir([b("lp", BOLME[1], fs), b("lp", BOLME[1], fs)])
        self.yuksek = Zincir([b("hp", BOLME[1], fs), b("hp", BOLME[1], fs), b("lp", self.kes_ust, fs), b("lp", self.kes_ust, fs)])
        self.D = max(1, int(round(fs / K_HZ))); self.L = max(1, int(round(ONE_BAK * fs)))
        self.gecikme = [[0.0] * self.L for _ in range(3)]; self.gi = 0
        self.toplam = [0.0, 0.0, 0.0]; self.sayac = 0
        self.son5 = [[0.0] * 5 for _ in range(3)]; self.s5 = 0
        self.N = int(round(HALKA_SN * K_HZ)); self.halka = [[0.0] * self.N for _ in range(3)]; self.hi = 0; self.adet = 0
        self.zemin = [None] * 3; self.tepe = [None] * 3; self.bel = [0.0] * 3
        self.yon = 1; self.Tb = [0, 0, 0]; self.rb = [0.0, 0.0, 0.0]; self.Tg = [[], [], []]; self.karar = [0.0, 0.0, 0.0]
        self.T = 0; self.r = 0.0; self.guven = 0.0
        self.w = [1.0, 1.0, 1.0]; self.wh = [1.0, 1.0, 1.0]; self.a_w = 1.0 - math.exp(-1.0 / (BANT_TAU * K_HZ))
        self.hedef = 1.0; self.g = 1.0; self.pen = PENCERE
        self.a_ac = 1.0 - math.exp(-1.0 / (ACILIS_MS / 1000.0 * fs)); self.a_kap = 1.0 - math.exp(-1.0 / (KAPANIS_MS / 1000.0 * fs))

    def _gecmis(self, b, geri):
        """geri = 0 en son düzey örneği."""
        return self.halka[b][(self.hi - 1 - geri) % self.N]

    def _sirali(self, b):
        n = min(self.adet, self.N)
        return [self.halka[b][(self.hi - n + i) % self.N] for i in range(n)]

    def _duzeyler(self):
        for b in range(3):
            s = sorted(self._sirali(b)); n = len(s)
            self.zemin[b] = s[int(ZEMIN_P * (n - 1))]; self.tepe[b] = s[int(TEPE_P * (n - 1))]
            self.bel[b] = self.tepe[b] / max(self.zemin[b], 1e-12)

    def _ritim_bant(self, b):
        """Banttaki düzeyin kendini tekrarladığı aralık: (T düzey örneği, r). Bulunamazsa (0, 0)."""
        x = np.array(self._sirali(b)); x = x - x.mean(); n = len(x); pay = float(np.dot(x, x))
        l0 = int(round(self.gec[0] * K_HZ)); l1 = min(int(round(self.gec[1] * K_HZ)), n // 2)
        if pay <= 0 or l1 <= l0 + 2: return 0, 0.0
        ac = [float(np.dot(x[:n - l], x[l:])) / pay for l in range(0, l1 + 4)]
        m = len(ac); sm = [sum(ac[max(0, l - 2):min(m, l + 3)]) / float(min(m, l + 3) - max(0, l - 2)) for l in range(m)]   # 5'lik düzleştirme
        cukur = 0
        for l in range(1, l1):
            if sm[l] <= CUKUR: cukur = l; break
        if not cukur: return 0, 0.0
        bas = max(l0, cukur); enb = max(sm[bas:l1 + 1])
        if enb <= 0: return 0, 0.0
        for i in range(bas, l1 + 1):                   # en kısa gecikmeli, en yükseğin %80'ine ulaşan GERÇEK yerel tepe
            if sm[i] > sm[i - 1] and sm[i] >= sm[i + 1] and sm[i] >= TEPE_ORAN * enb: return i, sm[i]
        return 0, 0.0                                  # yalnız aralığın kenarına doğru yükselen eğri: tepe değil

    def _ritim(self):
        """Her bantta ritim ve kararlılığı; yönetici bant = ritmi en güçlü ve en kararlı olan."""
        for b in range(3):
            T, r = self._ritim_bant(b); self.Tb[b] = T; self.rb[b] = r
            g = self.Tg[b]; g.append(T)
            if len(g) > KARAR_N: g.pop(0)
            var = sorted(t for t in g if t > 0); orta = var[len(var) // 2] if var else 0
            self.karar[b] = sum(1 for t in g if t > 0 and abs(t - orta) <= KARAR_YAKIN * orta) / float(KARAR_N)
        puan = [max(self.rb[b], 0.0) * self.karar[b] for b in range(3)]
        en = max(range(3), key=lambda b: puan[b])
        if en != self.yon and puan[en] > BANT_GECIS * puan[self.yon]: self.yon = en
        self.T = self.Tb[self.yon]; self.r = self.rb[self.yon]
        tau = KAPANIS_MS / 1000.0; self.pen = PENCERE          # ritim biliniyorsa kapı ve hoşgörü vuruş aralığına uyar
        if self.T > 0 and self.r >= R_ALT:
            tau = max(KAPANIS_MIN_MS / 1000.0, min(tau, KAPANIS_ORAN * self.T / K_HZ))
            self.pen = max(PENCERE_MIN, min(PENCERE, int(round(PENCERE_ORAN * self.T))))
        self.a_kap = 1.0 - math.exp(-1.0 / (tau * self.fs))

    def _duzey(self, v3):
        for b in range(3):
            self.son5[b][self.s5] = v3[b]; self.halka[b][self.hi] = sum(self.son5[b]) / 5.0
        self.s5 = (self.s5 + 1) % 5; self.hi = (self.hi + 1) % self.N; self.adet += 1
        if self.adet >= 2 * K_HZ and self.adet % (K_HZ // 4) == 0: self._duzeyler()
        if self.adet >= 4 * K_HZ and self.adet % (K_HZ // 2) == 0: self._ritim()
        for b in range(3): self.w[b] += (self.wh[b] - self.w[b]) * self.a_w
        y = self.yon
        if self.zemin[y] is None: self.hedef = 1.0; return
        gr = max(0.0, min(1.0, (self.r - R_ALT) / R_ARALIK))
        gr *= max(0.0, min(1.0, (self.karar[y] - KARAR_ALT) / KARAR_ARALIK))   # ritim hem güçlü hem kararlı olmalı
        self.guven = gr; kuv = min(1.0, self.guc) * self.guven
        for b in range(3):                             # vuruş taşımayan bant kısılır; yönetici bant hep tam geçer
            q = 1.0 if b == y else max(BANT_MIN, min(1.0, (self.bel[b] - BANT_ALT) / (BANT_UST - BANT_ALT)))
            self.wh[b] = 1.0 - kuv * (1.0 - q)
        e = self._gecmis(y, 0); c = e; n = min(self.adet, self.N)
        if gr > 0 and self.T > 0 and 2 * self.T + self.pen < n:
            p1 = max(self._gecmis(y, self.T + k) for k in range(-self.pen, self.pen + 1))
            p2 = max(self._gecmis(y, 2 * self.T + k) for k in range(-self.pen, self.pen + 1))
            c = (max(e, 1e-12) ** (1.0 - 0.5 * gr)) * (max(0.5 * (p1 + p2), 1e-12) ** (0.5 * gr))
        alt = self.zemin[y] * ALT_KAT; ust = alt + UST_ORAN * max(self.tepe[y] - alt, 1e-12)
        u = max(0.0, min(1.0, (c - alt) / (ust - alt))); u = u * u * (3.0 - 2.0 * u)
        gmin = 10 ** (-(self.guc * DERINLIK_DB * self.guven) / 20.0)
        self.hedef = gmin + (1.0 - gmin) * u

    def isle(self, xs):
        out = [0.0] * len(xs); L = self.L; G = self.gecikme; t = self.toplam; w = self.w
        for i, v in enumerate(xs):
            p = self.on.isle(float(v)); a = self.alcak.isle(p); u = self.ust.isle(p); o = self.orta.isle(u); h = self.yuksek.isle(u)
            gi = self.gi; ea, eo, eh = G[0][gi], G[1][gi], G[2][gi]; G[0][gi] = a; G[1][gi] = o; G[2][gi] = h
            self.gi = gi + 1 if gi + 1 < L else 0
            t[0] += abs(a); t[1] += abs(o); t[2] += abs(h); self.sayac += 1
            if self.sayac == self.D:
                self._duzey([t[0] / self.D, t[1] / self.D, t[2] / self.D]); t[0] = t[1] = t[2] = 0.0; self.sayac = 0
            self.g += (self.hedef - self.g) * (self.a_ac if self.hedef > self.g else self.a_kap)
            out[i] = (w[0] * ea + w[1] * eo + w[2] * eh) * self.g
        return out


# ───────────────────────── nefes susturma (kalp aramaz) ─────────────────────────
N_ALT, N_UST = 40.0, 150.0            # kalan ses bandı
ND_ALT, ND_UST = 250.0, 1500.0        # nefesin arandığı bant
N_DILIM = 0.05                        # sn: nefes düzeyi bu dilimlerle ölçülür
N_HALKA_SN = 12.0                     # zemin için bakılan geçmiş
N_ZEMIN_P, N_KAT = 0.35, 2.0          # nefes var: düzey > zeminin (35. yüzdelik) 2 katı
N_ONE_BAK = 0.20                      # sn: ses bu kadar geciktirilir, kısma nefesin başından önce başlayabilsin
N_TUT = 3                             # nefes bittikten sonra bu kadar dilim (150 ms) daha kısık kalır
N_TABAN = 0.08                        # nefes anında kazanç (-22 dB)
N_KAPAN_MS, N_ACIL_MS = 60.0, 150.0   # kısılma ve geri açılma yumuşatması
# Geçirme bandı düz kalsın diye Butterworth katsayıları: alt kesim 4. derece, üst kesim 8. derece (150 Hz'in üstü hızla düşer)
N_Q_ALT = (0.5412, 1.3066); N_Q_UST = (0.5098, 0.6013, 0.9000, 2.5629)


class NefesSusturucu:
    """Örnek örnek çalışır, yalnız geçmişe bakar. isle(dizi) → aynı uzunlukta dizi (N_ONE_BAK kadar gecikmiş)."""
    def __init__(self, fs=HZ):
        self.fs = fs; b = biquad
        self.ses = Zincir([b("hp", N_ALT, fs, q) for q in N_Q_ALT] + [b("lp", N_UST, fs, q) for q in N_Q_UST])
        self.algi = Zincir([b("hp", ND_ALT, fs)] * 2 + [b("lp", ND_UST, fs)] * 2)
        self.D = max(1, int(round(N_DILIM * fs))); self.L = max(1, int(round(N_ONE_BAK * fs)))
        self.gecikme = [0.0] * self.L; self.gi = 0; self.toplam = 0.0; self.sayac = 0
        self.son5 = [0.0] * 5; self.s5 = 0
        self.N = int(round(N_HALKA_SN / N_DILIM)); self.halka = [0.0] * self.N; self.hi = 0; self.adet = 0
        self.zemin = None; self.nefes = False; self.tut = 0; self.hedef = 1.0; self.g = 1.0; self.nefes_dilim = 0
        self.a_kapan = 1.0 - math.exp(-1.0 / (N_KAPAN_MS / 1000.0 * fs)); self.a_acil = 1.0 - math.exp(-1.0 / (N_ACIL_MS / 1000.0 * fs))

    def _dilim(self, v):
        self.son5[self.s5] = v; self.s5 = (self.s5 + 1) % 5
        e = sum(self.son5) / 5.0
        self.halka[self.hi] = e; self.hi = (self.hi + 1) % self.N; self.adet += 1
        n = min(self.adet, self.N)
        if n >= int(round(2.0 / N_DILIM)):                # 2 sn'den sonra zemin bilinir
            s = sorted(self.halka[(self.hi - n + i) % self.N] for i in range(n)); self.zemin = s[int(N_ZEMIN_P * (n - 1))]
        self.nefes = self.zemin is not None and e > N_KAT * self.zemin
        if self.nefes: self.tut = N_TUT; self.nefes_dilim += 1
        elif self.tut > 0: self.tut -= 1
        self.hedef = N_TABAN if (self.nefes or self.tut > 0) else 1.0

    def isle(self, xs):
        out = [0.0] * len(xs); L = self.L; G = self.gecikme
        for i, v in enumerate(xs):
            v = float(v); s = self.ses.isle(v); gi = self.gi; eski = G[gi]; G[gi] = s; self.gi = gi + 1 if gi + 1 < L else 0
            self.toplam += abs(self.algi.isle(v)); self.sayac += 1
            if self.sayac == self.D: self._dilim(self.toplam / self.D); self.toplam = 0.0; self.sayac = 0
            self.g += (self.hedef - self.g) * (self.a_kapan if self.hedef < self.g else self.a_acil)
            out[i] = eski * self.g
        return out


# ───────────────────────── dosya işleri (yalnız bu araçta) ─────────────────────────
def oku(yol):
    with wave.open(yol) as f:
        fs, w, n = f.getframerate(), f.getsampwidth(), f.getnframes(); d = f.readframes(n)
    if w == 3:
        a = np.frombuffer(d, dtype=np.uint8).reshape(-1, 3).astype(np.int32)
        r = a[:, 0] | a[:, 1] << 8 | a[:, 2] << 16
        return np.where(r >= 1 << 23, r - (1 << 24), r) / 2 ** 23, fs
    return np.frombuffer(d, dtype=np.int16) / 2 ** 15, fs

def yaz(yol, x, fs):
    b = np.round(x * (2 ** 23 - 1)).astype(np.int32)
    o = np.zeros((len(b), 3), dtype=np.uint8); o[:, 0] = b & 255; o[:, 1] = (b >> 8) & 255; o[:, 2] = (b >> 16) & 255
    with wave.open(yol, "wb") as f:
        f.setnchannels(1); f.setsampwidth(3); f.setframerate(fs); f.writeframes(o.tobytes())

def ritim(x, fs):
    S = np.fft.rfft(x); F = np.fft.rfftfreq(len(x), 1 / fs); S[(F < 20) | (F > 300)] = 0
    e = np.abs(np.fft.irfft(S, len(x))); L = fs // 100; e = e[:len(e) // L * L].reshape(-1, L).mean(1)
    e = np.convolve(e, np.ones(5) / 5, "same"); e = e - e.mean()
    ac = np.correlate(e, e, "full")[len(e) - 1:]; ac = ac / ac[0]
    i = 20 + int(np.argmax(ac[20:171]))
    return 6000 / i, float(ac[i]), float(ac[i // 2])

def temizle(v, fs, guc=1.0, tur=None, guclu=False):
    """Bütün dosya: 8 kHz'e indir, baştaki 6 sn ile ön ısıt, temizle, eski hıza çıkar. Dönüş: (ses, temizleyici)."""
    k = max(1, int(round(fs / HZ))); n = len(v) // k
    x = v[:n * k].reshape(-1, k).mean(1)                       # k'lık ortalama: 8 kHz
    t = Temizleyici(fs / k, guc, tur, guclu)
    isin = min(len(x), int(HALKA_SN * fs / k))
    t.isle(x[:isin])                                           # ön ısıtma: düzeyler ve ritim öğrenilir, çıktısı atılır
    y = np.array(t.isle(x)); L = t.L
    y = np.concatenate([y[L:], np.zeros(L)])                   # öne bakma gecikmesini geri al
    o = np.interp(np.arange(n * k) / k, np.arange(n) + (k - 1) / (2.0 * k) if k > 1 else np.arange(n), y)
    return o, t

def nefes_sustur(v, fs):
    """Bütün dosya: 8 kHz'e indir, baştaki 6 sn ile ön ısıt, nefesi sustur, eski hıza çıkar. Dönüş: (ses, susturucu)."""
    k = max(1, int(round(fs / HZ))); n = len(v) // k
    x = v[:n * k].reshape(-1, k).mean(1); t = NefesSusturucu(fs / k)
    t.isle(x[:min(len(x), int(HALKA_SN * fs / k))]); t.nefes_dilim = 0; bas = t.adet
    y = np.array(t.isle(x)); L = t.L; y = np.concatenate([y[L:], np.zeros(L)])
    o = np.interp(np.arange(n * k) / k, np.arange(n) + (k - 1) / (2.0 * k) if k > 1 else np.arange(n), y)
    t.oran = t.nefes_dilim / float(max(1, t.adet - bas))
    return o, t

def main():
    v, fs = oku(sys.argv[1])
    guc = float(os.environ["TEMIZ_GUC"]) if os.environ.get("TEMIZ_GUC") else None
    tur = os.environ.get("TEMIZ_TUR") or None; guclu = os.environ.get("TEMIZ_KIP") == "guclu"; nefessiz = os.environ.get("TEMIZ_KIP") == "nefessiz"
    for a in sys.argv[3:]:                              # sıra önemli değil: sayı = güç, tür adı, "guclu"
        if a in TUR_ARALIK: tur = a
        elif a == "guclu": guclu = True
        elif a == "nefessiz": nefessiz = True
        else:
            try: guc = float(a)
            except ValueError: print(f"anlaşılmayan seçenek: {a} (sayı, insan|kopek|kedi, guclu ya da nefessiz)"); sys.exit(1)
    if tur and tur not in TUR_ARALIK: print("tür insan, kopek ya da kedi olmalı"); sys.exit(1)
    if nefessiz:                                         # kalp aranmaz: yalnız 40-150 Hz + nefes anlarını kısma
        o, t = nefes_sustur(v, fs)
        o = np.tanh(o * 1.2 / max(np.percentile(np.abs(o), 99.9), 1e-9)); o = o * 0.891 / max(np.abs(o).max(), 1e-12)
        yaz(sys.argv[2], o, fs)
        print(f"nefes susturma: 40-150 Hz birakildi, nefes anlari (surenin %{100 * t.oran:.0f}'i) 22 dB kisildi; kalp aranmadi, nabiz verilmez")
        return
    o, t = temizle(v, fs, guc, tur, guclu); guc = t.guc
    o = np.tanh(o * 1.2 / max(np.percentile(np.abs(o), 99.9), 1e-9))   # tek darbeler seviyeyi düşürmesin
    o = o * 0.891 / max(np.abs(o).max(), 1e-12)
    yaz(sys.argv[2], o, fs)
    a, b = ritim(v, fs), ritim(o, fs)
    print(f"ritim ham {a[0]:.0f}/dk r={a[1]:.2f} (yarı periyot r={a[2]:.2f}); temiz {b[0]:.0f}/dk r={b[1]:.2f}")
    ad = ("20-60", "60-150", "150-%d" % t.kes_ust)
    print(f"temizleme: {'GUCLU, ust kesim %d Hz, ' % t.kes_ust if t.guclu else ''}guc {guc:.2f}, vurus guveni {t.guven:.2f}, yonetici bant {ad[t.yon]} Hz, bant agirliklari "
          + " ".join(f"{ad[b]}:{t.w[b]:.2f}" for b in range(3)) + (" (vurus gorulmedi: yalniz suzuldu)" if t.guven < 0.05 else ""))

if __name__ == "__main__":
    main()
