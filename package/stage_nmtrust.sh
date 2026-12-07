#!/bin/bash
# stage_nmtrust.sh <pkgroot> <NMTrust.kext built by kexts/NMTrust/build.sh>: put the code-signing exception into a package
# tree. NMTrust.kext goes to Library/NullMoth/kexts, where the 1401 setup takes it into OpenCore (after Lilu); the empty
# allow-list template goes to Library/NullMoth/NMTrustList.plist, which install.sh fills with the hashes of the files it
# installs and builds into the auxiliary kernel collection as NMTrustList.kext.
set -euo pipefail
ROOT=${1:?pkgroot}; KEXT=${2:?NMTrust.kext}
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/.." && pwd)/kexts/NMTrustList/Info.plist.in
[ -f "$KEXT/Contents/MacOS/NMTrust" ] && [ -f "$KEXT/Contents/Info.plist" ] || { echo "STOP: $KEXT is not a built NMTrust.kext"; exit 1; }
lipo -archs "$KEXT/Contents/MacOS/NMTrust" | grep -qx x86_64 || { echo "STOP: NMTrust is not x86_64"; exit 1; }
plutil -lint "$SRC" >/dev/null || { echo "STOP: $SRC is not a valid plist"; exit 1; }
D="$ROOT/Library/NullMoth/kexts/NMTrust.kext"
rm -rf "$D" && mkdir -p "$ROOT/Library/NullMoth/kexts" && ditto "$KEXT" "$D"
cp "$SRC" "$ROOT/Library/NullMoth/NMTrustList.plist"
while IFS= read -r f; do bash "$HERE/sums_refresh.sh" "$ROOT" "$f"; done < <(cd "$ROOT" && find Library/NullMoth/kexts/NMTrust.kext -type f | LC_ALL=C sort)
bash "$HERE/sums_refresh.sh" "$ROOT" Library/NullMoth/NMTrustList.plist
echo "staged NMTrust $(shasum -a 256 "$D/Contents/MacOS/NMTrust" | cut -c1-8) and the allow-list template"
