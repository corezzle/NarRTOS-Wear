#!/bin/zsh
# NAR-ESP32S3 donanım teşhisi (2026-11-14): açılış listesi + sıcaklık, sonra ROM kipinde SDA/SCL ped testi,
# hat kurtarma, bit-bang I2C taraması ve PMIC durumu. Flash/eFuse'a yazmaz. Ayrıntı: tools/nar_teshis.py
# Kullanım: tools/nar_teshis.sh [--hizli]     Çıkış: 0 sağlam, 1 hat arızası, 2 port yok, 3 ROM'a bağlanılamadı
# Rapor ~/Desktop/NAR-kayitlar/teshis/<MAC'siz zaman damgası>.txt olarak da kaydedilir.
P=~/.platformio/penv/bin/python
R=~/Desktop/NAR-kayitlar/teshis; mkdir -p $R; F=$R/$(date +%Y-%m-%d_%H-%M-%S)_teshis.txt
"$P" "$(dirname $0)/nar_teshis.py" "$@" 2>&1 | tee $F
k=${pipestatus[1]}; echo "\nrapor: $F"; exit $k
