#!/bin/bash
# make_gpu_kits_tarball.sh OUT.tar.gz NVRMLegacy.kext
#
# The older-card kits the 1401 Mac app runs (setup --gpukit, its "Older graphics cards" panel), as one package for
# NullMoth's mirror: package/{amdgcn,kepler,legacyrm,inteligpu}, apple_slice.py and its plans (package/slices: byte
# offsets and SHA-256s into Apple's installers, no Apple file) from this commit, plus the built NVRMLegacy.kext the
# Maxwell / Pascal kit installs as its bridge (package/legacyrm/NVRMLegacy.kext). The kits download Apple's installers
# themselves and check them against their own pins; this package carries scripts and the one NullMoth kext, no Apple
# file. Root-owned, fixed timestamps, gzip without a name, so the same commit makes the same bytes. Prints the values the
# Mac app pins (GKURL, GKSHA, GKSIZE in mac/Resources/nullmoth-setup.sh) and the mirror file to upload with the release.
set -u
[ $# -eq 2 ] || { sed -n 2,10p "$0" >&2; exit 2; }
OUT=$1; BRIDGE=$2
HERE=$(cd "$(dirname "$0")/.." && pwd)
fail() { echo "STOP: $*" >&2; exit 1; }
[ -f "$BRIDGE/Contents/MacOS/NVRMLegacy" ] || fail "$BRIDGE is not a built NVRMLegacy.kext"
nm -gU "$BRIDGE/Contents/MacOS/NVRMLegacy" | grep -q ' _kmod_info$' || fail "$BRIDGE has no _kmod_info (built before 7572d29)"
[ -z "$(git -C "$HERE" status --porcelain -- package/amdgcn package/kepler package/legacyrm package/inteligpu package/apple_slice.py package/macho_names.py package/slices)" ] \
  || fail "the kit folders have uncommitted changes; the package is made from a commit"
W=$(mktemp -d) || fail "mktemp"; trap 'rm -rf "$W" "$W.src.tar" "$W.out.tar"' EXIT
# each stage of what used to be a pipe is checked on its own: a failing git archive or tar left a short package that
# gzip alone called a success
git -C "$HERE" archive --format=tar -o "$W.src.tar" HEAD package/amdgcn package/kepler package/legacyrm package/inteligpu package/apple_slice.py package/macho_names.py package/slices \
  || fail "git archive"
tar -xf "$W.src.tar" -C "$W" || fail "unpack the archive"; rm -f "$W.src.tar"
[ -f "$W/package/macho_names.py" ] && [ -f "$W/package/apple_slice.py" ] || fail "the package lacks macho_names.py or apple_slice.py"
ditto "$BRIDGE" "$W/package/legacyrm/NVRMLegacy.kext" || fail "copy the bridge"
find "$W" -name '__pycache__' -prune -exec rm -rf {} + ; find "$W" -exec touch -h -t 202601010000 {} +
( cd "$W" && find package -print | LC_ALL=C sort > "$W/list" \
  && tar --uid 0 --gid 0 --uname root --gname wheel --no-recursion -cf "$W.out.tar" -T "$W/list" ) || fail "tar"
gzip -n -9 < "$W.out.tar" > "$OUT" || fail "gzip"; rm -f "$W.out.tar"
python3 ~/.nullmoth-guard/aimarks.py --artifact "$OUT" >/dev/null 2>&1 || fail "the identity scan refuses the package (run aimarks.py --artifact $OUT)"
sha=$(shasum -a 256 "$OUT" | awk '{print $1}'); size=$(stat -f %z "$OUT")
echo "GKURL=https://nullmothsystems.com/mirror/$sha"
echo "GKSHA=$sha"
echo "GKSIZE=$size"
