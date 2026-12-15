#!/bin/bash
# install-amdgcn.sh SETDIR [--check] [--uninstall]: install the AMD GCN 1-3 set amdgcn_build.sh rebuilt (macOS 15 or 26, built on that Mac).
# EXPERIMENTAL.
#
#     sudo bash install-amdgcn.sh /path/to/amdgcn-set            (the --dest folder of amdgcn_build.sh)
#
# What it does, in order; it stops before changing anything if a step up to 3 fails:
#   1. checks this Mac runs macOS 15 or 26, has an AMD GCN 1-3 card, and has no Polaris card (macOS 26's Polaris driver
#      and the GCN set share class names, so the two cannot run side by side)
#   2. checks every file of the set against its SHA256SUMS and every bundle/kext signature
#   3. test-links the five kexts against this system's kernel collections (kmutil print-diagnostics, then a
#      throwaway test collection built with kmutil create, as the driver installer does; needs sudo)
#   4. copies the bundles to /Library/GPUBundles and the kexts to /Library/Extensions, keeping what it replaced in
#      /Library/GPUBundles/AMDGCN/replaced-<time>
#   5. asks macOS to rebuild the auxiliary kernel collection (kmutil load); macOS then asks for approval and a restart
# The sealed system volume is never written. --check runs steps 1 to 3 only. --uninstall removes exactly the files
# step 4 placed.
# A copy that fails in step 4 puts back everything it replaced. --uninstall also puts back what the first install
# replaced, and stops with an error when macOS refuses a removal.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH
SET=""; CHECK=0; UNINSTALL=0
while [ $# -gt 0 ]; do
  case "$1" in
    --check) CHECK=1;; --uninstall) UNINSTALL=1;;
    -*) echo "usage: install-amdgcn.sh SETDIR [--check] [--uninstall]" >&2; exit 2;;
    *) SET=$1;;
  esac; shift
done
fail() { echo "   STOP: $*" >&2; exit 1; }
step() { echo "== $*"; }
BUNDLES="AMDMTLBronzeDriver AMDRadeonX4000GLDriver AMDRadeonVADriver AMDRadeonVADriver2 AMDShared"
LINKS="AGM AGG"
KEXTS="AMD7000Controller AMD8000Controller AMD9000Controller AMDRadeonX4000 AMDRadeonX4000HWServices"
GBD=/Library/GPUBundles; LE=/Library/Extensions
KEEPBASE=$GBD/AMDGCN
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
  unplace $(for b in $BUNDLES $LINKS; do echo "$GBD/$b.bundle"; done) $(for k in $KEXTS; do echo "$LE/$k.kext"; done)
  kmutil install --update-all >/dev/null 2>&1 || echo "   NOTE: run 'sudo kmutil install --update-all' and restart"
  echo "AMDGCN_REMOVED (restart to finish)"; exit 0
fi
[ -n "$SET" ] && [ -f "$SET/SHA256SUMS" ] || fail "give the folder amdgcn_build.sh made (it holds SHA256SUMS)"
# The set is checked and then installed as root, and what is installed is kernel code. Read from a folder a user can
# write, a file could be swapped between the check and the copy. A root run works on its own private copy.
SETP=""
if [ "$(id -u)" = 0 ]; then
  SETP=$(mktemp -d /var/tmp/nullmoth-kitset.XXXXXX) || fail "no private folder for the set"
  trap 'rm -rf ${SETP:+"$SETP"}' EXIT
  ditto "$SET" "$SETP/set" || fail "could not copy the set to a private folder"
  SET="$SETP/set"
fi

step "1. this Mac"
maj=$(sw_vers -productVersion | cut -d. -f1)
case "$maj" in 15|26) ;; *) fail "this set is for macOS 15 and 26; this Mac runs $(sw_vers -productVersion)";; esac
# AMD (vendor 0x1002) GCN 1-3 device ids the macOS 12 drivers list: Tahiti 6780-679f, Hawaii 67b0-67bf,
# Pitcairn/Cape Verde 6800-683f, Oland/Bonaire 6600-666f, Tonga 6920-693f, Fiji 7300-730f. Polaris 67c0-67ff, 6980-699f.
gcn=""; polaris=""
# ioreg does not print a device's properties in a fixed order (vendor-id can come before device-id), so each "+-o"
# block is judged when the next one starts, or at the end of the output.
for id in $(ioreg -r -c IOPCIDevice -l | awk -F'<|>' 'function out() {if (v == "02100000" && d != "") print d; d = ""; v = ""} /\+-o / {out()} /"device-id" = </ {d = $2} /"vendor-id" = </ {v = $2} END {out()}'); do
  d=$(( 0x${id:2:2}${id:0:2} ))
  if { [ $d -ge $((0x6780)) ] && [ $d -le $((0x67bf)) ]; } || { [ $d -ge $((0x6800)) ] && [ $d -le $((0x683f)) ]; } \
     || { [ $d -ge $((0x6600)) ] && [ $d -le $((0x666f)) ]; } || { [ $d -ge $((0x6920)) ] && [ $d -le $((0x693f)) ]; } \
     || { [ $d -ge $((0x7300)) ] && [ $d -le $((0x730f)) ]; }; then gcn=$(printf '%04x' $d); fi
  if { [ $d -ge $((0x67c0)) ] && [ $d -le $((0x67ff)) ]; } || { [ $d -ge $((0x6980)) ] && [ $d -le $((0x699f)) ]; }; then
    polaris=$(printf '%04x' $d); fi
done
[ -n "$gcn" ] || fail "no AMD GCN 1-3 card found (Radeon HD 7000, R7/R9 200/300, FirePro D/W of those chips); nothing changed"
[ -z "$polaris" ] || fail "a Polaris card (1002:$polaris) is present too; macOS 26's Polaris driver and this set cannot run together"
echo "   GCN card 1002:$gcn"

step "2. the set"
( cd "$SET" && shasum -a 256 -c SHA256SUMS >/dev/null 2>&1 ) || fail "a file differs from SHA256SUMS; rebuild the set"
for b in $BUNDLES; do codesign -v "$SET/GPUBundles/$b.bundle" >/dev/null 2>&1 || fail "$b.bundle signature"; done
for k in $KEXTS; do codesign -v "$SET/Extensions/$k.kext" >/dev/null 2>&1 || fail "$k.kext signature"; done
for l in $LINKS; do [ -L "$SET/GPUBundles/$l.bundle" ] || fail "$l.bundle link missing"; done

step "3. kext test-link against this system"
for k in $KEXTS; do
  out=$(kmutil print-diagnostics -p "$SET/Extensions/$k.kext" 2>&1)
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
trap 'rm -rf "$TL" ${SETP:+"$SETP"}' EXIT
# the same bundle ids already in this Mac's own collections (an OpenCore Legacy Patcher root patch puts Apple's old
# drivers there) win over a copy in /Library/Extensions, so this set would silently not load: say so instead
kmutil inspect -B /System/Library/KernelCollections/BootKernelExtensions.kc -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
  2>/dev/null | awk '{print $1}' > "$TL/system-ids.txt"
for k in $KEXTS; do
  id=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$SET/Extensions/$k.kext/Contents/Info.plist" 2>/dev/null)
  [ -n "$id" ] && grep -qxF "$id" "$TL/system-ids.txt" && { rm -rf "$TL"; fail "this Mac's system volume already carries $id (an OpenCore Legacy Patcher root patch does this); the copy from this set would be ignored. Nothing changed"; }
done
for x in /Library/Extensions/*.kext; do
  [ -d "$x" ] || continue; n=$(basename "$x" .kext)
  case " $KEXTS " in *" $n "*) ;; *) cp -R "$x" "$TL/repo/" || fail "stage installed $n";; esac
done
for k in $KEXTS; do cp -R "$SET/Extensions/$k.kext" "$TL/repo/" || fail "stage $k"; done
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
rm -rf "$TL"; trap 'rm -rf ${SETP:+"$SETP"}' EXIT; echo "   every kext links into a test kernel collection"
# <<< testlink
[ "$CHECK" = 1 ] && { echo "AMDGCN_CHECK_OK"; exit 0; }

[ "$(id -u)" = 0 ] || fail "run with sudo"
step "4. placing the files"
new_keep
for b in $BUNDLES $LINKS; do place "$SET/GPUBundles/$b.bundle" "$GBD/$b.bundle"; done
for k in $KEXTS; do place "$SET/Extensions/$k.kext" "$LE/$k.kext"; done
placed_ok
for b in $BUNDLES; do chown -R root:wheel "$GBD/$b.bundle"; chmod -R go-w "$GBD/$b.bundle"; done
for k in $KEXTS; do chown -R root:wheel "$LE/$k.kext"; chmod -R go-w "$LE/$k.kext"; done
step "5. kernel collection"
kmutil load $(for k in $KEXTS; do echo -p "$LE/$k.kext"; done) \
  || echo "   NOTE: macOS asks to approve the kexts (System Settings > Privacy & Security), then restart."
echo "AMDGCN_INSTALLED (restart to finish; replaced files kept in $keep)"
