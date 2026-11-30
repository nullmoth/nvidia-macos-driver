// clang -fobjc-arc -O2 tools/test_storage16_offset_gpu.m -o storage16-offset \
//   -framework Foundation -framework Metal -framework IOKit
// ./storage16-offset /path/to/NVMTLDriver
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>

static void require(BOOL condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(2);
    }
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        require(argc == 2, "supply a Metal driver executable");
        require(dlopen(argv[1], RTLD_NOW | RTLD_LOCAL) != NULL, dlerror());
        io_service_t accelerator = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
        require(accelerator != MACH_PORT_NULL, "find NVAccel");
        id<MTLDevice> device = ((id (*)(id, SEL, mach_port_t))objc_msgSend)(
            [NSClassFromString(@"NVMTLDevice") alloc], NSSelectorFromString(@"initWithAcceleratorPort:"), accelerator);
        IOObjectRelease(accelerator);
        require(device != nil, "create private Metal device");

        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:
            @"#include <metal_stdlib>\nusing namespace metal;\n"
             "kernel void rewrite(const device ushort *src [[buffer(0)]], device ushort *dst [[buffer(1)]],"
             " constant uint &n [[buffer(2)]], uint tid [[thread_position_in_grid]]) {"
             " if (tid >= n) return; uint i = 3 * tid;"
             " ushort a = src[i], b = src[i + 1], c = src[i + 2];"
             " dst[i] = c; dst[i + 1] = a; dst[i + 2] = b; }"
            options:nil error:&error];
        if (!library) NSLog(@"%@", error);
        require(library != nil, "compile shader");
        id<MTLComputePipelineState> pipeline =
            [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"rewrite"] error:&error];
        if (!pipeline) NSLog(@"%@", error);
        require(pipeline != nil, "create compute pipeline");

        enum { capacity = 1024 };
        const uint32_t primitives = 73;
        const uint16_t canary = 0x3a3a;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        uint16_t input[capacity];
        for (unsigned i = 0; i < capacity; ++i) input[i] = 1000 + i;
        unsigned failures = 0;
        for (unsigned srcOffset = 0; srcOffset < 8; ++srcOffset) {
            for (unsigned dstOffset = 0; dstOffset < 8; ++dstOffset) {
                id<MTLBuffer> src = [device newBufferWithBytes:input length:sizeof input options:MTLResourceStorageModeShared];
                id<MTLBuffer> dst = [device newBufferWithLength:sizeof input options:MTLResourceStorageModeShared];
                require(src && dst, "allocate buffers");
                memset(dst.contents, canary & 255, sizeof input);
                id<MTLCommandBuffer> command = [queue commandBuffer];
                id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
                [encoder setComputePipelineState:pipeline];
                [encoder setBuffer:src offset:srcOffset * sizeof(uint16_t) atIndex:0];
                [encoder setBuffer:dst offset:dstOffset * sizeof(uint16_t) atIndex:1];
                [encoder setBytes:&primitives length:sizeof primitives atIndex:2];
                [encoder dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [encoder endEncoding];
                [command commit];
                [command waitUntilCompleted];
                require(command.status == MTLCommandBufferStatusCompleted, "complete compute dispatch");

                const uint16_t *output = dst.contents;
                unsigned mismatches = 0;
                for (unsigned i = 0; i < capacity; ++i) {
                    uint16_t expected = canary;
                    if (i >= dstOffset && i < dstOffset + 3 * primitives) {
                        const unsigned at = i - dstOffset;
                        expected = input[srcOffset + (at / 3) * 3 + (at + 2) % 3];
                    }
                    mismatches += output[i] != expected;
                }
                if (mismatches || memcmp(input, src.contents, sizeof input) != 0) {
                    ++failures;
                    printf("FAIL: source offset %u, destination offset %u, %u wrong elements\n",
                           2 * srcOffset, 2 * dstOffset, mismatches);
                }
            }
        }
        printf("%u of 64 buffer offset cases passed\n", 64 - failures);
        return failures != 0;
    }
}
