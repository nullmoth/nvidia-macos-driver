#!/bin/bash
# amdgcn_build.sh --dest DIR [--pkg-dir DIR] [--work DIR] [--support-version V]
#
# Rebuilds Apple's own AMD GCN 1-3 graphics drivers (Radeon HD 7000 / R7 / R9 200 and 300 / FirePro D and W of
# those chips) for macOS 26, on this Mac, from Apple's own macOS 12.7.4 installer. NullMoth ships none of Apple's
# files: the installer is downloaded from Apple's servers (pinned in ../kepler/kepler_pins.sh, SHA-256 checked), only
# the GCN files are taken out, and they are adapted:
#
#   kexts  (amdgcn_fix.py, ../kepler/kextsym.py)
#     AMD7000/8000/9000Controller  depend on macOS 26's own AMDSupport (same class layouts, measured); one vtable
#                                  slot their base class never defined is bound to __cxa_pure_virtual
#     AMDRadeonX4000 (+HWServices) new com.nullmoth.legacy.* identifiers beside macOS 26's Polaris copies, GCN
#                                  personalities only, bundle names aimed at /Library/GPUBundles, two parent methods
#                                  bound to their macOS 26 names (the same two the Kepler set needs)
#   user space  (../kepler/unslide.py, amdgcn_paths.py)
#     the Metal, OpenGL, video and shader-compiler images come out of the macOS 12 system cache as stand-alone files,
#     and every /System/Library/Extensions path in them points at /Library/GPUBundles
#
# Output (nothing outside DIR is touched):
#   DIR/GPUBundles/AMDMTLBronzeDriver.bundle, AMDRadeonX4000GLDriver.bundle, AMDRadeonVADriver.bundle,
#       AMDRadeonVADriver2.bundle, AMDShared.bundle, and the links AGM.bundle / AGG.bundle the accelerator names
#   DIR/Extensions/AMD7000Controller.kext, AMD8000Controller.kext, AMD9000Controller.kext, AMDRadeonX4000.kext,
#       AMDRadeonX4000HWServices.kext
#   DIR/SHA256SUMS
# Every rebuilt file is ad-hoc signed. Installing them is install-amdgcn.sh's job.
#
# Needs: macOS 26 (the AMDSupport version is read from this system), about 20 GB free under --work while it runs,
# python3 (xcode-select --install), and the network. --pkg-dir DIR uses a Monterey-12.7.4-21H1123-InstallAssistant.pkg
# already there when its SHA-256 matches the pin; it is never deleted. --support-version V builds on another Mac
# for a macOS 26 whose AMDSupport.kext CFBundleVersion is V (7.0.1 on macOS 26.7.1).
#
# Exit 0 and "AMDGCN_OK <dir>" when DIR holds the whole set. Any other outcome exits 1 after printing why.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH
HERE=$(cd "$(dirname "$0")" && pwd)
KEP=$HERE/../kepler
. "$KEP/kepler_pins.sh" || exit 2
DEST=""; PKGDIR=""; WORK=""; SUP=""
while [ $# -gt 0 ]; do
  case "$1" in
    --dest) shift; DEST=${1:-};;
    --pkg-dir) shift; PKGDIR=${1:-};;
    --work) shift; WORK=${1:-};;
    --support-version) shift; SUP=${1:-};;
    *) echo "usage: amdgcn_build.sh --dest DIR [--pkg-dir DIR] [--work DIR]" >&2; exit 2;;
  esac; shift
done
[ -n "$DEST" ] || { echo "usage: amdgcn_build.sh --dest DIR [--pkg-dir DIR] [--work DIR]" >&2; exit 2; }
fail() { echo "   STOP: $*" >&2; exit 1; }
step() { echo "== $*"; }
# KIT_PY: the self-contained Python 1401's setup fetches (pinned), so no Command Line Tools are needed
PY=${KIT_PY:-/usr/bin/python3}
"$PY" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)' >/dev/null 2>&1 \
  || fail "python3 is not available ($PY); 1401's setup provides one, or install the Command Line Tools: xcode-select --install"
[ -n "$SUP" ] || SUP=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' /System/Library/Extensions/AMDSupport.kext/Contents/Info.plist 2>/dev/null) \
  || fail "this Mac has no AMDSupport.kext to read its version from (build on macOS 26, or give --support-version)"
[ -n "$WORK" ] || WORK=$(dirname "$DEST")/amdgcn-work.$$
mkdir -p "$WORK" "$DEST" || fail "cannot create $WORK or $DEST"
MNT=""
cleanup() { [ -z "$MNT" ] || hdiutil detach -quiet "$MNT" >/dev/null 2>&1; rm -rf "$WORK"; }
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
free_kb=$(df -k "$WORK" | awk 'NR==2 {print $4}')
[ "${free_kb:-0}" -ge $((20 * 1024 * 1024)) ] || fail "needs 20 GB free at $WORK (has $((free_kb / 1024 / 1024)) GB)"
sha_of() { shasum -a 256 "$1" 2>/dev/null | cut -d' ' -f1; }

# get_pkg NAME URL SHA SIZE -> prints the path of a verified installer
get_pkg() {
  local name=$1 url=$2 sha=$3 size=$4 p
  if [ -n "$PKGDIR" ] && [ -f "$PKGDIR/$name" ]; then
    step "checking $PKGDIR/$name" >&2
    [ "$(sha_of "$PKGDIR/$name")" = "$sha" ] && { echo "$PKGDIR/$name"; return 0; }
    echo "   $PKGDIR/$name does not match its pin; downloading instead" >&2
  fi
  p=$WORK/$name
  step "downloading $name from Apple (12.4 GB)" >&2
  curl -fL --proto '=https' --retry 5 --retry-delay 5 -C - -o "$p" "$url" >&2 || return 1
  [ "$(stat -f %z "$p")" = "$size" ] || { echo "   size differs from the pin" >&2; return 1; }
  [ "$(sha_of "$p")" = "$sha" ] || { echo "   SHA-256 differs from the pin" >&2; return 1; }
  echo "$p"
}

# extract PKG OUT REGEX: the files of the installed system whose path matches REGEX, into OUT
extract() {
  local pkg=$1 out=$2 re=$3 x=$WORK/x zip f
  rm -rf "$x"; mkdir -p "$x" "$out"
  ( cd "$x" && xar -xf "$pkg" SharedSupport.dmg ) || return 1
  case "$pkg" in "$WORK"/*) rm -f "$pkg";; esac
  MNT=$WORK/mnt; mkdir -p "$MNT"
  if ! hdiutil attach -quiet -nobrowse -readonly -mountpoint "$MNT" "$x/SharedSupport.dmg" 2>/dev/null; then
    # some volumes refuse a mount point inside them (measured on an external work disk): use the default one
    MNT=$(hdiutil attach -nobrowse -readonly "$x/SharedSupport.dmg" 2>/dev/null | awk -F'\t' '/Apple_HFS|APFS/ {print $NF}' | tail -1)
    [ -n "$MNT" ] && [ -d "$MNT" ] || { MNT=""; return 1; }
  fi
  zip=$(find "$MNT" -name '*.zip' -size +1G | head -1)
  [ -n "$zip" ] || return 1
  unzip -q -o "$zip" 'AssetData/payloadv2/*' -d "$x" || return 1
  hdiutil detach -quiet "$MNT"; MNT=""
  rm -f "$x/SharedSupport.dmg"
  for f in "$x"/AssetData/payloadv2/payload.[0-9][0-9][0-9]; do
    aa extract -d "$out" -i "$f" -include-regex "$re" 2>/dev/null || true
  done
  rm -rf "$x"
}

KEXTS="AMD7000Controller AMD8000Controller AMD9000Controller AMDRadeonX4000 AMDRadeonX4000HWServices"
BUNDLES="AMDMTLBronzeDriver AMDRadeonX4000GLDriver AMDRadeonVADriver AMDRadeonVADriver2 AMDShared"
# sliced PLAN OUT REGEX: only the files REGEX names, read by byte range from Apple's own server with the kit's plan
# (package/slices/PLAN.json, made by package/apple_slice.py from the same installer): hundreds of MB, not 12.4 GB.
# Every block and every file is checked against the plan's SHA-256. Returns 1 when there is no plan for exactly these
# files, or anything fails; the caller then takes the whole installer as before.
sliced() {
  local plan="$HERE/../slices/$1.json" mb
  [ -z "$PKGDIR" ] && [ -f "$plan" ] && [ -f "$HERE/../apple_slice.py" ] || return 1
  mb=$("$PY" -I -c 'import json,sys; print(round(json.load(open(sys.argv[1]))["download_bytes"] / 2**20))' "$plan") || return 1
  step "taking only the files the kit needs from Apple's installer ($mb MB, not the whole 12.4 GB)" >&2
  rm -rf "$2"
  "$PY" -I "$HERE/../apple_slice.py" fetch "$plan" --dest "$2" --expect-re "$3" >&2 && return 0
  echo "   the partial download did not finish; taking the whole installer instead" >&2; rm -rf "$2"; return 1
}

MO=$WORK/monterey
RE_MO="System/Library/dyld/dyld_shared_cache_x86_64(\\.[0-9]+)?\$|System/Library/Extensions/($(echo $KEXTS | tr ' ' '|'))\\.kext/|System/Library/Extensions/($(echo $BUNDLES | tr ' ' '|'))\\.bundle/"
if ! sliced amdgcn-monterey "$MO" "$RE_MO"; then
  pkg=$(get_pkg Monterey-12.7.4-21H1123-InstallAssistant.pkg "$KEPLER_MONTEREY_URL" "$KEPLER_MONTEREY_SHA" "$KEPLER_MONTEREY_SIZE") \
    || fail "could not get the macOS 12.7.4 installer from Apple"
  step "extracting the AMD GCN files from macOS 12.7.4"
  extract "$pkg" "$MO" "$RE_MO" || fail "could not extract from the macOS 12.7.4 installer"
fi
C12=$MO/System/Library/dyld/dyld_shared_cache_x86_64
[ -f "$C12" ] || fail "the system cache is missing from the extracted files"
SLE=/System/Library/Extensions
GB=$DEST/GPUBundles; EX=$DEST/Extensions
rm -rf "$GB" "$EX"; mkdir -p "$GB" "$EX"
for k in $KEXTS; do
  [ -d "$MO$SLE/$k.kext" ] || fail "$k.kext is missing from the macOS 12.7.4 installer"
  cp -R "$MO$SLE/$k.kext" "$EX/" || fail "copy $k.kext"
done
for b in $BUNDLES; do
  [ -d "$MO$SLE/$b.bundle" ] || fail "$b.bundle is missing from the macOS 12.7.4 installer"
  cp -R "$MO$SLE/$b.bundle" "$GB/" || fail "copy $b.bundle"
  rm -rf "$GB/$b.bundle/Contents/_CodeSignature"
done

# unslide IMAGE (path inside the bundles): macOS 12 keeps these executables only inside its system cache
IMAGES="AMDMTLBronzeDriver.bundle/Contents/MacOS/AMDMTLBronzeDriver
AMDRadeonVADriver.bundle/Contents/MacOS/AMDRadeonVADriver
AMDRadeonVADriver2.bundle/Contents/MacOS/AMDRadeonVADriver2
AMDRadeonX4000GLDriver.bundle/Contents/MacOS/ATIRadeonX4000SCLib.dylib
AMDShared.bundle/Contents/MacOS/AMDShared
AMDShared.bundle/Contents/PlugIns/libAMDIL902.dylib
AMDShared.bundle/Contents/PlugIns/libGCNASM.dylib
AMDShared.bundle/Contents/PlugIns/libSC.dylib"
for i in $IMAGES; do
  step "rebuilding $(basename "$i")"
  mkdir -p "$(dirname "$GB/$i")"
  "$PY" -I "$KEP/unslide.py" "$C12" - "$SLE/$i" - "$GB/$i" || fail "could not rebuild $i"
done
# the OpenGL driver itself is an ordinary file in the macOS 12 installer (not in the cache)
GLX=$GB/AMDRadeonX4000GLDriver.bundle/Contents/MacOS/AMDRadeonX4000GLDriver
[ -s "$GLX" ] || fail "AMDRadeonX4000GLDriver executable missing"
rm -rf "$MO"

step "pointing the user-space drivers at /Library/GPUBundles"
"$PY" -I "$HERE/amdgcn_paths.py" $(for i in $IMAGES; do echo "$GB/$i"; done) "$GLX" || fail "path rewrite"

step "adapting the kexts to macOS 26 (AMDSupport $SUP)"
"$PY" -I "$HERE/amdgcn_fix.py" "$EX" "$SUP" || fail "kext plist/name changes"
for p in "AMD7000Controller SI" "AMD8000Controller CI" "AMD9000Controller VI"; do
  set -- $p
  "$PY" -I "$KEP/kextsym.py" "$EX/$1.kext/Contents/MacOS/$1" \
    "__ZN18${2}SharedController16statusSMURunningEv=___cxa_pure_virtual" || fail "rebind $1"
done
"$PY" -I "$KEP/kextsym.py" "$EX/AMDRadeonX4000.kext/Contents/MacOS/AMDRadeonX4000" \
  __ZN16IOAccelMemoryMap26_RESERVEDIOAccelMemoryMap0Ev=__ZNK16IOAccelMemoryMap34getAssignedGPUVirtualAddressLengthEv \
  __ZN22IOGraphicsAccelerator214createDrawableEP20IOAccelLegacySurfaceP14IOAccelShared2b=__ZN22IOGraphicsAccelerator214createDrawableEP14IOAccelSurfaceP14IOAccelShared2b \
  || fail "could not rebind AMDRadeonX4000's 2 renamed parent methods"

# the accelerator's bundle-name slots hold 31 characters: short links reach the real bundles
ln -s AMDMTLBronzeDriver.bundle "$GB/AGM.bundle" || fail "link AGM"
ln -s AMDRadeonX4000GLDriver.bundle "$GB/AGG.bundle" || fail "link AGG"

step "signing (ad hoc)"
for i in $IMAGES; do
  case "$i" in */MacOS/*.dylib|*/PlugIns/*) codesign -s - -f "$GB/$i" >/dev/null 2>&1 || fail "sign $i";; esac
done
for b in $BUNDLES; do
  codesign -s - -f "$GB/$b.bundle" >/dev/null 2>&1 || fail "sign $b"
  codesign -v "$GB/$b.bundle" >/dev/null 2>&1 || fail "signature check $b"
done
for k in $KEXTS; do
  for p in "$EX/$k.kext"/Contents/PlugIns/*.kext; do [ -d "$p" ] && { codesign -s - -f "$p" >/dev/null 2>&1 || fail "sign $p"; }; done
  codesign -s - -f "$EX/$k.kext" >/dev/null 2>&1 || fail "sign $k"
  codesign -v "$EX/$k.kext" >/dev/null 2>&1 || fail "signature check $k"
done
( cd "$DEST" && find GPUBundles Extensions -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 shasum -a 256 > SHA256SUMS ) \
  || fail "could not write SHA256SUMS"
echo "AMDGCN_OK $DEST"
