#!/bin/bash
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"
/usr/bin/shasum -a 256 --strict -c SHA256SUMS --quiet
if [ -d "$HERE/Library/GPUBundles/NVKZinkGLDriver.bundle" ]; then
  for accelerator in Library/Extensions/NVAccel.kext Library/NullMoth/kexts/{15,26}/NVAccel.kext; do
    selected=$(/usr/libexec/PlistBuddy -c 'Print :IOKitPersonalities:NVAccel:IOGLBundleName' \
               "$HERE/$accelerator/Contents/Info.plist" 2>/dev/null || true)
    [ "$selected" = NVKZinkGLDriver ] || { echo "STOP: native Zink selection missing from $accelerator" >&2; exit 1; }
  done
  [ -x "$HERE/Library/GPUBundles/nvmtl/zink/gld_bundle_probe" ] || { echo "STOP: native GLD lookup checker is missing" >&2; exit 1; }
fi
for bundle in NVMTLDriver.bundle NVKZinkGLDriver.bundle; do
  if [ -d "$HERE/Library/GPUBundles/$bundle" ]; then
    /usr/bin/codesign --verify --strict "$HERE/Library/GPUBundles/$bundle"
  fi
done
# The package no longer carries NVIDIAShared.bundle (NVIDIA's closed compiler libraries).
[ ! -e "$HERE/Library/GPUBundles/NVIDIAShared.bundle" ] || { echo "STOP: the package carries NVIDIAShared.bundle"; exit 1; }
/bin/bash "$HERE/nullmoth-runtime-check.sh" "$HERE" "$(sw_vers -productVersion)"
RUNTIME="$HERE/Library/GPUBundles/nvmtl/zink"
export NVKZINK_PRESENT=gpu NVKZINK_REQUIRE_GPU=1
"$RUNTIME/zink_sync_probe"
"$RUNTIME/zink_probe" "$RUNTIME/libnvk_zink.dylib" "$RUNTIME/nvk_icd.json"
NVKZINK_RGBX=1 "$RUNTIME/zink_probe" "$RUNTIME/libnvk_zink.dylib" "$RUNTIME/nvk_icd.json"
MODE=()
NATIVE_MODE=()
if /usr/sbin/ioreg -r -c NVAccel -d 1 | /usr/bin/grep -q '"IOGLBundleName" = "NVKZinkGLDriver"'; then
  "$RUNTIME/cgl_renderer_probe" --require-zink
  MODE=(--system)
  NATIVE_MODE=(automatic)
fi
"$RUNTIME/cgl_zink_probe" "$RUNTIME/libnvk_cgl.dylib" "$RUNTIME/nvk_icd.json" ${MODE[@]+"${MODE[@]}"}
"$RUNTIME/cgl_zink_legacy_probe" "$RUNTIME/libnvk_cgl.dylib" "$RUNTIME/nvk_icd.json" ${MODE[@]+"${MODE[@]}"}
"$RUNTIME/cgl_zink_window_probe" "$RUNTIME/libnvk_cgl.dylib" "$RUNTIME/nvk_icd.json" ${MODE[@]+"${MODE[@]}"}
"$RUNTIME/cgl_zink_window_probe" "$RUNTIME/libnvk_cgl.dylib" "$RUNTIME/nvk_icd.json" ${MODE[@]+"${MODE[@]}"} --legacy --no-alpha --appkit-present
if [ "${#MODE[@]}" -gt 0 ]; then
  "$RUNTIME/cgl_zink_window_probe" "$RUNTIME/libnvk_cgl.dylib" "$RUNTIME/nvk_icd.json" "${MODE[@]}" --legacy --no-alpha --appkit-present --render-thread
fi
"$RUNTIME/cgl_zink_window_probe" "$RUNTIME/libnvk_cgl.dylib" "$RUNTIME/nvk_icd.json" ${MODE[@]+"${MODE[@]}"} --legacy --transparent
"$RUNTIME/zink_native_present_probe" "$RUNTIME/libnvk_cgl.dylib" "$RUNTIME/nvk_icd.json" ${NATIVE_MODE[@]+"${NATIVE_MODE[@]}"} default
"$RUNTIME/zink_native_present_probe" "$RUNTIME/libnvk_cgl.dylib" "$RUNTIME/nvk_icd.json" ${NATIVE_MODE[@]+"${NATIVE_MODE[@]}"} transparent
echo "Package verification passed."
