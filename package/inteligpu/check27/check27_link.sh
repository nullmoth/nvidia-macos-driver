#!/bin/bash
# check27_link.sh SET KCDIR [GEN]: the kernel-collection link gate for macOS 27, offline.
#
# KCDIR holds a macOS 27 BootKernelExtensions.kc and SystemKernelExtensions.kc (copied from a macOS 27 volume, read
# only). Needs root (kmutil refuses kexts not owned by root) and a kmutil that can still build x86_64 collections:
# macOS 26 has one (Intel or Apple silicon); macOS 27's own kmutil answers "unsupported arch: x86_64" (measured).
# Cases, each a throwaway x86_64 auxiliary collection that kmutil inspect must then list:
#   both kexts                         want OK
#   framebuffer only                   want OK
#   accelerator with _IOLog renamed    want FAIL  (the gate's own control: a code import no 27 kernel component exports)
# Writes only a /var/tmp folder. Exit 0 and "CHECK27_LINK_OK <gen>" when every case comes out as wanted.
set -u
SET=${1:?usage: check27_link.sh SET KCDIR [haswell|broadwell|ivybridge]}; KC=${2:?kc folder}; G=${3:-broadwell}
T=$(cd "$(dirname "$0")" && pwd)
case "$G" in broadwell) FB=AppleIntelBDWGraphicsFramebuffer; AC=AppleIntelBDWGraphics;;
  haswell) FB=AppleIntelFramebufferAzul; AC=AppleIntelHD5000Graphics;; ivybridge) FB=AppleIntelFramebufferCapri; AC=AppleIntelHD4000Graphics;;
  *) echo "unknown generation $G" >&2; exit 2;; esac
[ "$(id -u)" = 0 ] || { echo "STOP: run with sudo (kmutil refuses kexts not owned by root)" >&2; exit 1; }
[ -f "$KC/BootKernelExtensions.kc" ] && [ -f "$KC/SystemKernelExtensions.kc" ] || { echo "STOP: $KC lacks the boot/system collections" >&2; exit 1; }
W=$(mktemp -d /var/tmp/check27-link.XXXX) || exit 1; trap 'rm -rf "$W"' EXIT
mkdir -p "$W/ok" "$W/neg" && cp -R "$SET/$G/Extensions/$FB.kext" "$SET/$G/Extensions/$AC.kext" "$W/ok/" && cp -R "$W/ok/"*.kext "$W/neg/" || exit 1
python3 -I "$T/../../kepler/kextsym.py" "$W/neg/$AC.kext/Contents/MacOS/$AC" _IOLog=_nullmothIOLogNotExported >/dev/null || exit 1
codesign -f -s - "$W/neg/$AC.kext" 2>/dev/null
chown -R root:wheel "$W/ok" "$W/neg" && chmod -R go-w "$W/ok" "$W/neg"
pass=0; bad=0
link() { # name expect repo kext...
  local name=$1 expect=$2 repo=$3; shift 3; local ps=() got=FAIL k id
  for k in "$@"; do ps+=(-p "$repo/$k.kext"); done
  kmutil create -n aux -a x86_64 --allow-missing-kdk -B "$KC/BootKernelExtensions.kc" -S "$KC/SystemKernelExtensions.kc" \
    -r "$repo" "${ps[@]}" -A "$W/$name.kc" -z > "$W/$name.log" 2>&1
  if [ -s "$W/$name.kc" ]; then got=OK; kmutil inspect -a x86_64 -A "$W/$name.kc" > "$W/$name.ins" 2>/dev/null
    for k in "$@"; do id=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$repo/$k.kext/Contents/Info.plist")
      grep -qF "$id" "$W/$name.ins" || got=FAIL; done; fi
  [ "$got" = "$expect" ] && pass=$((pass+1)) || bad=$((bad+1))
  printf '   %-22s want %-4s got %-4s %s\n' "$name" "$expect" "$got" \
    "$( [ "$got" = OK ] && stat -f '%z bytes' "$W/$name.kc" || grep -m1 -E 'Failed to bind|Error' "$W/$name.log" | cut -c1-200)"
}
link both OK "$W/ok" "$FB" "$AC"
link framebuffer-only OK "$W/ok" "$FB"
link control-bogus-import FAIL "$W/neg" "$FB" "$AC"
[ $bad = 0 ] && echo "CHECK27_LINK_OK $G ($pass as wanted)" || { echo "CHECK27_LINK_FAILED $G ($bad not as wanted)"; exit 1; }
