#!/bin/bash
# build_plugin_release.sh <git-rev> <out-dir>: the release NVMTLDriver from plugin/ at <git-rev>, built on the build Mac
# (ssh host $NULLMOTH_BUILD_HOST) and copied back to <out-dir>. The package installs one plugin on macOS 15 and 26, so it is built
# for macOS 15: a plugin built against the 26 SDK without a deployment target carries minos 26.0 and dyld refuses it on
# Sequoia, which stopped every Sequoia install of 2.3.0 and 2.3.1. The build stops if the result is not minos 15.0 or
# if the compiler reports an API newer than macOS 15 used without an availability check.
set -euo pipefail
REV=${1:?git revision}; OUT=${2:?output directory}
# The build Mac and its build folder come from the environment, so the public tree names no machine of ours.
H=${NULLMOTH_BUILD_HOST:?set NULLMOTH_BUILD_HOST to the build Mac ssh host}
BASE=${NULLMOTH_BUILD_ROOT:?set NULLMOTH_BUILD_ROOT to the build folder on that Mac}
HERE=$(cd "$(dirname "$0")/.." && pwd)
R=$BASE/build/plugin-release
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
ARCHIVE=(plugin)
ACCOUNTING_ABI=kexts/NVRM/nvrm_gpu_accounting_abi.h
if git -C "$HERE" cat-file -e "$REV:$ACCOUNTING_ABI" 2>/dev/null; then ARCHIVE+=("$ACCOUNTING_ABI"); fi
for header in tools/rotation/gpu_protocol.h tools/rotation/gpu_shader.h; do
  if git -C "$HERE" cat-file -e "$REV:$header" 2>/dev/null; then ARCHIVE+=("$header"); fi
done
git -C "$HERE" archive "$REV" "${ARCHIVE[@]}" | tar x -C "$TMP"
ssh "$H" "rm -rf $R/src $R/out $R/tools $R/kexts && mkdir -p $R/src $R/out"
rsync -a "$TMP/plugin/" "$H:$R/src/"
if [ -d "$TMP/tools" ]; then rsync -a "$TMP/tools/" "$H:$R/tools/"; fi
if [ -d "$TMP/kexts" ]; then rsync -a "$TMP/kexts/" "$H:$R/kexts/"; fi
ssh "$H" "cd $R/src && xcrun clang -arch x86_64 -mmacosx-version-min=15.0 -bundle -fobjc-arc -O2 -DNVMTL_RELEASE=1 \
  -Wno-protocol -Wno-incomplete-implementation -Werror=unguarded-availability-new \
  -I$BASE/build/gpu-src/mesa/include -o ../out/NVMTLDriver NVMTLDevice.m nvmtl_dlss.c dlss/elfhost.c dlss/lnxlibc.c \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -framework MetalFX -liconv 2>../out/build.err" \
  || { ssh "$H" "grep ' error:' $R/out/build.err | head -20"; exit 1; }
mkdir -p "$OUT"
scp -q "$H:$R/out/NVMTLDriver" "$H:$R/out/build.err" "$OUT/"
bash "$HERE/build/warn_ceiling.sh" plugin "$(grep -c ': warning:' "$OUT/build.err" || true)" "$OUT/build.err" || exit 4
minos=$(vtool -show-build "$OUT/NVMTLDriver" | awk '/minos/{print $2; exit}')
[ "$minos" = 15.0 ] || { echo "STOP: minos $minos, not 15.0"; exit 1; }
# A release plugin carries the release marker and none of the development request names (plugin/nvmtl_devtmp.h compiles them out).
# Read the strings once: under pipefail, grep -q closing the pipe early makes strings exit with SIGPIPE and fails the check.
strings -a "$OUT/NVMTLDriver" > "$OUT/strings.txt"
grep -q 'NVMTL_FLAVOR=release' "$OUT/strings.txt" && ! grep -q 'NVMTL_FLAVOR=dev' "$OUT/strings.txt" \
  || { echo "STOP: the plugin does not carry exactly the release flavour marker"; exit 1; }
for pat in nvmtl-dump-request nvmtl-trace-request nvmtl-noseed nvmtl-passtime-request; do
  ! grep -q -- "$pat" "$OUT/strings.txt" || { echo "STOP: the release plugin holds the development request name $pat"; exit 1; }
done
rm -f "$OUT/strings.txt"
echo "NVMTLDriver $(git -C "$HERE" rev-parse --short "$REV") sha $(shasum -a 256 "$OUT/NVMTLDriver" | cut -c1-8) minos $minos warnings $(grep -c ': warning:' "$OUT/build.err" || true)"
