#!/bin/bash
# intel_build.sh --dest DIR [--pkg-dir DIR] [--work DIR] [--gen haswell,broadwell,ivybridge]
#
# Rebuilds Apple's own last Intel integrated-graphics drivers for macOS 26, on this Mac, from Apple's own installers:
#   haswell    HD 4400 / 4600 / 5000 / 5100 / 5200, Iris, Iris Pro   macOS 12.7.4   AppleIntelFramebufferAzul +
#              AppleIntelHD5000Graphics, its Metal / OpenGL / video bundles, AppleIntelHSWVA
#   broadwell  HD 5300 / 5500 / 6000 / 6100 / 6200                     macOS 12.7.4   AppleIntelBDWGraphicsFramebuffer +
#              AppleIntelBDWGraphics, its Metal / OpenGL / video bundles, AppleIntelBDWGraphicsVAME
#   ivybridge  HD 4000                                                  macOS 11.7.10  AppleIntelFramebufferCapri +
#              AppleIntelHD4000Graphics, its Metal / OpenGL / video bundles, AppleIntelIVBVA
# Sandy Bridge (HD 3000) has no Metal driver from Apple and is not built.
#
# NullMoth ships none of Apple's files: the installers are downloaded from Apple's servers (pinned in
# ../kepler/kepler_pins.sh, SHA-256 checked), only the Intel graphics files are taken out, and they are adapted:
#   kexts  (intel_fix.py, ../kepler/kextsym.py)
#     the accelerator names its Metal, OpenGL and video bundles under /Library/GPUBundles; the parent methods macOS 26
#     renames are rebound to their macOS 26 names (1 for Haswell and Broadwell, 5 for Ivy Bridge, the 4 Kepler needs
#     plus IOAccelResource2::initSurfaceBuffer). Bundle identifiers stay Apple's: macOS 26 has none of them.
#   user space  (../kepler/unslide.py, intel_paths.py)
#     the Metal and OpenGL drivers and libIGIL-Metal come out of the system cache as stand-alone files; GPUCompiler
#     3802 (libGPUCompiler, libGPUCompilerImpl, libGPUCompilerImplLazy, libLLVM), which the HD 4000 / HD 5000 Metal
#     compiler and libIGIL-Metal link and macOS 26 lacks, comes out of the macOS 12 cache the same way; every
#     /System/Library/Extensions and GPUCompiler 3802 path in them points at /Library/GPUBundles. That matters:
#     macOS 26's own AppleIntelGraphicsShared.bundle (for Kaby Lake and newer) holds libigc.dylib and
#     libMTLIGCCompilerPlugin.dylib under the same names.
#
# Output (nothing outside DIR is touched):
#   DIR/<gen>/GPUBundles/<the generation's bundles, AppleIntelGraphicsShared.bundle of its macOS release>
#   DIR/<gen>/Extensions/<framebuffer>.kext, <accelerator>.kext
#   DIR/<gen>/DEVICES          the PCI device ids the two kexts match (read by install-inteligpu.sh)
#   DIR/common/GPUBundles/IntelLegacyGPUCompiler/  GPUCompiler 3802 from macOS 12.7.4
#   DIR/SHA256SUMS
# Every rebuilt file is ad-hoc signed. Installing them is install-inteligpu.sh's job.
#
# Needs: about 40 GB free under --work for the time it runs (an installer is 12.4 GB and is deleted as soon as its
# files are out, unless it came from --pkg-dir; the finished set takes about 10.5 GB for all three generations, most of
# it the address gaps the cache leaves between an image's code and data, kept so the code stays byte-identical),
# python3 (xcode-select --install), and the network. --pkg-dir DIR uses BigSur-11.7.10-20G1427-InstallAssistant.pkg and
# Monterey-12.7.4-21H1123-InstallAssistant.pkg already there when their SHA-256 matches the pin; they are never deleted.
#
# Exit 0 and "INTELIGPU_OK <dir>" when DIR holds every requested generation. Any other outcome exits 1 after printing why.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH
HERE=$(cd "$(dirname "$0")" && pwd)
KEP=$HERE/../kepler
. "$KEP/kepler_pins.sh" || exit 2
DEST=""; PKGDIR=""; WORK=""; GENS="haswell,broadwell,ivybridge"
usage() { echo "usage: intel_build.sh --dest DIR [--pkg-dir DIR] [--work DIR] [--gen haswell,broadwell,ivybridge]" >&2; exit 2; }
while [ $# -gt 0 ]; do
  case "$1" in
    --dest) shift; DEST=${1:-};;
    --pkg-dir) shift; PKGDIR=${1:-};;
    --work) shift; WORK=${1:-};;
    --gen) shift; GENS=${1:-};;
    *) usage;;
  esac; shift
done
[ -n "$DEST" ] || usage
fail() { echo "   STOP: $*" >&2; exit 1; }
step() { echo "== $*"; }
GENS=$(echo "$GENS" | tr ',' ' ')
for g in $GENS; do
  case "$g" in haswell|broadwell|ivybridge) ;; *) fail "unknown generation '$g' (haswell, broadwell, ivybridge)";; esac
done
[ -n "$GENS" ] || usage
# KIT_PY: the self-contained Python 1401's setup fetches (pinned), so no Command Line Tools are needed
PY=${KIT_PY:-/usr/bin/python3}
"$PY" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)' >/dev/null 2>&1 \
  || fail "python3 is not available ($PY); 1401's setup provides one, or install the Command Line Tools: xcode-select --install"
[ -n "$WORK" ] || WORK=$(dirname "$DEST")/inteligpu-work.$$
mkdir -p "$WORK" "$DEST" || fail "cannot create $WORK or $DEST"
MNT=""
cleanup() { [ -z "$MNT" ] || hdiutil detach -quiet "$MNT" >/dev/null 2>&1; rm -rf "$WORK"; }
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
free_kb=$(df -k "$WORK" | awk 'NR==2 {print $4}')
[ "${free_kb:-0}" -ge $((40 * 1024 * 1024)) ] || fail "needs 40 GB free at $WORK (has $((free_kb / 1024 / 1024)) GB)"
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

# Per generation: source release, framebuffer kext, accelerator kext, bundles, and the images only the cache holds.
gen_src() { case "$1" in ivybridge) echo bigsur;; *) echo monterey;; esac; }
gen_fb() { case "$1" in haswell) echo AppleIntelFramebufferAzul;; broadwell) echo AppleIntelBDWGraphicsFramebuffer;; ivybridge) echo AppleIntelFramebufferCapri;; esac; }
gen_accel() { case "$1" in haswell) echo AppleIntelHD5000Graphics;; broadwell) echo AppleIntelBDWGraphics;; ivybridge) echo AppleIntelHD4000Graphics;; esac; }
gen_bundles() {
  local a; a=$(gen_accel "$1")
  case "$1" in
    haswell) echo "${a}MTLDriver ${a}GLDriver ${a}VADriver AppleIntelHSWVA AppleIntelGraphicsShared";;
    broadwell) echo "${a}MTLDriver ${a}GLDriver ${a}VADriver AppleIntelBDWGraphicsVAME AppleIntelGraphicsShared";;
    ivybridge) echo "${a}MTLDriver ${a}GLDriver ${a}VADriver AppleIntelIVBVA AppleIntelGraphicsShared";;
  esac
}
gen_images() {
  local a; a=$(gen_accel "$1")
  echo "${a}MTLDriver.bundle/Contents/MacOS/${a}MTLDriver ${a}GLDriver.bundle/Contents/MacOS/${a}GLDriver AppleIntelGraphicsShared.bundle/Contents/MacOS/libIGIL-Metal.dylib"
}
# Parent methods macOS 26 holds under new names, each at the same vtable index or with the same argument layout
# (IOAccelLegacySurface derives from IOAccelSurface at offset 0 in macOS 26). Measured: docs/INTEL-IGPU-LEGACY.md.
MM=__ZN16IOAccelMemoryMap26_RESERVEDIOAccelMemoryMap0Ev=__ZNK16IOAccelMemoryMap34getAssignedGPUVirtualAddressLengthEv
gen_rebinds() {
  echo "$MM"
  [ "$1" = ivybridge ] && echo "__ZN16IOAccelResource225_RESERVEDIOAccelResource0Ev=__ZN16IOAccelResource216dirtyBufferRangeEyy
__ZN16IOAccelResource225_RESERVEDIOAccelResource1Ev=__ZN16IOAccelResource218dirtyVendorCommandEjy
__ZN22IOGraphicsAccelerator214createDrawableEP20IOAccelLegacySurfaceP14IOAccelShared2b=__ZN22IOGraphicsAccelerator214createDrawableEP14IOAccelSurfaceP14IOAccelShared2b
__ZN16IOAccelResource217initSurfaceBufferEP20IOAccelLegacySurfacejjjjj=__ZN16IOAccelResource217initSurfaceBufferEP14IOAccelSurfacejjjjj"
  return 0
}
regex_for() {  # regex_for SRC: the kexts and bundles of every requested generation that comes from SRC
  local k="" b="" g
  for g in $GENS; do
    [ "$(gen_src "$g")" = "$1" ] || continue
    k="$k|$(gen_fb "$g")|$(gen_accel "$g")"; b="$b|$(gen_bundles "$g" | tr ' ' '|')"
  done
  echo "System/Library/Extensions/(${k#|})\\.kext/|System/Library/Extensions/(${b#|})\\.bundle/"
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

SLE=/System/Library/Extensions
GPC=/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3802/Libraries
GPCLIBS="libGPUCompiler.dylib libGPUCompilerImpl.dylib libGPUCompilerImplLazy.dylib libLLVM.dylib"
MO=$WORK/monterey; BS=$WORK/bigsur
re="System/Library/dyld/dyld_shared_cache_x86_64(\\.[0-9]+)?\$"
case " $GENS " in *" haswell "*|*" broadwell "*) re="$re|$(regex_for monterey)";; esac
if ! sliced inteligpu-monterey "$MO" "$re"; then
  pkg=$(get_pkg Monterey-12.7.4-21H1123-InstallAssistant.pkg "$KEPLER_MONTEREY_URL" "$KEPLER_MONTEREY_SHA" "$KEPLER_MONTEREY_SIZE") \
    || fail "could not get the macOS 12.7.4 installer from Apple"
  step "extracting the Intel graphics files and GPUCompiler 3802 from macOS 12.7.4"
  extract "$pkg" "$MO" "$re" || fail "could not extract from the macOS 12.7.4 installer"
fi
C12=$MO/System/Library/dyld/dyld_shared_cache_x86_64
[ -f "$C12" ] || fail "the macOS 12.7.4 system cache is missing from the extracted files"
case " $GENS " in
  *" ivybridge "*)
    reb="System/Library/dyld/dyld_shared_cache_x86_64(\\.map)?\$|$(regex_for bigsur)"
    if ! sliced inteligpu-bigsur "$BS" "$reb"; then
      pkg=$(get_pkg BigSur-11.7.10-20G1427-InstallAssistant.pkg "$KEPLER_BIGSUR_URL" "$KEPLER_BIGSUR_SHA" "$KEPLER_BIGSUR_SIZE") \
        || fail "could not get the macOS 11.7.10 installer from Apple"
      step "extracting the Intel HD 4000 files from macOS 11.7.10"
      extract "$pkg" "$BS" "$reb" || fail "could not extract from the macOS 11.7.10 installer"
    fi
    C11=$BS/System/Library/dyld/dyld_shared_cache_x86_64
    [ -f "$C11" ] && [ -f "$C11.map" ] || fail "the macOS 11.7.10 system cache is missing from the extracted files";;
esac

CG=$DEST/common/GPUBundles/IntelLegacyGPUCompiler
rm -rf "${DEST:?}/common"; mkdir -p "$CG"
for l in $GPCLIBS; do
  step "rebuilding GPUCompiler 3802 $l"
  "$PY" -I "$KEP/unslide.py" "$C12" - "$GPC/$l" - "$CG/$l" || fail "could not rebuild $l"
done

MACHOS=""
for g in $GENS; do
  case "$(gen_src "$g")" in bigsur) R=$BS; C=$C11; M=$C11.map;; *) R=$MO; C=$C12; M=-;; esac
  GB=$DEST/$g/GPUBundles; EX=$DEST/$g/Extensions
  rm -rf "${DEST:?}/$g"; mkdir -p "$GB" "$EX"
  for k in $(gen_fb "$g") $(gen_accel "$g"); do
    [ -d "$R$SLE/$k.kext" ] || fail "$k.kext is missing from the installer"
    cp -R "$R$SLE/$k.kext" "$EX/" || fail "copy $k.kext"
  done
  for b in $(gen_bundles "$g"); do
    [ -d "$R$SLE/$b.bundle" ] || fail "$b.bundle is missing from the installer"
    cp -R "$R$SLE/$b.bundle" "$GB/" || fail "copy $b.bundle"
    rm -rf "$GB/$b.bundle/Contents/_CodeSignature"
  done
  if [ "$g" = ivybridge ]; then
    # macOS 11's IGC Metal compiler (for Broadwell and newer) links GPUCompiler 3902, which macOS 26 does not have;
    # the HD 4000 Metal driver never names it (it loads its own libMTLIntelCompilerPlugin), so it stays out.
    rm -f "$GB/AppleIntelGraphicsShared.bundle/Contents/MacOS/libMTLIGCCompilerPlugin.dylib"
  fi
  for i in $(gen_images "$g"); do
    step "rebuilding $g $(basename "$i")"
    mkdir -p "$(dirname "$GB/$i")"
    "$PY" -I "$KEP/unslide.py" "$C" "$M" "$SLE/$i" - "$GB/$i" || fail "could not rebuild $i"
  done
  for b in $(gen_bundles "$g"); do
    for f in "$GB/$b.bundle"/Contents/MacOS/*; do
      [ -f "$f" ] && [ ! -L "$f" ] || continue
      file -b "$f" | grep -q '^Mach-O 64-bit' || continue
      MACHOS="$MACHOS $f"
    done
  done
  step "adapting the $g kexts to macOS 26"
  "$PY" -I "$HERE/intel_fix.py" "$DEST/$g" "$(gen_accel "$g")" "$(gen_fb "$g")" || fail "kext plist changes ($g)"
  a=$(gen_accel "$g")
  "$PY" -I "$KEP/kextsym.py" "$EX/$a.kext/Contents/MacOS/$a" $(gen_rebinds "$g") || fail "could not rebind $a's renamed parent methods"
done
rm -rf "$MO" "$BS"

step "pointing the user-space drivers at /Library/GPUBundles"
case "$MACHOS" in *[!\ ]*) ;; *) fail "no user-space executables found";; esac
"$PY" -I "$HERE/intel_paths.py" $MACHOS $(for l in $GPCLIBS; do echo "$CG/$l"; done) || fail "path rewrite"

# Methods these macOS 11/12 Metal drivers call that macOS 26 and 27 no longer have (compat/LegacyMetalCompat.c, built
# from that source and shipped prebuilt: users have no compiler): -[MTLResourceAllocationInfo pageoffRequired]. The
# driver loads it beside itself; add_dylib.py adds the one load command in the header's free space, nothing moves.
step "adding LegacyMetalCompat to each Metal driver"
for g in $GENS; do
  a=$(gen_accel "$g"); M=$DEST/$g/GPUBundles/${a}MTLDriver.bundle/Contents/MacOS
  [ -f "$M/${a}MTLDriver" ] || fail "no ${a}MTLDriver in the set"
  cp "$HERE/compat/LegacyMetalCompat.dylib" "$M/" || fail "copy LegacyMetalCompat"
  "$PY" -I "$HERE/add_dylib.py" "$M/${a}MTLDriver" @loader_path/LegacyMetalCompat.dylib >/dev/null || fail "LegacyMetalCompat load command ($g)"
  codesign -s - -f "$M/LegacyMetalCompat.dylib" >/dev/null 2>&1 || fail "sign LegacyMetalCompat ($g)"
done

step "signing (ad hoc)"
for f in $MACHOS $(for l in $GPCLIBS; do echo "$CG/$l"; done); do
  codesign -s - -f "$f" >/dev/null 2>&1 || fail "sign $f"
done
for g in $GENS; do
  for b in $(gen_bundles "$g"); do
    p=$DEST/$g/GPUBundles/$b.bundle
    codesign -s - -f "$p" >/dev/null 2>&1 || fail "sign $b"
    codesign -v "$p" >/dev/null 2>&1 || fail "signature check $b"
  done
  for k in $(gen_fb "$g") $(gen_accel "$g"); do
    p=$DEST/$g/Extensions/$k.kext
    codesign -s - -f "$p" >/dev/null 2>&1 || fail "sign $k"
    codesign -v "$p" >/dev/null 2>&1 || fail "signature check $k"
  done
done
( cd "$DEST" && find common $GENS -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 shasum -a 256 > SHA256SUMS ) \
  || fail "could not write SHA256SUMS"
echo "INTELIGPU_OK $DEST"
