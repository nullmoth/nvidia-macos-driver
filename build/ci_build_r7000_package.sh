#!/bin/bash
# ci_build_r7000_package.sh <work-dir> <out-dir>
# Builds the R7000 (feat/r7000-vram-mode6) NVIDIA driver install package on macOS:
#   1. fetches NVIDIA open-gpu-kernel-modules 620.70.06 and builds the RM + NVKMS archives
#      (build/build_rm620.sh, build/build_kms620.sh; cached in OGKM_CACHE_DIR or <work-dir>);
#   2. builds the kexts changed on this branch: NVRM, NVRMFB, NVAccel (macOS 15 and 26),
#      NVRMAGDC and NMSMN, against that tree;
#   3. extracts the pinned upstream v3.4.1 base package, replaces those kexts, ad-hoc signs
#      NVRM, updates BASELINE-IDENTITY.json, regenerates SHA256SUMS, runs
#      package/check_package.sh, and writes
#        <out-dir>/nullmoth-nvidia-3.4.1-r7000.tar.gz (+ .sha256)
# Requirements: macOS 15+ with Xcode command line tools (clang, libtool, ditto, codesign,
# python3, curl, tar). No network is needed for base/OGKM once they are cached in <work-dir>.
# Env: JOBS (parallel compile jobs), OGKM_CACHE_DIR (optional cache dir for OGKM build).
set -euo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
WORK=${1:?usage: ci_build_r7000_package.sh <work-dir> <out-dir>}
OUT=${2:?usage: ci_build_r7000_package.sh <work-dir> <out-dir>}
mkdir -p "$WORK" "$OUT"
WORK=$(cd "$WORK" && pwd)
OUT=$(cd "$OUT" && pwd)

JOBS=${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}
OGKM_TAG=620.70.06
OGKM_URL="https://github.com/NVIDIA/open-gpu-kernel-modules/archive/refs/tags/${OGKM_TAG}.tar.gz"
BASE_URL="https://github.com/nullmoth/nvidia-macos-driver/releases/download/v3.4.1/nullmoth-nvidia-3.4.1.tar.gz"
BASE_SHA256="10919508bb2e3927e638f90b7b9e95af4aff96107fbd0821dea4c68866d55e2e"
PKG_NAME="nullmoth-nvidia-3.4.1-r7000"

CACHE=${OGKM_CACHE_DIR:-$WORK}
mkdir -p "$CACHE/logs"
LLVM_TAG=llvmorg-21.1.8
LLVM_URL="https://github.com/llvm/llvm-project/releases/download/${LLVM_TAG}/llvm-project-21.1.8.src.tar.xz"
LLVM_ROOT="$CACHE/llvm-project-21.1.8.src"
AIR_OUT="$CACHE/air-runtime-21.1.8"
AIR_BUILD="$CACHE/air-build-21.1.8"
PRISTINE_ROOT="$CACHE/ogkm-pristine"
PRISTINE="$PRISTINE_ROOT/open-gpu-kernel-modules-$OGKM_TAG"
OGKM_WORK_ROOT="$CACHE/ogkm-work"
mkdir -p "$OGKM_WORK_ROOT"
OGKM="$OGKM_WORK_ROOT/ogkm-$OGKM_TAG"

if [ ! -d "$PRISTINE/src/nvidia" ]; then
  echo "== fetching open-gpu-kernel-modules $OGKM_TAG"
  rm -rf "$PRISTINE_ROOT" "$PRISTINE_ROOT.tar.gz"
  mkdir -p "$PRISTINE_ROOT"
  curl -fSL --retry 3 "$OGKM_URL" -o "$PRISTINE_ROOT.tar.gz"
  tar -xzf "$PRISTINE_ROOT.tar.gz" -C "$PRISTINE_ROOT"
  rm -f "$PRISTINE_ROOT.tar.gz"
fi
[ -d "$PRISTINE/src/nvidia" ] || { echo "STOP: pristine OGKM tree missing at $PRISTINE"; exit 1; }

want=$(cd "$HERE/kexts/NVRM/patches" && ls *.patch | LC_ALL=C sort | tr '\n' ' ')
have=""
if [ -f "$OGKM/.nm-patches" ]; then have=$(LC_ALL=C sort "$OGKM/.nm-patches" | tr '\n' ' '); fi
if [ ! -f "$OGKM/src/nvidia/_out/Darwin_x86_64/libnvkernel.a" ] || \
   [ ! -f "$OGKM/src/nvidia-modeset/_out/Darwin_x86_64/libnvkms.a" ] || \
   [ "$want" != "$have" ]; then
  echo "== building RM core and NVKMS archives (JOBS=$JOBS)"
  rm -rf "$OGKM_WORK_ROOT/ogkm-$OGKM_TAG"
  LOG="$CACHE/logs/rm620.log"
  JOBS="$JOBS" bash "$HERE/build/build_rm620.sh" "$OGKM_WORK_ROOT" "$PRISTINE" 2>&1 | tee "$LOG"
  grep -q '^failed: 0 of ' "$LOG" || { echo "STOP: build_rm620 reported compile failures"; exit 1; }
  grep -q '^libnvkernel.a ' "$LOG" || { echo "STOP: build_rm620 produced no libnvkernel.a"; exit 1; }
  LOG="$CACHE/logs/kms620.log"
  JOBS="$JOBS" bash "$HERE/build/build_kms620.sh" "$OGKM_WORK_ROOT" > "$LOG" 2>&1 || { tail -30 "$LOG"; exit 1; }
  grep -q '^failed: 0 of ' "$LOG" || { tail -20 "$LOG"; exit 1; }
  grep -q '^libnvkms.a ' "$LOG" || { echo "STOP: build_kms620 produced no libnvkms.a"; exit 1; }
  find "$OGKM/src/nvidia/_out" "$OGKM/src/nvidia-modeset/_out" -name "*.o" -delete 2>/dev/null || true
fi

KOUT="$WORK/kexts"
rm -rf "$KOUT"; mkdir -p "$KOUT"
echo "== building NVRM"
NVRM_PRISTINE_OGKM="$PRISTINE" bash "$HERE/build/build_nvrm.sh" "$HERE/kexts/NVRM" "$OGKM" "$KOUT/nvrm"
echo "== building NVRMFB"
OGKM="$OGKM" bash "$HERE/build/fb_build.sh" "$HERE/kexts" "$KOUT/fb"
echo "== building NVAccel (macOS 15 + 26)"
OGKM="$OGKM" bash "$HERE/build/accel_build_all.sh" "$HERE/kexts/NVRM" "$KOUT/accel-all"
echo "== building NVRMAGDC"
bash "$HERE/build/build_agdc.sh" "$HERE/kexts/NVRMAGDC" "$KOUT/agdc"
echo "== building NMSMN"
bash "$HERE/kexts/NMSMN/build.sh" "$KOUT/nmsmn" 15.0

for f in \
  "$KOUT/nvrm/NVRM.kext/Contents/MacOS/NVRM" \
  "$KOUT/fb/NVRMFB.kext/Contents/MacOS/NVRMFB" \
  "$KOUT/accel-all/15/NVAccel.kext/Contents/MacOS/NVAccel" \
  "$KOUT/accel-all/26/NVAccel.kext/Contents/MacOS/NVAccel" \
  "$KOUT/agdc/NVRMAGDC.kext/Contents/MacOS/NVRMAGDC" \
  "$KOUT/nmsmn/NMSMN.kext/Contents/MacOS/NMSMN"; do
  [ -f "$f" ] || { echo "STOP: missing build product $f"; exit 1; }
done

if [ ! -f "$AIR_OUT/air-runtime/libLLVM.dylib" ]; then
  if [ -z "${ZSTD_INCLUDE:-}" ] || [ -z "${ZSTD_LIB:-}" ]; then
    ZP=$(brew --prefix zstd 2>/dev/null || true)
    if [ -n "$ZP" ]; then
      ZSTD_INCLUDE=${ZSTD_INCLUDE:-$ZP/include}
      if [ -z "${ZSTD_LIB:-}" ]; then
        if [ -f "$ZP/lib/libzstd.1.dylib" ]; then ZSTD_LIB="$ZP/lib/libzstd.1.dylib"; elif [ -f "$ZP/lib/libzstd.dylib" ]; then ZSTD_LIB="$ZP/lib/libzstd.dylib"; fi
      fi
    fi
  fi
  : "${ZSTD_INCLUDE:?set ZSTD_INCLUDE to the zstd include directory (brew install zstd)}"
  : "${ZSTD_LIB:?set ZSTD_LIB to libzstd.1.dylib (brew install zstd)}"
  echo "== building private AIR runtime (LLVM 21.1.8)"
  if [ ! -d "$LLVM_ROOT/llvm" ]; then
    rm -rf "$LLVM_ROOT" "$CACHE/llvm-project-21.1.8.src.tar.xz"
    curl -fSL --retry 3 "$LLVM_URL" -o "$CACHE/llvm-project-21.1.8.src.tar.xz"
    tar -xJf "$CACHE/llvm-project-21.1.8.src.tar.xz" -C "$CACHE"
    rm -f "$CACHE/llvm-project-21.1.8.src.tar.xz"
  fi
  [ -d "$LLVM_ROOT/llvm" ] || { echo "STOP: LLVM source tree missing at $LLVM_ROOT"; exit 1; }
  rm -rf "$AIR_BUILD"
  JOBS="$JOBS" bash "$HERE/build/build_air_runtime.sh" "$LLVM_ROOT/llvm" "$AIR_BUILD" "$ZSTD_INCLUDE" "$ZSTD_LIB"
  mkdir -p "$AIR_OUT"
  rm -rf "$AIR_OUT/air-runtime"
  ditto "$AIR_BUILD/air-runtime" "$AIR_OUT/air-runtime"
  cp "$AIR_BUILD/LICENSE.txt" "$AIR_OUT/LICENSE.txt"
  rm -rf "$AIR_BUILD" "$LLVM_ROOT" "$CACHE/llvm-project-21.1.8.src.tar.xz"
fi
[ -f "$AIR_OUT/air-runtime/libLLVM.dylib" ] || { echo "STOP: no private AIR runtime at $AIR_OUT"; exit 1; }

BASE_DIR="$WORK/base"
BASE_TGZ="$WORK/base.tar.gz"
if ! { [ -f "$BASE_TGZ" ] && printf '%s  %s\n' "$BASE_SHA256" "$BASE_TGZ" | shasum -a 256 -c - >/dev/null 2>&1; }; then
  echo "== fetching pinned upstream v3.4.1 base package"
  rm -f "$BASE_TGZ" "$BASE_TGZ.tmp"
  curl -fSL --retry 3 "$BASE_URL" -o "$BASE_TGZ.tmp"
  mv "$BASE_TGZ.tmp" "$BASE_TGZ"
fi
printf '%s  %s\n' "$BASE_SHA256" "$BASE_TGZ" | shasum -a 256 -c -
rm -rf "$BASE_DIR"; mkdir -p "$BASE_DIR"
tar -xzf "$BASE_TGZ" -C "$BASE_DIR"
ROOT="$BASE_DIR/pkgroot"
[ -f "$ROOT/SHA256SUMS" ] || { echo "STOP: base tree has no SHA256SUMS"; exit 1; }
cmp -s "$HERE/package/install.sh" "$ROOT/install.sh" || { echo "STOP: base package install.sh differs from package/install.sh"; exit 1; }

replace_kext() { rm -rf "$2"; ditto "$1" "$2"; }
replace_kext "$KOUT/nvrm/NVRM.kext" "$ROOT/Library/Extensions/NVRM.kext"
replace_kext "$KOUT/fb/NVRMFB.kext" "$ROOT/Library/Extensions/NVRMFB.kext"
replace_kext "$KOUT/agdc/NVRMAGDC.kext" "$ROOT/Library/Extensions/NVRMAGDC.kext"
replace_kext "$KOUT/accel-all/15/NVAccel.kext" "$ROOT/Library/Extensions/NVAccel.kext"
replace_kext "$KOUT/accel-all/15/NVAccel.kext" "$ROOT/Library/NullMoth/kexts/15/NVAccel.kext"
replace_kext "$KOUT/accel-all/26/NVAccel.kext" "$ROOT/Library/NullMoth/kexts/26/NVAccel.kext"
replace_kext "$KOUT/nmsmn/NMSMN.kext" "$ROOT/Library/NullMoth/kexts/NMSMN.kext"

BUNDLE="$ROOT/Library/GPUBundles/NVMTLDriver.bundle"
cp "$AIR_OUT/air-runtime/libLLVM.dylib" "$BUNDLE/Contents/MacOS/air-runtime/libLLVM.dylib"
cp "$AIR_OUT/LICENSE.txt" "$BUNDLE/Contents/Resources/air-runtime/LLVM-LICENSE.txt"
chmod 755 "$BUNDLE/Contents/MacOS/air-runtime/libLLVM.dylib"
codesign --force --sign - "$ROOT/Library/Extensions/NVRM.kext"
codesign --verify --strict "$ROOT/Library/Extensions/NVRM.kext"
codesign --force --sign - --deep "$BUNDLE"
codesign --verify --deep --strict "$BUNDLE"

python3 - "$ROOT" <<'PY'
import hashlib, json, os, sys
root = sys.argv[1]
p = os.path.join(root, "BASELINE-IDENTITY.json")
with open(p) as f:
    d = json.load(f)
rels = {
    "NVRM": "Library/Extensions/NVRM.kext/Contents/MacOS/NVRM",
    "NVRMFB": "Library/Extensions/NVRMFB.kext/Contents/MacOS/NVRMFB",
    "NVAccel": "Library/NullMoth/kexts/15/NVAccel.kext/Contents/MacOS/NVAccel",
    "NVRMAGDC": "Library/Extensions/NVRMAGDC.kext/Contents/MacOS/NVRMAGDC",
}
for name, rel in rels.items():
    with open(os.path.join(root, rel), "rb") as f:
        d["paired_kexts"][name]["sha256"] = hashlib.sha256(f.read()).hexdigest()
with open(p, "w") as f:
    json.dump(d, f, indent=2)
    f.write("\n")
PY

python3 - "$ROOT" <<'PY'
import hashlib, os, sys
root = sys.argv[1]
lines = []
for dp, dns, fns in os.walk(root):
    dns.sort()
    fns.sort()
    for fn in fns:
        full = os.path.join(dp, fn)
        rel = os.path.relpath(full, root).replace(os.sep, "/")
        if rel == "SHA256SUMS":
            continue
        if os.path.islink(full):
            continue
        with open(full, "rb") as f:
            h = hashlib.sha256(f.read()).hexdigest()
        lines.append(f"{h}  {rel}")
with open(os.path.join(root, "SHA256SUMS"), "w") as f:
    f.write("\n".join(lines) + "\n")
PY

bash "$HERE/package/sums_complete.sh" "$ROOT"
bash "$HERE/package/check_package.sh" "$ROOT"

echo "== packing $PKG_NAME.tar.gz"
rm -f "$OUT/$PKG_NAME.tar.gz" "$OUT/$PKG_NAME.tar.gz.sha256"
( cd "$BASE_DIR" && COPYFILE_DISABLE=1 tar -czf "$OUT/$PKG_NAME.tar.gz" pkgroot )
( cd "$OUT" && shasum -a 256 "$PKG_NAME.tar.gz" > "$PKG_NAME.tar.gz.sha256" )
ls -la "$OUT/$PKG_NAME.tar.gz"
cat "$OUT/$PKG_NAME.tar.gz.sha256"
echo "built $OUT/$PKG_NAME.tar.gz from $(git -C "$HERE" rev-parse --short HEAD 2>/dev/null || echo tarball)"
