#!/usr/bin/env python3
"""#630: which NVDEC classes the AV1 and VP9 decoders accept (vendor/nvenc/src/nvdec_class.h, host build), and that the
Blackwell path is opt-in and reads planes in Blackwell's layout. What only a card can prove is listed at the end."""
import pathlib, subprocess, tempfile, sys
root = pathlib.Path(__file__).resolve().parents[1]; V = root / 'vendor/nvenc'
F = []
def arm(n, ok):
    print(("ok   " if ok else "FAIL ") + n)
    if not ok: F.append(n)
t = r'''
#include <assert.h>
#include <stdio.h>
#include "nvdec_class.h"
int main(void) {
    assert(nvdec_class_av1(0xc7b0, 0) && nvdec_class_av1(0xc9b0, 0));          // GA10x and Ada: always
    assert(!nvdec_class_av1(0xc4b0, 0) && !nvdec_class_av1(0xc4b0, 1));        // Turing: never
    assert(!nvdec_class_av1(0xc6b0, 1));                                       // GA100: never
    assert(!nvdec_class_av1(0xcfb0, 0));                                       // Blackwell: not by default
    assert(nvdec_class_av1(0xcfb0, 1));                                        // Blackwell: with the opt-in
    assert(!nvdec_class_av1(0, 1));                                            // no class (RM answered 0): none
    assert(nvdec_class_blackwell(0xcfb0) && !nvdec_class_blackwell(0xc9b0));
    puts("class gate ok"); return 0;
}'''
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d/'t.c').write_text(t)
    subprocess.run(['clang','-std=c11','-Wall','-Werror',f'-I{V}/src',str(d/'t.c'),'-o',str(d/'t')],check=True)
    o = subprocess.run([str(d/'t')],capture_output=True,text=True)
    arm("class gate: GA10x and Ada yes; Turing and GA100 never; Blackwell only with the opt-in; class 0 never", o.returncode==0 and 'class gate ok' in o.stdout)
av1=(V/'src/av1dec.c').read_text(); vp9=(V/'src/vp9dec.c').read_text(); reg=(V/'vt/nvencvt_dec.c').read_text()
arm("AV1 open uses the shared gate and the env opt-in", 'nvdec_class_av1(cls, nvdec_blackwell_optin(getenv("NVENCVT_BLACKWELL_AV1DEC")))' in av1 and 'cls != 0xc7b0 && cls != 0xc9b0' not in av1)
arm("AV1 and VP9 read Blackwell planes with gob_untile_plane, the older classes keep nvenc_in_untile_plane",
    all(s.count('gob_untile_plane(d->gobY') == 1 and s.count('nvenc_in_untile_plane(y') == 1 for s in (av1, vp9)))
arm("the gob layout comes from the class and the element size (1 or 2 bytes luma, twice that for chroma)",
    all('gob_layout_for(cls, (unsigned)d->bps)' in s and 'gob_layout_for(cls, 2u * (unsigned)d->bps)' in s for s in (av1, vp9)))
arm("registration: Blackwell stays H.264-only unless NVENCVT_BLACKWELL_AV1DEC is set, and then adds AV1 and VP9 only",
    'const bool h264Only = gNvencvtGpu == 4;' in reg and '(!h264Only || blackwellAv1) && !getenv("NVENCVT_NO_VP9DEC")' in reg
    and 'nvdec_class_av1(nvcls, blackwellAv1)' in reg)
arm("NEG: HEVC, MPEG and the other codecs are still gated by h264Only", reg.count('!h264Only') >= 3)
print("""NOT PROVEN offline (needs an RTX 50 card): (1) that class 0xcfb0 accepts the c9b0 method offsets the AV1 and VP9 setups
write (no public header lists 0xcfb0 methods; vendor/nvenc/vt/nvencvt_dec.c:977); (2) that the picture-setup structs of
nvdec_drv.h match the Blackwell firmware for AV1 and VP9; (3) that Blackwell's decoded planes are the Blackwell8/16 GOB
layouts blocklinear.c models (modelled from Mesa NIL, tested only against the model); (4) that the film-grain, filter and
intra buffers the Ada setup sizes are large enough for Blackwell.""")
print("FAILED" if F else "all ok"); sys.exit(1 if F else 0)
