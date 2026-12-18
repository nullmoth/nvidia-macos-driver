#!/usr/bin/env python3
"""A mipmapped tiled texture made from a buffer must have all its levels, not only level 0.

newTiledTextureWithDescriptor: copies the buffer into an ordinary texture when the linear view is refused, which a
mipmapped one always is. The buffer holds level 0 only. WindowServer wraps app icons this way as RGBA16Float, and
Spotlight draws them smaller than level 0, so empty smaller levels made the icons invisible (#676).
This runs the plugin's own method with the device, the upload and the Vulkan mip blit stubbed. An optional path checks
another revision of plugin/NVMTLObjects.m; the control is the same method without the mip step."""
import pathlib, re, subprocess, sys, tempfile

R = pathlib.Path(__file__).resolve().parents[1]
source = (pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else R / "plugin/NVMTLObjects.m").read_text()
METHOD = "- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)d offset:"
HELPER = "static BOOL nvmtl_mips_after_copy(MTLPixelFormat f) {"
MIPS = re.compile(r"    if \(c && d\.mipmapLevelCount > 1.*?\n    }\n", re.S)


def block(signature):
    start = source.find(signature)
    if start < 0:
        return ""
    at = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[at] == "{") - (source[at] == "}")
        at += 1
    return source[start:at] + "\n"


FIXTURE = r'''
#import <Metal/Metal.h>
#include <stdio.h>
#define nvlog(...) (logged++)
typedef struct { unsigned mips, filled; } nvk_image;
typedef struct { int unused; } nvk_queue;
typedef struct { size_t size; } nvk_buffer;
static int logged, generated, fail, bad;
static nvk_queue texture_queue;
static int nvmtl_vk_image_gen_mipmaps(nvk_queue *q, nvk_image *i) {
    generated++;
    if (q != &texture_queue) { printf("FAIL the levels are made on another queue than the texture's\n"); bad++; }
    if (fail) return -1;
    i->filled = (1u << i->mips) - 1; return 0;
}
@interface NVMTLTexture : NSObject { @public nvk_image _i; nvk_queue *_q; } @end
@implementation NVMTLTexture
- (nvk_image *)nvi { return &_i; }
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)l withBytes:(const void *)b bytesPerRow:(NSUInteger)n { _i.filled |= 1u << l; }
@end
@interface Device : NSObject @end
@implementation Device
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d {
    NVMTLTexture *t = [NVMTLTexture new]; t->_i.mips = (unsigned)d.mipmapLevelCount; t->_q = &texture_queue; return t;
}
@end
@interface NVMTLBuffer : NSObject { @public nvk_buffer _b; NSMutableData *_bytes; Device *_dev; } @end
HELPER_SOURCE
@implementation NVMTLBuffer
- (id)device { return _dev; }
- (void *)contents { return _bytes.mutableBytes; }
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)o bytesPerRow:(NSUInteger)b { return nil; }
METHOD_SOURCE
@end
static NVMTLTexture *make(MTLPixelFormat f, BOOL mipmapped) {
    NVMTLBuffer *b = [NVMTLBuffer new]; b->_b.size = 128 * 1024; b->_dev = [Device new];
    b->_bytes = [NSMutableData dataWithLength:b->_b.size]; generated = logged = 0;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:128 height:128 mipmapped:mipmapped];
    return (NVMTLTexture *)[b newTiledTextureWithDescriptor:d offset:0 bytesPerRow:1024];
}
static void arm(const char *name, BOOL ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", name); bad += !ok; }
int main(void) { @autoreleasepool {
    NVMTLTexture *t = make(MTLPixelFormatRGBA16Float, YES);
    arm("every level of a mipmapped RGBA16Float copy is filled", t && t->_i.mips == 8 && t->_i.filled == 0xff);
    t = make(MTLPixelFormatRGB10A2Unorm, YES);
    arm("every level of a mipmapped RGB10A2 copy is filled", t && t->_i.filled == 0xff);
    t = make(MTLPixelFormatRGBA16Float, NO);
    arm("a copy with one level runs no mip blit", t && t->_i.filled == 1 && !generated);
    t = make(MTLPixelFormatBGRA8Unorm, YES);
    arm("an 8-bit copy is left to replaceRegion, which fills it", t && !generated);
    t = make(MTLPixelFormatRGBA16Uint, YES);
    arm("an integer copy, which a linear blit cannot filter, runs none", t && !generated);
    fail = 1; t = make(MTLPixelFormatRGBA16Float, YES);
    arm("a failed mip blit is logged and the copy is still returned", t && t->_i.filled == 1 && logged);
} return bad != 0; }
'''


def run(method):
    with tempfile.TemporaryDirectory() as tmp:
        src, exe = pathlib.Path(tmp, "t.m"), pathlib.Path(tmp, "t")
        src.write_text(FIXTURE.replace("HELPER_SOURCE", block(HELPER)).replace("METHOD_SOURCE", method))
        built = subprocess.run(["xcrun", "clang", "-fobjc-arc", "-Wno-objc-method-access", "-Wno-incompatible-pointer-types",
                                str(src), "-o", str(exe), "-framework", "Foundation", "-framework", "Metal"],
                               capture_output=True, text=True)
        if built.returncode:
            sys.exit(built.stderr[-3000:])
        return subprocess.run([str(exe)], capture_output=True, text=True)


method = block(METHOD)
result = run(method)
print(result.stdout, end="")
control = run(MIPS.sub("", method))
caught = "FAIL every level of a mipmapped RGBA16Float copy is filled" in control.stdout
print(("ok   " if caught else "FAIL ") + "control: without the mip step the smaller levels stay empty")
sys.exit(1 if result.returncode or not caught else 0)
