#!/bin/bash
# stage_ai.sh <pkgroot> <Hackintosh-cuda-vX.Y.Z.zip>: put the Local AI package (Hackintosh-cuda by GeekAudio, bundled with
# the author's permission) and its installer step into a package tree. ai_install.sh gets the zip's SHA-256 pinned in,
# so the step refuses any other file. install.sh runs it after the driver (NULLMOTH_AI=0 skips it).
set -euo pipefail
ROOT=${1:?pkgroot}; ZIP=${2:?Hackintosh-cuda zip}
HERE=$(cd "$(dirname "$0")" && pwd)
NAME=$(basename "$ZIP" .zip)
[ "$NAME" = Hackintosh-cuda-v3.3.0 ] || { echo "STOP: ai_install.sh expects Hackintosh-cuda-v3.3.0.zip, got $NAME.zip"; exit 1; }
/usr/bin/unzip -tq "$ZIP" >/dev/null || { echo "STOP: $ZIP is not a readable zip"; exit 1; }
LISTING=$(/usr/bin/unzip -l "$ZIP")
grep -q "$NAME/LICENSE\$" <<<"$LISTING" || { echo "STOP: $ZIP has no LICENSE (credit and licence must ship with it)"; exit 1; }
SHA=$(shasum -a 256 "$ZIP" | cut -d' ' -f1)
mkdir -p "$ROOT/ai"
cp "$ZIP" "$ROOT/ai/$NAME.zip"
sed "s/@AI_ZIP_SHA256@/$SHA/" "$HERE/ai_install.sh" > "$ROOT/ai_install.sh"
chmod 755 "$ROOT/ai_install.sh"; chmod 644 "$ROOT/ai/$NAME.zip"
grep -q "^ZIP_SHA=$SHA$" "$ROOT/ai_install.sh" || { echo "STOP: the SHA-256 pin did not land in ai_install.sh"; exit 1; }
bash "$HERE/sums_refresh.sh" "$ROOT" "ai/$NAME.zip" ai_install.sh
echo "staged Local AI $NAME ${SHA:0:8}"
