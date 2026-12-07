#!/bin/bash
# build_rdna3.sh --dest DIR [--work DIR]
#
# Builds the RDNA 3 (Radeon RX 7000 / Pro W7000) kext: the RX4Darwin driver (github.com/RX4Darwin/AMDRadeonRDNA4.kext,
# BSD-3, by its author) at the commit 1401 pins, with rdna3-port.patch applied (a per-generation build, `make GEN=3`;
# RDNA 4 builds as before). Its build fetches MacKernelSDK and Lilu (submodules), the parts of Linux it reads, and the
# pinned linux-firmware AMD blobs. See docs/RDNA3.md for what the port covers and the bring-up order on a card.
#
# The kext does nothing on a card unless the Mac starts with rdna3-bringup=<stage>; its defaults are read-only.
# Needs Xcode or its Command Line Tools, git, python3, and the network.
# Exit 0 and "RDNA3_OK <kext>" when built. Any other outcome exits 1 after printing why.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin; export PATH
HERE=$(cd "$(dirname "$0")" && pwd)
UPSTREAM=https://github.com/RX4Darwin/AMDRadeonRDNA4.kext
PIN=46310422da175493ecb1198cc0410781b78334eb
DEST=""; WORK=""
while [ $# -gt 0 ]; do
  case "$1" in
    --dest) shift; DEST=${1:-};; --work) shift; WORK=${1:-};;
    *) echo "usage: build_rdna3.sh --dest DIR [--work DIR]" >&2; exit 2;;
  esac; shift
done
[ -n "$DEST" ] || { echo "usage: build_rdna3.sh --dest DIR [--work DIR]" >&2; exit 2; }
fail() { echo "   STOP: $*" >&2; exit 1; }
step() { echo "== $*"; }
[ -n "$WORK" ] || WORK=$(dirname "$DEST")/rdna3-work.$$
mkdir -p "$WORK" "$DEST" || fail "cannot create $WORK or $DEST"
S=$WORK/rx4d
step "fetching RX4Darwin at $PIN"
[ -d "$S/.git" ] || git clone -q "$UPSTREAM" "$S" || fail "clone"
git -C "$S" checkout -q "$PIN" || fail "checkout $PIN"
[ "$(git -C "$S" rev-parse HEAD)" = "$PIN" ] || fail "not at the pinned commit"
step "applying the RDNA 3 port"
git -C "$S" apply --check "$HERE/rdna3-port.patch" || fail "the patch does not apply to $PIN"
git -C "$S" apply "$HERE/rdna3-port.patch" || fail "patch"
step "build dependencies (MacKernelSDK, Lilu, Linux headers, linux-firmware)"
git -C "$S" submodule update --init --depth 1 lib/MacKernelSDK lib/Lilu >/dev/null 2>&1 || fail "submodules"
( cd "$S" && bash tools/build/fetch-linux.sh >/dev/null 2>&1 ) || fail "fetch-linux.sh"
( cd "$S" && bash tools/build/fetch-firmware.sh >/dev/null 2>&1 ) || fail "fetch-firmware.sh"
step "building (GEN=3, RELEASE)"
( cd "$S" && make kext GEN=3 > "$WORK/make.log" 2>&1 ) || { tail -20 "$WORK/make.log" >&2; fail "make kext GEN=3"; }
K=$(ls -d "$S"/Build/*-RDNA3/*.kext 2>/dev/null | head -1)
[ -n "$K" ] && [ -s "$K/Contents/MacOS/AMDRadeonRDNA4" ] || fail "no kext was built"
nm -u "$K/Contents/MacOS/AMDRadeonRDNA4" | grep -q '___chkstk_darwin' && fail "the kext imports ___chkstk_darwin (the kernel has none)"
rm -rf "$DEST/${K##*/}" && cp -R "$K" "$DEST/" || fail "copy"
echo "RDNA3_OK $DEST/${K##*/}"
