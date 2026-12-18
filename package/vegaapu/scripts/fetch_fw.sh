#!/bin/bash
# fetch_fw.sh - fetch the linux-firmware blobs the Vega APUs (Raven, Raven2, Picasso, Renoir, Green Sardine)
# use, from ONE pinned linux-firmware commit, and refuse anything that does not match BOTH pins:
#   - SHA-256 (column 1 of fw_pins.txt)
#   - git blob id (column 2), i.e. the exact object in the upstream tree at $COMMIT
#
# usage: fetch_fw.sh <out-dir> [chip-prefix ...]      e.g. fetch_fw.sh /tmp/fw renoir
#   With no prefixes it fetches all 62 pinned files.
# Runs at install time on the target Mac (curl, shasum, git are enough; git is only used for hash-object).
# Exit 0 only when every requested file is present and matches. A mismatch deletes the file and exits 1.
#
# Phase 1 of the design uses NONE of these (Apple's HWLibs carries its own Raven/Raven2/Renoir GFX/SDMA/RLC ucode
# and the DCN1 DMCU image). They are fetched for Phase 2 (newer ucode / Green Sardine / Picasso) and Phase 3
# (display: DMCUB) and for the offline comparisons in DESIGN.md.
# Licence of these files: LICENSE.amdgpu in linux-firmware (redistribution permitted, no modification).
set -euo pipefail
COMMIT=f567178d07c4873df35be4c7ae6bf2f3d289e860
BASE="https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/amdgpu"
HERE="$(cd "$(dirname "$0")" && pwd)"
PINS="$HERE/fw_pins.txt"
OUT="${1:?usage: fetch_fw.sh <out-dir> [chip-prefix ...]}"; shift || true
mkdir -p "$OUT"
[ -s "$PINS" ] || { echo "fetch_fw: pin file missing: $PINS" >&2; exit 1; }
command -v git >/dev/null || { echo "fetch_fw: git needed for blob-id check" >&2; exit 1; }

want() {  # want <name>: true if no prefixes given or the name starts with one of them
  [ "$#" -ge 1 ] || return 0
  local n="$1"; shift
  [ ${#PREFIXES[@]} -eq 0 ] && return 0
  for p in "${PREFIXES[@]}"; do case "$n" in "$p"_*|"$p".bin) return 0;; esac; done
  return 1
}
PREFIXES=("$@")

fail=0; n=0; ok=0
while read -r sha blob name; do
  [ -n "${name:-}" ] || continue
  want "$name" || continue
  n=$((n+1)); dst="$OUT/$name"
  if [ ! -f "$dst" ]; then
    got_it=0
    for wait in 0 5 15 30; do                     # back off on HTTP 429 instead of failing on the first refusal
      [ "$wait" -gt 0 ] && sleep "$wait"
      if curl -sS -f -A generic-client -o "$dst.part" "$BASE/$name?id=$COMMIT"; then got_it=1; break; fi
    done
    [ "$got_it" = 1 ] || { echo "fetch_fw: FAILED download $name" >&2; rm -f "$dst.part"; fail=1; continue; }
    mv "$dst.part" "$dst"
  fi
  s=$(shasum -a 256 "$dst" | awk '{print $1}')
  b=$(git hash-object "$dst")
  if [ "$s" != "$sha" ] || [ "$b" != "$blob" ]; then
    echo "fetch_fw: MISMATCH $name sha=$s (want $sha) blob=$b (want $blob) - deleted" >&2
    rm -f "$dst"; fail=1
  else
    ok=$((ok+1)); echo "ok  $name"
  fi
done < "$PINS"
echo "fetch_fw: $ok of $n requested files verified in $OUT"
[ "$n" -gt 0 ] || { echo "fetch_fw: no pinned file matched the prefixes given" >&2; exit 1; }
[ "$fail" = 0 ] && [ "$ok" = "$n" ]
