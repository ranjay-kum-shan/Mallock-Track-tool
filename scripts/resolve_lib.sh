#!/bin/bash
export PATH=/usr/bin:/bin:/opt/iotgw-debug/3.1/sysroots/x86_64-fslcsdk-linux/usr/bin/arm-fslc-linux-gnueabi/:$PATH
SYSROOT=/opt/iotgw-debug/3.1/sysroots/cortexa9t2hf-neon-fslc-linux-gnueabi

echo "=== 0x76056f2f in libstdc++ (base 0x75de7000, offset 0x26ff2f) ==="
arm-fslc-linux-gnueabi-addr2line -e $SYSROOT/usr/lib/libstdc++.so.6.0.28 -f -C 0x26ff2f 2>&1
echo

echo "=== retry offset 0x21ff2f ==="
arm-fslc-linux-gnueabi-addr2line -e $SYSROOT/usr/lib/libstdc++.so.6.0.28 -f -C 0x21ff2f 2>&1
echo
