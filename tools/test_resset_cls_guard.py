#!/usr/bin/env python3
"""Verify NVMTLResSet argument validation avoids objc_getClassList and validates Obj-C classes safely."""
import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
objects = (root / "plugin/NVMTLObjects.m").read_text()

assert "objc_getClassList" not in objects, "objc_getClassList triggers realizeAllClasses() on Swift/Catalyst apps"
assert "objc_copyClassList" not in objects, "objc_copyClassList triggers realizeAllClasses() on Swift/Catalyst apps"

a = objects.index("#if defined(__x86_64__)\n#define NVMTL_OBJC_ISA_MASK")
b = objects.index("static NSMutableSet *nvmtl_identity_set(")
snippet = objects[a:b]

HARNESS = r'''
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include <mach/mach.h>
#include <dlfcn.h>
#include <malloc/malloc.h>
#include <stdatomic.h>
#include <stdint.h>
#include <assert.h>
static void nvlog(const char *fmt, ...) { (void)fmt; }
''' + snippet + r'''
@interface GuardTestObj : NSObject @end
@implementation GuardTestObj @end
int main(void) {
    @autoreleasepool {
        GuardTestObj *obj = [GuardTestObj new];
        assert(nvmtl_resset_arg_ok((__bridge const void *)obj, __builtin_return_address(0)) == YES);
        NSData *dat = [NSData dataWithBytes:"nv" length:2];
        assert(nvmtl_resset_arg_ok((__bridge const void *)dat, __builtin_return_address(0)) == YES);
        NSNumber *tagged = @42;
        assert(nvmtl_resset_arg_ok((__bridge const void *)tagged, __builtin_return_address(0)) == YES);
        Class dyn = objc_allocateClassPair([NSObject class], "GuardDynCls", 0);
        objc_registerClassPair(dyn);
        id dynObj = [dyn new];
        assert(nvmtl_resset_arg_ok((__bridge const void *)dynObj, __builtin_return_address(0)) == YES);
        assert(nvmtl_resset_arg_ok((__bridge const void *)[GuardTestObj class], __builtin_return_address(0)) == YES);
        assert(nvmtl_resset_arg_ok((__bridge const void *)object_getClass((id)[GuardTestObj class]), __builtin_return_address(0)) == YES);
        Class swiftRoot = NSClassFromString(@"Swift._SwiftObject") ?: NSClassFromString(@"_TtCs12_SwiftObject");
        if (swiftRoot) assert(nvmtl_cls_known((uintptr_t)(__bridge void *)swiftRoot) == YES);

        unsigned imgCount = 0;
        const char **imgs = objc_copyImageNames(&imgCount);
        const char *targets[] = { "Foundation", "CoreFoundation", "Metal", "QuartzCore", "IOSurface", "libdispatch", "libobjc" };
        int tested = 0, metaTested = 0;
        for (unsigned i = 0; i < imgCount; i++) {
            int match = 0;
            for (int t = 0; t < 7; t++) if (strstr(imgs[i], targets[t])) { match = 1; break; }
            if (!match) continue;
            unsigned cn = 0;
            const char **names = objc_copyClassNamesForImage(imgs[i], &cn);
            for (unsigned j = 0; j < cn; j++) {
                Class c = objc_lookUpClass(names[j]);
                if (!c) continue;
                assert(nvmtl_cls_known((uintptr_t)(__bridge void *)c) == YES);
                tested++;
                Class m = object_getClass((id)c);
                if (m) {
                    assert(nvmtl_cls_known((uintptr_t)(__bridge void *)m) == YES);
                    metaTested++;
                }
            }
            free(names);
        }
        free(imgs);
        assert(tested > 100 && metaTested == tested);

        assert(nvmtl_resset_arg_ok((const void *)0x12342, __builtin_return_address(0)) == NO);
        assert(nvmtl_resset_arg_ok((const void *)0xdeadbeef0000ULL, __builtin_return_address(0)) == NO);
        uintptr_t *fake = (uintptr_t *)calloc(16, sizeof(uintptr_t));
        fake[0] = 0xdeadbeef0000ULL;
        assert(nvmtl_resset_arg_ok((const void *)fake, __builtin_return_address(0)) == NO);
        fake[0] = 0x4141414141414140ULL;
        assert(nvmtl_resset_arg_ok((const void *)fake, __builtin_return_address(0)) == NO);
        fake[0] = (uintptr_t)(fake + 2);
        fake[2] = (uintptr_t)(fake + 4);
        fake[4] = (uintptr_t)(fake + 4);
        fake[5] = 0;
        assert(nvmtl_resset_arg_ok((const void *)fake, __builtin_return_address(0)) == NO);
        free(fake);

        printf("PASS: resset class guard (%d classes, %d metaclasses, 0 objc_getClassList)\n", tested, metaTested);
    }
    return 0;
}
'''

with tempfile.TemporaryDirectory() as td:
    src = pathlib.Path(td) / "guard.m"
    exe = pathlib.Path(td) / "guard"
    src.write_text(HARNESS)
    subprocess.run(
        ["xcrun", "clang", "-fobjc-arc", "-O2", "-Wall", "-Werror", "-fsanitize=address,undefined",
         str(src), "-o", str(exe), "-framework", "Foundation", "-framework", "Metal",
         "-framework", "QuartzCore", "-framework", "IOSurface"],
        check=True,
    )
    r = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
    print(r.stdout.strip())
