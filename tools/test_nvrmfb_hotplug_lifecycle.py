#!/usr/bin/env python3
'''Compile and exercise production NVRMFB connection and DDC methods.'''
import pathlib, subprocess, sys, tempfile
here = pathlib.Path(__file__).resolve()
roots = [pathlib.Path(sys.argv[1]).resolve()] if len(sys.argv) > 1 else [here.parent.parent, here.parent.parent.parent]
root = next((p for p in roots if (p / 'kexts/NVRMFB/fb/nvrm-fb.cpp').exists() or (p / 'source.cpp').exists()), None)
if root is None: raise SystemExit('source.cpp or kexts/NVRMFB/fb/nvrm-fb.cpp not found')
srcpath = root / 'kexts/NVRMFB/fb/nvrm-fb.cpp'
if not srcpath.exists(): srcpath = root / 'source.cpp'
src = srcpath.read_text(encoding='utf-8')
def extract(text, marker):
    start = text.index(marker); opening = text.index('{', start); depth = 0
    for pos in range(opening, len(text)):
        if text[pos] == '{': depth += 1
        elif text[pos] == '}':
            depth -= 1
            if not depth: return text[start:pos + 1]
    raise AssertionError(f'unclosed production function: {marker}')
attrs = extract(src, 'IOReturn NVRMNVDAFramebuffer::getAttributeForConnection(')
ddc = extract(src, 'IOReturn NVRMNVDAFramebuffer::getDDCBlock(')
notify = extract(src, 'void NVRMNVDAFramebuffer::notifyConnectionChanged(')
callback = extract(src, 'void NVRMNVDAFramebuffer::connectNotifyFire(')
assert 'scheduleCall(fConnectNotify, deadline)' in notify and 'thread_call_enter' not in notify and 'startLock()' not in notify
assert 'NVRMCallReference callReference(me)' in callback and 'me->fConnect.proc(me->fConnect.target, me->fConnect.ref)' in callback
assert '&fConnectNotify' in extract(src, 'void NVRMNVDAFramebuffer::stop(')
assert src.index('fConnectNotify = nvrmfbCall(connectNotifyFire, this)') < src.index('super::start(provider)')
assert 'return !fDpyLost && !fHidden && fEdidSize >= 128;' in src
hotplug = extract(src, 'void NVRMNVDAFramebuffer::hotplugFire(')
missing = hotplug[hotplug.index('for (int k = 0; k < gNDpy; k++'):]
missing = missing[:missing.index('surroundCheck();')]
assert 'if (!me->fKms->getDynamicDisplayInfo(me->fDev, dd) || dd->connected) continue;' in missing
assert 'fb->fDpyLost = true;' in missing and 'fb->fEdidSize = 0;' in missing and 'fb->clearDisplayAudioProperties();' in missing
assert hotplug.index('if (sl) IORecursiveLockUnlock(sl);') < hotplug.index('notify[f]->notifyConnectionChanged(500);')
assert hotplug.index('if (sl) IORecursiveLockUnlock(sl);') < hotplug.index('fb->reflip()')
assert 'fb->fDpyLost = false;' in hotplug and 'fb->notifyConnectionChanged(500);' in hotplug
assert 'fb->fSurf =' not in hotplug and 'fb->fSize =' not in hotplug
fixture = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
using IOIndex=unsigned; using IOSelect=unsigned; using IOByteCount=unsigned long; using IOOptionBits=unsigned;
using UInt32=unsigned; using UInt8=unsigned char; using IOReturn=int; using thread_call_param_t=void*; using thread_call_t=void*;
enum { kIOReturnSuccess=0,kIOReturnUnsupported=-1,kIOReturnBadArgument=-2,kConnectionEnable=1,kConnectionFlags=2,
kConnectionColorModesSupported=3,kConnectionColorDepthsSupported=4,kConnectionControllerColorDepth=5,
kConnectionControllerDepthsSupported=6,kConnectionColorMode=7,kConnectionCheckEnable=8,kConnectionDisplayFlags=9,
kConnectionSupportsHLDDCSense=10,kConnectionSupportsAppleSense=11,kConnectionSupportsLLDDCSense=12,
kConnectionDisplayParameterCount=13,kConnectionDisplayParameters=14,kIOConnectionBuiltIn=1,kIODDCBlockTypeEDID=1 };
#define FBSEL(a) char _s[5]={(char)((a)>>24),(char)((a)>>16),(char)((a)>>8),(char)(a),0}
#define FBLOG(...) ((void)0)
#define FBLOGV(...) ((void)0)
static void nvu_copy(void*d,const void*s,size_t n){std::memcpy(d,s,n);}
static void clock_interval_to_deadline(unsigned ms,int,std::uint64_t*d){*d=ms;} static int kMillisecondScale=1;
struct OSObject{int refs=1;void retain(){++refs;}void release(){--refs;}};
class Base{public:IOReturn getAttributeForConnection(IOIndex,IOSelect,std::uintptr_t*){return 77;}};
struct NVRMNVDAFramebuffer:OSObject,Base{
using super=Base; bool fDpyLost=false,fHidden=false,fInternal=false,fConnectFired=false; volatile int fConnectOwed=0; unsigned fEdidSize=0,fIndex=0; UInt8 fEdid[256]={};
volatile int fStopping=0; thread_call_t fConnectNotify=reinterpret_cast<void*>(1);
struct{void(*proc)(void*,void*);void*target;void*ref;}fConnect{}; unsigned scheduled=0;std::uint64_t deadline=0;
void scheduleCall(thread_call_t,std::uint64_t d){++scheduled;deadline=d;retain();}
IOReturn getAttributeForConnection(IOIndex,IOSelect,std::uintptr_t*); IOReturn getDDCBlock(IOIndex,UInt32,IOSelect,IOOptionBits,UInt8*,IOByteCount*);
void notifyConnectionChanged(unsigned); static void connectNotifyFire(thread_call_param_t,thread_call_param_t);
};
class NVRMCallReference{OSObject*p;public:explicit NVRMCallReference(OSObject*v):p(v){}~NVRMCallReference(){p->release();}};
static int OSAddAtomic(int,volatile int*v){return *v;}
static bool OSCompareAndSwap(int o,int n,volatile int*v){if(*v!=o)return false;*v=n;return true;}
'''
checks = r'''
int main(){NVRMNVDAFramebuffer f;std::uintptr_t v=0;f.fEdidSize=128;
assert(f.getAttributeForConnection(0,kConnectionEnable,&v)==kIOReturnSuccess&&v==1);
assert(f.getAttributeForConnection(0,kConnectionCheckEnable,&v)==kIOReturnSuccess&&v==1);
assert(f.getAttributeForConnection(0,99,&v)==77);f.fDpyLost=true;f.fEdidSize=0;
assert(f.getAttributeForConnection(0,kConnectionEnable,&v)==kIOReturnSuccess&&v==0);
assert(f.getAttributeForConnection(0,kConnectionCheckEnable,&v)==kIOReturnSuccess&&v==0);
assert(f.getAttributeForConnection(0,kConnectionSupportsHLDDCSense,&v)==kIOReturnUnsupported);
UInt8 out[128]={};IOByteCount n=128;assert(f.getDDCBlock(0,1,kIODDCBlockTypeEDID,0,out,&n)==kIOReturnUnsupported);
f.fDpyLost=false;f.fEdidSize=128;for(unsigned i=0;i<128;i++)f.fEdid[i]=(UInt8)i;n=128;
assert(f.getDDCBlock(0,1,kIODDCBlockTypeEDID,0,out,&n)==kIOReturnSuccess&&n==128&&out[127]==127);
n=127;assert(f.getDDCBlock(0,1,kIODDCBlockTypeEDID,0,out,&n)==kIOReturnBadArgument);
assert(f.getDDCBlock(0,0,kIODDCBlockTypeEDID,0,out,&n)==kIOReturnUnsupported);
assert(f.getDDCBlock(0,1,99,0,out,&n)==kIOReturnUnsupported);f.notifyConnectionChanged(500);
assert(f.scheduled==1&&f.deadline==500&&f.refs==2);unsigned calls=0;
f.fConnect.proc=[](void*t,void*r){++*static_cast<unsigned*>(t);assert(r==reinterpret_cast<void*>(7));};
f.fConnect.target=&calls;f.fConnect.ref=reinterpret_cast<void*>(7);NVRMNVDAFramebuffer::connectNotifyFire(&f,nullptr);
assert(calls==1&&f.fConnectFired&&f.refs==1);puts("PASS: extracted production connection, DDC, scheduling, callback methods");}
'''
with tempfile.TemporaryDirectory() as td:
    temp=pathlib.Path(td); cpp=temp/'check.cpp'; cpp.write_text(fixture+'\n'+attrs+'\n'+ddc+'\n'+notify+'\n'+callback+'\n'+checks,encoding='utf-8')
    subprocess.run(['clang++','-std=c++17','-Wall','-Wextra',str(cpp),'-o',str(temp/'check')],check=True)
    subprocess.run([str(temp/'check')],check=True)
print('PASS: hotplug transition path; omitted handles require successful offline query; callback and relight run outside display gate; scanout stays allocated')

# Run the production activation transaction against a KMS that can reject a
# modeset before commit or lose completion after the head has been programmed.
activation = extract(src, 'bool NVRMNVDAFramebuffer::activateStandby()')
assert hotplug.index('if (sl) IORecursiveLockUnlock(sl);') < hotplug.index('standby->activateStandby()')
assert 'if (standby->activateStandby()) standby->notifyConnectionChanged(100);' in hotplug
standby_fixture = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "nvrmfb_scanout_reserve.h"
using NvU32 = uint32_t;
using NvU64 = uint64_t;
using IOReturn = int;
constexpr unsigned kModeId = 1, kIOReturnSuccess = 0, kMillisecondScale = 1;
#define FBLOG(...) ((void)0)
struct NVRMDisplayGate { bool valid() const { return true; } };
struct NvKmsKapiDisplayMode { struct { unsigned hVisible, vVisible; } timings; };
struct Sink { bool connected = true, internal = false, vrr = true; unsigned headMask = 3,
    handle = 21, connector = 3, edidSize = 128; unsigned char edid[128] = {}; };
static Sink gDpy[2];
static int gNDpy = 2;
static unsigned gHeadsTaken = 1;
struct NVRMNVDAFramebuffer;
static NVRMNVDAFramebuffer *gFBs[2];
static int OSAddAtomic(int, int *v) { return *v; }
static void clock_interval_to_deadline(unsigned ms, unsigned, NvU64 *value) { *value = ms; }
struct NVRMNVDAFramebuffer {
    unsigned fIndex=1, fHead=0, fDisplay=0, fConnector=0, fPitchAlign=256;
    bool fStandby=true, fSubmissionFaulted=false, fOwnsHead=false, fDpyLost=true;
    bool fHaveKmsMode=false, fBootInDT=true, fInternal=false, fVrrSupported=false;
    int fStopping=0, fNDT=3, result=0, submissions=0, publications=0;
    bool loseCompletion=false, haveMode=true;
    unsigned fW=640, fH=480, fPitch=2560, fBootW=0, fBootH=0, fBootPitch=0;
    unsigned fScalerMaxW=0, fScalerMaxH=0, fRasterMaxW=0;
    NvU64 fMemBytes=32ull<<20, fAllocSize=fMemBytes, fSize=0, fModesAllocSize=0, fBlackLutDeadline=0;
    NvKmsKapiDisplayMode fMode{}, fBootMode{}, fKmsMode{};
    bool rmGpuReady() const { return true; }
    bool vrrAllowed() const { return true; }
    bool selectInitialMode(unsigned, NvU64 bytes, unsigned, NvKmsKapiDisplayMode &mode) {
        assert(bytes == fMemBytes); mode.timings = {1920,1080}; return haveMode;
    }
    int switchMode(unsigned, NvKmsKapiDisplayMode mode, unsigned w, unsigned h, unsigned) {
        ++submissions;
        assert(fDpyLost && fStandby && fOwnsHead && fHead == 1 && gHeadsTaken == 3);
        if (loseCompletion) fSubmissionFaulted = true;
        if (!result) { fMode = mode; fW = w; fH = h; fPitch = w*4; }
        return result;
    }
    void computeScanoutCaps(unsigned) { fScalerMaxW=7680; fScalerMaxH=4320; fAllocSize=256ull<<20; }
    void takeEdid(const unsigned char *, unsigned bytes) { assert(fDpyLost && bytes == 128); }
    void publishTimingCaps() { assert(!fDpyLost && !fStandby); }
    void publishStartupTiming() {}
    void publishDisplayAudioProperties() { ++publications; }
    bool activateStandby();
};
'''
standby_checks = r'''
int main() {
    NVRMNVDAFramebuffer fb;
    gFBs[1] = &fb;
    gDpy[1].connected = false;
    assert(!fb.activateStandby());
    gDpy[1].connected = true;
    gDpy[1].headMask = 1;
    assert(!fb.activateStandby());
    gDpy[1].headMask = 3;
    fb.haveMode = false;
    assert(!fb.activateStandby() && fb.submissions == 0 && gHeadsTaken == 1);
    fb.haveMode = true;
    fb.result = -1;
    assert(!fb.activateStandby() && fb.fDpyLost && !fb.fOwnsHead && gHeadsTaken == 1);
    assert(fb.fDisplay == 0 && fb.fConnector == 0 && fb.publications == 0);
    fb.result = 0;
    assert(fb.activateStandby() && fb.fOwnsHead && !fb.fDpyLost && fb.fDisplay == 21);
    assert(fb.fBootW == 1920 && fb.fBootH == 1080 && fb.fBlackLutDeadline && fb.fVrrSupported);
    assert(fb.fAllocSize == fb.fMemBytes && fb.fScalerMaxW == 1920);
    assert(!fb.activateStandby() && fb.submissions == 2 && fb.publications == 1);

    NVRMNVDAFramebuffer fault;
    gFBs[1] = &fault;
    gHeadsTaken = 1;
    fault.result = -1; fault.loseCompletion = true;
    assert(!fault.activateStandby() && fault.fOwnsHead && gHeadsTaken == 3);
    assert(!fault.activateStandby() && fault.submissions == 1 && fault.publications == 0);
}
'''
with tempfile.TemporaryDirectory() as td:
    temp = pathlib.Path(td)
    cpp = temp / 'activate.cpp'
    cpp.write_text(standby_fixture + activation + standby_checks)
    binary = temp / 'activate'
    subprocess.run(['c++', '-std=c++17', '-I', str(here.parent.parent / 'kexts/NVRMFB/fb'),
                    str(cpp), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('PASS: reserved head activation, rejected modeset retry, duplicate event and lost completion')
