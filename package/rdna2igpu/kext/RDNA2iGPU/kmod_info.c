// kmod_info.c - the kmod_info record Xcode would generate: identifier/version must equal Info.plist;
// libkmod's _start/_stop call _realmain/_antimain = Lilu plugin_start.cpp's ADDPR(kern_start/kern_stop)
// (ADDPR(x) = PRODUCT_NAME_x, PRODUCT_NAME = RDNA2iGPUPlugin, the IOClass in Info.plist).
#include <mach/mach_types.h>

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
extern kern_return_t RDNA2iGPUPlugin_kern_start(kmod_info_t *ki, void *data);
extern kern_return_t RDNA2iGPUPlugin_kern_stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(com.nullmoth.RDNA2iGPU, "0.1.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = RDNA2iGPUPlugin_kern_start;
__private_extern__ kmod_stop_func_t *_antimain = RDNA2iGPUPlugin_kern_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
