// LegacyMetalCompat: methods Apple's macOS 11 / 12 Intel Metal drivers call that newer Metal no longer has.
//
// -[MTLResourceAllocationInfo pageoffRequired]: a property of the class in macOS 11 (Metal.framework method lists:
// dirtySize, pageoffRequired, purgeable). macOS 26.7.1 still has the class but only copyWithZone:, encodeWithCoder: and
// initWithCoder: (measured), and 27.2 has the same gap, so -[MTLIGAccelBuffer newTextureWithDescriptor:offset:
// bytesPerRow:] in the Intel MTLDriver ends in "unrecognized selector" for any app that makes a texture from a buffer.
// The getter goes back answering NO (no page-offset requirement), and only when the class exists and does not answer
// it, so a system that still has the property is left exactly as it is.
#include <objc/runtime.h>

static signed char nm_pageoff_required(id self, SEL cmd) { (void)self; (void)cmd; return 0; }

__attribute__((constructor)) static void nm_legacy_metal_compat(void)
{
    Class c = objc_getClass("MTLResourceAllocationInfo");
    SEL s = sel_registerName("pageoffRequired");
    if (c && !class_getInstanceMethod(c, s))
        class_addMethod(c, s, (IMP)nm_pageoff_required, "c@:");
}
