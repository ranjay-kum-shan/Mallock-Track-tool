#!/bin/bash
# Build malloc_track.so for ARM Eagle panel
#
# Prerequisites: ARM cross-compiler in PATH
# (same toolchain used to build Eagle_Main)
#
# Usage:
#   cd scripts/
#   chmod +x build.sh
#   ./build.sh
#
# Project layout:
#   ../src/malloc_track.c            (entrypoints + lifecycle)
#   ../src/malloc_track_runtime.c    (bootstrap + maps)
#   ../src/malloc_track_tracking.c   (tracking + reports)
#   ../bin/malloc_track.so           (output)

# Resolve project root (parent of scripts/)
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC_DIR="$PROJECT_ROOT/src"
BIN_DIR="$PROJECT_ROOT/bin"
mkdir -p "$BIN_DIR"
#
# Deploy:
#   scp malloc_track.so root@<panel_ip>:/tmp/
#
# Activate on panel:
#   1. Edit service file:
#      sed -i '/^\[Service\]/a Environment="LD_PRELOAD=/tmp/malloc_track.so"' /lib/systemd/system/01eagleMain.service
#
#   2. Restart:
#      systemctl daemon-reload
#      systemctl restart 01eagleMain.service
#
#   3. Wait 10-20 minutes, then check:
#      cat /tmp/malloc_track_dump.txt
#
#   4. Map addresses to source lines:
#      arm-fslc-linux-gnueabi-addr2line -e Eagle_Main -f 0x<address>
#
#   5. Clean up (IMPORTANT):
#      sed -i '/LD_PRELOAD/d' /lib/systemd/system/01eagleMain.service
#      systemctl daemon-reload
#      systemctl restart 01eagleMain.service
#      rm /tmp/malloc_track.so /tmp/malloc_track_dump.txt
# Add Eagle toolchain for IMX6
export TOOLCHAIN_ROOT=/opt/iotgw-debug/3.1

# Add GCP and Eagle project paths
export GCP_ROOT=/home/ranj/WorkDir_Ranj/Eagle_Panel_Software/Lib/GCPFW_Software
export MBEMEA_ROOT=/home/ranj/WorkDir_Ranj/Eagle_Panel_Software/

# Add the tools to the path 
# export PATH=${TOOLCHAIN_ROOT}/sysroots/x86_64-fslcsdk-linux/usr/bin/arm-fslc-linux-gnueabi:$PATH
export PATH=/opt/iotgw-debug/3.1/sysroots/x86_64-fslcsdk-linux/usr/bin/arm-fslc-linux-gnueabi/:$PATH
set -e

# Try common ARM cross-compiler names
CC=""
for candidate in \
    arm-fslc-linux-gnueabi-gcc \
    arm-poky-linux-gnueabi-gcc \
    arm-linux-gnueabi-gcc \
    arm-linux-gnueabihf-gcc; do
    if command -v "$candidate" >/dev/null 2>&1; then
        CC="$candidate"
        break
    fi
done

if [ -z "$CC" ]; then
    echo "ERROR: No ARM cross-compiler found in PATH."
    echo "Source your cross-compile environment first, e.g.:"
    echo "  source /opt/fslc-*/environment-setup-*"
    exit 1
fi

SYSROOT=${TOOLCHAIN_ROOT}/sysroots/cortexa9t2hf-neon-fslc-linux-gnueabi

if [ ! -d "$SYSROOT" ]; then
    echo "ERROR: Sysroot not found at $SYSROOT"
    echo "Available sysroots:"
    ls ${TOOLCHAIN_ROOT}/sysroots/
    exit 1
fi

echo "Using compiler: $CC"
echo "Using sysroot: $SYSROOT"
$CC --sysroot="$SYSROOT" \
    -mthumb -march=armv7-a -mfloat-abi=hard -mfpu=neon \
    -shared -fPIC -O2 -fno-omit-frame-pointer -funwind-tables -Wall \
    -o "$BIN_DIR/malloc_track.so" \
    "$SRC_DIR/malloc_track.c" \
    "$SRC_DIR/malloc_track_runtime.c" \
    "$SRC_DIR/malloc_track_tracking.c" \
    -ldl -lpthread

echo ""
echo "Built: $BIN_DIR/malloc_track.so"
echo "Deploy: scp $BIN_DIR/malloc_track.so root@<panel_ip>:/tmp/"
ls -la "$BIN_DIR/malloc_track.so"
