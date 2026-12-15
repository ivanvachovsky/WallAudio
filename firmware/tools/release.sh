#!/bin/bash
# Copies the built firmware into the web installer (docs/) and writes its manifest.
# usage: tools/release.sh <path to the WallAudio repo>   (run after building s3-main, wifi-test,
#        bt-receiver/build and bt-receiver/build-devlink)
set -euo pipefail
FW=$(cd "$(dirname "$0")/.." && pwd)
SITE="$1/docs"
OUT="$SITE/firmware"
mkdir -p "$OUT"
. /opt/esp/env.sh >/dev/null 2>&1
S3="$FW/s3-main/build"
VER=$(python3 -c "import json;print(json.load(open('$S3/project_description.json'))['project_version'])")
python3 "$FW/tools/make_bt_package.py" "$FW/bt-receiver/build" "$OUT/zumungo-bt.bin"
BTVER=$(python3 -c "print(open('$OUT/zumungo-bt.bin','rb').read()[8:40].split(b'\0')[0].decode())")
cp "$S3/bootloader/bootloader.bin"               "$OUT/s3-bootloader.bin"
cp "$S3/partition_table/partition-table.bin"     "$OUT/s3-partitions.bin"
cp "$S3/ota_data_initial.bin"                    "$OUT/s3-otadata.bin"
cp "$S3/zamp-s3.bin"                             "$OUT/zumungo-streamer-s3-update.bin"
rm -f "$OUT/zumungo-streamer-s3.bin"
(cd "$FW/wifi-test/build" && python3 -m esptool --chip esp32 merge_bin -o "$OUT/zumungo-wifi-test-esp32.bin" @flash_args >/dev/null)
(cd "$FW/bt-receiver/build-devlink" && python3 -m esptool --chip esp32 merge_bin -o "$OUT/zumungo-bt-test-esp32.bin" \
    --flash_mode dio --flash_size 4MB 0x1000 bootloader/bootloader.bin 0x8000 partition_table/partition-table.bin 0x10000 zamp-bt.bin >/dev/null)
BTOFF=$(python3 - "$FW/s3-main/partitions.csv" <<'PY'
import sys
for l in open(sys.argv[1]):
    f=[x.strip() for x in l.split(',')]
    if f[0]=='btfw': print(int(f[3],16))
PY
)
cat > "$SITE/manifest.json" <<JSON
{
  "name": "Zumungo Streamer-Amp",
  "version": "$VER",
  "bt_version": "$BTVER",
  "builds": [
    {
      "chipFamily": "ESP32-S3",
      "parts": [
        { "path": "firmware/s3-bootloader.bin", "offset": 0 },
        { "path": "firmware/s3-partitions.bin", "offset": 32768 },
        { "path": "firmware/s3-otadata.bin", "offset": 61440 },
        { "path": "firmware/zumungo-streamer-s3-update.bin", "offset": 131072 },
        { "path": "firmware/zumungo-bt.bin", "offset": $BTOFF }
      ]
    },
    {
      "chipFamily": "ESP32",
      "parts": [ { "path": "firmware/zumungo-wifi-test-esp32.bin", "offset": 0 } ]
    },
    {
      "chipFamily": "ESP32",
      "role": "bt-test",
      "parts": [ { "path": "firmware/zumungo-bt-test-esp32.bin", "offset": 0 } ]
    }
  ]
}
JSON
echo "release $VER (Bluetooth $BTVER) staged in $SITE"
