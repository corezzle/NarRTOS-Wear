#!/bin/zsh
# NAR-ESP32S3 tek komutla kayıt (2026-11-02, saha testi için).
#   tools/nar_kayit.sh normal [sn]   → standart ayar (HPF açık), kanal 3, 48 kHz, 24 bit, MP3 320 kbit/s
#   tools/nar_kayit.sh kedi   [sn]   → "kalp ... kedi" ile aynı (eski ad korunur; dosya adı _kedi)
#   KANAL=13 tools/nar_kayit.sh ...    → iki mikrofon aynı anda; her kanal ayrı dosya (_k1, _k3) ve ayrı işlenir
#   tools/nar_kayit.sh kalp   [sn] [insan|kopek|kedi] [guclu|nefessiz]   → HPF açık (2026-11-06 kullanıcı karşılaştırması), kanal 3, 48 kHz, 24 bit, 320 kbit/s; ham + _temiz MP3 + ritim
#     Tür verilirse temizleme (tools/mic_temiz.py) ritmi yalnız o türün nabız aralığında arar.
#     guclu: güçlü temizleme: vuruş araları daha çok kısılır ve 200 Hz üstü atılır (arka plandaki konuşma azalır; ince sesler de gider).
#     nefessiz: nefes susturma (boyun için): yalnız 40-150 Hz kalır, nefes anları kısılır; kalp aranmaz.
#   tools/nar_kayit.sh boyun  [sn] [insan|kopek|kedi]   → BOYUNDAN NABIZ (göğüste de çalışır): kayıt kayıpsız WAV olarak da saklanır,
#     tools/nabiz_bul.py nabzı hesaplar (ince bantlı arama) ve sonucu yazar; emin olamazsa da sayı verir, ama "TAHMİN (güven çok
#     düşük)" diye ve nedeniyle. Ayrıca YALNIZ NABZIN SESİ üretilir (_saf-atim.mp3; 24 Kasım 2026): nefes, hışırtı, tıkırtı ve vuruş
#     aralarındaki uğultu çıkarılır, kayıttaki nabız sesi kalır (ses eklenmez). Ses çok kalınsa (boyunda 20-50 Hz: çoğu hoparlör
#     vermez) perdesi yükseltilmiş kopyası da yazılır (_saf-atim_duyulur.mp3). Kayıtta izlenebilir bir atım yoksa bu dosyalar
#     üretilmez (gürültüden atım sesi yapılmaz). Resim: _nabiz.png. En az 10 saniyelik kayıt gerekir.
# Kayıt KAYIT_DIZINI'ne (varsayılan ~/Desktop/NAR-kayitlar) YYYY-MM-DD_HH-MM-SS_<mod>.mp3 olarak yazılır
# (ffmpeg yoksa .wav). Kart takılı değilse 60 sn bekler. Eski metin akışı: tools/mic_ham.py + tools/mic_wav.py.
MOD=${1:-normal}; SN=${2:-30}; TUR=${TEMIZ_TUR:-}; KIP=${TEMIZ_KIP:-}
for A in $3 $4; do                                   # sıra önemli değil: tür adı ve/veya "guclu"
  case "$A" in insan|kopek|kedi) TUR=$A ;; guclu|nefessiz) KIP=$A ;; *) echo "anlaşılmayan seçenek: $A (insan|kopek|kedi, guclu ya da nefessiz)"; exit 1 ;; esac
done
case "$TUR" in ""|insan|kopek|kedi) ;; *) echo "tür insan, kopek ya da kedi olmalı (yazılan: $TUR)"; exit 1 ;; esac
DIZIN=${KAYIT_DIZINI:-$HOME/Desktop/NAR-kayitlar}; mkdir -p "$DIZIN"
cd "$(dirname $0)/.." || exit 1
case $MOD in normal) VAR=0 ;; kalp) VAR=0 ;; kedi) VAR=0; TUR=${TUR:-kedi} ;; boyun) VAR=0 ;; *) echo "kullanım: nar_kayit.sh normal|kalp|kedi|boyun [saniye] [insan|kopek|kedi] [guclu|nefessiz]"; exit 1 ;; esac
# 2026-11-06: 48 kHz, ikili akış, 24 bit, MP3 320 kbit/s. BIT=16 ile 16 bit.
TMP=$(mktemp -d)/kayit.wav
for DENEME in 1 2 3; do
  python3 -u tools/mic_raw.py "$TMP" "$SN" "${KANAL:-3}" "${BIT:-24}" "$VAR" && ls ${TMP%.wav}*.wav >/dev/null 2>&1 && break
  echo "kayıt yarım kaldı, yeniden deneniyor ($DENEME/3)"
done
ls ${TMP%.wav}*.wav >/dev/null 2>&1 || { echo "kayıt alınamadı"; exit 2; }
AD0="$DIZIN/$(date +%F)_$(date +%H-%M-%S)_${MOD}"
for W in ${TMP%.wav}*.wav(N); do                       # KANAL=13 → kayit_k1.wav, kayit_k3.wav; tek kanal → kayit.wav
  case $W in *_temiz.wav|*_saf*.wav) continue ;; esac
  EK=${${W:t:r}#kayit}; AD="$AD0$EK"
  ffmpeg -hide_banner -loglevel error -y -i "$W" -ac 1 -c:a libmp3lame -b:a 320k "$AD.mp3" || { cp "$W" "$AD.wav"; echo "dosya: $AD.wav"; continue; }
  echo "dosya: $AD.mp3"; echo "wav: $W"
  if [ "$MOD" = kalp ] || [ "$MOD" = kedi ]; then
    /opt/homebrew/bin/python3 tools/mic_temiz.py "$W" "${W%.wav}_temiz.wav" ${TEMIZ_GUC:+"$TEMIZ_GUC"} ${TUR:+"$TUR"} ${KIP:+"$KIP"} \
      && ffmpeg -hide_banner -loglevel error -y -i "${W%.wav}_temiz.wav" -ac 1 -c:a libmp3lame -b:a 320k "${AD}_temiz.mp3" \
      && echo "temiz: ${AD}_temiz.mp3"
  fi
  if [ "$MOD" = boyun ]; then
    cp "$W" "$AD.wav" && echo "kayıpsız kayıt: $AD.wav"
    /opt/homebrew/bin/python3 tools/nabiz_bul.py "$AD.wav" ${TUR:+"$TUR"} --temiz "${W%.wav}_saf" --resim "${AD}_nabiz.png"
    [ -f "${W%.wav}_saf.wav" ] && ffmpeg -hide_banner -loglevel error -y -i "${W%.wav}_saf.wav" -ac 1 -c:a libmp3lame -b:a 320k "${AD}_saf-atim.mp3" \
      && echo "yalnız nabız sesi (gerçek kalınlığında; iyi kulaklıkla): ${AD}_saf-atim.mp3"
    [ -f "${W%.wav}_saf_duyulur.wav" ] && ffmpeg -hide_banner -loglevel error -y -i "${W%.wav}_saf_duyulur.wav" -ac 1 -c:a libmp3lame -b:a 320k "${AD}_saf-atim_duyulur.mp3" \
      && echo "aynı ses, her hoparlörde duyulur (perdesi yükseltilmiş): ${AD}_saf-atim_duyulur.mp3"
  fi
done
exit 0
