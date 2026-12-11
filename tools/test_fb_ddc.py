#!/usr/bin/env python3
"""Compile the framebuffer's DDC request handling with a mocked RM transfer and IOGraphics completion."""
import filecmp, pathlib, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
rm = (root / 'kexts/NVRM/nvrm_ddc.cpp').read_text()
hook = (root / 'kexts/NVRM/NVRM.cpp').read_text()
assert filecmp.cmp(root / 'kexts/NVRMFB/nvrm_ddc_abi.h', root / 'kexts/NVRM/nvrm_ddc_abi.h', shallow=False), 'the two copies of the DDC ABI header differ'
assert 'IOReturn NVRMNVDAFramebuffer::doI2CRequest(' in fb and 'kIOFBI2CInterfaceInfoKey' in fb, 'the framebuffer no longer publishes an I2C bus'
bus_start = fb.index('void NVRMNVDAFramebuffer::publishDdcBus()')
bus = fb[bus_start:fb.index('\n}\n', bus_start)]
assert 'OSNumber *id = OSNumber::withNumber((UInt64)0, 32)' in bus
assert bus.index('bus->setObject(kIOI2CInterfaceIDKey, id)') < bus.index('setProperty(kIOFBI2CInterfaceInfoKey')
assert 'PE_parse_boot_argn("nvrmfbddc"' in fb and 'PE_parse_boot_argn("nvrmfbddc"' in rm, 'DDC must be opt-in on both kexts'
assert fb.index('publishDdcBus();') < fb.index('if (!super::start(provider))'), 'the bus must be published before super::start'
assert 'isEqualTo(NVRM_DDC_FN)' in hook and 'nvrm_ddc_transfer' in hook, 'NVRM does not answer NVRMDdcTransfer'
assert 'ddcSetPowered(ordinal != 0)' in fb, 'isPowered() is never made true'
direct = rm[rm.index('if (isDirectDisplayPort'):rm.index('// The display\'s DDC port')]
assert 'displayPortI2cTransfer(nv, r)' in direct
assert 'if (r->status != NV_ERR_NOT_SUPPORTED)' in direct
assert 'NV0073_CTRL_CMD_SPECIFIC_OR_GET_INFO' in rm and 'NV0073_CTRL_CMD_DP_AUXCH_I2C_TRANSFER_CTRL' in rm

def extract(signature):
    start = fb.index('IOReturn NVRMNVDAFramebuffer::' + signature + '(')
    return fb[start:fb.index('\n}\n', start) + 3].replace('NVRMNVDAFramebuffer::', 'FB::')


methods = ''.join(extract(name) for name in ('ddcPowerGated', 'ddcRequest', 'doI2CRequest'))
invalidate = next(line.strip() for line in fb.splitlines() if 'void invalidateDdc() {' in line)
fixture = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "nvrm_ddc_abi.h"
#include "nvrm_ddc_brightness_check.h"
#include "nvrm_ddc_vcp.h"
#include "nvrm_eld.h"
#include "nvrm-fb-safety.h"
typedef int IOReturn; typedef uint32_t UInt32; typedef uint32_t IOOptionBits; typedef uint64_t UInt64;
enum { kIOReturnSuccess=0, kIOReturnUnsupported=-1, kIOReturnUnsupportedMode=-2, kIOReturnBadArgument=-3,
       kIOReturnNoDevice=-4, kIOReturnNotReady=-9, kIOReturnBusy=-10, kMillisecondScale=1000 };
enum { kIOI2CNoTransactionType=0, kIOI2CSimpleTransactionType=1, kIOI2CDDCciReplyTransactionType=2, kIOI2CUseSubAddressCommFlag=2 };
struct IOI2CBusTiming; struct IOI2CRequest {
    IOOptionBits sendTransactionType, replyTransactionType; uint32_t sendAddress, replyAddress; uint8_t sendSubAddress, replySubAddress;
    uint64_t minReplyDelay; IOReturn result; IOOptionBits commFlags; uint32_t sendBytes; uint32_t replyBytes;
    uintptr_t sendBuffer, replyBuffer; void (*completion)(IOI2CRequest *);
};
static void absolutetime_to_nanoseconds(uint64_t a, uint64_t *n) { *n = a; }
static unsigned gSlept, gDisplayDepth;
static void (*gWhileWaiting)();
static void IOSleep(unsigned ms) {
    assert(gDisplayDepth == 0);
    gSlept += ms;
    if (gWhileWaiting) gWhileWaiting();
}
static void clock_interval_to_deadline(unsigned ms, int, uint64_t *deadline) { *deadline = ms; }
struct Call { unsigned op, addr, len; std::vector<unsigned char> w; };
static std::vector<Call> gCalls; static IOReturn gFail = 0; static std::vector<unsigned char> gReply;
struct NVRMDisplayGate {
    explicit NVRMDisplayGate(void * = nullptr) { ++gDisplayDepth; }
    ~NVRMDisplayGate() { --gDisplayDepth; }
    bool valid() { return true; }
};
static int OSAddAtomic(int, const int *n) { return *n; }
using IOInterruptState = int;
static IOInterruptState IOSimpleLockLockDisableInterrupt(void *) { return 0; }
static void IOSimpleLockUnlockEnableInterrupt(void *, IOInterruptState) {}
struct FB {
    void *fFlipCacheLock = this;
    NVRMBrightnessCheck fDdcCheck;
    UInt64 fDdcPending = 0;
    bool fInternal = false, awake = true;
    int fStopping = 0;
    bool rmGpuReady() { return awake; }
    bool fDdcOn = true, fDpyLost = false; void *fKms = this;
    bool fDdcInFlight = false;
    UInt64 fDdcGeneration = 1;
    bool fDdcPowered = true;
    void *fDdcSinkLock = nullptr;
    UInt32 pendingPowerState = 1;
    INVALIDATE_DDC
    IOReturn ddcPowerGated(void *, void *, void *, void *);
    IOReturn ddcRequest(UInt32 bus, IOI2CRequest &rq);
    uint64_t fDdcWriteAfter = 0;
    UInt32 fDdcSinkGeneration = 1, fDdcFastReadGeneration = 0;
    IOReturn ddcTransfer(unsigned op, unsigned addr, unsigned char *d, unsigned len) {
        assert(gDisplayDepth == 1);
        Call c{op, addr, len, {}};
        if (op == kNvrmDdcWrite) c.w.assign(d, d + len); else memcpy(d, gReply.data(), len < gReply.size() ? len : gReply.size());
        gCalls.push_back(c); return gFail;
    }
    IOReturn doI2CRequest(UInt32 bus, IOI2CBusTiming *, IOI2CRequest *rq);
};
'''
checks = r'''
static IOI2CRequest req(unsigned char *w, unsigned wn, unsigned char *r, unsigned rn) {
    IOI2CRequest q{}; q.sendTransactionType = wn ? kIOI2CSimpleTransactionType : 0; q.sendAddress = 0x6E; q.sendBytes = wn; q.sendBuffer = (uintptr_t)w;
    q.replyTransactionType = rn ? kIOI2CDDCciReplyTransactionType : 0; q.replyAddress = 0x6F; q.replyBytes = rn; q.replyBuffer = (uintptr_t)r; return q;
}

static void checkVolume(FB &fb)
{
    uint8_t query[5], reply[11] = {}, write[7];
    const uint8_t getVolume[] = {0x51, 0x82, 0x01, 0x62, 0xde};
    const uint8_t setVolume[] = {0x51, 0x84, 0x03, 0x62, 0x00, 0x2a, 0xf0};
    nvrmVcpGet(kNvrmVcpSpeakerVolume, query);
    assert(memcmp(query, getVolume, sizeof query) == 0);
    nvrmVcpSet(kNvrmVcpSpeakerVolume, 42, write);
    assert(memcmp(write, setVolume, sizeof write) == 0);

    gReply = {0x6e, 0x88, 0x02, 0x00, 0x62, 0x00, 0x00, 0x64, 0x00, 0x2a, 0};
    auto checksum = [](uint8_t *bytes) {
        bytes[10] = 0x50;
        for (size_t i = 0; i < 10; ++i) bytes[10] ^= bytes[i];
    };
    checksum(gReply.data());
    auto request = req(query, sizeof query, reply, sizeof reply);
    assert(fb.doI2CRequest(0, nullptr, &request) == kIOReturnSuccess);
    uint32_t value = 0, maximum = 0;
    assert(nvrmVcpParse(kNvrmVcpSpeakerVolume, reply, request.replyBytes, value, maximum) == NVRMVcpReply::valid);
    assert(value == 42 && maximum == 100);
    assert(nvrmVcpParse(kNvrmVcpBrightness, reply, sizeof reply, value, maximum) == NVRMVcpReply::retry);
    assert(nvrmVcpParse(kNvrmVcpSpeakerVolume, reply, sizeof reply - 1, value, maximum) == NVRMVcpReply::retry);
    reply[9] = 101;
    assert(nvrmVcpParse(kNvrmVcpSpeakerVolume, reply, sizeof reply, value, maximum) == NVRMVcpReply::retry);
    checksum(reply);
    assert(nvrmVcpParse(kNvrmVcpSpeakerVolume, reply, sizeof reply, value, maximum) == NVRMVcpReply::retry);
    reply[3] = 1;
    checksum(reply);
    assert(nvrmVcpParse(kNvrmVcpSpeakerVolume, reply, sizeof reply, value, maximum) == NVRMVcpReply::unsupported);
    reply[3] = 0;
    reply[7] = 255;
    reply[9] = 255;
    checksum(reply);
    assert(nvrmVcpParse(kNvrmVcpSpeakerVolume, reply, sizeof reply, value, maximum) == NVRMVcpReply::muted);
    assert(value == 1 && maximum == 254);
    reply[9] = 0;
    checksum(reply);
    assert(nvrmVcpParse(kNvrmVcpSpeakerVolume, reply, sizeof reply, value, maximum) == NVRMVcpReply::unsupported);
    reply[9] = 254;
    checksum(reply);
    assert(nvrmVcpParse(kNvrmVcpSpeakerVolume, reply, sizeof reply, value, maximum) == NVRMVcpReply::valid);
    assert(value == 254 && maximum == 254);
    puts("PASS: volume VCP framing, checksum, unsupported opcodes, reported range and reserved values");
}

static void checkDisplayName()
{
    uint8_t edid[128] = {};
    auto *descriptor = edid + 108;
    descriptor[3] = 0xfc;
    memcpy(descriptor + 5, "Redmi 215 NF\n", 13);
    char name[14];
    assert(nvrm_edid_product_name(edid, sizeof edid, &name) == 12);
    assert(strcmp(name, "Redmi 215 NF") == 0);
    memcpy(descriptor + 5, "T2751U\n      ", 13);
    assert(nvrm_edid_product_name(edid, sizeof edid, &name) == 6);
    assert(strcmp(name, "T2751U") == 0);
    descriptor[5] = 0x80;
    assert(nvrm_edid_product_name(edid, sizeof edid, &name) == 0 && name[0] == 0);
    assert(nvrm_edid_product_name(edid, sizeof edid - 1, &name) == 0 && name[0] == 0);
    puts("PASS: EDID product names are per display and reject malformed descriptors");
}
static unsigned gCompletions;
static void completed(IOI2CRequest *) { assert(gDisplayDepth == 0); ++gCompletions; }
static IOReturn requestResult(FB &fb, UInt32 bus, IOI2CRequest &q) {
    // IOFramebufferI2CInterface::startIO completes a request that the framebuffer returns as an error.
    const IOReturn dispatch = fb.doI2CRequest(bus, nullptr, &q);
    if (dispatch != kIOReturnSuccess) {
        q.result = dispatch;
        if (q.completion) q.completion(&q);
    }
    return q.result;
}
static FB *gTarget;

int main() {
    FB fb; unsigned char w[6] = {0x51, 0x82, 0x01, 0x10, 0x00, 0x00}, r[40] = {};
    gTarget = &fb;
    assert(fb.doI2CRequest(0, nullptr, nullptr) == kIOReturnBadArgument);
    // DDC/CI "get VCP 0x10": write 0x6E, wait, read 0x6F; the reply says 8 payload bytes of 40 asked for
    gReply = {0x6E, 0x88, 0x02, 0x00, 0x10, 0x00, 0x00, 0x64, 0x00, 0x32, 0xAA};
    IOI2CRequest q = req(w, 6, r, 40);
    q.completion = completed;
    assert(requestResult(fb, 0, q) == kIOReturnSuccess && gCompletions == 1);
    assert(gCalls.size() == 2 && gCalls[0].op == kNvrmDdcWrite && gCalls[0].addr == 0x37 && gCalls[0].w[1] == 0x82);   // 0x6E -> 0x37
    assert(gCalls[1].op == kNvrmDdcRead && gCalls[1].addr == 0x37);
    assert(gSlept >= 40);                              // the monitor gets its 40 ms before the reply is read
    assert(q.replyBytes == 11);                        // 0x88 & 0x7f = 8 payload + 3 framing bytes
    assert(fb.fDdcWriteAfter == 140);
    unsigned char edid[128] = {};
    edid[8] = 0x21; edid[9] = 0x63; edid[10] = 0x51; edid[11] = 0x27;
    assert(nvrmDdcFastBrightnessRead(edid, sizeof edid, 0x400));
    assert(!nvrmDdcFastBrightnessRead(edid, sizeof edid, 0x800));
    assert(!nvrmDdcFastBrightnessRead(edid, 12, 0x400));
    edid[10] = 0x52;
    assert(!nvrmDdcFastBrightnessRead(edid, sizeof edid, 0x400));
    unsigned char brightness[] = {0x51, 0x82, 0x01, 0x10, 0xac};
    auto readBrightness = [&] {
        IOI2CRequest get = req(brightness, sizeof brightness, r, sizeof r);
        assert(fb.doI2CRequest(0, nullptr, &get) == kIOReturnSuccess);
        return fb.fDdcWriteAfter;
    };
    fb.fDdcFastReadGeneration = fb.fDdcSinkGeneration;
    assert(readBrightness() == 140);                   // a short read cannot cut an outstanding deadline
    fb.fDdcWriteAfter = 0;
    assert(readBrightness() == 40);
    ++fb.fDdcSinkGeneration;
    assert(readBrightness() == 140);                   // an unplug invalidates the old display's timing
    // set VCP: write only, no reply, no wait
    gCalls.clear(); gSlept = 0; IOI2CRequest s = req(w, 6, nullptr, 0);
    assert(requestResult(fb, 0, s) == kIOReturnSuccess && gCalls.size() == 1 && gSlept == 0);
    gCalls.clear(); IOI2CRequest readOnly = req(nullptr, 0, r, 40);
    assert(requestResult(fb, 0, readOnly) == kIOReturnSuccess && gCalls.size() == 1 && gSlept == 0);
    // an address that is not the DDC/CI channel or the EDID EEPROM is refused before it reaches the display
    gCalls.clear(); IOI2CRequest bad = req(w, 6, nullptr, 0); bad.sendAddress = 0x74;
    assert(requestResult(fb, 0, bad) == kIOReturnBadArgument && gCalls.empty());
    IOI2CRequest dir = req(w, 6, nullptr, 0); dir.sendAddress = 0x6F;      // read bit on a write
    assert(requestResult(fb, 0, dir) == kIOReturnBadArgument && gCalls.empty());
    IOI2CRequest invalidReply = req(w, 6, r, 40); invalidReply.replyAddress = 0x6E;
    assert(requestResult(fb, 0, invalidReply) == kIOReturnBadArgument && gCalls.empty());
    IOI2CRequest sub = req(w, 6, nullptr, 0); sub.commFlags = kIOI2CUseSubAddressCommFlag;
    assert(requestResult(fb, 0, sub) == kIOReturnUnsupportedMode && gCalls.empty());
    IOI2CRequest big = req(w, 200, nullptr, 0);
    assert(requestResult(fb, 0, big) == kIOReturnBadArgument && gCalls.empty());
    assert(requestResult(fb, 1, s) == kIOReturnUnsupported);
    fb.fDpyLost = true; assert(requestResult(fb, 0, s) == kIOReturnUnsupported); fb.fDpyLost = false;
    FB off; off.fDdcOn = false; assert(requestResult(off, 0, s) == kIOReturnUnsupported && gCalls.empty());
    gFail = -5; IOI2CRequest dead = req(w, 6, r, 40);
    dead.completion = completed;
    gCompletions = 0;
    assert(requestResult(fb, 0, dead) == kIOReturnNoDevice && gCompletions == 1 && gCalls.size() == 1 && gSlept == 0);
    gFail = 0;
    // the EDID EEPROM takes only the one-byte read offset; a longer write would program it
    gCalls.clear(); unsigned char off1[1] = {0}, eep[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    IOI2CRequest rd = req(off1, 1, nullptr, 0); rd.sendAddress = 0xA0;
    assert(requestResult(fb, 0, rd) == kIOReturnSuccess && gCalls.size() == 1 && gCalls[0].addr == 0x50);
    gCalls.clear(); IOI2CRequest prog = req(eep, 8, nullptr, 0); prog.sendAddress = 0xA0;
    assert(requestResult(fb, 0, prog) == kIOReturnBadArgument && gCalls.empty());
    assert(nvrmDdcWriteLenAllowed(0x37, 6) && nvrmDdcWriteLenAllowed(0x50, 1) && !nvrmDdcWriteLenAllowed(0x50, 2));

    // While the first monitor prepares its reply, another framebuffer may transfer.
    // A competing request on the same framebuffer completes once with Busy.
    gWhileWaiting = [] {
        unsigned char write[5] = {};
        IOI2CRequest other = req(write, sizeof write, nullptr, 0);
        other.completion = completed;
        assert(gCalls.size() == 1);
        assert(requestResult(*gTarget, 0, other) == kIOReturnBusy && gCalls.size() == 1 && gCompletions == 1);
        FB peer;
        other.completion = nullptr;
        assert(requestResult(peer, 0, other) == kIOReturnSuccess && gCalls.size() == 2);
    };
    gCompletions = 0;
    q = req(w, 6, r, 40);
    q.completion = completed;
    assert(requestResult(fb, 0, q) == kIOReturnSuccess && gCompletions == 2 && gCalls.size() == 3);

    auto interrupted = [&](void (*transition)(), IOReturn expected) {
        gWhileWaiting = transition;
        gCalls.clear(); gCompletions = 0;
        IOI2CRequest request = req(w, 6, r, 40);
        request.completion = completed;
        assert(requestResult(fb, 0, request) == expected);
        assert(gCompletions == 1 && gCalls.size() == 1 && gCalls[0].op == kNvrmDdcWrite);
    };
    interrupted([] { gTarget->invalidateDdc(); }, kIOReturnNoDevice);   // same connector with a replacement monitor
    interrupted([] {
        gTarget->ddcPowerGated(nullptr, nullptr, nullptr, nullptr);
        gTarget->ddcPowerGated(gTarget, nullptr, nullptr, nullptr);
    }, kIOReturnNoDevice);
    interrupted([] { gTarget->awake = false; }, kIOReturnNotReady);
    fb.awake = true;
    interrupted([] { gTarget->fStopping = 1; }, kIOReturnNotReady);
    fb.fStopping = 0;
    gWhileWaiting = nullptr;
    assert(requestResult(fb, 0, s) == kIOReturnSuccess);

    unsigned char rawSet[] = {0x51, 0x84, 0x03, 0x10, 0, 23, 0xbf};
    FB raw;
    raw.fDdcPending = (UInt64(1) << 32) | 40;
    raw.fDdcCheck.begin(raw.fDdcPending, 1);
    IOI2CRequest rawReq = req(rawSet, sizeof rawSet, nullptr, 0);
    rawSet[6] ^= 1;
    assert(requestResult(raw, 0, rawReq) == kIOReturnSuccess && raw.fDdcCheck.request);
    rawSet[6] ^= 1;
    assert(requestResult(raw, 0, rawReq) == kIOReturnSuccess && !raw.fDdcCheck.request && !raw.fDdcPending);

    // ABI helpers
    assert(nvrmDdcAddr7(0x6E, false) == 0x37 && nvrmDdcAddr7(0x6F, true) == 0x37 && nvrmDdcAddr7(0xA0, false) == 0x50);
    assert(nvrmDdcAddr7(0x6F, false) == 0 && nvrmDdcAddr7(0xA8, false) == 0);
    unsigned char unframed[4] = {1, 2, 3, 4}; assert(nvrmDdcReplyLength(unframed, 4) == 4);
    assert(nvrmDdcReplyDelayMs(0) == 40 && nvrmDdcReplyDelayMs(100000000ull) == 100 && nvrmDdcReplyDelayMs(9000000000ull) == 500);
    puts("PASS: DDC/CI framing and address limits, single completion, unlocked reply wait, per-display serialization and lifecycle checks");
    checkVolume(fb);
    checkDisplayName();
}
'''
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d)
    (d / 't.cpp').write_text(fixture.replace('INVALIDATE_DDC', invalidate) + methods + checks)
    subprocess.run(['clang++', '-std=c++17', '-Wall', f'-I{root}/kexts/NVRMFB', f'-I{root}/kexts/NVRMFB/fb', str(d / 't.cpp'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
