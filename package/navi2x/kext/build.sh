#!/bin/bash
# build.sh - build Navi2xEnabler.kext (x86_64) with Xcode CLT clang.
#
# needs:  LILU_SDK=<dir containing Lilu's Headers/ and Library/>   (Lilu, BSD-3; from a Lilu DEBUG/RELEASE zip)
#         KERN_SDK=<MacKernelSDK dir with Headers/ and Library/x86_64/libkmod.a>
#         FW_DIR=<dir filled by scripts/fetch_fw.sh>   (pinned linux-firmware)
#         PRELINK_XML=<prelink_raw.xml cut from the target's SystemKernelExtensions.kc>
# out:    build/Navi2xEnabler.kext
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
KIT="$(cd "$HERE/.." && pwd)"
: "${LILU_SDK:?set LILU_SDK}" "${KERN_SDK:?set KERN_SDK}" "${FW_DIR:?set FW_DIR}" "${PRELINK_XML:?set PRELINK_XML}"
OUT="$HERE/build"; GEN="$OUT/gen"; K="$OUT/Navi2xEnabler.kext"
rm -rf "$OUT"; mkdir -p "$GEN" "$K/Contents/MacOS"

# 1. pinned firmware -> per-component payloads + index (fails on any header that does not add up)
( cd "$FW_DIR" && shasum -a 256 -c "$KIT/scripts/fw_pins.sha256" >/dev/null ) || { echo "pins do not verify"; exit 1; }
python3 -I "$KIT/scripts/fwpack.py" "$FW_DIR" "$GEN"

# 2. Info.plist with Apple-class personalities for the real ids
python3 -I "$KIT/scripts/gen_personalities.py" "$PRELINK_XML" "$HERE/Navi2xEnabler/Info.plist.in" "$K/Contents/Info.plist"

# 3. compile (kernel C++: no exceptions/RTTI, kext ABI)
CXXFLAGS=(-target x86_64-apple-macos11.0 -std=c++17 -O2 -mkernel -fapple-kext -fno-rtti -fno-exceptions
  -fno-builtin -fno-common -nostdinc -nostdlib -Wall -Wno-unused-function
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -DPRODUCT_NAME=Navi2xEnabler -DMODULE_VERSION=0.1.0 -DLILU_KEXTPATCH_SUPPORT=1
  -I"$GEN" -I"$LILU_SDK" -I"$KERN_SDK/Headers")
clang++ "${CXXFLAGS[@]}" -c "$HERE/Navi2xEnabler/nv2x.cpp" -o "$GEN/nv2x.o"
clang++ "${CXXFLAGS[@]}" -c "$HERE/Navi2xEnabler/kern_start.cpp" -o "$GEN/kern_start.o"
clang++ "${CXXFLAGS[@]}" -c "$LILU_SDK/Library/plugin_start.cpp" -o "$GEN/plugin_start.o"   # Lilu's plugin entry (kmod start/stop)
clang -target x86_64-apple-macos11.0 -c "$GEN/fw_data.s" -o "$GEN/fw_data.o" -Wa,-I"$GEN"
clang -target x86_64-apple-macos11.0 -mkernel -nostdinc -isystem "$KERN_SDK/Headers" -DKERNEL -DKERNEL_PRIVATE \
  -c "$HERE/Navi2xEnabler/kmod_info.c" -o "$GEN/kmod_info.o"   # the kmod_info record a kext must carry
clang++ -target x86_64-apple-macos11.0 -nostdlib -Xlinker -kext -Xlinker -no_data_const \
  "$GEN/nv2x.o" "$GEN/kern_start.o" "$GEN/plugin_start.o" "$GEN/fw_data.o" "$GEN/kmod_info.o" \
  "$KERN_SDK/Library/x86_64/libkmod.a" \
  -o "$K/Contents/MacOS/Navi2xEnabler"
echo "built $K ($(stat -f %z "$K/Contents/MacOS/Navi2xEnabler") bytes)"
