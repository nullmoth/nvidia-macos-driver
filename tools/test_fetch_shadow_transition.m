#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *kSource =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "vertex float4 v(uint i [[vertex_id]]) { float2 p=float2((i<<1)&2,i&2); return float4(p*2.0-1.0,0,1); }\n"
    "fragment float4 plain(constant float4 &colour [[buffer(0)]]) { return colour; }\n"
    "fragment float4 fetch(constant float4 &add [[buffer(0)]], float4 previous [[color(0)]]) { return previous+add; }\n";

typedef struct { int fetch; float value[4]; int rightHalf; } Draw;

static void expect(const Draw *draws, unsigned count, NSUInteger x, NSUInteger width, float out[4]) {
    memset(out, 0, 4 * sizeof(float));
    for (unsigned i = 0; i < count; i++) {
        if (draws[i].rightHalf && x < width / 2) continue;
        for (unsigned k = 0; k < 4; k++) out[k] = draws[i].fetch ? out[k] + draws[i].value[k] : draws[i].value[k];
    }
}

static unsigned verify(const uint8_t *pixels, size_t row, NSUInteger width, NSUInteger height, const Draw *draws, unsigned count) {
    unsigned bad = 0;
    for (NSUInteger y = 0; y < height; y++) for (NSUInteger x = 0; x < width; x++) {
        float want[4]; expect(draws, count, x, width, want);
        const uint8_t *p = pixels + y * row + 4 * x;
        const float got[4] = { p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f, p[3] / 255.0f };
        for (unsigned k = 0; k < 4; k++) bad += fabsf(got[k] - want[k]) > 0.01f;
    }
    return bad;
}

int main(int argc, char **argv) { @autoreleasepool {
    alarm(90); setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 2 || !dlopen(argv[1], RTLD_NOW | RTLD_LOCAL)) { fprintf(stderr, "plugin: %s\n", dlerror()); return 2; }
    io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    if (!accel) return 2;
    id<MTLDevice> device = ((id(*)(id, SEL, mach_port_t))objc_msgSend)([NSClassFromString(@"NVMTLDevice") alloc],
        NSSelectorFromString(@"initWithAcceleratorPort:"), accel);
    IOObjectRelease(accel);
    if (!device) return 2;
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:@(kSource) options:nil error:&error];
    if (!library) { fprintf(stderr, "library: %s\n", error.description.UTF8String); return 2; }
    id<MTLCommandQueue> queue = [device newCommandQueue];

    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"v"];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    descriptor.fragmentFunction = [library newFunctionWithName:@"plain"];
    id<MTLRenderPipelineState> plain = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    descriptor.fragmentFunction = [library newFunctionWithName:@"fetch"];
    id<MTLRenderPipelineState> fetch = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!plain || !fetch) { fprintf(stderr, "pipeline: %s\n", error.description.UTF8String); return 2; }

    const Draw plainFirst[] = {
        { 0, { 0.25f, 0.5f, 0.75f, 1.0f }, 0 }, { 1, { 0.25f, 0, 0, 0 }, 0 },
        { 0, { 0, 0, 0.5f, 1.0f }, 1 }, { 1, { 0.25f, 0.25f, 0, 0 }, 1 } };
    const Draw fetchFirst[] = {
        { 1, { 0.25f, 0.25f, 0.25f, 0.5f }, 0 }, { 0, { 0.5f, 0.25f, 0.25f, 1.0f }, 1 },
        { 1, { 0.25f, 0, 0, 0 }, 1 }, { 0, { 0.25f, 0.5f, 0.75f, 1.0f }, 0 }, { 1, { 0, 0.25f, 0, 0 }, 0 } };
    const struct { const char *name; const Draw *draws; unsigned count; } scenarios[] = {
        { "plain-then-fetch", plainFirst, 4 }, { "fetch-first", fetchFirst, 5 } };

    unsigned failures = 0, cases = 0;
    for (unsigned s = 0; s < 2; s++) for (unsigned padded = 0; padded < 2; padded++) for (unsigned load = 0; load < 2; load++) { @autoreleasepool {
        const NSUInteger width = padded ? 52 : 128, height = padded ? 37 : 64;
        const size_t row = (width * 4 + 63) & ~(size_t)63;
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(row), (id)kIOSurfaceAllocSize: @(row * height),
            (id)kIOSurfacePixelFormat: @(0x42475241) });
        if (!surface) return 2;
        IOSurfaceLock(surface, 0, NULL); memset(IOSurfaceGetBaseAddress(surface), 0, row * height); IOSurfaceUnlock(surface, 0, NULL);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:width height:height mipmapped:NO];
        td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:td iosurface:surface plane:0];
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:width height:height mipmapped:NO];
        dd.storageMode = MTLStorageModePrivate; dd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> depth = [device newTextureWithDescriptor:dd];
        if (!target || !depth) return 2;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = load ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore; pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        pass.depthAttachment.texture = depth; pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare; pass.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
        for (unsigned i = 0; i < scenarios[s].count; i++) {
            const Draw *draw = &scenarios[s].draws[i];
            [encoder setRenderPipelineState:draw->fetch ? fetch : plain];
            [encoder setFragmentBytes:draw->value length:sizeof draw->value atIndex:0];
            const NSUInteger half = width / 2;
            [encoder setScissorRect:(MTLScissorRect){ draw->rightHalf ? half : 0, 0, draw->rightHalf ? width - half : width, height }];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [encoder endEncoding]; [cb commit]; [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "command: %s\n", cb.error.description.UTF8String); return 2; }
        if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL)) return 2;
        const unsigned bad = verify(IOSurfaceGetBaseAddress(surface), IOSurfaceGetBytesPerRow(surface), width, height, scenarios[s].draws, scenarios[s].count);
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
        printf("scenario=%s padded=%u load=%u errors=%u\n", scenarios[s].name, padded, load, bad);
        failures += !!bad; cases++; CFRelease(surface);
    } }
    printf("%s: %u cases, %u failures\n", failures ? "FAIL" : "PASS", cases, failures);
    return failures ? 1 : 0;
} }
