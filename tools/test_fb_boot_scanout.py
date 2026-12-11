#!/usr/bin/env python3
"""HDR boot admission and the copy/flip paths that complete it."""

import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
accel = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()


def body(signature):
    start = fb.index(signature)
    return fb[start:fb.index('\n}\n', start) + 3].replace('NVRMNVDAFramebuffer::', 'Framebuffer::')


modeset = body('IOReturn NVRMNVDAFramebuffer::switchMode(')
assert modeset.index('admitHdrMode()') < modeset.index('createSurface')
submit = body('bool NVRMNVDAFramebuffer::flipToMemory(')
assert submit.index('const bool accepted') < submit.index('if (accepted && mem && (fHdrEnabled || fTenBitEnabled)) noteHdrFrame();')
copy = accel[accel.index('if (nvAccelIopHome(fb, head) == kIOReturnNotReady)'):accel.index('static int nvacceliop_sysctl SYSCTL_HANDLER_ARGS')]
assert copy.index('dp[x] = sp[x]') < copy.index('fb->callPlatformFunction(ready, false, &q')
assert 'q.flags & NVRM_VRAM_SCANOUT_REPORT_FRAME' in copy
managed_copy = body('IOReturn NVRMNVDAFramebuffer::copyScanout(')
assert managed_copy.index('IORecursiveLockUnlock(lock)') < managed_copy.index('nv_iop_convert_row') < managed_copy.index('noteHdrFrame()')
assert 'r->flags |= NVRM_VRAM_SCANOUT_REPORT_FRAME' in fb
assert 'frame->handle != fMem || frame->width != fW || frame->height != fH || frame->pitch != fPitch' in fb

fixture = r'''
#include <cassert>
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnUnsupportedMode, kIOReturnNotReady };

struct Framebuffer {
    bool fHdrFrameReady = false, fHdrModeDeferred = false;
    bool fModeSet = true, fHeadSlept = false, fConsoleCopied = false;
    bool fConsoleAperture = false, fSurActive = false, fHidden = false, fScanConsole = false;
    bool hdr = true;
    int reprobes = 0;

    bool hdrAllowed() const { return hdr; }
    void notifyConnectionChanged(unsigned) { ++reprobes; }
    IOReturn admitHdrMode();
    void noteHdrFrame();
};
ADMISSION
FIRST_FRAME

int main()
{
    Framebuffer boot;
    assert(boot.admitHdrMode() == kIOReturnNotReady);
    boot.fConsoleCopied = true;
    boot.noteHdrFrame();
    assert(boot.admitHdrMode() == kIOReturnNotReady);
    boot.fConsoleCopied = false;
    boot.fHeadSlept = true;
    boot.noteHdrFrame();
    assert(boot.admitHdrMode() == kIOReturnNotReady && boot.reprobes == 0);
    boot.fHeadSlept = false;
    boot.noteHdrFrame();
    assert(boot.admitHdrMode() == kIOReturnSuccess && boot.reprobes == 1);
    boot.noteHdrFrame();
    assert(boot.reprobes == 1);

    Framebuffer desktop;
    desktop.noteHdrFrame();
    assert(desktop.admitHdrMode() == kIOReturnSuccess && desktop.reprobes == 0);

    Framebuffer sdr;
    sdr.hdr = false;
    assert(sdr.admitHdrMode() == kIOReturnUnsupportedMode);
    sdr.noteHdrFrame();
    assert(sdr.admitHdrMode() == kIOReturnUnsupportedMode && sdr.reprobes == 0);

    Framebuffer surround;
    surround.fSurActive = true;
    surround.noteHdrFrame();
    assert(surround.admitHdrMode() == kIOReturnNotReady);
    surround.fSurActive = false;
    surround.noteHdrFrame();
    assert(surround.admitHdrMode() == kIOReturnSuccess && surround.reprobes == 1);
}
'''

source = fixture.replace('ADMISSION', body('IOReturn NVRMNVDAFramebuffer::admitHdrMode()'))
source = source.replace('FIRST_FRAME', body('void NVRMNVDAFramebuffer::noteHdrFrame()'))
with tempfile.TemporaryDirectory() as temp:
    directory = pathlib.Path(temp)
    (directory / 'test.cpp').write_text(source)
    subprocess.run(['xcrun', 'clang++', '-std=c++17', '-Wall', '-Werror',
                    '-fsanitize=address,undefined', str(directory / 'test.cpp'),
                    '-o', str(directory / 'test')], check=True)
    subprocess.run([str(directory / 'test')], check=True)
print('PASS: early HDR waits for an accelerated frame, deferred mode selection triggers one probe, SDR and Surround are guarded')
