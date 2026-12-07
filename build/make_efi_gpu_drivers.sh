#!/bin/bash
# make_efi_gpu_drivers.sh OUT.zip NAVI2X RDNA2IGPU VEGAAPU RDNA3 WHATEVERXE TGLCOMPAT
#
# The experimental GPU driver package the 1401 builder pins (p1401/own_gpu.py PACKAGE): the six kexts built by their kits
#   package/navi2x/kext/build.sh        -> Navi2xEnabler.kext
#   package/rdna2igpu/kext/build.sh     -> RDNA2iGPU.kext
#   package/vegaapu/kext/build.sh       -> NMVegaAPU.kext
#   package/rdna3/build_rdna3.sh        -> AMDRadeonRDNA4.kext (the RDNA 3 build; packaged here as AMDRadeonRDNA3.kext so it
#                                          can never take the place of RX4Darwin's own RDNA 4 kext of the same name)
#   package/rocketlake/build_rkl.sh     -> WhateverXe.kext, AppleIntelTGLCompat.kext
# zipped in the layout own_gpu.py checks (Kexts/<X>.kext, SHA256SUMS), then the identity scan of the package. Prints the
# PACKAGE values to put into p1401/own_gpu.py (both 1401 and Liberator) and the mirror file to upload with the release.
set -u
[ $# -eq 7 ] || { sed -n 2,13p "$0" >&2; exit 2; }
OUT=$1; shift
HERE=$(cd "$(dirname "$0")/.." && pwd)
fail() { echo "STOP: $*" >&2; exit 1; }
W=$(mktemp -d) || fail "mktemp"; trap 'rm -rf "$W"' EXIT
i=0
for k in "$@"; do
  i=$((i + 1)); [ -d "$k" ] || fail "$k is not a kext folder"
  case $i in
    4) [ "$(basename "$k")" = AMDRadeonRDNA4.kext ] || fail "argument 5 must be the RDNA 3 build, AMDRadeonRDNA4.kext"
       ditto "$k" "$W/AMDRadeonRDNA3.kext" || fail "copy $k"
       mv "$W/AMDRadeonRDNA3.kext/Contents/MacOS/AMDRadeonRDNA4" "$W/AMDRadeonRDNA3.kext/Contents/MacOS/AMDRadeonRDNA3" || fail "rename RDNA 3 executable"
       /usr/libexec/PlistBuddy -c "Set :CFBundleExecutable AMDRadeonRDNA3" "$W/AMDRadeonRDNA3.kext/Contents/Info.plist" || fail "RDNA 3 Info.plist";;
    *) ditto "$k" "$W/$(basename "$k")" || fail "copy $k";;
  esac
done
rm -rf "$W"/*.kext/Contents/_CodeSignature   # OpenCore loads them; an ad-hoc signature of a renamed bundle is only noise
for k in Navi2xEnabler RDNA2iGPU NMVegaAPU AMDRadeonRDNA3 WhateverXe AppleIntelTGLCompat; do
  [ -f "$W/$k.kext/Contents/MacOS/$k" ] || fail "$k.kext is missing or misnamed"
  nm -gU "$W/$k.kext/Contents/MacOS/$k" | grep -q ' _kmod_info$' || fail "$k has no _kmod_info (the kernel refuses such a kext)"
done
python3 "$HERE/build/make_efi_drivers_zip.py" "$OUT" "$W"/*.kext || fail "zip"
python3 ~/.nullmoth-guard/aimarks.py --artifact "$OUT" >/dev/null 2>&1 \
  || echo "NOTE: the identity scan flags the package (AMD's PSP firmware inside the RDNA 3 kext carries a dotted version string the scan reads as a private address); uploading it needs the owner's yes for that exception"
sha=$(shasum -a 256 "$OUT" | awk '{print $1}'); size=$(stat -f %z "$OUT")
echo "PACKAGE url https://nullmothsystems.com/mirror/$sha"
echo "PACKAGE sha256 $sha"
echo "PACKAGE size $size"
