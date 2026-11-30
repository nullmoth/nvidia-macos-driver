#!/usr/bin/env python3
"""The boot screen of a 30-bit mode, on the production code.

Until the accelerator presents, macOS draws the boot screen into the scanout as 8-bit BGRA. Scanned out as X2B10G10R10 its
opaque black is blue 1008 of 1023, so a 30-bit mode set that early must scan out 8 bits and change over at the first
accelerated frame. Runs promoteScanout(), the two decisions in switchMode() and the zero-copy branch of flipToMemory()
against a recording NVKMS. The control is the same harness with the old decision: it shows the blue screen."""
import pathlib, re, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()


def method(signature):
    start = fb.index(signature)
    return fb[start:fb.index('\n}\n', start) + 3].replace('NVRMNVDAFramebuffer::', 'FB::')


def span(start, end):
    i = fb.index(start)
    return fb[i:fb.index(end, i)]


flip = method('bool NVRMNVDAFramebuffer::flipToMemory(')
decide = re.search(r'    const bool want30 = .*?;\n    const bool tenBit = .*?;\n', fb).group(0)
publish = re.search(r'    fScan30 = tenBit;\n    fScanWant30 = .*?;\n', fb).group(0)
retire = re.search(r'    if \(fRetiredSurf\) \{.*?\}\n', fb).group(0)
branch = span('        fAccelLive = true;\n', '        const UInt64 bytes = gAllocations.size(mem, cookie);')
assert flip.index('fAccelLive = true;') > flip.index('if (mem) {')
fixture = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>
#define FBLOG(...) do {} while (0)
typedef unsigned NvU32; typedef long IOIndex; typedef unsigned long long UInt64;
enum { NvKmsSurfaceMemoryFormatX8R8G8B8 = 1, NvKmsSurfaceMemoryFormatX2B10G10R10 = 2 };
enum { NV_KMS_FLIP_RESULT_SUCCESS = 0, NV_KMS_FLIP_RESULT_IN_PROGRESS = 2 };
struct NvKmsKapiMemory {}; struct NvKmsKapiDevice {}; struct NvKmsKapiSurface { int format; bool alive; };
struct NvKmsKapiCreateSurfaceParams { struct { NvKmsKapiMemory *memory; unsigned offset, pitch; } planes[1]; unsigned width, height; int format; };
static bool gCreateFails; static std::vector<NvKmsKapiSurface *> gAll;
static NvKmsKapiSurface *createSurface(NvKmsKapiDevice *, NvKmsKapiCreateSurfaceParams *p)
{ if (gCreateFails) return nullptr; auto *s = new NvKmsKapiSurface{p->format, true}; gAll.push_back(s); return s; }
static void destroySurface(NvKmsKapiDevice *, NvKmsKapiSurface *s) { assert(s->alive && "destroyed twice"); s->alive = false; }
struct Kms { NvKmsKapiSurface *(*createSurface)(NvKmsKapiDevice *, NvKmsKapiCreateSurfaceParams *); void (*destroySurface)(NvKmsKapiDevice *, NvKmsKapiSurface *); };
static Kms gKms = {createSurface, destroySurface};
static void nvu_zero_wide(void *p, size_t n) { memset(p, 0, n); }
struct FB {
    Kms *fKms = &gKms; NvKmsKapiDevice dev, *fDev = &dev; NvKmsKapiMemory mem, *fMem = &mem;
    unsigned char vram[64]; void *fKva = vram; unsigned fPitch = 16, fW = 4, fH = 4, fHead = 0;
    NvKmsKapiSurface *fSurf = nullptr, *fFrontSurf = nullptr, *fRetiredSurf = nullptr, *panel = nullptr;
    bool fScan30 = false, fScanWant30 = false, fAccelLive = false, fHdrActive = false, fModeSet = true, fHeadSlept = false;
    bool fConsoleAperture = false, fSurActive = false, fSubmissionFaulted = false, fTenBitEnabled = false, fDviModeValidation = false;
    int result = NV_KMS_FLIP_RESULT_SUCCESS, flips = 0; bool dirtyFlip = false;
    bool promoteScanout();
    // the home flip and the mode set: what NVKMS puts on the panel, without its queueing
    bool flipToMemory(NvKmsKapiMemory *, unsigned, unsigned, unsigned, int *rc, bool pure, UInt64)
    {
        flips++; assert(pure); for (unsigned char b : vram) if (b) dirtyFlip = true;
        *rc = result; if (result != NV_KMS_FLIP_RESULT_SUCCESS) return false;
        panel = fFrontSurf = fSurf; return true;
    }
    void modeSet(bool hdr, IOIndex depth)
    {
        (void)depth;
        DECIDE
        NvKmsKapiCreateSurfaceParams sp = {}; sp.format = tenBit ? NvKmsSurfaceMemoryFormatX2B10G10R10 : NvKmsSurfaceMemoryFormatX8R8G8B8;
        NvKmsKapiSurface *ns = fKms->createSurface(fDev, &sp), *old = fSurf; panel = fSurf = fFrontSurf = ns;
        PUBLISH
        if (old) destroySurface(fDev, old);
        RETIRE
    }
    bool zeroCopy(NvKmsKapiMemory *mem) { if (mem) { BRANCH } return true; }   // true: the BGRA surface goes on the panel
    void bootPainter() { for (int i = 0; i < 16; i++) ((unsigned *)vram)[i] = 0xff000000u; }
    // blue as the panel shows it, of 1023
    unsigned blue() { unsigned v = ((unsigned *)vram)[0]; return panel->format == NvKmsSurfaceMemoryFormatX2B10G10R10 ? (v >> 20) & 0x3ff : (v & 0xff) * 4; }
};
PROMOTE
int main()
{
    NvKmsKapiMemory bgra;
    { FB f; f.modeSet(true, 0); f.bootPainter();                       // macOS restores HDR while the boot screen is up
      if (f.blue() != 0) { printf("blue %u\n", f.blue()); return 3; }
      assert(!f.fScan30 && f.fScanWant30);
      f.modeSet(false, 0); assert(!f.fScanWant30); f.modeSet(true, 0); f.bootPainter(); assert(f.blue() == 0);
      assert(!f.zeroCopy(&bgra));                                      // first frame: changes over, then is copied
      assert(f.fScan30 && !f.fScanWant30 && f.flips == 1 && !f.dirtyFlip && f.panel->format == 2);
      assert(f.fRetiredSurf && f.fRetiredSurf->alive && f.fSurf->alive);
      assert(!f.zeroCopy(&bgra) && f.flips == 1);                      // once
      f.modeSet(true, 0); assert(f.fScan30 && f.panel->format == 2 && !f.fRetiredSurf);   // accelerator up: 30 bits at once
      f.modeSet(false, 0); assert(!f.fScan30 && f.zeroCopy(&bgra));    // SDR keeps zero copy
      unsigned alive = 0; for (auto *s : gAll) alive += s->alive; assert(alive == 1); }
    { FB f; f.modeSet(true, 0); f.bootPainter(); f.result = NV_KMS_FLIP_RESULT_IN_PROGRESS;   // late flip: owed, retried
      assert(!f.zeroCopy(&bgra) && f.fScanWant30 && !f.fScan30 && f.panel == f.fSurf && f.fSurf->alive);
      f.result = 0; assert(!f.zeroCopy(&bgra) && f.fScan30); }
    { FB f; f.modeSet(true, 0); f.result = -1;                         // refused: 8-bit until the next mode set, not a retry loop
      assert(f.zeroCopy(&bgra) && !f.fScan30 && !f.fScanWant30 && f.panel == f.fSurf && f.fSurf->alive && f.flips == 1);
      assert(f.zeroCopy(&bgra) && f.flips == 1); f.result = 0; f.modeSet(true, 0); assert(f.fScan30); }
    { FB f; f.modeSet(true, 0); gCreateFails = true; assert(f.zeroCopy(&bgra) && !f.fScan30 && f.fSurf->alive); gCreateFails = false; }
    { FB f; f.modeSet(true, 0); f.fHeadSlept = true; assert(!f.zeroCopy(&bgra) && f.fScanWant30 && !f.flips);
      f.fHeadSlept = false; assert(!f.zeroCopy(&bgra) && f.fScan30); }
    { FB f; f.modeSet(false, 0); assert(f.zeroCopy(&bgra) && !f.flips && f.panel->format == 1); }   // SDR only: untouched
    puts("PASS: 30-bit boot screen stays 8-bit until the first accelerated frame");
}
'''
promote = method('bool NVRMNVDAFramebuffer::promoteScanout(')


def run(decision):
    src = fixture
    for k, v in (('DECIDE', decision), ('PUBLISH', publish), ('RETIRE', retire), ('BRANCH', branch), ('PROMOTE', promote)):
        src = src.replace(k, v)
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d); (d / 't.cpp').write_text(src)
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', '-Wno-unused-private-field', '-fsanitize=address,undefined',
                        str(d / 't.cpp'), '-o', str(d / 't')], check=True)
        return subprocess.run([str(d / 't')], capture_output=True, text=True)


r = run(decide)
assert r.returncode == 0, r.stdout + r.stderr
print(r.stdout.strip())
old = run(decide.replace('want30 && fAccelLive', 'want30'))
assert old.returncode == 3 and old.stdout.strip() == 'blue 1008', ('negative control', old.returncode, old.stdout, old.stderr)
print('PASS: negative control, the old decision shows opaque black as blue 1008')
