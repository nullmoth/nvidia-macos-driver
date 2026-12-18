// kmod_info.c - the kmod_info record Xcode generates for a Lilu plugin target: identifier/version must match
// Info.plist; libkmod's _start/_stop call _realmain/_antimain = the plugin's kern_start/kern_stop
// (Lilu Library/plugin_start.cpp, ADDPR(kern_start) = NMVegaAPUPlugin_kern_start).
#include <mach/mach_types.h>

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
extern kern_return_t NMVegaAPUPlugin_kern_start(kmod_info_t *ki, void *data);
extern kern_return_t NMVegaAPUPlugin_kern_stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(com.nullmoth.NMVegaAPU, "0.0.2", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = NMVegaAPUPlugin_kern_start;
__private_extern__ kmod_stop_func_t *_antimain = NMVegaAPUPlugin_kern_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
