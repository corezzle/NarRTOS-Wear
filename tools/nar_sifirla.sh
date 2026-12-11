#!/bin/zsh
# NAR-ESP32S3'u uygulama kipinde yeniden başlatır (2026-12-05). RTS/DTR darbesi bazen kartı indirme kipinde
# bırakıyor (USB-Serial-JTAG DTR'yi GPIO0 gibi görüyor); bekçi zamanlayıcısıyla sıfırlama strap'leri o anki
# pin seviyesinden yeniden okur, BOOT basılı değilse uygulama açılır.
P=~/.platformio/penv/bin/python; D=~/.platformio/packages/tool-esptoolpy
PORT=$(ls /dev/cu.usbmodem* 2>/dev/null | head -1)
[ -z "$PORT" ] && { echo "kart yok"; exit 1; }
"$P" $D/esptool.py --chip esp32s3 --port $PORT --before default_reset --after watchdog_reset --no-stub read_mac 2>&1 | grep -E "MAC|rror"
