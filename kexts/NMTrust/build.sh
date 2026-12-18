#!/bin/bash
# build.sh <Lilu DEBUG kext (its Contents/Resources holds the SDK)> <MacKernelSDK checkout> <out dir>  ->  <out>/NMTrust.kext
# Lilu plugins build against acidanthera's MacKernelSDK (BSD-3), not Apple's Kernel.framework headers.
set -euo pipefail
cd "$(dirname "$0")"
LILU=$1; MKSDK=$2; OUT=$3; SDK="$LILU/Contents/Resources"
[ -f "$SDK/Headers/plugin_start.hpp" ] || { echo "STOP: no Lilu SDK in $LILU (use the DEBUG Lilu.kext)"; exit 1; }
K="$MKSDK/Headers"; [ -d "$K" ] || { echo "STOP: no MacKernelSDK at $MKSDK"; exit 1; }
mkdir -p "$OUT/NMTrust.kext/Contents/MacOS"
: > "$OUT/NMTrust.err"
FLAGS=(-arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -mkernel -nostdinc -I"$K" -I"$SDK"
       -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -DPRODUCT_NAME=NMTrust -DMODULE_VERSION=1.0.0
       -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -O2 -Wall -Wno-unused-parameter -g0)
xcrun clang++ "${FLAGS[@]}" -c nmtrust.cpp -o "$OUT/nmtrust.o" 2>> "$OUT/NMTrust.err" || { cat "$OUT/NMTrust.err"; exit 1; }
# Lilu's bundled startup source carries its own conversion and shadow warnings.
xcrun clang++ "${FLAGS[@]}" -Wno-sign-conversion -Wno-shadow -c "$SDK/Library/plugin_start.cpp" -o "$OUT/plugin_start.o" 2>> "$OUT/NMTrust.err" || { cat "$OUT/NMTrust.err"; exit 1; }
bash ../../build/warn_ceiling.sh nmtrust "$(grep -c ': warning:' "$OUT/NMTrust.err" || true)" "$OUT/NMTrust.err"
xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib -Xlinker -kext -L"$MKSDK/Library/x86_64" -lkmodc++ -lkmod -lcc_kext \
  "$OUT/nmtrust.o" "$OUT/plugin_start.o" -o "$OUT/NMTrust.kext/Contents/MacOS/NMTrust" 2> "$OUT/link.err" || { cat "$OUT/link.err"; exit 1; }
bash ../../build/warn_ceiling.sh nmtrust-link "$(grep -c 'warning' "$OUT/link.err" || true)" "$OUT/link.err"
cp Info.plist "$OUT/NMTrust.kext/Contents/Info.plist"
bash ../../build/check_kext_libraries.sh "$OUT/NMTrust.kext"
echo "NMTrust $(shasum -a 256 "$OUT/NMTrust.kext/Contents/MacOS/NMTrust" | cut -c1-8) $(stat -f %z "$OUT/NMTrust.kext/Contents/MacOS/NMTrust") B"
