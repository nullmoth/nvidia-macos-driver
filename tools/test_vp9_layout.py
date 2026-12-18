#!/usr/bin/env python3
"""#630: the VP9 edge padding and surface copy follow the plane's layout (Blackwell's as well as Turing's).

Review finding (docs/batch-review-1202.md, item 15): extend_plane / copy_plane addressed the CPU-mapped surfaces with
nvenc_in_offset (Turing's byte mapping) while only vp9dec_read_nv12 knew about Blackwell. On a 1080p stream the padding of
every frame whose size is not a multiple of 64 was written at Turing offsets into a Blackwell surface: it landed on valid
pixels, and the next inter frame referenced a corrupted picture. Frame 0 looks fine, so this compares frames 0 to 3.

The functions are cut out of vendor/nvenc/src/vp9dec.c and run against blocklinear.c on a host (macOS: blocklinear.c uses
dispatch). The control is the pre-fix extend_plane / copy_plane, kept below as text: on a Blackwell plane they must be wrong,
or the test would pass for any code. Needs clang on macOS; blocklinear.c is x86-only (SSE), so it is built -arch x86_64 and runs under Rosetta on an arm64 host.

usage: test_vp9_layout.py [repo root]"""
import pathlib, platform, shutil, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
V = root / 'vendor/nvenc'
F = []


def arm(name, ok, detail=''):
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    if not ok:
        F.append(name)


src = (V / 'src/vp9dec.c').read_text()


def cut(a, b):
    i = src.index(a)
    return src[i:src.index(b, i)]


run_of = cut('static size_t run_of(int layout)', 'int vp9dec_migrate')            # run_of + copy_plane
extend = cut('static void extend_plane(', 'static void extend_edges(')
arm('the three helpers are in vp9dec.c', 'copy_plane(' in run_of and 'extend_plane(' in extend)
arm('no helper addresses a plane with the Turing mapping any more', 'nvenc_in_offset' not in run_of + extend)
arm('every caller passes the plane layout',
    'to->gobY);' in src and 'to->gobC);' in src and 'extend_plane(d->luma[surf].cpu, d->gobY,' in src
    and 'extend_plane(d->chroma[surf].cpu, d->gobC,' in src)
arm('the I420 readers sample through gob_offset',
    'nvenc_in_offset' not in (V / 'src/vp9dec.c').read_text() and 'nvenc_in_offset' not in (V / 'src/av1dec.c').read_text())

OLD = r'''
static void old_copy_plane(uint8_t *dst, size_t dpitch, const uint8_t *src, size_t spitch, size_t bytes, size_t rows)
{
    for (size_t y = 0; y < rows; y++) for (size_t x = 0; x < bytes; x += 16) memcpy(dst + nvenc_in_offset(x, y, dpitch), src + nvenc_in_offset(x, y, spitch), 16);
}
static void old_extend_plane(uint8_t *p, size_t pitch, unsigned w, unsigned h, unsigned aw, unsigned ah, unsigned g)
{
    if (aw > w)
        for (unsigned y = 0; y < h; y++) {
            const uint8_t *src = p + nvenc_in_offset((size_t)(w - 1) * g, y, pitch);
            for (size_t x = (size_t)w * g; x < (size_t)aw * g; x++) p[nvenc_in_offset(x, y, pitch)] = src[x % g];
        }
    for (unsigned y = h; y < ah; y++)
        for (size_t x = 0; x < (size_t)aw * g; x += 16) memcpy(p + nvenc_in_offset(x, y, pitch), p + nvenc_in_offset(x, h - 1, pitch), 16);
}
'''

MAIN = r'''
static unsigned pix(unsigned x, unsigned y, unsigned f) { unsigned v = x * 2654435761u ^ y * 40503u ^ f * 97u; return (v >> 7) & 0xff; }

/* One plane of w x h samples of g bytes, aligned to aw x ah, pitch bytes per row, in `layout`. Returns mismatches against the
   expected picture: every valid sample unchanged, every padded sample the replicated edge. */
static long check(const uint8_t *p, int layout, size_t pitch, unsigned w, unsigned h, unsigned aw, unsigned ah, unsigned g, unsigned f, long *valid_bad)
{
    long bad = 0; *valid_bad = 0;
    for (unsigned y = 0; y < ah; y++) for (size_t x = 0; x < (size_t)aw * g; x++) {
        unsigned sy = y < h ? y : h - 1;
        size_t sx = x < (size_t)w * g ? x : (size_t)(w - 1) * g + x % g;
        unsigned want = pix((unsigned)sx, sy, f);
        if (p[gob_offset(layout, x, y, pitch)] != want) { bad++; if (y < h && x < (size_t)w * g) (*valid_bad)++; }
    }
    return bad;
}

static void fill(uint8_t *p, int layout, size_t pitch, unsigned w, unsigned h, unsigned ah, unsigned aw, unsigned g, unsigned f)
{
    for (unsigned y = 0; y < ah; y++) for (size_t x = 0; x < (size_t)aw * g; x++)
        p[gob_offset(layout, x, y, pitch)] = (y < h && x < (size_t)w * g) ? (uint8_t)pix((unsigned)x, y, f) : 0xEE;   /* padding holds junk */
}

int main(void) {
    struct { const char *name; int layout; unsigned w, h, g; } cases[] = {
        { "luma 8-bit, Blackwell8, 1000x1080", GOB_BLACKWELL8, 1000, 1080, 1 },
        { "chroma 8-bit, Blackwell16, 500x540 pairs", GOB_BLACKWELL16, 500, 540, 2 },
        { "luma 8-bit, Turing, 1000x1080", GOB_TURING, 1000, 1080, 1 },
    };
    for (unsigned c = 0; c < 3; c++) {
        const unsigned w = cases[c].w, h = cases[c].h, g = cases[c].g;
        const unsigned aw = (w + 63) & ~63u, ah = (h + 63) & ~63u;
        const size_t pitch = (size_t)aw * g, size = pitch * ((ah + 15) & ~15u);
        uint8_t *buf = malloc(size);
        for (unsigned f = 0; f < 4; f++) {          /* frame 0 alone hides the bug: compare 0..3 */
            long vbad_new, vbad_old;
            memset(buf, 0, size); fill(buf, cases[c].layout, pitch, w, h, ah, aw, g, f);
            extend_plane(buf, cases[c].layout, pitch, w, h, aw, ah, g);
            long bad_new = check(buf, cases[c].layout, pitch, w, h, aw, ah, g, f, &vbad_new);
            memset(buf, 0, size); fill(buf, cases[c].layout, pitch, w, h, ah, aw, g, f);
            old_extend_plane(buf, pitch, w, h, aw, ah, g);
            long bad_old = check(buf, cases[c].layout, pitch, w, h, aw, ah, g, f, &vbad_old);
            printf("extend %d %u %u %ld %ld %ld %ld\n", (int)c, f, g, bad_new, vbad_new, bad_old, vbad_old);
        }
        /* copy between two sessions of different pitch (vp9dec_migrate) */
        const size_t dpitch = pitch * 2, dsize = dpitch * ((ah + 15) & ~15u);
        uint8_t *dst = calloc(1, dsize), *src2 = malloc(size), *dst_old = calloc(1, dsize);
        fill(src2, cases[c].layout, pitch, w, h, ah, aw, g, 5);
        copy_plane(dst, dpitch, src2, pitch, (size_t)aw * g, ah, cases[c].layout);
        old_copy_plane(dst_old, dpitch, src2, pitch, (size_t)aw * g, ah);
        long cbad = 0, cbad_old = 0;
        for (unsigned y = 0; y < ah; y++) for (size_t x = 0; x < (size_t)aw * g; x++) {
            uint8_t want = src2[gob_offset(cases[c].layout, x, y, pitch)];
            cbad += dst[gob_offset(cases[c].layout, x, y, dpitch)] != want;
            cbad_old += dst_old[gob_offset(cases[c].layout, x, y, dpitch)] != want;
        }
        printf("copy %d %ld %ld\n", (int)c, cbad, cbad_old);
        free(buf); free(dst); free(src2); free(dst_old);
    }
    return 0;
}
'''

prog = ('#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include <stdint.h>\n#include "blocklinear.h"\n'
        + run_of + extend + OLD + MAIN)
if shutil.which('clang') and platform.system() == 'Darwin':
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        (d / 't.c').write_text(prog)
        r = subprocess.run(['clang', '-std=gnu11', '-O1', '-arch', 'x86_64', '-fblocks', '-Wall', '-Werror', '-Wno-unused-function', f'-I{V}/src',
                            str(d / 't.c'), str(V / 'src/blocklinear.c'), '-framework', 'Accelerate', '-o', str(d / 't')], capture_output=True, text=True)
        arm('the harness compiles against blocklinear.c', r.returncode == 0, r.stderr[-400:])
        if r.returncode == 0:
            out = subprocess.run([str(d / 't')], capture_output=True, text=True).stdout.splitlines()
            ext = [tuple(int(x) for x in l.split()[1:]) for l in out if l.startswith('extend')]
            cp = [tuple(int(x) for x in l.split()[1:]) for l in out if l.startswith('copy')]
            arm('twelve extend runs (3 planes x frames 0..3) and three copy runs', len(ext) == 12 and len(cp) == 3, f'{len(ext)} {len(cp)}')
            for c, f, g, bad_new, vbad_new, bad_old, vbad_old in ext:
                names = ['Blackwell8 luma', 'Blackwell16 chroma', 'Turing luma']
                arm(f'{names[c]}, frame {f}: padding and valid samples exactly as the picture', bad_new == 0, f'{bad_new} wrong')
                if c < 2:   # CONTROL: the old code on a Blackwell plane must be wrong, and must hurt valid pixels in later frames
                    arm(f'control: {names[c]}, frame {f}: the old Turing-offset code is wrong here', bad_old > 0, f'{bad_old} wrong, {vbad_old} valid')
                else:
                    arm(f'control: Turing layout, frame {f}: the old code was right for Turing', bad_old == 0, f'{bad_old} wrong')
            for c, bad_new, bad_old in cp:
                arm(f'copy between pitches, plane {c}: identical in the plane layout', bad_new == 0, f'{bad_new} wrong')
                # FINDING: the old copy was NOT wrong. vp9dec_migrate copies whole 64x16 tiles (rows are multiples of 16) and every
                # layout keeps a tile at the same 1 KB slot, so moving whole tiles by the Turing mapping lands each byte right.
                # copy_plane is layout-aware now so a partial-tile copy cannot scramble; the review's claim holds only for that.
                arm(f'copy, plane {c}: old whole-tile copy was already equivalent (documented, not a control)', bad_old == 0, f'{bad_old} wrong')
else:
    print('skip the compiled part: needs clang on macOS (run it on the mini)')

# the opt-in: =0 means off
env = r'''#include <assert.h>
#include <stdio.h>
#include "nvdec_class.h"
int main(void) {
    assert(!nvdec_blackwell_optin(NULL) && !nvdec_blackwell_optin("") && !nvdec_blackwell_optin("0"));
    assert(nvdec_blackwell_optin("1") && nvdec_blackwell_optin("yes") && nvdec_blackwell_optin("00") == 1);
    puts("optin ok"); return 0; }'''
if shutil.which('clang'):
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        (d / 'e.c').write_text(env)
        r = subprocess.run(['clang', '-std=c11', '-Wall', '-Werror', f'-I{V}/src', str(d / 'e.c'), '-o', str(d / 'e')], capture_output=True, text=True)
        o = subprocess.run([str(d / 'e')], capture_output=True, text=True) if r.returncode == 0 else r
        arm('NVENCVT_BLACKWELL_AV1DEC: unset, empty and 0 are off; 1 is on', r.returncode == 0 and 'optin ok' in o.stdout, (r.stderr or '')[-200:])
arm('both opt-in sites use it',
    'nvdec_blackwell_optin(getenv("NVENCVT_BLACKWELL_AV1DEC"))' in (V / 'src/av1dec.c').read_text()
    and 'nvdec_blackwell_optin(getenv("NVENCVT_BLACKWELL_AV1DEC"))' in (V / 'vt/nvencvt_dec.c').read_text())
print('FAILED' if F else 'all ok')
sys.exit(1 if F else 0)
