#!/bin/bash
# snb_build.sh --dest DIR [--pkg-dir DIR] [--work DIR] [--board-id ID] [--template ID]
#
# Rebuilds Apple's own last Intel Sandy Bridge graphics drivers (HD 2000 / HD 3000, PCI 8086:0102 0106 010a 0112 0116
# 0122 0126) for macOS 26, on this Mac, from Apple's own macOS High Sierra 10.13.6 installer. Sandy Bridge never had a
# Metal driver: this set is the framebuffer, the OpenGL accelerator and video decode. NullMoth ships none of Apple's
# files: the installer is downloaded from Apple's servers (pinned in snb_pins.sh, SHA-256 checked), only the Sandy
# Bridge files are taken out of its Core.pkg, and they are adapted (snb_fix.py):
#   AppleIntelSNBGraphicsFB.kext    the framebuffer. It works only on the twelve Mac models it lists by board-id; on
#                                   any other board-id the --template id (default: Mac mini 5,1, or MacBook Pro 8,1
#                                   on a MacBook) is overwritten with this Mac's (--board-id, default: its own)
#   AppleIntelHD3000Graphics.kext   the accelerator. Its OpenGL, video and GA plug-in names point at
#                                   /Library/GPUBundles. No symbol rebinds: it subclasses IOGraphicsFamily's
#                                   IOAccelerator, not IOAcceleratorFamily2, and every kernel symbol both kexts import
#                                   exists in macOS 26.7.1 (measured, docs/INTEL-SANDY-BRIDGE.md)
#   AppleIntelHD3000GraphicsGLDriver.bundle, AppleIntelHD3000GraphicsVADriver.bundle, AppleIntelSNBVA.bundle,
#   AppleIntelHD3000GraphicsGA.plugin   copied unchanged except for the signature
#
# Output (nothing outside DIR is touched):
#   DIR/GPUBundles/<the three bundles and the GA plug-in>
#   DIR/Extensions/AppleIntelSNBGraphicsFB.kext, AppleIntelHD3000Graphics.kext
#   DIR/DEVICES      the PCI device ids the two kexts match, and the board-id the framebuffer was built for
#   DIR/SHA256SUMS
# Every file is ad-hoc signed. Installing them is install-snb.sh's job.
#
# This set is the kernel half of a non-Metal desktop only. macOS 26's WindowServer needs a Metal device; the
# user-space half (older SkyLight, CoreDisplay, QuartzCore, IOSurface, OpenGL and GPUSupport) replaces files on the
# sealed system volume and is NOT built here: docs/INTEL-SANDY-BRIDGE.md lists it file by file.
#
# Needs: about 15 GB free under --work while it runs (the 4.5 GB installer, its 4.5 GB InstallESD.dmg and the 4.5 GB
# Core.pkg payload, which is streamed into cpio without being unpacked to disk; everything is deleted at the end), python3 (xcode-select --install), and the network. --pkg-dir DIR uses a
# HighSierra-10.13.6-17G2208-InstallESDDmg.pkg already there when its SHA-256 matches the pin; it is never deleted.
#
# Exit 0 and "SNB_OK <dir>" when DIR holds the whole set. Any other outcome exits 1 after printing why.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/snb_pins.sh" || exit 2
DEST=""; PKGDIR=""; WORK=""; BOARD=""; TEMPLATE=""
usage() { echo "usage: snb_build.sh --dest DIR [--pkg-dir DIR] [--work DIR] [--board-id Mac-XXXXXXXXXXXXXXXX] [--template Mac-XXXXXXXXXXXXXXXX]" >&2; exit 2; }
while [ $# -gt 0 ]; do
  case "$1" in
    --dest) shift; DEST=${1:-};;
    --pkg-dir) shift; PKGDIR=${1:-};;
    --work) shift; WORK=${1:-};;
    --board-id) shift; BOARD=${1:-};;
    --template) shift; TEMPLATE=${1:-};;
    *) usage;;
  esac; shift
done
[ -n "$DEST" ] || usage
fail() { echo "   STOP: $*" >&2; exit 1; }
step() { echo "== $*"; }
# KIT_PY: the self-contained Python 1401's setup fetches (pinned), so no Command Line Tools are needed
PY=${KIT_PY:-/usr/bin/python3}
"$PY" -c 'import sys, lzma; sys.exit(0 if sys.version_info >= (3, 8) else 1)' >/dev/null 2>&1 \
  || fail "python3 is not available ($PY); 1401's setup provides one, or install the Command Line Tools: xcode-select --install"
case "$SNB_HS_SHA" in [0-9a-f][0-9a-f][0-9a-f][0-9a-f]*) ;; *) fail "snb_pins.sh holds no SHA-256 for the installer";; esac
if [ -z "$BOARD" ]; then
  BOARD=$(ioreg -rd1 -c IOPlatformExpertDevice | awk -F'"' '/"board-id"/ {print $4; exit}')
  [ -n "$BOARD" ] || fail "could not read this Mac's board-id; give --board-id"
fi
case "$BOARD" in Mac-*) ;; *) fail "board-id '$BOARD' is not of the Mac-XXXXXXXXXXXXXXXX form";; esac
# the framebuffer's per-model tables differ between laptops (built-in panel) and desktops; OpenCore Legacy Patcher
# makes the same choice from the model name
if [ -z "$TEMPLATE" ]; then
  case "$(sysctl -n hw.model 2>/dev/null)" in MacBook*) TEMPLATE=Mac-94245B3640C91C81;; *) TEMPLATE=Mac-8ED6AF5B48C039E1;; esac
fi
[ -n "$WORK" ] || WORK=$(dirname "$DEST")/snb-work.$$
mkdir -p "$WORK" "$DEST" || fail "cannot create $WORK or $DEST"
MNT=""
cleanup() { [ -z "$MNT" ] || hdiutil detach -quiet "$MNT" >/dev/null 2>&1; rm -rf "$WORK"; }
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
free_kb=$(df -k "$WORK" | awk 'NR==2 {print $4}')
[ "${free_kb:-0}" -ge $((15 * 1024 * 1024)) ] || fail "needs 15 GB free at $WORK (has $((free_kb / 1024 / 1024)) GB)"
sha_of() { shasum -a 256 "$1" 2>/dev/null | cut -d' ' -f1; }

# get_pkg -> prints the path of a verified installer. Apple's server closes long transfers part-way (measured:
# curl error 18 at 1.7 of 4.5 GB), so the download resumes up to 8 times.
get_pkg() {
  local p i
  if [ -n "$PKGDIR" ] && [ -f "$PKGDIR/$SNB_HS_NAME" ]; then
    step "checking $PKGDIR/$SNB_HS_NAME" >&2
    [ "$(sha_of "$PKGDIR/$SNB_HS_NAME")" = "$SNB_HS_SHA" ] && { echo "$PKGDIR/$SNB_HS_NAME"; return 0; }
    echo "   $PKGDIR/$SNB_HS_NAME does not match its pin; downloading instead" >&2
  fi
  p=$WORK/$SNB_HS_NAME
  step "downloading $SNB_HS_NAME from Apple (4.5 GB)" >&2
  for i in 1 2 3 4 5 6 7 8; do
    curl -fL --proto '=https' --retry 5 --retry-delay 5 -C - -o "$p" "$SNB_HS_URL" >&2 && break
    [ "$i" = 8 ] && return 1
    echo "   transfer stopped at $(stat -f %z "$p" 2>/dev/null) bytes; resuming" >&2
  done
  [ "$(stat -f %z "$p")" = "$SNB_HS_SIZE" ] || { echo "   size differs from the pin" >&2; return 1; }
  [ "$(sha_of "$p")" = "$SNB_HS_SHA" ] || { echo "   SHA-256 differs from the pin" >&2; return 1; }
  echo "$p"
}

KEXTS="AppleIntelSNBGraphicsFB AppleIntelHD3000Graphics"
BUNDLES="AppleIntelHD3000GraphicsGLDriver.bundle AppleIntelHD3000GraphicsVADriver.bundle AppleIntelSNBVA.bundle AppleIntelHD3000GraphicsGA.plugin"
SLE=System/Library/Extensions
pkg=$(get_pkg) || fail "could not get the macOS 10.13.6 installer from Apple"

# 10.13's installer: InstallESDDmg.pkg (xar) -> InstallESD.dmg -> Packages/Core.pkg (xar) -> Payload (pbzx cpio)
step "taking the Sandy Bridge files out of macOS 10.13.6's Core.pkg"
X=$WORK/x; rm -rf "$X"; mkdir -p "$X" || fail "mkdir $X"
( cd "$X" && xar -xf "$pkg" InstallESD.dmg ) || fail "InstallESD.dmg is not in $pkg"
case "$pkg" in "$WORK"/*) rm -f "$pkg";; esac
MNT=$WORK/mnt; mkdir -p "$MNT"
if ! hdiutil attach -quiet -nobrowse -readonly -mountpoint "$MNT" "$X/InstallESD.dmg" 2>/dev/null; then
  # some volumes refuse a mount point inside them (measured on an external work disk): use the default one
  MNT=$(hdiutil attach -nobrowse -readonly "$X/InstallESD.dmg" 2>/dev/null | awk -F'\t' '/Apple_HFS|APFS/ {print $NF}' | tail -1)
  [ -n "$MNT" ] && [ -d "$MNT" ] || { MNT=""; fail "could not attach InstallESD.dmg"; }
fi
[ -f "$MNT/Packages/Core.pkg" ] || fail "Packages/Core.pkg is not in InstallESD.dmg"
( cd "$X" && xar -xf "$MNT/Packages/Core.pkg" Payload ) || fail "could not read Core.pkg's Payload"
hdiutil detach -quiet "$MNT"; MNT=""
rm -f "$X/InstallESD.dmg"
mkdir -p "$X/root"
pats=""; for n in $KEXTS; do pats="$pats ./$SLE/$n.kext*"; done
for n in $BUNDLES; do pats="$pats ./$SLE/$n*"; done
set -f
"$PY" -I "$HERE/snb_pbzx.py" "$X/Payload" - | ( cd "$X/root" && cpio -idm $pats 2>/dev/null )
rc=("${PIPESTATUS[@]}")
set +f
[ "${rc[0]}" = 0 ] || fail "could not unpack Core.pkg's Payload"
[ "${rc[1]}" = 0 ] || fail "cpio could not extract the Sandy Bridge files"
rm -f "$X/Payload"

GB=$DEST/GPUBundles; EX=$DEST/Extensions
rm -rf "$GB" "$EX"; mkdir -p "$GB" "$EX"
for k in $KEXTS; do
  [ -d "$X/root/$SLE/$k.kext" ] || fail "$k.kext is missing from macOS 10.13.6's Core.pkg"
  cp -R "$X/root/$SLE/$k.kext" "$EX/" || fail "copy $k.kext"
  rm -rf "$EX/$k.kext/Contents/_CodeSignature"
done
for b in $BUNDLES; do
  [ -d "$X/root/$SLE/$b" ] || fail "$b is missing from macOS 10.13.6's Core.pkg"
  cp -R "$X/root/$SLE/$b" "$GB/" || fail "copy $b"
  rm -rf "$GB/$b/Contents/_CodeSignature"
done
rm -rf "$X"

step "adapting the kexts to macOS 26 (framebuffer board-id $BOARD)"
"$PY" -I "$HERE/snb_fix.py" "$DEST" "$BOARD" "$TEMPLATE" || fail "kext changes"

step "signing (ad hoc)"
for b in $BUNDLES; do
  for f in "$GB/$b"/Contents/MacOS/*; do
    [ -f "$f" ] && [ ! -L "$f" ] && file -b "$f" | grep -q '^Mach-O' || continue
    codesign -s - -f "$f" >/dev/null 2>&1 || fail "sign $f"
  done
  codesign -s - -f "$GB/$b" >/dev/null 2>&1 || fail "sign $b"
  codesign -v "$GB/$b" >/dev/null 2>&1 || fail "signature check $b"
done
for k in $KEXTS; do
  codesign -s - -f "$EX/$k.kext" >/dev/null 2>&1 || fail "sign $k"
  codesign -v "$EX/$k.kext" >/dev/null 2>&1 || fail "signature check $k"
done
( cd "$DEST" && find GPUBundles Extensions DEVICES -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 shasum -a 256 > SHA256SUMS ) \
  || fail "could not write SHA256SUMS"
echo "SNB_OK $DEST"
