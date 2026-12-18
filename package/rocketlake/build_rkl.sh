#!/bin/bash
# build_rkl.sh --dest DIR [--work DIR]
#
# Builds WhateverXe (github.com/b00t0x/WhateverXe, BSD-3, by its author) at tag 0.8.7 with rkl-port.patch applied: the
# Rocket Lake (11th gen desktop, UHD 730/750, 8086:4C8A/4C8B/4C80/4C8C/4C90/4C9A) port. See docs/ROCKET-LAKE.md.
# The port stays closed unless the Mac starts with -wex-rkl (or the iGPU property wex-rocket-lake) AND a 500-series PCH
# is present; -wex-rkl-readout only records registers.
#
# Needs, as with the other Lilu plugin kits in package/:
#   LILU_KEXT=<a Lilu 1.7.2 DEBUG Lilu.kext, which carries the plugin SDK in Contents/Resources>  (acidanthera, BSD-3)
#   KERN_SDK=<MacKernelSDK: Headers/ and Library/x86_64/libkmod.a>                                  (acidanthera)
# plus Xcode or its Command Line Tools, git, python3 and the network.
# Exit 0 and "RKL_OK <dir>" when built. Any other outcome exits 1 after printing why.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin; export PATH
HERE=$(cd "$(dirname "$0")" && pwd)
UPSTREAM=https://github.com/b00t0x/WhateverXe
PIN=9092eb48c4865df1136d5f472339ae5c8c735e5c   # tag 0.8.7
DEST=""; WORK=""
while [ $# -gt 0 ]; do
  case "$1" in
    --dest) shift; DEST=${1:-};; --work) shift; WORK=${1:-};;
    *) echo "usage: build_rkl.sh --dest DIR [--work DIR]" >&2; exit 2;;
  esac; shift
done
[ -n "$DEST" ] || { echo "usage: build_rkl.sh --dest DIR [--work DIR]" >&2; exit 2; }
fail() { echo "   STOP: $*" >&2; exit 1; }
step() { echo "== $*"; }
: "${LILU_KEXT:?set LILU_KEXT to a Lilu 1.7.2 DEBUG Lilu.kext}" "${KERN_SDK:?set KERN_SDK to MacKernelSDK}"
[ -f "$LILU_KEXT/Contents/Resources/Library/plugin_start.cpp" ] || fail "$LILU_KEXT has no plugin SDK (use Lilu's DEBUG build)"
[ -f "$KERN_SDK/Library/x86_64/libkmod.a" ] || fail "$KERN_SDK has no Library/x86_64/libkmod.a"
[ -n "$WORK" ] || WORK=$(dirname "$DEST")/rkl-work.$$
mkdir -p "$WORK" "$DEST" || fail "cannot create $WORK or $DEST"
WORK=$(cd "$WORK" && pwd); DEST=$(cd "$DEST" && pwd)   # the build runs from inside the clone
S=$WORK/WhateverXe
step "fetching WhateverXe at $PIN (0.8.7)"
[ -d "$S/.git" ] || git clone -q "$UPSTREAM" "$S" || fail "clone"
git -C "$S" checkout -q "$PIN" || fail "checkout $PIN"
[ "$(git -C "$S" rev-parse HEAD)" = "$PIN" ] || fail "not at the pinned commit"
step "applying the Rocket Lake port"
git -C "$S" apply --check "$HERE/rkl-port.patch" || fail "the patch does not apply to $PIN"
git -C "$S" apply "$HERE/rkl-port.patch" || fail "patch"
step "building (RELEASE)"
( cd "$S" && python3 tools/build.py --release --sdk "$KERN_SDK" --lilu "$LILU_KEXT" --output "$WORK/build" > "$WORK/build.log" 2>&1 ) \
  || { tail -20 "$WORK/build.log" >&2; fail "tools/build.py --release"; }
n=0
for K in "$WORK"/build/*.kext; do
  [ -d "$K" ] || continue
  for X in "$K"/Contents/MacOS/*; do
    nm -u "$X" | grep -q '___chkstk_darwin' && fail "$(basename "$X") imports ___chkstk_darwin (the kernel has none)"
  done
  plutil -lint "$K/Contents/Info.plist" >/dev/null || fail "$(basename "$K") Info.plist"
  rm -rf "$DEST/${K##*/}" && cp -R "$K" "$DEST/" || fail "copy ${K##*/}"
  n=$((n + 1))
done
[ "$n" -ge 2 ] || fail "expected WhateverXe.kext and AppleIntelTGLCompat.kext, built $n kext(s)"
echo "RKL_OK $DEST"
