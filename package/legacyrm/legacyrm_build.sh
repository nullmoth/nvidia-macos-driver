#!/bin/bash
# legacyrm_build.sh --dest DIR --bridge NVRMLegacy.kext [--pkg-dir DIR]
# Builds the kernel half of the Maxwell / Pascal set (EXPERIMENTAL): NVIDIA's own resource manager from its 387 web
# driver (downloaded from NVIDIA and checked against legacyrm_pins.sh) plus NullMoth's NVRMLegacy bridge, which lets the
# NullMoth Vulkan/Metal stack use it. GeForceWeb.kext (NVIDIA's 10.13 acceleration) is not taken: it does not fit
# macOS 26's accelerator family.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); . "$HERE/legacyrm_pins.sh"
DEST=""; BRIDGE=""; PKGDIR=""
while [ $# -gt 0 ]; do
  case $1 in --dest) DEST=$2; shift;; --bridge) BRIDGE=$2; shift;; --pkg-dir) PKGDIR=$2; shift;;
    *) echo "usage: legacyrm_build.sh --dest DIR --bridge NVRMLegacy.kext [--pkg-dir DIR]" >&2; exit 2;; esac; shift
done
fail() { echo "   STOP: $*" >&2; exit 1; }
step() { echo "== $*"; }
[ -n "$DEST" ] && [ -d "$BRIDGE" ] || fail "give --dest and --bridge (the built NVRMLegacy.kext)"
sha_of() { shasum -a 256 "$1" | cut -d' ' -f1; }
WORK=$(mktemp -d "${TMPDIR:-/tmp}/legacyrm.XXXXXX") || fail "mktemp"
trap 'rm -rf "$WORK"' EXIT

step "1. NVIDIA web driver package"
PKG=""
if [ -n "$PKGDIR" ] && [ -f "$PKGDIR/$LEGACYRM_PKG_NAME" ] && [ "$(sha_of "$PKGDIR/$LEGACYRM_PKG_NAME")" = "$LEGACYRM_PKG_SHA" ]; then
  PKG=$PKGDIR/$LEGACYRM_PKG_NAME
else
  PKG=$WORK/$LEGACYRM_PKG_NAME
  curl -fL --retry 3 -o "$PKG" "$LEGACYRM_PKG_URL" || fail "download from NVIDIA failed"
  [ "$(stat -f %z "$PKG")" = "$LEGACYRM_PKG_SIZE" ] || fail "size differs from the pin"
  [ "$(sha_of "$PKG")" = "$LEGACYRM_PKG_SHA" ] || fail "SHA-256 differs from the pin"
fi
echo "   $PKG matches the pin"

step "2. the resource-manager kexts"
pkgutil --expand-full "$PKG" "$WORK/x" >/dev/null || fail "pkgutil could not expand the package"
SRC=$(ls -d "$WORK"/x/*NVWebDrivers.pkg/Payload/Library/Extensions 2>/dev/null | head -1)
[ -d "$SRC" ] || fail "no Extensions folder in the package"
EX=$DEST/Extensions; rm -rf "$EX"; mkdir -p "$EX"
for k in NVDAStartupWeb NVDAResmanWeb NVDAGM100HalWeb NVDAGP100HalWeb; do
  [ -d "$SRC/$k.kext" ] || fail "$k.kext missing from the package"
  cp -R "$SRC/$k.kext" "$EX/" || fail "copy $k.kext"
done
cp -R "$BRIDGE" "$EX/NVRMLegacy.kext" || fail "copy the bridge"

step "3. signing (ad hoc) and checksums"
for k in "$EX"/*.kext; do codesign -s - -f "$k" >/dev/null 2>&1 && codesign -v "$k" >/dev/null 2>&1 || fail "sign $k"; done
( cd "$DEST" && find Extensions -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 shasum -a 256 > SHA256SUMS ) || fail "SHA256SUMS"
echo "LEGACYRM_OK $DEST"
