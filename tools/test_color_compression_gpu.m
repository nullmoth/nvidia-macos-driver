#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void require(BOOL ok, NSString *what)
{
    if (!ok) {
        fprintf(stderr, "%s\n", what.UTF8String);
        exit(1);
    }
}

static NSUInteger image_dimension(const char *text)
{
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    require(end != text && *end == '\0' && value >= 64 && value <= 4096,
            @"Image dimension must be between 64 and 4096");
    return value;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        alarm(45);
        require(argc == 2 || argc == 3 || argc == 5,
                @"Usage: test_color_compression_gpu NVMTLDriver|--system [rgba|bgra|storage [width height]]");
        const char *mode = argc >= 3 ? argv[2] : "rgba";
        const BOOL bgra = !strcmp(mode, "bgra");
        const BOOL storage = !strcmp(mode, "storage");
        require(bgra || storage || !strcmp(mode, "rgba"), @"Unknown image mode");
        id<MTLDevice> device = nil;
        if (!strcmp(argv[1], "--system")) {
            device = MTLCreateSystemDefaultDevice();
        } else {
            void *driver = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
            if (!driver) {
                fprintf(stderr, "%s\n", dlerror());
                return 1;
            }
            io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
            require(accel != IO_OBJECT_NULL, @"NVAccel unavailable");
            device = ((id(*)(id, SEL, mach_port_t))objc_msgSend)(
                [NSClassFromString(@"NVMTLDevice") alloc], NSSelectorFromString(@"initWithAcceleratorPort:"), accel);
            IOObjectRelease(accel);
        }
        require(device != nil, @"NVMTLDevice unavailable");
        require([device.name containsString:@"RTX 4050"], @"Metal selected a different GPU");
        Method textureMethod = class_getInstanceMethod(object_getClass(device), @selector(newTextureWithDescriptor:));
        Dl_info image;
        if (textureMethod && dladdr((const void *)method_getImplementation(textureMethod), &image) && image.dli_fname)
            printf("Metal texture implementation: %s\n", image.dli_fname);

        const MTLPixelFormat format = bgra ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
        const NSUInteger width = argc == 5 ? image_dimension(argv[3]) : 1024;
        const NSUInteger height = argc == 5 ? image_dimension(argv[4]) : 1024;
        const NSUInteger rowBytes = (4 * width + 255) & ~(NSUInteger)255;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                      width:width
                                                                                     height:height
                                                                                  mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        if (storage)
            desc.usage |= MTLTextureUsageShaderWrite;

        id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
        id<MTLBuffer> readback = [device newBufferWithLength:rowBytes * height options:MTLResourceStorageModeShared];
        require(texture && readback.contents, @"Texture or readback allocation failed");

        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vertex_main(uint id [[vertex_id]]) {\n"
             "    float2 p = float2((id << 1) & 2, id & 2);\n"
             "    return float4(p * 2.0 - 1.0, 0, 1);\n"
             "}\n"
             "fragment float4 fragment_main(float4 pos [[position]]) {\n"
             "    uint2 p = uint2(pos.xy);\n"
             "    return float4((p.x >> 2) & 255, (p.y >> 2) & 255, 128, 255) / 255.0;\n"
             "}\n"
            options:nil error:&error];
        require(library != nil, error.description ?: @"Shader compilation failed");
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [library newFunctionWithName:@"vertex_main"];
        pd.fragmentFunction = [library newFunctionWithName:@"fragment_main"];
        pd.colorAttachments[0].pixelFormat = format;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
        require(pipeline != nil, error.description ?: @"Pipeline creation failed");

        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> render = [cmd renderCommandEncoderWithDescriptor:pass];
        require(render != nil, @"Render encoder unavailable");
        [render setRenderPipelineState:pipeline];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render endEncoding];

        id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
        require(blit != nil, @"Blit encoder unavailable");
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(width, height, 1) toBuffer:readback destinationOffset:0
        destinationBytesPerRow:rowBytes destinationBytesPerImage:rowBytes * height];
        [blit endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        require(cmd.status == MTLCommandBufferStatusCompleted, cmd.error.description ?: @"GPU command failed");

        const uint8_t *pixels = readback.contents;
        for (NSUInteger y = 0; y < height; y++) {
            for (NSUInteger x = 0; x < width; x++) {
                const uint8_t *pixel = pixels + y * rowBytes + x * 4;
                if (pixel[bgra ? 2 : 0] != ((x >> 2) & 255) || pixel[1] != ((y >> 2) & 255) ||
                    pixel[bgra ? 0 : 2] != 128 || pixel[3] != 255) {
                    fprintf(stderr, "Pixel (%lu,%lu) differed: %u %u %u %u\n",
                            x, y, pixel[0], pixel[1], pixel[2], pixel[3]);
                    return 1;
                }
            }
        }
        printf("%s: %s%s, %lu pixels matched\n", device.name.UTF8String,
               bgra ? "BGRA8" : "RGBA8", storage ? " with ShaderWrite" : "", width * height);
        return 0;
    }
}
