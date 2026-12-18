#!/bin/bash
# build.sh - build RDNA2iGPU.kext (x86_64 Lilu plugin), ONE translation unit at a time (the build host may be
# under memory pressure). Output: build/RDNA2iGPU.kext (unsigned). Nothing is installed or loaded.
#
# needs:  LILU_SDK=<Lilu.kext/Contents/Resources: Headers/ and Library/plugin_start.cpp>  (acidanthera, BSD-3)
#         KERN_SDK=<MacKernelSDK: Headers/ and Library/x86_64/libkmod.a>
#         FW_DIR=<dir filled by ../scripts/fetch_fw.sh>           (pinned linux-firmware, SHA-256 + blob id)
#         PRELINK_XML=<__PRELINK_INFO XML cut from the target SystemKernelExtensions.kc>
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
KIT="$(cd "$HERE/.." && pwd)"
: "${LILU_SDK:?set LILU_SDK}" "${KERN_SDK:?set KERN_SDK}" "${FW_DIR:?set FW_DIR}" "${PRELINK_XML:?set PRELINK_XML}"
OUT="$HERE/build"; OBJ="$OUT/obj"; GEN="$OUT/gen"; K="$OUT/RDNA2iGPU.kext"
rm -rf "$OUT"; mkdir -p "$OBJ" "$GEN" "$K/Contents/MacOS"

# 1. pinned firmware -> payloads + index (fails on any pin or header that does not add up)
( cd "$FW_DIR" && shasum -a 256 -c "$KIT/scripts/fw_pins.sha256" >/dev/null ) || { echo "pins do not verify"; exit 1; }
python3 -I "$KIT/scripts/fwpack.py" "$FW_DIR" "$GEN" >/dev/null
# 2. Info.plist: Apple's own personalities, APU ids, gated by NullMoth readiness keys
python3 -I "$KIT/scripts/gen_personalities.py" "$PRELINK_XML" "$HERE/RDNA2iGPU/Info.plist.in" "$K/Contents/Info.plist"
plutil -lint "$K/Contents/Info.plist"

COMMON=(-target x86_64-apple-macos11.0 -O2 -mkernel -fapple-kext -fno-stack-check -fno-stack-protector
  -fno-builtin -fno-common -nostdinc -nostdlib
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
  -DPRODUCT_NAME=RDNA2iGPUPlugin -DMODULE_VERSION=0.1.0 -DLILU_KEXTPATCH_SUPPORT=1
  -I"$GEN" -I"$LILU_SDK" -isystem "$KERN_SDK/Headers"
  -Wall -Werror -Wno-unused-function -Wno-deprecated-declarations
  "-ffile-prefix-map=$HERE=." "-ffile-prefix-map=$LILU_SDK=lilu" "-ffile-prefix-map=$KERN_SDK=mks")
CXX=(-std=gnu++17 -fno-rtti -fno-exceptions)
objs=()
cxx() { xcrun clang++ "${COMMON[@]}" "${CXX[@]}" -c "$1" -o "$OBJ/$2.o"; objs+=("$OBJ/$2.o"); echo "compiled $2"; }
cxx "$HERE/RDNA2iGPU/r2i.cpp" r2i
cxx "$HERE/RDNA2iGPU/r2i_smu13.cpp" r2i_smu13   # SMU 13 APU list (MIT, AMD notice in the file)
cxx "$HERE/RDNA2iGPU/kern_start.cpp" kern_start
cxx "$LILU_SDK/Library/plugin_start.cpp" plugin_start          # Lilu plugin entry + plugin IOService
xcrun clang "${COMMON[@]}" -c "$HERE/RDNA2iGPU/kmod_info.c" -o "$OBJ/kmod_info.o"; objs+=("$OBJ/kmod_info.o"); echo "compiled kmod_info"
xcrun clang -target x86_64-apple-macos11.0 -c "$GEN/fw_data.s" -o "$OBJ/fw_data.o" -Wa,-I"$GEN"; objs+=("$OBJ/fw_data.o"); echo "assembled fw_data"
xcrun clang++ -target x86_64-apple-macos11.0 -nostdlib -Xlinker -kext -Xlinker -no_data_const \
  "${objs[@]}" "$KERN_SDK/Library/x86_64/libkmod.a" -o "$K/Contents/MacOS/RDNA2iGPU"
echo "linked $K/Contents/MacOS/RDNA2iGPU ($(stat -f %z "$K/Contents/MacOS/RDNA2iGPU") bytes)"
