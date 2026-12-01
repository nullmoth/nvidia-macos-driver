#!/usr/bin/env python3
"""The kernel's text console in a 30-bit mode, on the production code.

Before the WindowServer's first frame and after the WindowServer has gone, the kernel draws the home scanout in 8-bit BGRA.
Scanned out as X2B10G10R10 its white is yellow and its opaque black is blue, so the scanout must be 8-bit at both ends.
Runs the format switch, the decisions in switchMode(), the zero-copy branch of flipToMemory() and the first-frame report
against a recording NVKMS. Each control puts one of the two defects back and must show its colour."""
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
publish = re.search(r'    fScan30 = tenBit;\n    fScanWant30 = .*?;\n    fScanDemoted = false;\n', fb).group(0)
retire = re.search(r'    if \(fRetiredSurf\) \{.*?\}\n', fb).group(0)
branch = span('        // A promotion still owed', '        const UInt64 bytes = gAllocations.size(mem, cookie);')
assert 'if (mem) {\n        // A promotion still owed' in flip
report = span('        NVRMHeadGate primary(startLock(), primaryGate(), false);\n        if (primary.valid() && fScanWant30)', '        return kIOReturnSuccess;')
assert 'if (fScanWant30 || ((fHdrEnabled || fTenBitEnabled)' in method('IOReturn NVRMNVDAFramebuffer::callPlatformFunction(')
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
static int OSAddAtomic(int, int *p) { return *p; }
struct NVRMDisplayGate { bool valid() { return true; } };
struct NVRMHeadGate { NVRMHeadGate(int, int, bool) {} bool valid() { return true; } };
static void nvu_zero_wide(void *p, size_t n) { memset(p, 0, n); }
struct FB {
    Kms *fKms = &gKms; NvKmsKapiDevice dev, *fDev = &dev; NvKmsKapiMemory mem, *fMem = &mem;
    unsigned char vram[64]; void *fKva = vram; unsigned fPitch = 16, fW = 4, fH = 4, fHead = 0;
    NvKmsKapiSurface *fSurf = nullptr, *fFrontSurf = nullptr, *fRetiredSurf = nullptr, *panel = nullptr;
    bool fScan30 = false, fScanWant30 = false, fHdrFrameReady = false, fHdrActive = false, fModeSet = true, fHeadSlept = false;
    bool fConsoleCopied = false, fHidden = false, fConsoleAperture = false, fSurActive = false, fSubmissionFaulted = false, fTenBitEnabled = false, fDviModeValidation = false;
    int result = NV_KMS_FLIP_RESULT_SUCCESS, flips = 0; bool dirtyFlip = false;
    bool promoteScanout(), demoteScanout(), setScanout30(bool, int *);
    int fStopping = 0, fDone = 0, sleeps = 0, landsAfter = -1; bool fScanDemoted = false, gpuReady = true, consoleOwns = true;
    bool rmGpuReady() { return gpuReady; }
    int startLock() { return 0; } int primaryGate() { return 0; }
    void IOSleep(unsigned) { if (++sleeps == landsAfter) result = NV_KMS_FLIP_RESULT_SUCCESS; }
    void superClose() { consoleOwns = true; for (int i = 0; i < 16; i++) ((unsigned *)vram)[i] = 0x00ffffffu; }   // console white
    void open() { consoleOwns = false; restorePromotion(); }
    void close(), restorePromotion();
    // the home flip and the mode set: what NVKMS puts on the panel, without its queueing
    bool flipToMemory(NvKmsKapiMemory *, unsigned, unsigned, unsigned, int *rc, bool pure, UInt64)
    {
        flips++; assert(pure); for (unsigned char b : vram) if (b) dirtyFlip = true;
        *rc = result; if (result != NV_KMS_FLIP_RESULT_SUCCESS) return false;
        panel = fFrontSurf = fSurf; return true;
    }
    void modeSet(bool hdr, int tenBitArg)
    {
        fTenBitEnabled = tenBitArg; fConsoleCopied = fHidden = false;
        assert(!hdr || fHdrFrameReady);   // admitHdrMode()
        DECIDE
        NvKmsKapiCreateSurfaceParams sp = {}; sp.format = tenBit ? NvKmsSurfaceMemoryFormatX2B10G10R10 : NvKmsSurfaceMemoryFormatX8R8G8B8;
        NvKmsKapiSurface *ns = fKms->createSurface(fDev, &sp), *old = fSurf; panel = fSurf = fFrontSurf = ns;
        PUBLISH
        if (old) destroySurface(fDev, old);
        RETIRE
    }
    bool zeroCopy(NvKmsKapiMemory *mem) { if (mem) { BRANCH } fHdrFrameReady = true; return true; }   // true: the BGRA surface goes on the panel
    void copied() { fHdrFrameReady = true; { REPORT } }
    void bootPainter() { for (int i = 0; i < 16; i++) ((unsigned *)vram)[i] = 0xff000000u; }
    // blue as the panel shows it, of 1023
    unsigned blue() { unsigned v = ((unsigned *)vram)[0]; return panel->format == NvKmsSurfaceMemoryFormatX2B10G10R10 ? (v >> 20) & 0x3ff : (v & 0xff) * 4; }
};
SET30
PROMOTE
DEMOTE
CLOSE
OPEN
int main()
{
    NvKmsKapiMemory bgra;
    for (int hdr = 0; hdr < 2; hdr++) for (int copy = 0; copy < 2; copy++)
    { FB f; gAll.clear();
      if (hdr) { f.modeSet(false, 0); f.zeroCopy(&bgra); f.modeSet(true, 0); }   // HDR is admitted after the first frame
      else { f.modeSet(false, 1); f.bootPainter();                               // nvfb10bit=1: the boot screen
             if (f.blue() != 0) { printf("black: blue %u\n", f.blue()); return 3; }
             assert(!f.fScan30 && f.fScanWant30);
             if (copy) f.copied(); else assert(!f.zeroCopy(&bgra));
             assert(!f.dirtyFlip); }
      assert(f.fScan30 && f.panel->format == 2); f.open();
      for (int round = 0; round < 3; round++) {                                  // log out, log in: no surface left behind
          f.close(); if (f.blue() != 1020) { printf("white: blue %u\n", f.blue()); return 4; }
          assert(!f.fScan30 && !f.dirtyFlip && f.panel->format == 1 && !f.fScanWant30);
          int n = f.flips; f.zeroCopy(&bgra); f.copied(); assert(!f.fScan30 && f.flips == n);   // late frames
          memset(f.vram, 0, sizeof f.vram); f.open(); assert(f.fScanWant30);
          if (copy) f.copied(); else assert(!f.zeroCopy(&bgra));
          assert(f.fScan30 && f.panel->format == 2 && !f.fScanWant30);
      }
      unsigned alive = 0; for (auto *s : gAll) alive += s->alive; assert(alive == 2);
      f.close(); f.modeSet(hdr, !hdr); assert(f.fScan30 && !f.fScanDemoted && !f.fRetiredSurf);   // a mode set decides afresh
      f.open(); assert(!f.fScanWant30);
      f.modeSet(false, 0); assert(!f.fScan30 && f.zeroCopy(&bgra)); }            // SDR keeps zero copy
    auto ten = [&](FB &f) { f.modeSet(false, 1); f.zeroCopy(&bgra); f.copied(); assert(f.fScan30); };
    { FB f; ten(f); f.result = NV_KMS_FLIP_RESULT_IN_PROGRESS; f.landsAfter = 2;   // previous flip late
      f.close(); assert(f.sleeps == 2 && f.consoleOwns && f.blue() == 1020); }
    { FB f; ten(f); f.result = NV_KMS_FLIP_RESULT_IN_PROGRESS;                     // never lands: bounded, still closes
      f.close(); assert(f.sleeps == 5 && f.consoleOwns && f.fScan30 && f.panel == f.fSurf && f.fSurf->alive && f.fRetiredSurf->alive);
      f.open(); assert(!f.fScanWant30); }
    { FB f; ten(f); f.modeSet(false, 1); f.result = -1;                            // refused
      f.close(); assert(!f.sleeps && f.consoleOwns && f.fScan30 && f.panel == f.fSurf && f.fSurf->alive); }
    { FB f; ten(f); f.modeSet(false, 1); gCreateFails = true; f.close(); gCreateFails = false; assert(f.consoleOwns && f.fScan30 && f.fSurf->alive); }
    { FB f; ten(f); int n = f.flips; f.gpuReady = false; f.close(); assert(f.flips == n && f.consoleOwns); }
    { FB f; ten(f); int n = f.flips; f.fHeadSlept = true; f.close(); assert(f.flips == n && f.consoleOwns); }
    { FB f; f.modeSet(false, 1); f.fSurActive = true; f.close(); f.open(); assert(!f.flips && f.fScanWant30 && !f.fScanDemoted); }
    { FB f; f.modeSet(false, 1); f.fConsoleCopied = true; assert(!f.zeroCopy(&bgra) && !f.flips && f.fScanWant30); }
    { FB f; f.modeSet(false, 1); f.close(); f.open(); assert(f.fScanWant30 && !f.zeroCopy(&bgra) && f.fScan30); }   // closed before any frame
    { FB f; f.modeSet(false, 1); f.result = NV_KMS_FLIP_RESULT_IN_PROGRESS;       // late first frame: owed, retried
      assert(!f.zeroCopy(&bgra) && f.fScanWant30 && !f.fScan30); f.result = 0; assert(!f.zeroCopy(&bgra) && f.fScan30); }
    { FB f; f.modeSet(false, 0); f.zeroCopy(&bgra); f.close(); f.open(); f.copied(); assert(!f.flips && !f.fScanWant30 && !f.fScan30); }   // 8-bit: untouched
    for (auto *s : gAll) delete s;
    puts("PASS: the text console is scanned out in 8 bits before the first frame and after the WindowServer");
}
'''
promote = method('bool NVRMNVDAFramebuffer::promoteScanout(')
set30 = method('bool NVRMNVDAFramebuffer::setScanout30(')
demote = method('bool NVRMNVDAFramebuffer::demoteScanout(')
closing = method('void NVRMNVDAFramebuffer::close(').replace('super::close()', 'superClose()')
opening = method('void NVRMNVDAFramebuffer::restorePromotion(')
assert 'restorePromotion();' in method('IOReturn NVRMNVDAFramebuffer::newUserClient(')


def run(decision, closing=closing):
    src = fixture
    for k, v in (('DECIDE', decision), ('PUBLISH', publish), ('RETIRE', retire), ('BRANCH', branch), ('REPORT', report), ('PROMOTE', promote), ('SET30', set30),
                 ('DEMOTE', demote), ('CLOSE', closing), ('OPEN', opening)):
        src = src.replace(k, v)
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d); (d / 't.cpp').write_text(src)
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', '-Wno-unused-private-field', '-fsanitize=address,undefined',
                        str(d / 't.cpp'), '-o', str(d / 't')], check=True)
        return subprocess.run([str(d / 't')], capture_output=True, text=True)


r = run(decide)
assert r.returncode == 0, r.stdout + r.stderr
print(r.stdout.strip())
gate = 'want30 && __atomic_load_n(&fHdrFrameReady, __ATOMIC_RELAXED)'
assert gate in decide
bad = run(decide.replace(gate, 'want30'))
assert bad.returncode == 3 and bad.stdout.strip() == 'black: blue 1008', ('boot control', bad.returncode, bad.stdout, bad.stderr)
print('PASS: control, without the boot gate opaque black has blue 1008 of 1023')
step = '!demoteScanout() && '
assert closing.count(step) == 1
bad = run(decide, closing.replace(step, 'false && '))
assert bad.returncode == 4 and bad.stdout.strip() == 'white: blue 15', ('close control', bad.returncode, bad.stdout, bad.stderr)
print('PASS: control, without the switch in close() white has blue 15 of 1023: yellow')
