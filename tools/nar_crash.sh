#!/bin/zsh
# Saatteki son çökme dökümünü okur ve geri izi kaynak satırlarına çevirir (2026-12-05).
# Kullanım: zsh tools/nar_crash.sh [env=nar_esp32s3_saat]   — saat USB'de, yeniden başlatmadan.
ENV=${1:-nar_esp32s3_saat}
ELF="$(cd "$(dirname $0)/.." && pwd)/.pio/build/$ENV/firmware.elf"
A=$(ls ~/.platformio/packages/toolchain-xtensa-esp-elf/bin/xtensa-esp-elf-addr2line)
OUT=$(~/.platformio/penv/bin/python - <<'PY'
import serial,glob,time,re
g=glob.glob('/dev/cu.usbmodem*'); s=serial.Serial(); s.port=g[0]; s.baudrate=115200; s.timeout=0.1
s.dsrdtr=True; s.rts=False; s.open(); time.sleep(0.05); s.dtr=False; s.dsrdtr=False
s.write(b'crash\r\nbtlog\r\n'); b=b''; t=time.time()
while time.time()-t<2.5: b+=s.read(8192)
print('\n'.join(l for l in re.sub(r'\x1b\[[0-9;]*m','',b.decode('utf-8','replace')).splitlines() if '[cmd]' in l))
PY
)
echo "$OUT"
BT=$(echo "$OUT" | grep "crash bt:" | grep -oE "0x[0-9a-f]{8}")
[ -n "$BT" ] && "$A" -pfiaC -e "$ELF" ${=BT} | sed "s|$(cd "$(dirname $0)/.." && pwd)/||"
