#!/usr/bin/env python3
"""Check that every NVIDIA scanout gives the display pipe a framebuffer resource.

IOAcceleratorFamily2 marks a display pipe active only when initFramebufferResource
returns memory, and refuses each WindowServer transaction while it is inactive.
HDR10 and 30-bit heads ask for managed copies, so refusing them a resource leaves
a black desktop. Run the production method for those heads and for the panels
that must still get none. No driver is built, installed or loaded.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "nvrm_vram_abi.h"
#include "nvrm_gopfb.h"
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnNoMemory, kIOReturnNotReady };
#define ALOG(...) ((void)0)
#define OSDynamicCast(T, p) dynamic_cast<T *>(p)
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)
static bool gNvScanout = true;
struct OSObject { virtual ~OSObject() = default; void release() {} };
struct OSSymbol {
    static const OSSymbol *withCStringNoCopy(const char *) { static OSSymbol s; return &s; }
    void release() const {}
};
static NVRMVramRequest answer;
static IOReturn status = kIOReturnSuccess;
static IOReturn fill(NVRMVramRequest *r) { const auto v = r->version; *r = answer; r->version = v; return status; }
struct IOService {
    unsigned refs = 1;
    void retain() { ++refs; }
    bool gop = false;
    bool metaCast(const char *) { return gop; }
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *p, void *, void *, void *) {
        return fill(static_cast<NVRMVramRequest *>(p));
    }
};
struct IOAccelResource2 {};
struct IOAccelMemory : OSObject {};
struct NVVidMemory : IOAccelMemory {
    unsigned char space[0x100] = {};
    bool fScanout = false;
    IOService *fScanoutFramebuffer = nullptr;
    unsigned long long fPhys = 0, fBytes = 0;
};
struct NVAccel {
    static NVAccel *gAccel;
    IOService fb;
    unsigned head = 0;
    NVVidMemory memory;
    unsigned created = 0;
    IOService *pipeFramebuffer(const void *, unsigned *h) { *h = head; return &fb; }
    IOReturn askFramebufferForScanout(NVRMVramRequest *r, IOService *) { return fill(r); }
    OSObject *createVidMemory(void *, IOAccelResource2 *, unsigned long long, void *) { ++created; return &memory; }
};
NVAccel *NVAccel::gAccel;
struct NVDisplayPipe {
    unsigned char space[0x100] = {};
    IOAccelMemory *initFramebufferResource(unsigned, IOAccelResource2 *);
};
@@METHOD@@
static bool ok(const char *name, unsigned flags, bool gop, unsigned long long phys, IOReturn rc, bool expected) {
    NVAccel accel; NVAccel::gAccel = &accel;
    NVDisplayPipe pipe; IOAccelResource2 res;
    memset(&answer, 0, sizeof answer);
    static unsigned pixels[4];
    answer.kva = pixels; answer.phys = phys; answer.actualSize = 2560ull * 1440 * 4;
    answer.width = 2560; answer.height = 1440; answer.pitch = 10240; answer.flags = flags;
    status = rc;
    accel.fb.gop = gop; if (gop) accel.head = kNvrmGopSlot;
    auto *m = static_cast<NVVidMemory *>(pipe.initFramebufferResource(0, &res));
    bool pass = expected == (m != nullptr) && accel.created == (expected ? 1u : 0u);
    if (m) pass = pass && m->fScanout && m->fPhys == phys && m->fBytes == answer.actualSize;
    std::printf("%s %s\n", pass ? "PASS" : "FAIL", name);
    return pass;
}
int main() {
    const unsigned long long phys = 0x2c00200000ull;
    bool good = ok("sdr", 0, false, phys, 0, true);
    good &= ok("managed, still 8-bit before the first frame", NVRM_VRAM_SCANOUT_MANAGED_COPY, false, phys, 0, true);
    good &= ok("managed, 30-bit", NVRM_VRAM_SCANOUT_MANAGED_COPY | NVRM_VRAM_SCANOUT_COPY_ONLY |
                                  NVRM_VRAM_SCANOUT_30BIT, false, phys, 0, true);
    good &= ok("cpu-only panel", 0, true, 0, 0, false);
    good &= ok("no answer", NVRM_VRAM_SCANOUT_MANAGED_COPY, false, phys, kIOReturnNotReady, false);
    return good ? 0 : 1;
}
'''


def run(source, output, name):
    signature = "IOAccelMemory *NVDisplayPipe::initFramebufferResource(unsigned int index, IOAccelResource2 *res)\n{"
    start = source.index(signature)
    text = HARNESS.replace("@@METHOD@@", source[start:source.index("\n}\n", start) + 3])
    cpp, exe = output / (name + ".cpp"), output / name
    cpp.write_text(text)
    subprocess.run(["xcrun", "clang++", "-std=c++17", "-g", "-w", "-fno-strict-aliasing",
                    "-I" + str(ROOT / "kexts/NVRM"), str(cpp), "-o", str(exe)], check=True)
    return subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)


def main():
    source = (ROOT / "kexts/NVRM/accel/nvrm-accel.cpp").read_text()
    with tempfile.TemporaryDirectory(prefix="accel-fb-resource-") as temporary:
        output = Path(temporary)
        result = run(source, output, "resource")
        print(result.stdout, end="")
        if result.returncode:
            raise SystemExit("FAIL: an NVIDIA scanout leaves its display pipe inactive" + result.stderr)
        site = "    if (ret == kIOReturnSuccess && r.kva && !r.phys) {\n"
        start = source.index("NVDisplayPipe::initFramebufferResource(unsigned int index")
        at = source.index(site, start)
        broken = source[:at] + ("    if (ret == kIOReturnSuccess && (r.flags & NVRM_VRAM_SCANOUT_MANAGED_COPY)) "
                                "return nullptr;\n") + source[at:]
        assert run(broken, output, "control").returncode == 1, "negative control passed"
    print("PASS: managed scanouts keep their framebuffer resource; the 3.0.5 refusal is detected")


if __name__ == "__main__":
    main()
