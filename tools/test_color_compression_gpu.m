#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <math.h>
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

static NSString *const shader_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 position [[position]]; };\n"
     "vertex V vertex_main(uint id [[vertex_id]], constant float2 &depth [[buffer(0)]]) {\n"
     "    float2 p = float2((id << 1) & 2, id & 2);\n"
     "    float x = p.x * 2.0 - 1.0;\n"
     "    float z = depth.y > 0.5 ? (x + 1.0) * 0.5 : depth.x;\n"
     "    V out; out.position = float4(x, p.y * 2.0 - 1.0, z, 1); return out;\n"
     "}\n"
     "fragment float4 pattern_main(V in [[stage_in]]) {\n"
     "    uint2 p = uint2(in.position.xy);\n"
     "    return float4((p.x >> 2) & 255, (p.y >> 2) & 255, 128, 255) / 255.0;\n"
     "}\n"
     "fragment float4 near_main(V in [[stage_in]]) { return float4(0, 1, 0, 1); }\n"
     "fragment float4 far_main(V in [[stage_in]]) { return float4(1, 0, 0, 1); }\n";

typedef struct {
    id<MTLDevice> device;
    id<MTLLibrary> library;
    id<MTLCommandQueue> queue;
    NSUInteger width, height, row_bytes;
} Context;

static id<MTLRenderPipelineState> make_pipeline(Context *c, NSString *fragment, MTLPixelFormat color,
                                                MTLPixelFormat depth, NSUInteger samples)
{
    NSError *error = nil;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [c->library newFunctionWithName:@"vertex_main"];
    pd.fragmentFunction = [c->library newFunctionWithName:fragment];
    pd.colorAttachments[0].pixelFormat = color;
    pd.depthAttachmentPixelFormat = depth;
    if (depth == MTLPixelFormatDepth32Float_Stencil8 || depth == MTLPixelFormatDepth24Unorm_Stencil8)
        pd.stencilAttachmentPixelFormat = depth;
    pd.rasterSampleCount = samples;
    id<MTLRenderPipelineState> pipeline = [c->device newRenderPipelineStateWithDescriptor:pd error:&error];
    require(pipeline != nil, error.description ?: @"Pipeline creation failed");
    return pipeline;
}

static id<MTLTexture> make_target(Context *c, MTLPixelFormat format, NSUInteger samples, MTLTextureUsage extra)
{
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                    width:c->width
                                                                                   height:c->height
                                                                                mipmapped:NO];
    if (samples > 1) {
        desc.textureType = MTLTextureType2DMultisample;
        desc.sampleCount = samples;
    }
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | extra;
    id<MTLTexture> texture = [c->device newTextureWithDescriptor:desc];
    require(texture != nil, @"Render target allocation failed");
    return texture;
}

static void draw(id<MTLRenderCommandEncoder> render, id<MTLRenderPipelineState> pipeline, float depth, BOOL ramp)
{
    const float args[2] = {depth, ramp ? 1.0f : 0.0f};
    [render setRenderPipelineState:pipeline];
    [render setVertexBytes:args length:sizeof args atIndex:0];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

static void copy_to_buffer(id<MTLCommandBuffer> cmd, id<MTLTexture> texture, id<MTLBuffer> buffer, NSUInteger row_bytes,
                           NSUInteger width, NSUInteger height, MTLBlitOption options)
{
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    require(blit != nil, @"Blit encoder unavailable");
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toBuffer:buffer destinationOffset:0
   destinationBytesPerRow:row_bytes destinationBytesPerImage:row_bytes * height options:options];
    [blit endEncoding];
}

static void finish(id<MTLCommandBuffer> cmd)
{
    [cmd commit];
    [cmd waitUntilCompleted];
    require(cmd.status == MTLCommandBufferStatusCompleted, cmd.error.description ?: @"GPU command failed");
}

static int check_pattern(Context *c, id<MTLBuffer> readback, BOOL bgra)
{
    const uint8_t *pixels = readback.contents;
    for (NSUInteger y = 0; y < c->height; y++) {
        for (NSUInteger x = 0; x < c->width; x++) {
            const uint8_t *pixel = pixels + y * c->row_bytes + x * 4;
            if (pixel[bgra ? 2 : 0] != ((x >> 2) & 255) || pixel[1] != ((y >> 2) & 255) ||
                pixel[bgra ? 0 : 2] != 128 || pixel[3] != 255) {
                fprintf(stderr, "Pixel (%lu,%lu) differed: %u %u %u %u\n",
                        x, y, pixel[0], pixel[1], pixel[2], pixel[3]);
                return 1;
            }
        }
    }
    return 0;
}

static int run_color(Context *c, BOOL bgra, BOOL storage)
{
    const MTLPixelFormat format = bgra ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
    id<MTLTexture> texture = make_target(c, format, 1, storage ? MTLTextureUsageShaderWrite : 0);
    id<MTLBuffer> readback = [c->device newBufferWithLength:c->row_bytes * c->height options:MTLResourceStorageModeShared];
    require(readback.contents != NULL, @"Readback allocation failed");
    id<MTLRenderPipelineState> pipeline = make_pipeline(c, @"pattern_main", format, MTLPixelFormatInvalid, 1);

    id<MTLCommandBuffer> cmd = [c->queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> render = [cmd renderCommandEncoderWithDescriptor:pass];
    require(render != nil, @"Render encoder unavailable");
    draw(render, pipeline, 0.5f, NO);
    [render endEncoding];
    copy_to_buffer(cmd, texture, readback, c->row_bytes, c->width, c->height, MTLBlitOptionNone);
    finish(cmd);
    if (check_pattern(c, readback, bgra))
        return 1;
    printf("%s: %s%s, %lu pixels matched\n", c->device.name.UTF8String,
           bgra ? "BGRA8" : "RGBA8", storage ? " with ShaderWrite" : "", c->width * c->height);
    return 0;
}

static int run_msaa(Context *c)
{
    const MTLPixelFormat format = MTLPixelFormatRGBA8Unorm;
    id<MTLTexture> multisample = make_target(c, format, 4, 0);
    id<MTLTexture> resolved = make_target(c, format, 1, 0);
    id<MTLTexture> reloaded = make_target(c, format, 1, 0);
    id<MTLBuffer> readback = [c->device newBufferWithLength:c->row_bytes * c->height options:MTLResourceStorageModeShared];
    require(readback.contents != NULL, @"Readback allocation failed");
    id<MTLRenderPipelineState> pattern = make_pipeline(c, @"pattern_main", format, MTLPixelFormatInvalid, 4);

    id<MTLCommandBuffer> cmd = [c->queue commandBuffer];
    MTLRenderPassDescriptor *first = [MTLRenderPassDescriptor renderPassDescriptor];
    first.colorAttachments[0].texture = multisample;
    first.colorAttachments[0].resolveTexture = resolved;
    first.colorAttachments[0].loadAction = MTLLoadActionClear;
    first.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    first.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
    id<MTLRenderCommandEncoder> render = [cmd renderCommandEncoderWithDescriptor:first];
    require(render != nil, @"Render encoder unavailable");
    draw(render, pattern, 0.5f, NO);
    [render endEncoding];

    MTLRenderPassDescriptor *second = [MTLRenderPassDescriptor renderPassDescriptor];
    second.colorAttachments[0].texture = multisample;
    second.colorAttachments[0].resolveTexture = reloaded;
    second.colorAttachments[0].loadAction = MTLLoadActionLoad;
    second.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    render = [cmd renderCommandEncoderWithDescriptor:second];
    require(render != nil, @"Render encoder unavailable");
    [render endEncoding];
    copy_to_buffer(cmd, resolved, readback, c->row_bytes, c->width, c->height, MTLBlitOptionNone);
    finish(cmd);
    if (check_pattern(c, readback, NO))
        return 1;

    cmd = [c->queue commandBuffer];
    copy_to_buffer(cmd, reloaded, readback, c->row_bytes, c->width, c->height, MTLBlitOptionNone);
    finish(cmd);
    if (check_pattern(c, readback, NO))
        return 1;
    printf("%s: RGBA8 4x MSAA resolved and reloaded, %lu pixels matched twice\n", c->device.name.UTF8String,
           c->width * c->height);
    return 0;
}

typedef struct {
    const char *mode;
    const char *name;
    MTLPixelFormat format;
    BOOL stencil;
    NSUInteger readback_bytes;
} DepthCase;

static const DepthCase depth_cases[] = {
    {"depth", "Depth32Float", MTLPixelFormatDepth32Float, NO, 4},
    {"depthstencil", "Depth32Float_Stencil8", MTLPixelFormatDepth32Float_Stencil8, YES, 4},
    {"depth16", "Depth16Unorm", MTLPixelFormatDepth16Unorm, NO, 2},
    {"depth24stencil", "Depth24Unorm_Stencil8", MTLPixelFormatDepth24Unorm_Stencil8, YES, 0},
};

static float stored_depth(const DepthCase *dc, const uint8_t *row, NSUInteger x)
{
    if (dc->readback_bytes == 2) {
        uint16_t value;
        memcpy(&value, row + x * 2, sizeof value);
        return value / 65535.0f;
    }
    float value;
    memcpy(&value, row + x * 4, sizeof value);
    return value;
}

static int run_depth(Context *c, const DepthCase *dc)
{
    const MTLPixelFormat color_format = MTLPixelFormatRGBA8Unorm;
    const MTLPixelFormat depth_format = dc->format;
    const BOOL stencil = dc->stencil;
    id<MTLTexture> color = make_target(c, color_format, 1, 0);
    id<MTLTexture> depth = make_target(c, depth_format, 1, 0);
    id<MTLBuffer> color_readback = [c->device newBufferWithLength:c->row_bytes * c->height
                                                          options:MTLResourceStorageModeShared];
    id<MTLBuffer> depth_readback = [c->device newBufferWithLength:c->row_bytes * c->height
                                                          options:MTLResourceStorageModeShared];
    require(color_readback.contents != NULL && depth_readback.contents != NULL, @"Readback allocation failed");
    id<MTLRenderPipelineState> far = make_pipeline(c, @"far_main", color_format, depth_format, 1);
    id<MTLRenderPipelineState> near = make_pipeline(c, @"near_main", color_format, depth_format, 1);
    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionLess;
    dsd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> less = [c->device newDepthStencilStateWithDescriptor:dsd];

    id<MTLCommandBuffer> cmd = [c->queue commandBuffer];
    MTLRenderPassDescriptor *first = [MTLRenderPassDescriptor renderPassDescriptor];
    first.colorAttachments[0].texture = color;
    first.colorAttachments[0].loadAction = MTLLoadActionClear;
    first.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    first.colorAttachments[0].storeAction = MTLStoreActionStore;
    first.depthAttachment.texture = depth;
    first.depthAttachment.loadAction = MTLLoadActionClear;
    first.depthAttachment.clearDepth = 1.0;
    first.depthAttachment.storeAction = MTLStoreActionStore;
    if (stencil) {
        first.stencilAttachment.texture = depth;
        first.stencilAttachment.loadAction = MTLLoadActionClear;
        first.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    id<MTLRenderCommandEncoder> render = [cmd renderCommandEncoderWithDescriptor:first];
    require(render != nil, @"Render encoder unavailable");
    [render setDepthStencilState:less];
    draw(render, far, 0.5f, NO);
    [render endEncoding];

    MTLRenderPassDescriptor *second = [MTLRenderPassDescriptor renderPassDescriptor];
    second.colorAttachments[0].texture = color;
    second.colorAttachments[0].loadAction = MTLLoadActionLoad;
    second.colorAttachments[0].storeAction = MTLStoreActionStore;
    second.depthAttachment.texture = depth;
    second.depthAttachment.loadAction = MTLLoadActionLoad;
    second.depthAttachment.storeAction = MTLStoreActionStore;
    if (stencil) {
        second.stencilAttachment.texture = depth;
        second.stencilAttachment.loadAction = MTLLoadActionLoad;
        second.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    render = [cmd renderCommandEncoderWithDescriptor:second];
    require(render != nil, @"Render encoder unavailable");
    [render setDepthStencilState:less];
    draw(render, near, 0.0f, YES);
    [render endEncoding];
    copy_to_buffer(cmd, color, color_readback, c->row_bytes, c->width, c->height, MTLBlitOptionNone);
    if (dc->readback_bytes)
        copy_to_buffer(cmd, depth, depth_readback, c->row_bytes, c->width, c->height,
                       stencil ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone);
    finish(cmd);

    const uint8_t *pixels = color_readback.contents;
    const uint8_t *depths = depth_readback.contents;
    const double boundary = c->width / 2.0;
    for (NSUInteger y = 0; y < c->height; y++) {
        for (NSUInteger x = 0; x < c->width; x++) {
            const double center = x + 0.5;
            if (fabs(center - boundary) < 1.0)
                continue;
            const BOOL near_side = center < boundary;
            const float ramp = (float)(center / c->width);
            const float want_depth = near_side ? ramp : 0.5f;
            const uint8_t *pixel = pixels + y * c->row_bytes + x * 4;
            const float got_depth = dc->readback_bytes ? stored_depth(dc, depths + y * c->row_bytes, x) : want_depth;
            const float tolerance = dc->readback_bytes == 2 ? 2.0f / 65535.0f : 1e-4f;
            const BOOL color_ok = near_side ? (pixel[0] == 0 && pixel[1] == 255 && pixel[2] == 0)
                                            : (pixel[0] == 255 && pixel[1] == 0 && pixel[2] == 0);
            if (!color_ok || pixel[3] != 255 || fabsf(got_depth - want_depth) > tolerance) {
                fprintf(stderr, "Pixel (%lu,%lu) differed: color %u %u %u %u depth %.6f (want %.6f)\n",
                        x, y, pixel[0], pixel[1], pixel[2], pixel[3], got_depth, want_depth);
                return 1;
            }
        }
    }
    printf("%s: %s depth test across two passes, color%s matched\n", c->device.name.UTF8String, dc->name,
           dc->readback_bytes ? " and depth" : "");
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        alarm(45);
        require(argc == 2 || argc == 3 || argc == 5,
                @"Usage: test_color_compression_gpu NVMTLDriver|--system "
                 "[rgba|bgra|storage|msaa|depth|depthstencil|depth16|depth24stencil [width height]]");
        const char *mode = argc >= 3 ? argv[2] : "rgba";
        const char *modes[] = {"rgba", "bgra", "storage", "msaa", "depth", "depthstencil", "depth16", "depth24stencil"};
        BOOL known = NO;
        for (size_t i = 0; i < sizeof modes / sizeof *modes; i++)
            known |= !strcmp(mode, modes[i]);
        require(known, @"Unknown image mode");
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
        require([device.name containsString:@"NVIDIA"], @"Metal selected a non-NVIDIA GPU");
        Method textureMethod = class_getInstanceMethod(object_getClass(device), @selector(newTextureWithDescriptor:));
        Dl_info image;
        if (textureMethod && dladdr((const void *)method_getImplementation(textureMethod), &image) && image.dli_fname)
            printf("Metal texture implementation: %s\n", image.dli_fname);

        Context c = {.device = device};
        c.width = argc == 5 ? image_dimension(argv[3]) : 1024;
        c.height = argc == 5 ? image_dimension(argv[4]) : 1024;
        c.row_bytes = (4 * c.width + 255) & ~(NSUInteger)255;
        NSError *error = nil;
        c.library = [device newLibraryWithSource:shader_source options:nil error:&error];
        require(c.library != nil, error.description ?: @"Shader compilation failed");
        c.queue = [device newCommandQueue];

        if (!strcmp(mode, "msaa"))
            return run_msaa(&c);
        for (size_t i = 0; i < sizeof depth_cases / sizeof *depth_cases; i++)
            if (!strcmp(mode, depth_cases[i].mode))
                return run_depth(&c, &depth_cases[i]);
        return run_color(&c, !strcmp(mode, "bgra"), !strcmp(mode, "storage"));
    }
}
