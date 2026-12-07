#!/bin/bash
# kepler_build.sh --dest DIR [--pkg-dir DIR] [--work DIR]
#
# Rebuilds Apple's own Kepler (GeForce GTX 600 / 700, GT 710 / 730) graphics drivers for macOS 26 from Apple's own
# installers, on this Mac. NullMoth ships none of Apple's files: this script downloads two Apple full installers from
# Apple's servers (pinned in kepler_pins.sh, SHA-256 checked), takes out only the Kepler files, and rebuilds them:
#
#   macOS 11 keeps the driver executables inside its system cache, where macOS 26 cannot load them. unslide.py turns
#   each one back into a stand-alone file (see its header). The Metal 3802 compiler library comes from macOS 12 the
#   same way.
#
# Output (nothing outside DIR is touched):
#   DIR/GPUBundles/GeForceMTLDriver.bundle, GeForceGLDriver.bundle (with libclh.dylib), GeForceAIRPlugin.bundle,
#       GeForceVADriver.bundle, GeForceKepler/libLLVM.dylib
#   DIR/Extensions/GeForce.kext, NVDAStartup.kext, NVDAResman.kext, NVDAGF100Hal.kext, NVDAGK100Hal.kext
#       (GeForce.kext points Metal, OpenGL and video at /Library/GPUBundles instead of the sealed system volume)
#   DIR/SHA256SUMS
# Every rebuilt file is ad-hoc signed. Installing them is install-kepler.sh's job.
#
# Needs: about 30 GB free under --work for the time it runs (each installer is 12.4 GB and is deleted as soon as its
# files are out, unless it came from --pkg-dir), python3 (Command Line Tools: xcode-select --install), and the network.
# --pkg-dir DIR uses InstallAssistant.pkg copies already there (named BigSur-11.7.10-20G1427-InstallAssistant.pkg and
# Monterey-12.7.4-21H1123-InstallAssistant.pkg) when their SHA-256 matches the pin; they are never deleted.
#
# Exit 0 and "KEPLER_OK <dir>" when DIR holds the whole set. Any other outcome exits 1 after printing why.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/kepler_pins.sh" || exit 2
DEST=""; PKGDIR=""; WORK=""
while [ $# -gt 0 ]; do
  case "$1" in
    --dest) shift; DEST=${1:-};;
    --pkg-dir) shift; PKGDIR=${1:-};;
    --work) shift; WORK=${1:-};;
    *) echo "usage: kepler_build.sh --dest DIR [--pkg-dir DIR] [--work DIR]" >&2; exit 2;;
  esac; shift
done
[ -n "$DEST" ] || { echo "usage: kepler_build.sh --dest DIR [--pkg-dir DIR] [--work DIR]" >&2; exit 2; }
fail() { echo "   STOP: $*" >&2; exit 1; }
step() { echo "== $*"; }
# KIT_PY: the self-contained Python 1401's setup fetches (pinned), so no Command Line Tools are needed
PY=${KIT_PY:-/usr/bin/python3}
"$PY" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)' >/dev/null 2>&1 \
  || fail "python3 is not available ($PY); 1401's setup provides one, or install the Command Line Tools: xcode-select --install"
[ -n "$WORK" ] || WORK=$(dirname "$DEST")/kepler-work.$$
mkdir -p "$WORK" "$DEST" || fail "cannot create $WORK or $DEST"
MNT=""
cleanup() { [ -z "$MNT" ] || hdiutil detach -quiet "$MNT" >/dev/null 2>&1; rm -rf "$WORK"; }
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
free_kb=$(df -k "$WORK" | awk 'NR==2 {print $4}')
[ "${free_kb:-0}" -ge $((30 * 1024 * 1024)) ] || fail "needs 30 GB free at $WORK (has $((free_kb / 1024 / 1024)) GB)"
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
  hdiutil attach -quiet -nobrowse -readonly -mountpoint "$MNT" "$x/SharedSupport.dmg" || { MNT=""; return 1; }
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

BS=$WORK/bigsur; MO=$WORK/monterey
RE_BS='System/Library/dyld/dyld_shared_cache_x86_64(\.map)?$|System/Library/Extensions/(GeForce|NVDAStartup|NVDAResman|NVDAGF100Hal|NVDAGK100Hal)\.kext/|System/Library/Extensions/GeForce(MTLDriver|GLDriver|AIRPlugin|VADriver)\.bundle/'
RE_MO='System/Library/dyld/dyld_shared_cache_x86_64(\.[0-9]+)?$'
if ! sliced kepler-bigsur "$BS" "$RE_BS"; then
  pkg=$(get_pkg BigSur-11.7.10-20G1427-InstallAssistant.pkg "$KEPLER_BIGSUR_URL" "$KEPLER_BIGSUR_SHA" "$KEPLER_BIGSUR_SIZE") \
    || fail "could not get the macOS 11.7.10 installer from Apple"
  step "extracting the Kepler files from macOS 11.7.10"
  extract "$pkg" "$BS" "$RE_BS" || fail "could not extract from the macOS 11.7.10 installer"
fi
if ! sliced kepler-monterey "$MO" "$RE_MO"; then
  pkg=$(get_pkg Monterey-12.7.4-21H1123-InstallAssistant.pkg "$KEPLER_MONTEREY_URL" "$KEPLER_MONTEREY_SHA" "$KEPLER_MONTEREY_SIZE") \
    || fail "could not get the macOS 12.7.4 installer from Apple"
  step "extracting the Metal 3802 compiler from macOS 12.7.4"
  extract "$pkg" "$MO" "$RE_MO" || fail "could not extract from the macOS 12.7.4 installer"
fi

C11=$BS/System/Library/dyld/dyld_shared_cache_x86_64
C12=$MO/System/Library/dyld/dyld_shared_cache_x86_64
[ -f "$C11" ] && [ -f "$C11.map" ] && [ -f "$C12" ] || fail "the system caches are missing from the extracted files"
SLE=/System/Library/Extensions
GB=$DEST/GPUBundles; EX=$DEST/Extensions
rm -rf "$GB" "$EX"; mkdir -p "$GB/GeForceKepler" "$EX"
for k in GeForce NVDAStartup NVDAResman NVDAGF100Hal NVDAGK100Hal; do
  [ -d "$BS$SLE/$k.kext" ] || fail "$k.kext is missing from the macOS 11.7.10 installer"
  cp -R "$BS$SLE/$k.kext" "$EX/" || fail "copy $k.kext"
done
for b in GeForceMTLDriver GeForceGLDriver GeForceAIRPlugin GeForceVADriver; do
  [ -d "$BS$SLE/$b.bundle" ] || fail "$b.bundle is missing from the macOS 11.7.10 installer"
  cp -R "$BS$SLE/$b.bundle" "$GB/" || fail "copy $b.bundle"
  rm -rf "$GB/$b.bundle/Contents/_CodeSignature"
done

# unslide CACHE MAP IMAGE OUT
unslide() {
  step "rebuilding $(basename "$4")"
  "$PY" -I "$HERE/unslide.py" "$1" "$2" "$3" - "$4" || fail "could not rebuild $3"
}
unslide "$C11" "$C11.map" $SLE/GeForceMTLDriver.bundle/Contents/MacOS/GeForceMTLDriver "$GB/GeForceMTLDriver.bundle/Contents/MacOS/GeForceMTLDriver"
unslide "$C11" "$C11.map" $SLE/GeForceGLDriver.bundle/Contents/MacOS/GeForceGLDriver "$GB/GeForceGLDriver.bundle/Contents/MacOS/GeForceGLDriver"
unslide "$C11" "$C11.map" $SLE/GeForceGLDriver.bundle/Contents/MacOS/libclh.dylib "$GB/GeForceGLDriver.bundle/Contents/MacOS/libclh.dylib"
unslide "$C11" "$C11.map" $SLE/GeForceAIRPlugin.bundle/Contents/MacOS/GeForceAIRPlugin "$GB/GeForceAIRPlugin.bundle/Contents/MacOS/GeForceAIRPlugin"
# GeForceVADriver is an ordinary file in the macOS 11 installer (not in the cache); the copy above already holds it.
[ -s "$GB/GeForceVADriver.bundle/Contents/MacOS/GeForceVADriver" ] || fail "GeForceVADriver executable missing"
LLVM=/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3802/Libraries/libLLVM.dylib
unslide "$C12" - $LLVM "$GB/GeForceKepler/libLLVM.dylib"
rm -rf "$BS" "$MO"

step "pointing the rebuilt files at their new places"
NEWLLVM=/Library/GPUBundles/GeForceKepler/libLLVM.dylib
# package/macho_names.py does what install_name_tool and otool do: those are stubs on a Mac without the Command Line
# Tools ("No developer tools were found"), which is every Mac this build is for.
MN="$HERE/../macho_names.py"; [ -f "$MN" ] || fail "macho_names.py is missing beside the kit"
"$PY" "$MN" change "$GB/GeForceKepler/libLLVM.dylib" -id "$NEWLLVM" >/dev/null || fail "renaming libLLVM"
"$PY" "$MN" change "$GB/GeForceAIRPlugin.bundle/Contents/MacOS/GeForceAIRPlugin" -change "$LLVM" "$NEWLLVM" >/dev/null || fail "renaming libLLVM in the AIR plugin"
"$PY" "$MN" change "$GB/GeForceGLDriver.bundle/Contents/MacOS/libclh.dylib" -id /Library/GPUBundles/GeForceGLDriver.bundle/Contents/MacOS/libclh.dylib >/dev/null || fail "renaming libclh"
"$PY" "$MN" change "$GB/GeForceGLDriver.bundle/Contents/MacOS/GeForceGLDriver" -change "$SLE/GeForceGLDriver.bundle/Contents/MacOS/libclh.dylib" \
  /Library/GPUBundles/GeForceGLDriver.bundle/Contents/MacOS/libclh.dylib >/dev/null || fail "renaming libclh in the GL driver"
"$PY" "$MN" list "$GB/GeForceAIRPlugin.bundle/Contents/MacOS/GeForceAIRPlugin" | grep -qF "LC_LOAD_DYLIB $NEWLLVM" || fail "the AIR plugin still names the old libLLVM path"
"$PY" "$MN" list "$GB/GeForceGLDriver.bundle/Contents/MacOS/GeForceGLDriver" | grep -qF "LC_LOAD_DYLIB /Library/GPUBundles/GeForceGLDriver.bundle/Contents/MacOS/libclh.dylib" || fail "the GL driver still names the old libclh path"

# Metal, OpenGL and video find a driver's bundles by name under /System/Library/Extensions; a relative name reaches
# /Library/GPUBundles, so the sealed system volume is never written.
PL="$EX/GeForce.kext/Contents/Info.plist"
n=0
for p in $(/usr/libexec/PlistBuddy -c 'Print :IOKitPersonalities' "$PL" | awk '/^    [A-Za-z0-9_]+ = Dict/ {print $1}'); do
  for key in MetalPluginName IOGLBundleName IOVABundleName IODVDBundleName; do
    v=$(/usr/libexec/PlistBuddy -c "Print :IOKitPersonalities:$p:$key" "$PL" 2>/dev/null) || continue
    case "$v" in ../*) continue;; esac
    /usr/libexec/PlistBuddy -c "Set :IOKitPersonalities:$p:$key ../../../Library/GPUBundles/$v" "$PL" || fail "plist $p $key"
    n=$((n + 1))
  done
done
[ "$n" -gt 0 ] || fail "GeForce.kext names no Metal/OpenGL bundle (unexpected Info.plist)"
echo "   $n bundle names now point at /Library/GPUBundles"

# GeForce.kext's vtables name 4 parent methods by their macOS 11 names; macOS 26 has the same vtable slots under
# new names (3 padding slots since filled, 1 parameter type renamed). kextsym.py rebinds each to the macOS 26 name.
step "matching GeForce.kext to macOS 26's accelerator family"
"$PY" -I "$HERE/kextsym.py" "$EX/GeForce.kext/Contents/MacOS/GeForce" \
  __ZN16IOAccelMemoryMap26_RESERVEDIOAccelMemoryMap0Ev=__ZNK16IOAccelMemoryMap34getAssignedGPUVirtualAddressLengthEv \
  __ZN16IOAccelResource225_RESERVEDIOAccelResource0Ev=__ZN16IOAccelResource216dirtyBufferRangeEyy \
  __ZN16IOAccelResource225_RESERVEDIOAccelResource1Ev=__ZN16IOAccelResource218dirtyVendorCommandEjy \
  __ZN22IOGraphicsAccelerator214createDrawableEP20IOAccelLegacySurfaceP14IOAccelShared2b=__ZN22IOGraphicsAccelerator214createDrawableEP14IOAccelSurfaceP14IOAccelShared2b \
  || fail "could not rebind GeForce.kext's 4 renamed parent methods"

step "signing (ad hoc)"
for f in "$GB/GeForceKepler/libLLVM.dylib" "$GB/GeForceGLDriver.bundle/Contents/MacOS/libclh.dylib"; do
  codesign -s - -f "$f" >/dev/null 2>&1 || fail "sign $f"
done
for b in "$GB"/*.bundle "$EX"/*.kext; do
  codesign -s - -f "$b" >/dev/null 2>&1 || fail "sign $b"
  codesign -v "$b" >/dev/null 2>&1 || fail "signature check $b"
done
( cd "$DEST" && find GPUBundles Extensions -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 shasum -a 256 > SHA256SUMS ) \
  || fail "could not write SHA256SUMS"
echo "KEPLER_OK $DEST"
