#!/bin/bash
# fetch_fw.sh - fetch the linux-firmware blobs Navi 22 (navy_flounder) and Navi 24 (beige_goby)
# need, from ONE pinned linux-firmware commit, and refuse anything whose SHA-256 is not the pinned one.
#
# usage: fetch_fw.sh <out-dir>
# Runs at install time on the target Mac (needs curl + shasum, both in macOS).
# Exit 0 only when every pinned file is present and matches. Any mismatch deletes the file and exits 1.
#
# The pins in fw_pins.sha256 were computed from the files served for commit $COMMIT below.
# Licence of these files: see LICENSE.amdgpu in linux-firmware (redistribution permitted, no modification).
set -euo pipefail
COMMIT=f567178d07c4873df35be4c7ae6bf2f3d289e860   # linux-firmware main, committed 2026-12-04T17:48:21Z
BASE="https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$COMMIT/amdgpu"
HERE="$(cd "$(dirname "$0")" && pwd)"
PINS="$HERE/fw_pins.sha256"
OUT="${1:?usage: fetch_fw.sh <out-dir>}"
mkdir -p "$OUT"
[ -s "$PINS" ] || { echo "fetch_fw: pin file missing: $PINS" >&2; exit 1; }

fail=0
while read -r sha name; do
  [ -n "$name" ] || continue
  dst="$OUT/$name"
  if [ ! -f "$dst" ]; then
    # NullMoth's mirror keeps each pinned file under its SHA-256; GitLab, which rate-limits bursts (HTTP 429),
    # is the fallback, retried with back-off
    ok=0
    if curl -sS -f -L --connect-timeout 15 --max-time 120 -o "$dst.part" "https://nullmothsystems.com/mirror/$sha" 2>/dev/null \
      && [ "$(shasum -a 256 "$dst.part" | awk '{print $1}')" = "$sha" ]; then ok=1; else rm -f "$dst.part"; fi
    [ "$ok" = 1 ] || for wait in 0 5 15 30; do
      [ "$wait" -gt 0 ] && sleep "$wait"
      if curl -sS -f -L -A generic-client -o "$dst.part" "$BASE/$name"; then ok=1; break; fi
    done
    [ "$ok" = 1 ] || { echo "fetch_fw: FAILED download $name" >&2; rm -f "$dst.part"; fail=1; continue; }
    mv "$dst.part" "$dst"
  fi
  got=$(shasum -a 256 "$dst" | awk '{print $1}')
  if [ "$got" != "$sha" ]; then
    echo "fetch_fw: SHA-256 MISMATCH $name want $sha got $got - deleted" >&2
    rm -f "$dst"; fail=1
  else
    echo "ok  $name"
  fi
done < "$PINS"

n=$(grep -c . "$PINS")
have=$(cd "$OUT" && shasum -a 256 -c "$PINS" 2>/dev/null | grep -c ': OK$' || true)
echo "fetch_fw: $have of $n pinned files verified in $OUT"
[ "$fail" = 0 ] && [ "$have" = "$n" ]
