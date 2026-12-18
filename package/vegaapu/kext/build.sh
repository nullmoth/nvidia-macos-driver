#!/bin/bash
# build.sh - build NMVegaAPU.kext (x86_64 Lilu plugin). One translation unit at a time (the build host may be
# under memory pressure). Output: build/NMVegaAPU.kext (unsigned). Nothing is installed or loaded.
#
# needs:  LILU_SDK=<Lilu.kext/Contents/Resources: Headers/ and Library/plugin_start.cpp>  (acidanthera, BSD-3)
#         KERN_SDK=<MacKernelSDK: Headers/ and Library/x86_64/libkmod.a>
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
: "${LILU_SDK:?set LILU_SDK}" "${KERN_SDK:?set KERN_SDK}"
OUT="$HERE/build"; OBJ="$OUT/obj"; K="$OUT/NMVegaAPU.kext"
rm -rf "$OUT"; mkdir -p "$OBJ" "$K/Contents/MacOS"

COMMON=(-target x86_64-apple-macos11.0 -O2 -mkernel -fapple-kext -fno-stack-check -fno-stack-protector
  -fno-builtin -fno-common -nostdinc -nostdlib
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
  -DPRODUCT_NAME=NMVegaAPUPlugin -DMODULE_VERSION=0.0.2 -DLILU_KEXTPATCH_SUPPORT=1
  -I"$LILU_SDK" -isystem "$KERN_SDK/Headers"
  -Wall -Werror -Wno-unused-function "-ffile-prefix-map=$HERE=." "-ffile-prefix-map=$LILU_SDK=lilu"
  "-ffile-prefix-map=$KERN_SDK=mks")
CXX=(-std=gnu++17 -fno-rtti -fno-exceptions)

objs=()
cxx() { xcrun clang++ "${COMMON[@]}" "${CXX[@]}" -c "$1" -o "$OBJ/$2.o"; objs+=("$OBJ/$2.o"); echo "compiled $2"; }
for s in NMVegaAPU HookTable Replacements LiluHooks kern_start; do cxx "$HERE/src/$s.cpp" "$s"; done
cxx "$LILU_SDK/Library/plugin_start.cpp" plugin_start          # Lilu plugin entry + plugin IOService
xcrun clang "${COMMON[@]}" -c "$HERE/src/kmod_info.c" -o "$OBJ/kmod_info.o"; objs+=("$OBJ/kmod_info.o"); echo "compiled kmod_info"

cp "$HERE/Info.plist" "$K/Contents/Info.plist"
xcrun clang++ -target x86_64-apple-macos11.0 -nostdlib -Xlinker -kext -Xlinker -no_data_const \
  "${objs[@]}" "$KERN_SDK/Library/x86_64/libkmod.a" -o "$K/Contents/MacOS/NMVegaAPU"
echo "linked $K/Contents/MacOS/NMVegaAPU ($(stat -f %z "$K/Contents/MacOS/NMVegaAPU") bytes)"
