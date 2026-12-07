#!/bin/bash
# stage_nouveau_libdrm.sh <pkgroot> <libdrm.2.dylib>: put the macOS libdrm (x86_64, install name @rpath/libdrm.2.dylib) and its licence into a
# package tree, for an NVK built with NVK_NOUVEAU=1 (build/build_nvk.sh, docs/NVK-NOUVEAU.md). Not part of the default package: run it only
# for a package whose NVK has the nouveau backend. install.sh copies the file beside libvulkan_nouveau.dylib when the installed NVK
# loads it, and ignores it otherwise.
set -euo pipefail
ROOT=${1:?pkgroot}; SRC=${2:?libdrm.2.dylib}
HERE=$(cd "$(dirname "$0")" && pwd)
D=Library/NullMoth/nouveau
lipo -archs "$SRC" | grep -qx x86_64 || { echo "STOP: $SRC is not x86_64"; exit 1; }
otool -D "$SRC" | grep -qx '@rpath/libdrm.2.dylib' || { echo "STOP: $SRC does not have the install name @rpath/libdrm.2.dylib"; exit 1; }
nm -gU "$SRC" | grep -q ' _drmNmxMmap$' || { echo "STOP: $SRC has no drmNmxMmap (not the macOS libdrm)"; exit 1; }
mkdir -p "$ROOT/$D" "$ROOT/licenses"
cp "$SRC" "$ROOT/$D/libdrm.2.dylib"
codesign -f -s - "$ROOT/$D/libdrm.2.dylib" >/dev/null 2>&1 || { echo "STOP: could not sign libdrm.2.dylib"; exit 1; }
cp "$HERE/../licenses/libdrm-MIT-LICENSE.txt" "$ROOT/licenses/libdrm-MIT-LICENSE.txt"
bash "$HERE/sums_refresh.sh" "$ROOT" "$D/libdrm.2.dylib" licenses/libdrm-MIT-LICENSE.txt
echo "staged the macOS libdrm $(shasum -a 256 "$ROOT/$D/libdrm.2.dylib" | cut -c1-8)"
