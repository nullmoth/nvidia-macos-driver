// Exercise NVMTL depth/stencil attachment validation on a process-local candidate plugin.
// clang -fobjc-arc -framework Foundation -framework Metal -framework IOKit \
//   tools/test_depth_stencil_attachments.m -o /tmp/test_depth_stencil_attachments
// /tmp/test_depth_stencil_attachments /absolute/path/to/NVMTLDriver
// /tmp/test_depth_stencil_attachments --native
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#include "../plugin/nvmtl_ds_range.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require(BOOL value, NSString *message) {
    if (!value) {
        fprintf(stderr, "FAIL: %s\n", message.UTF8String);
        exit(2);
    }
}

static id<MTLTexture> makeTexture(id<MTLDevice> device, MTLPixelFormat format,
                                  NSUInteger width, NSUInteger height, BOOL mipmapped) {
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                          width:width
                                                                                         height:height
                                                                                      mipmapped:mipmapped];
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    descriptor.storageMode = MTLStorageModePrivate;
    return [device newTextureWithDescriptor:descriptor];
}

static id<MTLTexture> makeArrayTexture(id<MTLDevice> device, MTLPixelFormat format,
                                       NSUInteger width, NSUInteger height, NSUInteger arrayLength,
                                       MTLTextureType type) {
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
    descriptor.textureType = type;
    descriptor.pixelFormat = format;
    descriptor.width = width;
    descriptor.height = height;
    descriptor.arrayLength = arrayLength;
    descriptor.mipmapLevelCount = 1;
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    descriptor.storageMode = MTLStorageModePrivate;
    return [device newTextureWithDescriptor:descriptor];
}

static id<MTLTexture> makeMultisampleTexture(id<MTLDevice> device, MTLPixelFormat format,
                                             NSUInteger width, NSUInteger height, NSUInteger samples) {
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
    descriptor.textureType = MTLTextureType2DMultisample;
    descriptor.pixelFormat = format;
    descriptor.width = width;
    descriptor.height = height;
    descriptor.sampleCount = samples;
    descriptor.mipmapLevelCount = 1;
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    descriptor.storageMode = MTLStorageModePrivate;
    return [device newTextureWithDescriptor:descriptor];
}

typedef struct {
    NSUInteger depthLevel, depthSlice, depthPlane;
    NSUInteger stencilLevel, stencilSlice, stencilPlane;
    NSUInteger renderTargetArrayLength;
    id<MTLTexture> depthResolve, stencilResolve;
    NSUInteger depthResolveLevel, depthResolveSlice, depthResolvePlane;
    NSUInteger stencilResolveLevel, stencilResolveSlice, stencilResolvePlane;
    BOOL verifyStencilResolve;
} CaseOptions;

static BOOL runCase(id<MTLDevice> device, id<MTLCommandQueue> queue,
                    id<MTLTexture> depth, id<MTLTexture> stencil,
                    MTLPixelFormat depthFormat, MTLPixelFormat stencilFormat,
                    NSString *label, BOOL expectRefusal, NSString *refusalNeedle,
                    const CaseOptions *options) {
    NSError *error = nil;
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "struct V { float4 p [[position]]; };\n"
        "vertex V vs(uint i [[vertex_id]]) { float2 p[3]={{-1,-1},{3,-1},{-1,3}}; V o; o.p=float4(p[i],0.25,1); return o; }\n"
        "fragment float4 fs() { return float4(0,1,0,1); }";
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    require(library != nil, [NSString stringWithFormat:@"%@ shader compilation", label]);

    MTLRenderPipelineDescriptor *pipelineDescriptor = [MTLRenderPipelineDescriptor new];
    pipelineDescriptor.vertexFunction = [library newFunctionWithName:@"vs"];
    pipelineDescriptor.fragmentFunction = [library newFunctionWithName:@"fs"];
    pipelineDescriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pipelineDescriptor.depthAttachmentPixelFormat = depthFormat;
    pipelineDescriptor.stencilAttachmentPixelFormat = stencilFormat;
    pipelineDescriptor.rasterSampleCount = MAX(1u, (uint32_t)depth.sampleCount);
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pipelineDescriptor error:&error];
    require(pipeline != nil, [NSString stringWithFormat:@"%@ pipeline creation: %@", label, error.description]);

    MTLStencilDescriptor *writeStencil = [MTLStencilDescriptor new];
    writeStencil.stencilCompareFunction = MTLCompareFunctionAlways;
    writeStencil.stencilFailureOperation = MTLStencilOperationKeep;
    writeStencil.depthFailureOperation = MTLStencilOperationKeep;
    writeStencil.depthStencilPassOperation = MTLStencilOperationReplace;
    writeStencil.readMask = 0xff;
    writeStencil.writeMask = 0xff;
    MTLDepthStencilDescriptor *writeDescriptor = [MTLDepthStencilDescriptor new];
    writeDescriptor.depthCompareFunction = MTLCompareFunctionAlways;
    writeDescriptor.depthWriteEnabled = NO;
    writeDescriptor.frontFaceStencil = writeStencil;
    writeDescriptor.backFaceStencil = writeStencil;
    id<MTLDepthStencilState> writeState = [device newDepthStencilStateWithDescriptor:writeDescriptor];
    require(writeState != nil, @"create stencil write state");

    MTLStencilDescriptor *testStencil = [MTLStencilDescriptor new];
    testStencil.stencilCompareFunction = MTLCompareFunctionEqual;
    testStencil.stencilFailureOperation = MTLStencilOperationKeep;
    testStencil.depthFailureOperation = MTLStencilOperationKeep;
    testStencil.depthStencilPassOperation = MTLStencilOperationKeep;
    testStencil.readMask = 0xff;
    testStencil.writeMask = 0;
    MTLDepthStencilDescriptor *testDescriptor = [MTLDepthStencilDescriptor new];
    testDescriptor.depthCompareFunction = MTLCompareFunctionAlways;
    testDescriptor.depthWriteEnabled = NO;
    testDescriptor.frontFaceStencil = testStencil;
    testDescriptor.backFaceStencil = testStencil;
    id<MTLDepthStencilState> testState = [device newDepthStencilStateWithDescriptor:testDescriptor];
    require(testState != nil, @"create stencil test state");

    const NSUInteger samples = MAX(1u, depth.sampleCount);
    id<MTLTexture> color = samples > 1 ? makeMultisampleTexture(device, MTLPixelFormatRGBA8Unorm, 4, 4, samples)
                                       : makeTexture(device, MTLPixelFormatRGBA8Unorm, 4, 4, NO);
    require(color != nil, @"create color target");
    id<MTLTexture> colorReadback = samples > 1 ? makeTexture(device, MTLPixelFormatRGBA8Unorm, 4, 4, NO) : color;
    require(colorReadback != nil, @"create color resolve target");
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].resolveTexture = samples > 1 ? colorReadback : nil;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = samples > 1 ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1,0,0,1);
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = 1;
    pass.stencilAttachment.storeAction = MTLStoreActionStore;
    pass.stencilAttachment.texture = stencil;
    pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.stencilAttachment.storeAction = MTLStoreActionStore;
    pass.stencilAttachment.clearStencil = 0;
    if (options) {
        pass.renderTargetArrayLength = options->renderTargetArrayLength ?: 1;
        pass.depthAttachment.level = options->depthLevel;
        pass.depthAttachment.slice = options->depthSlice;
        pass.depthAttachment.depthPlane = options->depthPlane;
        pass.stencilAttachment.level = options->stencilLevel;
        pass.stencilAttachment.slice = options->stencilSlice;
        pass.stencilAttachment.depthPlane = options->stencilPlane;
        if (options->depthResolve) {
            pass.depthAttachment.resolveTexture = options->depthResolve;
            pass.depthAttachment.resolveLevel = options->depthResolveLevel;
            pass.depthAttachment.resolveSlice = options->depthResolveSlice;
            pass.depthAttachment.resolveDepthPlane = options->depthResolvePlane;
            pass.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
        }
        if (options->stencilResolve) {
            pass.stencilAttachment.resolveTexture = options->stencilResolve;
            pass.stencilAttachment.resolveLevel = options->stencilResolveLevel;
            pass.stencilAttachment.resolveSlice = options->stencilResolveSlice;
            pass.stencilAttachment.resolveDepthPlane = options->stencilResolvePlane;
            pass.stencilAttachment.storeAction = MTLStoreActionMultisampleResolve;
        }
    }

    id<MTLCommandBuffer> commandBuffer = [queue commandBuffer];
    commandBuffer.label = label;
    id<MTLRenderCommandEncoder> encoder = [commandBuffer renderCommandEncoderWithDescriptor:pass];
    require(encoder != nil, [NSString stringWithFormat:@"%@ render encoder", label]);
    [encoder setRenderPipelineState:pipeline];
    [encoder setDepthStencilState:writeState];
    [encoder setStencilReferenceValue:0x5a];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];

    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = samples > 1 ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionStore;
    pass.depthAttachment.loadAction = MTLLoadActionLoad;
    pass.stencilAttachment.loadAction = MTLLoadActionLoad;
    id<MTLRenderCommandEncoder> testEncoder = [commandBuffer renderCommandEncoderWithDescriptor:pass];
    require(testEncoder != nil, [NSString stringWithFormat:@"%@ test encoder", label]);
    [testEncoder setRenderPipelineState:pipeline];
    [testEncoder setDepthStencilState:testState];
    [testEncoder setStencilReferenceValue:0x5a];
    [testEncoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [testEncoder endEncoding];
    id<MTLTexture> outputColor = colorReadback;
    if (options && options->verifyStencilResolve && options->stencilResolve && !expectRefusal) {
        id<MTLTexture> verifyColor = makeTexture(device, MTLPixelFormatRGBA8Unorm, 4, 4, NO);
        require(verifyColor != nil, @"create resolved-stencil verification color target");
        MTLRenderPassDescriptor *verifyPass = [MTLRenderPassDescriptor renderPassDescriptor];
        verifyPass.colorAttachments[0].texture = verifyColor;
        verifyPass.colorAttachments[0].loadAction = MTLLoadActionClear;
        verifyPass.colorAttachments[0].storeAction = MTLStoreActionStore;
        verifyPass.colorAttachments[0].clearColor = MTLClearColorMake(1,0,0,1);
        verifyPass.depthAttachment.texture = options->stencilResolve;
        verifyPass.depthAttachment.loadAction = MTLLoadActionLoad;
        verifyPass.depthAttachment.storeAction = MTLStoreActionStore;
        verifyPass.stencilAttachment.texture = options->stencilResolve;
        verifyPass.stencilAttachment.loadAction = MTLLoadActionLoad;
        verifyPass.stencilAttachment.storeAction = MTLStoreActionStore;
        MTLRenderPipelineDescriptor *singleSample = [MTLRenderPipelineDescriptor new];
        singleSample.vertexFunction = [library newFunctionWithName:@"vs"];
        singleSample.fragmentFunction = [library newFunctionWithName:@"fs"];
        singleSample.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        singleSample.depthAttachmentPixelFormat = depthFormat;
        singleSample.stencilAttachmentPixelFormat = stencilFormat;
        singleSample.rasterSampleCount = 1;
        id<MTLRenderPipelineState> verifyPipeline = [device newRenderPipelineStateWithDescriptor:singleSample error:&error];
        require(verifyPipeline != nil, [NSString stringWithFormat:@"%@ resolved-stencil verification pipeline: %@", label, error.description]);
        id<MTLRenderCommandEncoder> verifyEncoder = [commandBuffer renderCommandEncoderWithDescriptor:verifyPass];
        require(verifyEncoder != nil, [NSString stringWithFormat:@"%@ resolved-stencil verification encoder", label]);
        [verifyEncoder setRenderPipelineState:verifyPipeline];
        [verifyEncoder setDepthStencilState:testState];
        [verifyEncoder setStencilReferenceValue:0x5a];
        [verifyEncoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [verifyEncoder endEncoding];
        outputColor = verifyColor;
    }
    [commandBuffer commit];
    [commandBuffer waitUntilCompleted];

    if (expectRefusal) {
        NSString *detail = commandBuffer.error.localizedDescription ?: @"";
        BOOL refused = commandBuffer.status == MTLCommandBufferStatusError &&
            [detail containsString:refusalNeedle ?: @"separate backing images or nonmatching views"];
        printf("%s status=%lu error=%s %s\n", label.UTF8String, (unsigned long)commandBuffer.status,
               detail.UTF8String, refused ? "EXPECTED REFUSAL PASS" : "EXPECTED REFUSAL FAIL");
        return refused;
    }

    if (commandBuffer.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "%s command failed: %s\n", label.UTF8String, commandBuffer.error.description.UTF8String);
        return NO;
    }
    uint8_t pixel[4] = {0};
    [outputColor getBytes:pixel bytesPerRow:16 fromRegion:MTLRegionMake2D(2,2,1,1) mipmapLevel:0];
    BOOL passed = pixel[0] == 0 && pixel[1] == 255 && pixel[2] == 0 && pixel[3] == 255;
    printf("%s center=%u,%u,%u,%u %s\n", label.UTF8String, pixel[0], pixel[1], pixel[2], pixel[3],
           passed ? "PASS" : "FAIL");
    return passed;
}

static BOOL supportsMetal4(id<MTLDevice> device) {
    if (!device) return NO;
    if (@available(macOS 26.0, *)) return [device supportsFamily:MTLGPUFamilyMetal4];
    return NO;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        size_t cubeFaces = 0;
        require(nvmtl_ds_range_within(5, 1, 6), @"cube face 5 is inside a six-face image");
        require(!nvmtl_ds_range_within(5, 2, 6), @"cube face 5 plus two layers exceeds six faces");
        require(!nvmtl_ds_range_within(SIZE_MAX, 1, 6), @"NSUInteger-sized slice cannot wrap past the image");
        require(nvmtl_ds_cube_face_count(2, &cubeFaces) && cubeFaces == 12,
                @"two cube-array elements map to twelve image layers");
        require(!nvmtl_ds_cube_face_count(SIZE_MAX / 6u + 1u, &cubeFaces),
                @"cube-array face-count multiplication is overflow-safe");
        printf("range-guards cube-face=PASS face-span=PASS size-overflow=PASS cube-array=PASS\n");
        if (argc == 2 && strcmp(argv[1], "--native") == 0) {
            NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
            BOOL sawNative = NO;
            for (id<MTLDevice> native in devices) {
                NSString *className = NSStringFromClass(object_getClass(native));
                BOOL isWrapper = [className containsString:@"NVMTL"];
                printf("system-device=%s class=%s Apple2=%d Mac2=%d Metal4=%d native-reference=%s\n",
                       native.name.UTF8String, className.UTF8String,
                       [native supportsFamily:MTLGPUFamilyApple2], [native supportsFamily:MTLGPUFamilyMac2],
                       supportsMetal4(native), isWrapper ? "NO (NVMTL wrapper)" : "YES");
                sawNative |= !isWrapper;
            }
            if (!devices.count) printf("native-reference=UNAVAILABLE (MTLCopyAllDevices returned no devices)\n");
            else if (!sawNative) printf("native-reference=UNAVAILABLE (no non-NVMTL Metal device is exposed)\n");
            return 0;
        }
        require(argc == 2, @"usage: test_depth_stencil_attachments /path/to/candidate/NVMTLDriver | --native");

        require(dlopen(argv[1], RTLD_NOW | RTLD_LOCAL) != NULL,
                [NSString stringWithFormat:@"load candidate plugin: %s", dlerror()]);
        io_service_t accelerator = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
        require(accelerator != IO_OBJECT_NULL, @"find NVAccel for isolated device");
        id<MTLDevice> device = ((id (*)(id, SEL, mach_port_t))objc_msgSend)(
            [NSClassFromString(@"NVMTLDevice") alloc], NSSelectorFromString(@"initWithAcceleratorPort:"), accelerator);
        IOObjectRelease(accelerator);
        require(device != nil, @"create isolated candidate MTLDevice");
        id<MTLCommandQueue> queue = [device newCommandQueue];
        require(queue != nil, @"create command queue");
        printf("candidate-device=%s class=%s Apple2=%d Mac2=%d Metal4=%d\n", device.name.UTF8String,
               NSStringFromClass(object_getClass(device)).UTF8String,
               [device supportsFamily:MTLGPUFamilyApple2], [device supportsFamily:MTLGPUFamilyMac2],
               supportsMetal4(device));

        id<MTLTexture> combined = makeTexture(device, MTLPixelFormatDepth32Float_Stencil8, 4, 4, YES);
        require(combined != nil, @"create combined depth/stencil texture");
        BOOL combinedPassed = runCase(device, queue, combined, combined,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"combined-texture", NO, nil, NULL);

        id<MTLTexture> stencilView = [combined newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        require(stencilView != nil, @"create stencil aspect view of combined backing");
        BOOL sameBackingPassed = runCase(device, queue, combined, stencilView,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatX32_Stencil8,
            @"same-backing-stencil-view", NO, nil, NULL);

        CaseOptions mismatchedMip = { .stencilLevel = 1 };
        BOOL sameObjectMipRefused = runCase(device, queue, combined, combined,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"same-texture-mismatched-mip", YES, @"not representable by NVK's shared", &mismatchedMip);

        id<MTLTexture> array = makeArrayTexture(device, MTLPixelFormatDepth32Float_Stencil8, 4, 4, 2, MTLTextureType2DArray);
        require(array != nil, @"create two-layer combined depth/stencil texture");
        CaseOptions mismatchedSlice = { .stencilSlice = 1 };
        BOOL sameObjectSliceRefused = runCase(device, queue, array, array,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"same-texture-mismatched-slice", YES, @"not representable by NVK's shared", &mismatchedSlice);

        CaseOptions overflowSlice = { .depthSlice = NSUIntegerMax };
        BOOL overflowSliceRefused = runCase(device, queue, combined, combined,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"slice-index-overflow", YES, @"subresource index overflows", &overflowSlice);
        CaseOptions overflowLayers = { .renderTargetArrayLength = NSUIntegerMax };
        BOOL overflowLayersRefused = runCase(device, queue, combined, combined,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"layer-count-overflow", YES, @"renderTargetArrayLength exceeds", &overflowLayers);

        id<MTLTexture> cube = makeArrayTexture(device, MTLPixelFormatDepth32Float_Stencil8, 4, 4, 1, MTLTextureTypeCube);
        require(cube != nil, @"create combined depth/stencil cube");
        CaseOptions lastCubeFace = { .depthSlice = 5, .stencilSlice = 5 };
        BOOL cubeFacePassed = runCase(device, queue, cube, cube,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"cube-last-face", NO, nil, &lastCubeFace);
        CaseOptions pastCubeFace = { .depthSlice = 6, .stencilSlice = 6 };
        BOOL cubeOutOfRangeRefused = runCase(device, queue, cube, cube,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"cube-face-out-of-range", YES, @"slices exceed the selected texture view", &pastCubeFace);

        id<MTLTexture> cubeArray = makeArrayTexture(device, MTLPixelFormatDepth32Float_Stencil8, 4, 4, 2, MTLTextureTypeCubeArray);
        require(cubeArray != nil, @"create two-cube combined depth/stencil array");
        CaseOptions secondCubeFirstFace = { .depthSlice = 6, .stencilSlice = 6 };
        BOOL cubeArrayPassed = runCase(device, queue, cubeArray, cubeArray,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"cube-array-second-cube-first-face", NO, nil, &secondCubeFirstFace);

        id<MTLTexture> otherCombined = makeTexture(device, MTLPixelFormatDepth32Float_Stencil8, 4, 4, NO);
        require(otherCombined != nil, @"create second combined depth/stencil backing");
        id<MTLTexture> otherStencilView = [otherCombined newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        require(otherStencilView != nil, @"create stencil view of separate backing");
        BOOL separateRefused = runCase(device, queue, combined, otherStencilView,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatX32_Stencil8,
            @"separate-backing", YES, @"not representable by NVK's shared", NULL);

        id<MTLTexture> multisample = makeMultisampleTexture(device, MTLPixelFormatDepth32Float_Stencil8, 4, 4, 4);
        id<MTLTexture> resolveA = makeTexture(device, MTLPixelFormatDepth32Float_Stencil8, 4, 4, NO);
        id<MTLTexture> resolveB = makeTexture(device, MTLPixelFormatDepth32Float_Stencil8, 4, 4, NO);
        require(multisample && resolveA && resolveB, @"create multisample source and resolve targets");
        CaseOptions separateResolveTargets = { .depthResolve = resolveA, .stencilResolve = resolveB };
        BOOL separateResolveRefused = runCase(device, queue, multisample, multisample,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"separate-depth-stencil-resolve-targets", YES, @"simultaneous depth and stencil resolves", &separateResolveTargets);

        id<MTLTexture> resolveArray = makeArrayTexture(device, MTLPixelFormatDepth32Float_Stencil8, 4, 4, 2, MTLTextureType2DArray);
        require(resolveArray != nil, @"create depth/stencil resolve array");
        CaseOptions mismatchedResolveSlices = { .depthResolve = resolveArray, .stencilResolve = resolveArray, .stencilResolveSlice = 1 };
        BOOL mismatchedResolveSliceRefused = runCase(device, queue, multisample, multisample,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"mismatched-depth-stencil-resolve-slices", YES, @"simultaneous depth and stencil resolves", &mismatchedResolveSlices);

        id<MTLTexture> stencilResolveView = [resolveA newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        require(stencilResolveView != nil, @"create stencil aspect view of shared resolve target");
        CaseOptions sharedResolveView = { .depthResolve = resolveA, .stencilResolve = stencilResolveView };
        BOOL sharedResolveViewPassed = runCase(device, queue, multisample, multisample,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"same-backing-resolve-view", NO, nil, &sharedResolveView);

        CaseOptions depthOnlyResolve = { .depthResolve = resolveA };
        BOOL depthOnlyResolvePassed = runCase(device, queue, multisample, multisample,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"depth-only-resolve", NO, nil, &depthOnlyResolve);
        CaseOptions stencilOnlyResolve = { .stencilResolve = resolveA, .verifyStencilResolve = YES };
        BOOL stencilOnlyResolvePassed = runCase(device, queue, multisample, multisample,
            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
            @"stencil-only-resolve", NO, nil, &stencilOnlyResolve);

        printf("summary combined=%s same-backing-view=%s same-texture-mip-refused=%s same-texture-slice-refused=%s "
               "overflow-slice-refused=%s overflow-layers-refused=%s cube-last-face=%s cube-oob-refused=%s cube-array=%s "
               "separate-backing-refused=%s separate-resolve-refused=%s mismatched-resolve-slice-refused=%s "
               "same-backing-resolve-view=%s "
               "depth-only-resolve=%s stencil-only-resolve-readback=%s\n",
               combinedPassed ? "PASS" : "FAIL", sameBackingPassed ? "PASS" : "FAIL",
               sameObjectMipRefused ? "PASS" : "FAIL", sameObjectSliceRefused ? "PASS" : "FAIL",
               overflowSliceRefused ? "PASS" : "FAIL", overflowLayersRefused ? "PASS" : "FAIL",
               cubeFacePassed ? "PASS" : "FAIL", cubeOutOfRangeRefused ? "PASS" : "FAIL",
               cubeArrayPassed ? "PASS" : "FAIL", separateRefused ? "PASS" : "FAIL", separateResolveRefused ? "PASS" : "FAIL",
               mismatchedResolveSliceRefused ? "PASS" : "FAIL", sharedResolveViewPassed ? "PASS" : "FAIL",
               depthOnlyResolvePassed ? "PASS" : "FAIL", stencilOnlyResolvePassed ? "PASS" : "FAIL");
        return combinedPassed && sameBackingPassed && sameObjectMipRefused && sameObjectSliceRefused &&
            overflowSliceRefused && overflowLayersRefused && cubeFacePassed && cubeOutOfRangeRefused && cubeArrayPassed &&
            separateRefused && separateResolveRefused && mismatchedResolveSliceRefused &&
            sharedResolveViewPassed &&
            depthOnlyResolvePassed && stencilOnlyResolvePassed ? 0 : 1;
    }
}
