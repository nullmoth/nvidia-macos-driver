#!/bin/bash
# fetch_fw.sh - fetch the 35 linux-firmware files RDNA2iGPU embeds, from ONE pinned commit, and refuse
# anything that does not match BOTH pins: the git blob id from the upstream tree at that commit
# (fw_blobids.txt) and the SHA-256 (fw_pins.sha256). A mismatching file is deleted and the script fails.
#
# usage: fetch_fw.sh <out-dir> [name-prefix ...]     (no prefix = all 35)
# Source: git.kernel.org linux-firmware, commit below (main, 2026-12-04T17:48:21Z, same commit as the
# Navi 22/24 and Vega APU kits). Licence of the blobs: LICENSE.amdgpu in linux-firmware (redistributable).
set -euo pipefail
COMMIT=f567178d07c4873df35be4c7ae6bf2f3d289e860
BASE="https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/amdgpu"
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:?usage: fetch_fw.sh <out-dir> [prefix ...]}"; shift || true
mkdir -p "$OUT"
names=$(awk '{print $2}' "$HERE/fw_pins.sha256")
if [ $# -gt 0 ]; then
  sel=""; for p in "$@"; do sel="$sel $(printf '%s\n' $names | grep "^$p" || true)"; done
  names=$sel
  [ -n "$(echo $names | tr -d ' ')" ] || { echo "fetch_fw: no pinned file matches: $*" >&2; exit 1; }
fi
fail=0; n=0
for f in $names; do
  want_sha=$(awk -v f="$f" '$2==f{print $1}' "$HERE/fw_pins.sha256")
  want_blob=$(awk -v f="$f" '$2==f{print $1}' "$HERE/fw_blobids.txt")
  [ -n "$want_sha" ] && [ -n "$want_blob" ] || { echo "fetch_fw: $f has no pin" >&2; fail=1; continue; }
  tmp="$OUT/.$f.part"
  code=$(curl -s -o "$tmp" -w '%{http_code}' "$BASE/$f?id=$COMMIT") || code=000
  if [ "$code" != 200 ]; then echo "fetch_fw: $f HTTP $code" >&2; rm -f "$tmp"; fail=1; continue; fi
  got_sha=$(shasum -a 256 "$tmp" | awk '{print $1}')
  got_blob=$(git hash-object "$tmp")
  if [ "$got_sha" != "$want_sha" ] || [ "$got_blob" != "$want_blob" ]; then
    echo "fetch_fw: MISMATCH $f sha256=$got_sha blob=$got_blob - deleted" >&2; rm -f "$tmp"; fail=1; continue
  fi
  mv "$tmp" "$OUT/$f"; n=$((n+1))
done
echo "fetch_fw: $n file(s) verified into $OUT"
exit $fail
