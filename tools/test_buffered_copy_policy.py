#!/usr/bin/env python3
"""Test framebuffer GPU-copy policy on PCI registry fixtures and both explicit overrides."""
from rotation.test_support import FB, method, run

policy = method(FB, 'static bool nvrmCopyGpuProvider(')
start = method(FB, 'bool NVRMNVDAFramebuffer::start(IOService *provider)')
assert start.index('PE_parse_boot_argn("nvrmfbcopyflip"') < start.index('if (fCopyPresent) {')
assert 'if (nvrmCopyGpuProvider(provider)) setProperty(NVRM_COPY_PRESENT_VRAM_PROPERTY' in start
assert 'static int gCopyPresentGpu = NVRM_COPY_GPU_DEFAULT != 0;' in FB
default = FB[FB.index('#ifndef NVRM_COPY_GPU_DEFAULT'):].split('#endif', 1)[0] + '#endif\n'
fixture = r'''
#include <cassert>
#include <cstring>
using NvU32 = unsigned;
#define nvu_copy memcpy
#define OSDynamicCast(type,p) (p)
struct OSData {
    unsigned id, length=4;
    unsigned getLength(){ return length; }
    void *getBytesNoCopy(){ return &id; }
};
struct IOService {
    IOService *parent;
    bool pci;
    OSData *v, *d;
    IOService *getProvider(){ return parent; }
    bool metaCast(const char *s){ return pci && !strcmp(s,"IOPCIDevice"); }
    OSData *getProperty(const char *s){ return !strcmp(s,"vendor-id") ? v : d; }
};
'''
checks = r'''
int main() {
    static_assert(NVRM_COPY_GPU_DEFAULT==EXPECTED);
    OSData v{0x10de}, d{0x2206};
    IOService pci{nullptr,true,&v,&d}, fb{&pci,false,nullptr,nullptr};
    bool forced=EXPECTED==1;
    assert(nvrmCopyGpuProvider(&fb)==(EXPECTED!=0));
    assert(nvrmCopyGpuProvider(nullptr)==forced);
    d.id++; assert(nvrmCopyGpuProvider(&fb)==forced);
    d.id--; v.id++; assert(nvrmCopyGpuProvider(&fb)==forced);
    v.id--; d.length=2; assert(nvrmCopyGpuProvider(&fb)==forced);
    pci.d=nullptr; assert(nvrmCopyGpuProvider(&fb)==forced);
}
'''
for mode in (2, 0, 1):
    override = '' if mode == 2 else f'#define NVRM_COPY_GPU_DEFAULT {mode}\n'
    run(override + f'#define EXPECTED {mode}\n' + default + fixture + policy + checks)
print('PASS: buffered GPU copy defaults and explicit build overrides')
