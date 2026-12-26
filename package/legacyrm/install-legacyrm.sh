#!/bin/bash
# install-legacyrm.sh SETDIR [--driver PKGDIR --nvk LEGACY_NVK] [--check] [--uninstall]
# Installs the Maxwell / Pascal kernel set legacyrm_build.sh made (macOS 26). EXPERIMENTAL - not yet run on a card.
# With --driver (an extracted NullMoth driver package) and --nvk (libvulkan_nouveau.dylib built with
# NVK_EXTRA_PATCHES="nvk-legacy-rm nvk-legacy-maxwell") it also installs what gives apps Metal: NVAccel, the Metal plugin bundles and the
# nvmtl folder with the legacy NVK. NVAccel starts only with the boot-arg nvaccel=1 (set in the OpenCore config).
# Both are checked first: the driver package against its own SHA256SUMS, the legacy NVK against NVK_SHA256 below,
# which is empty until a reviewed legacy NVK build ships (until then --nvk is refused).
# The main installer (package/install.sh) is not used for these cards: it installs the open RM, which cannot drive them.
#   1. checks macOS 26 and an NVIDIA Maxwell or Pascal card (device id 1340-1d7f, Kepler ranges excluded)
#   2. checks the set against SHA256SUMS and every kext signature
#   3. sets NVIDIA's OS lock (NVDARequiredOS) to this system's build in a staging copy, checks that the
#      bridge's VBIOS step comes before NVDAStartupWeb, and signs it again
#   4. test-links NVDAStartupWeb and NVDAResmanWeb against this system's kernel collections
#   5. copies the kexts to /Library/Extensions (what it replaces is kept in /Library/NullMoth/legacyrm/replaced-<time>,
#      readable by root only, outside the folder macOS loads kexts from); a failed copy puts everything back
#   6. asks macOS to rebuild the auxiliary kernel collection; macOS then asks for approval and a restart
# --check runs steps 1 to 4 only. --uninstall removes exactly the kexts step 5 placed, puts back what the first install
# replaced, and stops with an error when macOS refuses a removal.
set -uo pipefail
SET=""; CHECK=0; UNINSTALL=0; DRV=""; NVK=""
while [ $# -gt 0 ]; do case $1 in --check) CHECK=1;; --uninstall) UNINSTALL=1;; --driver) DRV=$2; shift;; --nvk) NVK=$2; shift;;
  -*) echo "usage: install-legacyrm.sh SETDIR [--driver PKGDIR --nvk LEGACY_NVK] [--check] [--uninstall]" >&2; exit 2;; *) SET=$1;; esac; shift; done
fail() { echo "   STOP: $*" >&2; exit 1; }
step() { echo "== $*"; }
KEXTS="NVDAStartupWeb NVDAResmanWeb NVDAGM100HalWeb NVDAGP100HalWeb NVRMLegacy"
LE=/Library/Extensions; GB=/Library/GPUBundles
# What this installer keeps for itself lives outside /Library/Extensions: the folder macOS loads kexts from holds
# kexts only. OLDKEEP and OLDMANIFEST are where an earlier version kept the same things; --uninstall still reads them.
KEEPBASE=/Library/NullMoth/legacyrm
OLDKEEP="$LE/.legacyrm-replaced-*"
MANIFEST=$KEEPBASE/installed   # every path this installer placed, one per line; --uninstall removes exactly these
OLDMANIFEST=$LE/.legacyrm-installed
# >>> placement (the same block in every kit installer; tools/test_kit_placement.py checks that they match)
# Step 4 replaces files one at a time. A copy that fails part-way would leave old and new kexts and bundles mixed, which
# may not load together, so placing undoes itself: what the run placed is removed and what it moved aside is put back.
# Each run's folder ($KEEPBASE/replaced-<time>) keeps what that run moved aside and, in ABSENT, the names it placed
# where nothing was. --uninstall goes by the oldest run that placed a name, so it puts back what was there before the
# kit, not a kit's own earlier copy; each path it has finished goes into $KEEPBASE/UNINSTALLED, so running it again
# never removes a file it put back. A removal macOS refuses (System Integrity Protection) stops it with an error.
PLACED=""
new_keep() {
  keep=$KEEPBASE/replaced-$(date +%Y%m%d-%H%M%S)
  mkdir -p "$KEEPBASE" && mkdir "$keep" || fail "cannot create $keep (another run in the same second? run it again)"
}
place() {  # place SRC DEST: move what DEST holds into $keep, then copy SRC to DEST; any failure undoes the whole run
  local n; n=$(basename "$2")
  if [ -e "$2" ] || [ -L "$2" ]; then mv "$2" "$keep/$n" || undo_place "could not move the old $n aside"
  else echo "$n" >> "$keep/ABSENT" || undo_place "could not record $n"; fi
  PLACED="$PLACED$2
"
  cp -R "$1" "$2" || undo_place "copy $n"
}
placed_ok() { rm -f "$KEEPBASE/UNINSTALLED"; }   # every path is the kit's again
undo_place() {
  local d n left=""
  echo "   $1: putting back what this run replaced" >&2
  while IFS= read -r d; do
    [ -n "$d" ] || continue; n=$(basename "$d")
    rm -rf "$d"
    if [ -e "$keep/$n" ] || [ -L "$keep/$n" ]; then mv "$keep/$n" "$d" || left="$left $d"
    elif [ -e "$d" ] || [ -L "$d" ]; then left="$left $d"; fi
  done < <(printf '%s' "$PLACED" | tail -r)
  [ -z "$left" ] || fail "$1. Could not put back:$left (what was there is in $keep)"
  rm -rf "$keep"; fail "$1. Everything this run replaced is back; nothing changed"
}
replaced_runs() {   # every run folder, oldest first; OLDKEEP names folders an earlier version of the kit kept elsewhere
  local d
  for d in "$KEEPBASE"/replaced-* ${OLDKEEP:-}; do [ -d "$d" ] && echo "${d##*replaced-} $d"; done | sort | cut -d' ' -f2-
}
unplace() {  # unplace PATH...: remove each path the kit placed and put back what was there before the kit
  local p n d runs bad=""
  runs=$(replaced_runs)
  [ -n "$runs" ] || { echo "   no install by this kit is recorded in $KEEPBASE; nothing removed"; return 0; }
  mkdir -p "$KEEPBASE" || fail "cannot write $KEEPBASE; nothing removed"
  for p in "$@"; do
    grep -qxF "$p" "$KEEPBASE/UNINSTALLED" 2>/dev/null && continue
    n=$(basename "$p")
    rm -rf "$p" 2>/dev/null
    if [ -e "$p" ] || [ -L "$p" ]; then bad="$bad $p"; continue; fi
    for d in $runs; do
      if [ -e "$d/$n" ] || [ -L "$d/$n" ]; then mv "$d/$n" "$p" || bad="$bad $p"; break; fi
      grep -qxF "$n" "$d/ABSENT" 2>/dev/null && break
    done
    case " $bad " in *" $p "*) continue;; esac
    # finished: the newer runs hold only the kit's own earlier copies of this name
    for d in $runs; do
      rm -rf "$d/$n"
      [ -f "$d/ABSENT" ] && { grep -vxF "$n" "$d/ABSENT" > "$d/ABSENT.tmp"; mv "$d/ABSENT.tmp" "$d/ABSENT"; }
    done
    echo "$p" >> "$KEEPBASE/UNINSTALLED" || bad="$bad $p"
  done
  if [ -n "$bad" ]; then
    echo "   STOP: could not remove or put back:$bad" >&2
    echo "   With System Integrity Protection's filesystem protection on, macOS refuses these changes. What the kit" >&2
    echo "   replaced is still kept in $KEEPBASE; run --uninstall again once that is solved." >&2
    exit 1
  fi
  for d in $runs; do rm -f "$d/ABSENT"; rmdir "$d" 2>/dev/null || echo "   NOTE: $d still holds files; left in place"; done
}
# <<< placement
if [ "$UNINSTALL" = 1 ]; then
  [ "$(id -u)" = 0 ] || fail "run with sudo"
  # the kexts, and what --driver placed as the manifest lists it: only names directly inside the two folders
  manifest_paths() {
    local f
    { for k in $KEXTS; do echo "$LE/$k.kext"; done; cat "$MANIFEST" "$OLDMANIFEST" 2>/dev/null || :; } | while IFS= read -r f; do
      case $f in "$LE"/*/*|"$GB"/*/*|*..*) ;; "$LE"/?*|"$GB"/?*) echo "$f";; esac
    done | awk '!seen[$0]++'
  }
  unplace $(manifest_paths)
  rm -f "$MANIFEST" "$OLDMANIFEST"
  kmutil install --update-all >/dev/null 2>&1 || echo "   NOTE: run 'sudo kmutil install --update-all' and restart"
  echo "LEGACYRM_REMOVED (restart to finish)"; exit 0
fi
[ -n "$SET" ] && [ -f "$SET/SHA256SUMS" ] || fail "give the folder legacyrm_build.sh made (it holds SHA256SUMS)"
# The set is checked and then installed as root, and what is installed is kernel code. Read from a folder a user can
# write, a file could be swapped between the check and the copy. A root run works on its own private copy.
SETP=""
if [ "$(id -u)" = 0 ]; then
  SETP=$(mktemp -d /var/tmp/nullmoth-kitset.XXXXXX) || fail "no private folder for the set"
  trap 'rm -rf ${SETP:+"$SETP"}' EXIT
  ditto "$SET" "$SETP/set" || fail "could not copy the set to a private folder"
  SET="$SETP/set"
fi
MAJ=$(sw_vers -productVersion | cut -d. -f1)
# --driver and --nvk place a kernel extension and the code every Metal app loads, as root, from paths the caller gives,
# so neither is taken unchecked. Both are copied into this run's root-only private folder first and checked there, so
# nothing can be swapped between the check and the copy. The driver package must match its own SHA256SUMS, list every
# file it holds and hold no link that leaves it (as package/install.sh checks it); the legacy NVK must match NVK_SHA256.
# NVK_SHA256 is empty until a reviewed legacy NVK build ships: until then a kit refuses --nvk, and --driver with it.
NVK_SHA256=""
if [ -n "$DRV$NVK" ]; then
  [ -n "$DRV" ] && [ -n "$NVK" ] || fail "--driver and --nvk go together"
  [ -n "$SETP" ] || fail "--driver and --nvk need sudo"
  [ -n "$NVK_SHA256" ] || fail "--nvk: this kit pins no legacy NVK build, so it installs none; nothing changed"
  [ -f "$NVK" ] || fail "--nvk: no such file"
  ditto "$NVK" "$SETP/nvk.dylib" || fail "--nvk: could not copy it to a private folder"
  [ "$(shasum -a 256 "$SETP/nvk.dylib" | cut -d' ' -f1)" = "$NVK_SHA256" ] || fail "--nvk is not the pinned legacy NVK build; nothing changed"
  NVK=$SETP/nvk.dylib
  [ -f "$DRV/SHA256SUMS" ] || fail "--driver: $DRV has no SHA256SUMS"
  ditto "$DRV" "$SETP/drv" && chown -R root:wheel "$SETP/drv" && chmod -R go-w "$SETP/drv" || fail "--driver: could not copy it to a private folder"
  DRV=$SETP/drv
  # shasum follows links: a link to an identical file outside the copy passes the check and can still change later
  while IFS= read -r -d '' link; do
    case "$(readlink "$link")" in /*|..|../*|*/..|*/../*) fail "--driver holds a link that leaves the package: ${link#"$DRV/"}";; esac
  done < <(find "$DRV" -type l -print0)
  # --strict: without it shasum skips a malformed line and still reports success
  (cd "$DRV" && shasum -a 256 --strict -c SHA256SUMS --quiet) || fail "--driver does not match its SHA256SUMS; nothing changed"
  # shasum -c reads only the files the list names; a file it leaves out would still be copied
  [ -z "$(cd "$DRV" && find . -name $'*\n*' -print -quit)" ] || fail "--driver holds a path with a newline"
  listed=$(sed -E 's/^[0-9a-f]{64} [ *](\.\/)?//' "$DRV/SHA256SUMS" | LC_ALL=C sort -u)
  present=$(cd "$DRV" && find . -type f ! -path ./SHA256SUMS | sed 's|^\./||' | LC_ALL=C sort)
  [ -z "$(LC_ALL=C comm -13 <(printf '%s\n' "$listed") <(printf '%s\n' "$present"))" ] \
    || fail "--driver holds files its SHA256SUMS does not list; nothing changed"
  [ -d "$DRV/Library/NullMoth/kexts/$MAJ/NVAccel.kext" ] || fail "the driver package has no NVAccel for macOS $MAJ"
  # NVIDIAShared.bundle is in older packages only (install.sh stopped shipping it): placed when there, not required
  for b in NVMTLDriver.bundle nvmtl; do [ -e "$DRV/Library/GPUBundles/$b" ] || fail "the driver package has no $b"; done
fi

step "1. this Mac"
case $(sw_vers -productVersion) in 26.*) ;; *) fail "macOS 26 only";; esac
found=""
# ioreg does not print a device's properties in a fixed order (vendor-id can come before device-id), so each "+-o"
# block is judged when the next one starts, or at the end of the output.
for id in $(ioreg -r -c IOPCIDevice -l | awk -F'<|>' 'function out() {if (v == "de100000" && d != "") print d; d = ""; v = ""} /\+-o / {out()} /"device-id" = </ {d = $2} /"vendor-id" = </ {v = $2} END {out()}'); do
  dev=$(( 0x${id:2:2}${id:0:2} ))
  if [ $dev -ge $((0x1340)) ] && [ $dev -lt $((0x1d80)) ]; then found=$(printf "10de:%04x" $dev); break; fi
done
BOOTARGS=" $(nvram boot-args 2>/dev/null | cut -f2-) "
if [ -z "$found" ]; then
  # WhateverGreen's -wegnoegpu takes every external GPU out of the registry, so the card is there but cannot be seen
  case $BOOTARGS in *" -wegnoegpu "*) fail "no NVIDIA Maxwell or Pascal card visible: the boot-arg -wegnoegpu hides it. Remove it on a test system first";; esac
  fail "no NVIDIA Maxwell or Pascal card found"
fi
echo "   $found"
case $BOOTARGS in *" nvda_drv_vrl=1 "*) ;; *) echo "   NOTE: add nvda_drv_vrl=1 to boot-args in the OpenCore config, or NVIDIA's driver marks the card Unsupported";; esac

step "2. the set"
( cd "$SET" && shasum -a 256 -c SHA256SUMS >/dev/null 2>&1 ) || fail "a file differs from SHA256SUMS; rebuild the set"
for k in $KEXTS; do codesign -v "$SET/Extensions/$k.kext" >/dev/null 2>&1 || fail "$k.kext signature"; done

step "3. NVIDIA's OS lock"
STAGE=$(mktemp -d "${TMPDIR:-/tmp}/legacyrm-stage.XXXXXX") || fail "mktemp"
trap 'rm -rf "$STAGE" ${SETP:+"$SETP"}' EXIT
cp -R "$SET/Extensions/"*.kext "$STAGE/" || fail "staging copy"
BUILD=$(sw_vers -buildVersion)
/usr/libexec/PlistBuddy -c "Set :IOKitPersonalities:NVDAStartup:NVDARequiredOS $BUILD" "$STAGE/NVDAStartupWeb.kext/Contents/Info.plist" \
  || fail "NVDARequiredOS not found where expected"
# NVDAStartupWeb's probe brings the card up. The bridge's NVRMLegacyRom has to hand over the VBIOS a laptop keeps in its
# own firmware before that. Both are probed in one round, highest score first.
if ROM=$(/usr/libexec/PlistBuddy -c "Print :IOKitPersonalities:NVRMLegacyRom:IOProbeScore" "$STAGE/NVRMLegacy.kext/Contents/Info.plist" 2>/dev/null); then
  NVS=$(/usr/libexec/PlistBuddy -c "Print :IOKitPersonalities:NVDAStartup:IOProbeScore" "$STAGE/NVDAStartupWeb.kext/Contents/Info.plist" 2>/dev/null)
  [ "$ROM" -gt "${NVS:-999999999}" ] 2>/dev/null || fail "the bridge would hand over the VBIOS after NVDAStartupWeb needs it"
fi
codesign -s - -f "$STAGE/NVDAStartupWeb.kext" >/dev/null 2>&1 || fail "re-sign NVDAStartupWeb"
echo "   NVDARequiredOS = $BUILD"

step "4. kext test-link against this system"
args=""; for k in $KEXTS; do args="$args -p $STAGE/$k.kext"; done
for k in NVDAStartupWeb NVDAResmanWeb; do
  out=$(kmutil print-diagnostics -p "$STAGE/$k.kext" $args 2>&1)
  echo "$out" | grep -q "Dependencies: OK" || { echo "$out" | tail -5 >&2; fail "$k.kext does not resolve on this system"; }
done
echo "   dependencies resolve"
# >>> testlink
# The real link. print-diagnostics only resolves bundle dependencies: a kext that names a symbol the kernel does not
# export to kexts, or that has no kmod_info, passes it and is then refused when the collection is built (both happened:
# 2026-11-10, 2026-12-07). So build a throwaway auxiliary collection from what /Library/Extensions holds now plus this
# set, exactly as package/install.sh does, and require every kext of the set in it. Writes only a /var/tmp folder.
[ "$(id -u)" = 0 ] || fail "the kernel-collection test needs root: run with sudo (--check too)"
TL=$(mktemp -d /var/tmp/nullmoth-testlink.XXXX) && [ -n "$TL" ] && mkdir -p "$TL/repo" || fail "cannot create a test folder"
trap 'rm -rf "$TL" "$STAGE" ${SETP:+"$SETP"}' EXIT   # the staging copy's own cleanup (set above) stays in force
# the same bundle ids already in this Mac's own collections (an OpenCore Legacy Patcher root patch puts Apple's old
# drivers there) win over a copy in /Library/Extensions, so this set would silently not load: say so instead
kmutil inspect -B /System/Library/KernelCollections/BootKernelExtensions.kc -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
  2>/dev/null | awk '{print $1}' > "$TL/system-ids.txt"
for k in $KEXTS; do
  id=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$STAGE/$k.kext/Contents/Info.plist" 2>/dev/null)
  [ -n "$id" ] && grep -qxF "$id" "$TL/system-ids.txt" && { rm -rf "$TL"; fail "this Mac's system volume already carries $id (an OpenCore Legacy Patcher root patch does this); the copy from this set would be ignored. Nothing changed"; }
done
for x in /Library/Extensions/*.kext; do
  [ -d "$x" ] || continue; n=$(basename "$x" .kext)
  case " $KEXTS " in *" $n "*) ;; *) cp -R "$x" "$TL/repo/" || fail "stage installed $n";; esac
done
for k in $KEXTS; do cp -R "$STAGE/$k.kext" "$TL/repo/" || fail "stage $k"; done
chown -R root:wheel "$TL/repo" && chmod -R go-w "$TL/repo" || fail "test kext permissions"
# each kext of the set named explicitly, as step 5's kmutil load does: from a repository alone kmutil leaves out kexts
# with Apple identifiers (measured 2026-12-07, macOS 26.7.1); the repository still supplies their dependencies
TLP=(); for k in $KEXTS; do TLP+=(-p "$TL/repo/$k.kext"); done
kmutil create -n aux --volume-root / --allow-missing-kdk -B /System/Library/KernelCollections/BootKernelExtensions.kc \
  -S /System/Library/KernelCollections/SystemKernelExtensions.kc --repository "$TL/repo" "${TLP[@]}" -A "$TL/aux.kc" -z > "$TL/kmutil.log" 2>&1 \
  || { grep -vE '^No variant' "$TL/kmutil.log" | tail -8 >&2; rm -rf "$TL"; fail "the set does not link into a kernel collection on this macOS; nothing changed"; }
[ -s "$TL/aux.kc" ] || { rm -rf "$TL"; fail "the test kernel collection came out empty; nothing changed"; }
kmutil inspect -a x86_64 -A "$TL/aux.kc" > "$TL/inspect.txt" 2>/dev/null
for k in $KEXTS; do
  id=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$TL/repo/$k.kext/Contents/Info.plist" 2>/dev/null)
  [ -n "$id" ] && grep -qF "$id" "$TL/inspect.txt" || { rm -rf "$TL"; fail "$k.kext (${id:-no id}) is not in the test collection; nothing changed"; }
done
rm -rf "$TL"; trap 'rm -rf "$STAGE" ${SETP:+"$SETP"}' EXIT; echo "   every kext links into a test kernel collection"
# <<< testlink
[ "$CHECK" = 1 ] && { echo "LEGACYRM_CHECK_OK"; exit 0; }

[ "$(id -u)" = 0 ] || fail "run with sudo"
step "5. placing the kexts"
new_keep
{ chown root:wheel "$KEEPBASE" "$keep" && chmod 700 "$KEEPBASE" "$keep"; } || fail "cannot make $KEEPBASE readable by root only"
for k in $KEXTS; do place "$STAGE/$k.kext" "$LE/$k.kext"; done
ACCEL=""; mf=""
if [ -n "$DRV" ]; then
  step "5b. Metal for apps: NVAccel, the plugin, the legacy NVK"
  place "$DRV/Library/NullMoth/kexts/$MAJ/NVAccel.kext" "$LE/NVAccel.kext"; mf="$LE/NVAccel.kext"
  for b in NVMTLDriver.bundle NVIDIAShared.bundle nvmtl nvmtl-allow.txt; do
    [ -e "$DRV/Library/GPUBundles/$b" ] || continue
    # the app list is the user's once it is there: a reinstall must not take their apps off it
    [ "$b" = nvmtl-allow.txt ] && [ -f "$GB/$b" ] && { mf="$mf $GB/$b"; continue; }
    place "$DRV/Library/GPUBundles/$b" "$GB/$b"; mf="$mf $GB/$b"
  done
  ditto "$NVK" "$GB/nvmtl/libvulkan_nouveau.dylib" || undo_place "place the legacy NVK"
  codesign -s - -f "$GB/nvmtl/libvulkan_nouveau.dylib" >/dev/null 2>&1 || undo_place "sign the legacy NVK"
  chown -R root:wheel "$LE/NVAccel.kext" "$GB/NVMTLDriver.bundle" "$GB/nvmtl"
  [ ! -e "$DRV/Library/GPUBundles/NVIDIAShared.bundle" ] || chown -R root:wheel "$GB/NVIDIAShared.bundle"
  chmod -R go-w "$LE/NVAccel.kext" "$GB/nvmtl"
  ACCEL="-p $LE/NVAccel.kext"
  nvram boot-args 2>/dev/null | grep -q "nvaccel=1" || echo "   NOTE: NVAccel stays off until root asks for it on the running card (docs/930MX.md) or boot-args has nvaccel=1"
  case " $(nvram boot-args 2>/dev/null | cut -f2-) " in *" nvrmlchan="[12]" "*) ;; *) echo "   NOTE: without the boot-arg nvrmlchan=1 only root and the window server get GPU channels, so ordinary apps get no Metal. It lets every program on this Mac submit GPU work through a driver not proven to isolate them: test systems only";; esac
fi
placed_ok
for k in $KEXTS; do chown -R root:wheel "$LE/$k.kext"; chmod -R go-w "$LE/$k.kext"; done
# the manifest keeps what earlier installs placed too, so an install without --driver does not forget their files
{ for k in $KEXTS; do echo "$LE/$k.kext"; done; for f in $mf; do echo "$f"; done; cat "$MANIFEST" "$OLDMANIFEST" 2>/dev/null || :; } \
  | awk '!seen[$0]++' > "$MANIFEST.tmp" && mv "$MANIFEST.tmp" "$MANIFEST" && rm -f "$OLDMANIFEST" \
  || echo "   NOTE: could not write $MANIFEST; --uninstall still removes the kexts"
step "6. kernel collection"
kmutil load $(for k in $KEXTS; do echo -p "$LE/$k.kext"; done) $ACCEL \
  || echo "   NOTE: macOS asks to approve the kexts (System Settings > Privacy & Security), then restart."
echo "LEGACYRM_INSTALLED (restart to finish; replaced files kept in $keep)"
