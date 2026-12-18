// kmod_info.c - the kmod_info record Xcode would generate for an IOKit-only kext: identifier/version must equal
// Info.plist; no start/stop routines (the IOService personality does the work). Without it the kernel refuses the
// kext ("kexts must have a _kmod_info symbol", kmutil create on macOS 26.7.1 and 27.2).
#include <mach/mach_types.h>

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(com.nullmoth.NVRMLegacy, "1.0.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = 0;
__private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
