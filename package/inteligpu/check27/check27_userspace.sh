#!/bin/bash
# check27_userspace.sh SET WORK [GEN]: does a set built by intel_build.sh load on macOS 27's own x86_64 user space?
#
# Run on an Apple silicon Mac with macOS 27 and Rosetta. Golden Gate's x86_64 shared cache for macOS 27.2 (26B123) is
# byte-for-byte the Rosetta x86_64 cache of the same build (their .map files hash the same), so an x86_64 process
# under Rosetta there links against exactly the Metal, IOAccelerator, Foundation and libobjc a Golden Gate PC runs.
# Nothing is installed: the generation's bundles and GPUCompiler 3802 are copied to WORK, every "/Library/GPUBundles/"
# in the copies is rewritten to "/tmp/bdw/GPUBundles/" (same length, relocate.py), /tmp/bdw is a link to WORK, and the
# copies are signed ad hoc again.
# Then selcheck (x86_64): loads Metal, then the Metal driver and its compiler pieces with RTLD_NOW (every symbol bound
# at load), and checks that every selector the driver's __objc_selrefs names is implemented by some loaded class.
# Controls that must fire: a planted selector comes out NOT-IMPLEMENTED; the same library without the relocation (it
# names /Library/GPUBundles, not present here) must fail to load.
# Exit 0 and "CHECK27_USERSPACE_OK <gen>" when everything loads and every selector is implemented.
set -u
SET=${1:?usage: check27_userspace.sh SET WORK [haswell|broadwell|ivybridge]}; W=${2:?work folder}; G=${3:-broadwell}
T=$(cd "$(dirname "$0")" && pwd)
case "$G" in
  broadwell) DRV=AppleIntelBDWGraphics; VA="AppleIntelBDWGraphicsVADriver AppleIntelBDWGraphicsVAME";;
  haswell) DRV=AppleIntelHD5000Graphics; VA="AppleIntelHD5000GraphicsVADriver";;
  ivybridge) DRV=AppleIntelHD4000Graphics; VA="AppleIntelHD4000GraphicsVADriver";;
  *) echo "unknown generation $G" >&2; exit 2;;
esac
[ "$(sw_vers -productVersion | cut -d. -f1)" -ge 27 ] || { echo "STOP: needs macOS 27 (its Rosetta cache is the user space under test)" >&2; exit 1; }
arch -x86_64 /usr/bin/true 2>/dev/null || { echo "STOP: Rosetta is not installed" >&2; exit 1; }
rm -rf "$W/GPUBundles" && mkdir -p "$W/GPUBundles" || exit 1
ln -sfn "$W" /tmp/bdw || exit 1
cp -R "$SET/$G"/GPUBundles/*.bundle "$SET"/common/GPUBundles/IntelLegacyGPUCompiler "$W/GPUBundles/" || exit 1
B=/tmp/bdw/GPUBundles
MACHO=$(find "$W/GPUBundles" -type f -perm +111)
python3 -I "$T/relocate.py" $MACHO | awk '$1 > 0' || exit 1
for f in $MACHO; do codesign -f -s - "$f" 2>/dev/null || { echo "STOP: cannot sign $f" >&2; exit 1; }; done
clang -arch x86_64 -fobjc-arc -framework Foundation -o "$W/selcheck" "$T/selcheck.m" || exit 1
S=$B/AppleIntelGraphicsShared.bundle/Contents/MacOS
LIBS=""
for l in libMTLIGCCompilerPlugin.dylib libMTLIntelCompilerPlugin.dylib libigc.dylib libIGIL-Metal.dylib libISAProfilerDyn.dylib; do
  [ -f "$S/$l" ] && LIBS="$LIBS $S/$l"; done
for l in "$B/${DRV}MTLDriver.bundle/Contents/MacOS/"*.dylib; do [ -f "$l" ] && LIBS="$LIBS $l"; done
LIBS="$LIBS $B/IntelLegacyGPUCompiler/libGPUCompiler.dylib $B/IntelLegacyGPUCompiler/libGPUCompilerImpl.dylib"
LIBS="$LIBS $B/IntelLegacyGPUCompiler/libGPUCompilerImplLazy.dylib $B/IntelLegacyGPUCompiler/libLLVM.dylib"
bad=0
echo "== 1. ${DRV}MTLDriver and its compiler pieces (x86_64 under Rosetta, macOS $(sw_vers -productVersion) $(sw_vers -buildVersion))"
out=$(arch -x86_64 "$W/selcheck" "$B/${DRV}MTLDriver.bundle/Contents/MacOS/${DRV}MTLDriver" $LIBS 2>&1); rc=$?
printf '%s\n' "$out" | grep -E 'LOAD-|NOT-IMPL|SELCHECK'
printf '%s\n' "$out" | grep -q 'planted control' || { echo "CONTROL DID NOT FIRE: the planted selector was not reported"; bad=1; }
[ $rc = 0 ] || bad=1
echo "== 2. OpenGL and video drivers"
for d in ${DRV}GLDriver $VA; do
  out=$(arch -x86_64 "$W/selcheck" "$B/$d.bundle/Contents/MacOS/$d" 2>&1); rc=$?
  printf '%s\n' "$out" | grep -E 'LOAD-FAIL|NOT-IMPL|SELCHECK' | grep -v 'planted control'
  echo "   $d rc=$rc"; [ $rc = 0 ] || bad=1
done
echo "== 3. control: libIGIL-Metal as the set holds it (names /Library/GPUBundles, absent here) must not load"
out=$(arch -x86_64 "$W/selcheck" "$SET/$G/GPUBundles/AppleIntelGraphicsShared.bundle/Contents/MacOS/libIGIL-Metal.dylib" 2>&1); rc=$?
printf '%s\n' "$out" | grep -E 'LOAD-FAIL' | cut -c1-240
[ $rc != 0 ] && printf '%s\n' "$out" | grep -q 'LOAD-FAIL' || { echo "CONTROL DID NOT FIRE: an unrelocated copy loaded"; bad=1; }
[ $bad = 0 ] && echo "CHECK27_USERSPACE_OK $G" || { echo "CHECK27_USERSPACE_FAILED $G"; exit 1; }
