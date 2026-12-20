#!/usr/bin/env bash
# Publish the current build as the OTA image for one node.
# The node picks it up on its next wake (POST response offers it when the ELF sha differs).
#
#   ./ota_publish.sh <node_id>            e.g. esp32-7BF158_Viltstigen_Outdoor
#
# LOCATION_STR is compiled in, so build with the right value for that node first.
# Remove the image again with:  ssh $HOST rm $DIR/<node_id>.bin
set -euo pipefail

NODE_ID="${1:?usage: $0 <node_id>}"
HOST="${OTA_HOST:-pi@rpi7.local}"
DIR="${OTA_DIR:-app/esp32_bme280/server/firmware}"
BIN="$(dirname "$0")/build/env.bin"

[[ -f "$BIN" ]] || { echo "No $BIN - run idf.py build first" >&2; exit 1; }

# Show what is being published (version + sha16 from the app descriptor)
python3 - "$BIN" <<'EOF'
import struct, sys
d = open(sys.argv[1], "rb").read(0x20 + 0xB0)[0x20:]
assert struct.unpack_from("<I", d)[0] == 0xABCD5432, "no app descriptor"
print("version:", d[16:48].split(b"\0")[0].decode(), " sha:", d[0x90:0xB0].hex()[:16])
EOF

loc=$(grep -o 'LOCATION_STR *"[^"]*"' "$(dirname "$0")/main/globals.h" | cut -d'"' -f2)
case "$NODE_ID" in
  *_"${loc// /_}") ;;
  *) echo "WARNING: LOCATION_STR is \"$loc\" but node id is $NODE_ID" >&2
     read -r -p "Publish anyway? [y/N] " a; [[ "$a" == y ]] || exit 1 ;;
esac

ssh "$HOST" "mkdir -p $DIR"
scp -q "$BIN" "$HOST:$DIR/$NODE_ID.bin.tmp"
ssh "$HOST" "mv $DIR/$NODE_ID.bin.tmp $DIR/$NODE_ID.bin"
echo "Published to $HOST:$DIR/$NODE_ID.bin"
