#!/bin/bash
export PATH=/usr/bin:/bin:/opt/iotgw-debug/3.1/sysroots/x86_64-fslcsdk-linux/usr/bin/arm-fslc-linux-gnueabi/:$PATH
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BIN="${1:-$SCRIPT_DIR/../Eagle_Main}"
# Base from maps: 00499000-00e1f000 r-xp ... /honeywell/app/Eagle_Main
BASE=$((0x00499000))

for addr in 0x00b05b53 0x00be63c8 0x008a4250 0x008b2c14 0x00687b7c 0x008b903c 0x00b5e193 0x008b935c 0x00603bd4 0x008aa894 0x008a9910 0x005ffa54 0x005ffacc 0x00603ff8 0x00603344 0x00aff24d; do
    val=$((addr))
    offset=$(printf '0x%x' $((val - BASE)))
    echo "=== $addr (offset $offset) ==="
    arm-fslc-linux-gnueabi-addr2line -e "$BIN" -f -C "$offset" 2>&1
    echo
done
