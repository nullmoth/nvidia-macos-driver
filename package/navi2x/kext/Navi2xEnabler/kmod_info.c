// kmod_info.c - the kmod_info record Xcode would generate: identifier/version must equal Info.plist.in;
// libkmod's _start/_stop call _realmain/_antimain = Lilu plugin_start.cpp's ADDPR(kern_start/kern_stop)
// (ADDPR(x) = PRODUCT_NAME_x, PRODUCT_NAME = Navi2xEnabler). Without it the kernel refuses the kext
// ("kexts must have a _kmod_info symbol", kmutil create on macOS 26.7.1).
#include <mach/mach_types.h>

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
extern kern_return_t Navi2xEnabler_kern_start(kmod_info_t *ki, void *data);
extern kern_return_t Navi2xEnabler_kern_stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(com.nullmoth.Navi2xEnabler, "0.1.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = Navi2xEnabler_kern_start;
__private_extern__ kmod_stop_func_t *_antimain = Navi2xEnabler_kern_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
