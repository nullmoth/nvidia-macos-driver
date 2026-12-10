#!/bin/bash
# Build NVK (Mesa Vulkan driver for NVIDIA + the NAK compiler) for x86_64 macOS from pristine Mesa plus the patches in nvk/.
#
# Usage: build_nvk.sh <mesa git dir> <open-gpu-kernel-modules 610.57.04 tree> <out dir> [3.1|3.0|2.8]
#
# Every patch set uses the stable Mesa revision in nvk/MESA_BASE.
# 3.0 adds capability-negotiated mapping hubs, opt-in power controls and RT traversal.
# 3.1 (the release set) is 3.0 plus upstream 3.1/3.2's late memory-access split (nvk-nak-late-split) and the opt-in
# NVRM_610_BOOST=apps (nvk-boost-apps). 3.0 stays buildable for comparison.
# 2.8 retains one connection per mapping for comparison or recovery.
# All use the fork's native GPU-copy frontend and uncached command streams; none applies the software Metal WSI patch.
# The NAK changes (nvk/speed267) are already part of nvk-macos.patch; the scripts there are the history of how they
# were made and are not run here.
#
# Environment (build host specifics):
#   NVK_PATH        directories put first on PATH: python with mako/pyyaml, glslangValidator, llvm-spirv, llvm-config
#                   (LLVM 22.1.x), cargo with the x86_64-apple-darwin target, bindgen, cbindgen, meson, ninja
#   PKG_CONFIG_PATH must reach LLVMSPIRVLib.pc (SPIRV-LLVM-Translator matching the LLVM) for the native mesa_clc build
#   NVK_SYSROOT     x86_64 prefix holding lib/pkgconfig for zlib (and any other library the build needs)
#   NVK_JOBS        parallel jobs (default 6)
#   NVK_EXTRA_PATCHES  space-separated names of extra patches in nvk/ applied last (e.g. nvk-upstream-nak)
#   NVK_REF_EXPORTS optional file with the exported symbols to compare against (one name per line, sorted)
#
# The Mesa git must contain the commit in nvk/MESA_BASE. The tree is exported with git archive, so no .git is
# present and the binary carries no git sha. Rebuilding is deterministic: the same inputs give the same LC_UUID.
set -euo pipefail

MESA_GIT=${1:?mesa git dir}; OGKM=${2:?open-gpu-kernel-modules 610.57.04 tree}; OUT=${3:?output dir}; REL=${4:-3.1}
HERE=$(cd "$(dirname "$0")/.." && pwd); NVK=$HERE/nvk
BASE=$(cat "$NVK/MESA_BASE")
JOBS=${NVK_JOBS:-6}
[ -n "${NVK_PATH:-}" ] && export PATH="$NVK_PATH:$PATH"

case $REL in
  3.1) FIXES=$NVK/nvk-fixes-after-def16.patch   # the fork's 3.0 set plus the late memory-access split (nvk-nak-late-split, nvk-nak-split-narrow) the opt-in NVRM_610_BOOST=apps (nvk-boost-apps), and upstream NAK fixes with NIR/NAK optimizations (nvk-upstream-nak-nov2026, nvk-nir-nak-opt)
       CHAIN="nvk-macos @FIXES nvk-620-kernel nvk-recycle nvk-slab nvk-slabdef nvk-hubfix nvk-perf-boost-burst nvk-rated-tdp nvk-gps-maxpower nvk-card-select hwrt/ttu-nak hwrt/ttu-rq curves/curves hwrt/wide hwrt/cache-key nvk-warnings nvk-unbound-stage nvk-diag-nofollow nvk-hub-lifetime nvk-macos-frameworks nvk-small-bar-memory nvk-stream-uncached nvk-nak-late-split nvk-nak-split-narrow nvk-boost-apps nvk-bind-reuse-va nvk-sparse-rebind nvk-event-wait-gate nvk-upstream-nak-nov2026 nvk-nir-nak-opt nvk-vram-reclaim nvk-zcull nvk-depth-compression nvk-transfer-queue nvk-local-map-apps nvk-gdq-ada nvk-process-heap-budget nvk-owned-cpu-mappings nvk-nvrm-texel-va nvk-queue-finish-barrier" ;;
  3.0) FIXES=$NVK/nvk-fixes-after-def16.patch
       CHAIN="nvk-macos @FIXES nvk-620-kernel nvk-recycle nvk-slab nvk-slabdef nvk-hubfix nvk-perf-boost-burst nvk-rated-tdp nvk-gps-maxpower nvk-card-select hwrt/ttu-nak hwrt/ttu-rq curves/curves hwrt/wide hwrt/cache-key nvk-warnings nvk-unbound-stage nvk-diag-nofollow nvk-hub-lifetime nvk-macos-frameworks nvk-small-bar-memory nvk-stream-uncached" ;;
  2.8) FIXES=$NVK/release-2.8/nvk-fixes-after-def16.patch
       CHAIN="nvk-macos @FIXES nvk-620-kernel nvk-recycle nvk-slab nvk-slabdef nvk-warnings nvk-macos-frameworks nvk-small-bar-memory nvk-stream-uncached" ;;
  *) echo "STOP: release must be 3.1, 3.0 or 2.8"; exit 2 ;;
esac

# NVK_EXTRA_PATCHES="nvk-upstream-nak" appends patch files from nvk/ to the chain (upstream SM120 latency fixes newer
# than MESA_BASE; off by default until measured on the target card).
CHAIN="$CHAIN ${NVK_EXTRA_PATCHES:-}"

git -C "$MESA_GIT" cat-file -e "$BASE^{commit}" || { echo "STOP: $MESA_GIT has no commit $BASE"; exit 2; }
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
# Keep the exact Mesa and patch/helper inputs beside both the renderer and its
# native compiler tools. An existing host directory is usable only when matched.
{
  git -C "$MESA_GIT" rev-parse "$BASE^{commit}"
  for p in $CHAIN; do
    f=$NVK/$p.patch; [ "$p" = "@FIXES" ] && f=$FIXES
    shasum -a 256 "$f" | sed "s|$HERE/||"
  done
  for f in "$NVK/dlss/patch_dlss_cache.py" "$NVK/hwrt/nvk_hwrt.h" "$NVK/hwrt/nvk_hwrt_layout.h" \
    "$NVK/curves/nvk_curve.h" "$NVK/hwrt/encode_wide.comp" "$NVK/hwrt/encode_wide_body.h" \
    "$NVK/curves/curve_math.h" "$NVK/curves/curve_nir.h" "$NVK/ogkm-nvos-620.patch" "$NVK/ogkm-warnings.patch"; do
    shasum -a 256 "$f" | sed "s|$HERE/||"
  done
} > "$OUT/source-inputs.txt"
H=$OUT/host
if [ -e "$H/bin/mesa_clc" ] || [ -e "$H/bin/vtn_bindgen2" ]; then
  cmp -s "$OUT/source-inputs.txt" "$H/source-inputs.txt" || {
    echo "STOP: native Mesa tools have missing or different source identity; use a fresh output directory"; exit 2;
  }
fi
S=$OUT/mesa; rm -rf "$S" "$OUT/ogkm"; mkdir -p "$S"
git -C "$MESA_GIT" archive "$BASE" | tar -x -C "$S"

# Headers: NVK compiles against the 610 open kernel module headers with the 620 nvos.h change applied.
cp -R "$OGKM" "$OUT/ogkm"
patch -p1 -s --batch -N --fuzz=0 --no-backup-if-mismatch -d "$OUT/ogkm" < "$NVK/ogkm-nvos-620.patch"
patch -p1 -s --batch -N --fuzz=0 --no-backup-if-mismatch -d "$OUT/ogkm" < "$NVK/ogkm-warnings.patch"   # DRF_MASK, also defined by Mesa's drf.h

for p in $CHAIN; do
  f=$NVK/$p.patch; [ "$p" = "@FIXES" ] && f=$FIXES
  patch -p1 -s --batch -N --fuzz=0 --no-backup-if-mismatch -d "$S" < "$f" || { echo "STOP: $f does not apply"; exit 3; }
  echo "applied $(basename "$f")"
done
# the shared layout headers of the hardware ray-traversal part live in nvk/hwrt (the host tests include them too)
cp "$NVK/hwrt/nvk_hwrt.h" "$NVK/hwrt/nvk_hwrt_layout.h" "$NVK/curves/nvk_curve.h" "$S/src/nouveau/vulkan/"
cp "$NVK/hwrt/encode_wide.comp" "$NVK/hwrt/encode_wide_body.h" "$S/src/nouveau/vulkan/bvh/"
cp "$NVK/curves/curve_math.h" "$S/src/nouveau/vulkan/nvk_curve_math.h"
sed 's/#include "curve_math.h"/#include "nvk_curve_math.h"/' "$NVK/curves/curve_nir.h" > "$S/src/nouveau/vulkan/nvk_curve_nir.h"
# the nvrm directory comes from nvk-macos.patch
ln -s "$OUT/ogkm" "$S/src/nouveau/vulkan/nvkmd/nvrm/open-gpu-kernel-modules"
python3 "$NVK/dlss/patch_dlss_cache.py" "$S"
find "$S" -name '*.orig' -o -name '*.rej' | grep . && { echo "STOP: patch left .orig/.rej files"; exit 3; } || true

# mesa_clc and vtn_bindgen2 precompile NVK's internal CL shaders to serialized NIR. They MUST be built from this same
# tree: tools from another Mesa revision give no build error and deserialize as garbage at run time.
if [ ! -x "$H/bin/mesa_clc" ] || [ ! -x "$H/bin/vtn_bindgen2" ]; then
  meson setup "$OUT/clc-native" "$S" -Dbuildtype=release -Dprefix="$H" -Dllvm=enabled -Dmesa-clc=enabled -Dinstall-mesa-clc=true \
    -Dvulkan-drivers= -Dgallium-drivers= -Dplatforms= -Degl=disabled -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled -Dglx=disabled \
    -Dopengl=false > "$OUT/clc-native.setup.log" 2>&1
  ninja -C "$OUT/clc-native" -j"$JOBS" src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 > "$OUT/clc-native.log" 2>&1
  mkdir -p "$H/bin"; cp "$OUT/clc-native/src/compiler/clc/mesa_clc" "$OUT/clc-native/src/compiler/spirv/vtn_bindgen2" "$H/bin/"
  cp "$OUT/source-inputs.txt" "$H/source-inputs.txt"
fi
export PATH="$H/bin:$PATH"

SYS=${NVK_SYSROOT:-}
X=$OUT/x86_64-nvk.ini
cat > "$X" <<EOT
[binaries]
c = ['clang', '-arch', 'x86_64', '-mmacosx-version-min=15.0']
cpp = ['clang++', '-arch', 'x86_64', '-mmacosx-version-min=15.0']
objc = ['clang', '-arch', 'x86_64', '-mmacosx-version-min=15.0']
rust = ['rustc', '--target', 'x86_64-apple-darwin']
ar = 'ar'
strip = 'strip'
pkg-config = 'pkg-config'
[host_machine]
system = 'darwin'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
[properties]
pkg_config_libdir = '$SYS/lib/pkgconfig'
bindgen_clang_arguments = ['--target=x86_64-apple-darwin', '-mmacosx-version-min=15.0']
EOT

# -oso_prefix makes the object paths in the unstripped output (which the linker hashes into LC_UUID) relative to the
# build directory, so the UUID does not depend on where the build ran.
# The build directory sits inside the source tree: Rust and some C debug paths are recorded relative to it
# ("../src/..."), so a build directory elsewhere gives a different binary (and LC_UUID).
B=$S/build
meson setup "$B" "$S" --cross-file="$X" -Dbuildtype=release -Db_ndebug=true -Dvulkan-drivers=nouveau -Dgallium-drivers= -Dplatforms=macos \
  -Degl=disabled -Dglx=disabled -Dglvnd=disabled -Dllvm=disabled -Dmesa-clc=system -Dshared-glapi=disabled \
  -Dvulkan-layers= -Dtools= -Dbuild-tests=false -Dexpat=disabled -Dzstd=disabled -Dlibunwind=disabled \
  -Dlmsensors=disabled -Dvalgrind=disabled -Dxlib-lease=disabled -Dgallium-rusticl=false -Dspirv-tools=disabled \
  "-Dc_args=-ffile-prefix-map=$S=/src -ffile-prefix-map=$HOME=/build" "-Dcpp_args=-ffile-prefix-map=$S=/src -ffile-prefix-map=$HOME=/build" \
  "-Drust_args=--remap-path-prefix=$S=/src --remap-path-prefix=$HOME=/build" \
  "-Dc_link_args=-Wl,-oso_prefix,$B -Wl,-no_warn_duplicate_libraries" "-Dcpp_link_args=-Wl,-oso_prefix,$B -Wl,-no_warn_duplicate_libraries" > "$OUT/setup.log" 2>&1
ninja -C "$B" -j"$JOBS" src/nouveau/vulkan/libvulkan_nouveau.dylib > "$OUT/build.log" 2>&1
# Warnings may only go down: the committed count in nvk/WARNINGS is the ceiling (2.9 brought it to 0).
WARN=$(grep -c 'warning:' "$OUT/build.log" || true); WMAX=$(cat "$NVK/WARNINGS" 2>/dev/null || echo 0)
[ "$WARN" -le "$WMAX" ] || { echo "STOP: $WARN compiler/linker warnings, more than the $WMAX in nvk/WARNINGS"; grep 'warning:' "$OUT/build.log" | head -20; exit 4; }
echo "warnings $WARN (ceiling $WMAX)"

# Licence texts of the Rust crates Mesa fetched for NAK (meson setup downloads them into subprojects/packagecache).
# licenses/nvk-rust-crates.txt in the package must equal this; a different crate set stops the build until it is updated.
python3 -I "$HERE/build/gen_nvk_rust_crates.py" "${MESON_PACKAGE_CACHE_DIR:-$S/subprojects/packagecache}" "$OUT/nvk-rust-crates.txt"
cmp -s "$OUT/nvk-rust-crates.txt" "$HERE/licenses/nvk-rust-crates.txt" || { echo "STOP: licenses/nvk-rust-crates.txt is out of date; copy $OUT/nvk-rust-crates.txt over it"; exit 6; }

D=$B/src/nouveau/vulkan/libvulkan_nouveau.dylib
NMOUT=$(nm -m "$D")
printf '%s\n' "$NMOUT" | python3 -I "$HERE/build/check_nvk_imports.py" --ceiling-file "$NVK/WEAK_IMPORTS"
IMPORT_RC=("${PIPESTATUS[@]}")
[ "${IMPORT_RC[1]}" = 0 ] || exit "${IMPORT_RC[1]}"
# Compiler tools may use MacPorts/Homebrew libraries; the delivered renderer
# must load using only the operating system's libraries and frameworks.
HOST_DEPS=$(otool -L "$D" | tail -n +3 | awk '{print $1}' | grep -vE '^(/usr/lib/|/System/Library/Frameworks/)' || true)
[ -z "$HOST_DEPS" ] || { echo "STOP: renderer depends on build-host libraries; use a system-library target sysroot:"; echo "$HOST_DEPS"; exit 5; }
cp "$D" "$OUT/libvulkan_nouveau.dylib"; strip -S "$OUT/libvulkan_nouveau.dylib"
nm -gU "$OUT/libvulkan_nouveau.dylib" | awk '{print $3}' | sort > "$OUT/exports.txt"
UUID=$(otool -l "$OUT/libvulkan_nouveau.dylib" | awk '/uuid/{print $2; exit}')
echo "release $REL  sha256 $(shasum -a 256 "$OUT/libvulkan_nouveau.dylib" | cut -c1-8)  LC_UUID $UUID  exports $(wc -l < "$OUT/exports.txt")" | tee "$OUT/BUILD.txt"
if [ -n "${NVK_REF_EXPORTS:-}" ]; then
  diff "$NVK_REF_EXPORTS" "$OUT/exports.txt" > "$OUT/exports.diff" && echo "exports: identical to reference" || { echo "exports differ from reference:"; cat "$OUT/exports.diff"; }
fi
