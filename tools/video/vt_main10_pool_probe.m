/* SPDX-License-Identifier: MIT
 * Isolated Main10 NVDEC -> IOSurface -> candidate Metal fragment probe.
 *
 * Usage:
 *   vt-main10-pool-probe /path/to/NVMTLDriver /path/to/libnvencvt.dylib input.mov [frames]
 *
 * All VideoToolbox registration is process-local. The candidate addon is loaded
 * by the explicit path and its exported decoder factory is registered under a
 * probe-only high-rating implementation identity, so the session cannot fall
 * back to Apple's HEVC decoder without failing the factory-call assertion.
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P010_POOL_MARKER_KEY CFSTR("org.nvmtl.p010.pool-frame.v1")

typedef void *VTVideoDecoderRef;
typedef OSStatus (*CandidateFactory)(FourCharCode, CFAllocatorRef, VTVideoDecoderRef *);
typedef OSStatus (*PrivateRegister)(FourCharCode, CFDictionaryRef, void *);
static CandidateFactory gCandidateFactory;
static _Atomic unsigned gCandidateFactoryCalls;
static unsigned long long gTotalPixelsChecked, gTotalChannelsChecked, gTotalChannelMismatches;

static void require(BOOL ok, const char *message) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", message); exit(2); }
}

static OSStatus probe_factory(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *out) {
    atomic_fetch_add_explicit(&gCandidateFactoryCalls, 1, memory_order_relaxed);
    return gCandidateFactory(codec, allocator, out);
}

@interface DecodedFrame : NSObject {
@public
    CVPixelBufferRef _pixelBuffer;
    CMTime _pts;
    uint32_t _surfaceID;
    uint32_t _seed;
    int32_t _useCountAtCallback;
}
- (instancetype)initWithPixelBuffer:(CVPixelBufferRef)pixelBuffer pts:(CMTime)pts;
@end

@implementation DecodedFrame
- (instancetype)initWithPixelBuffer:(CVPixelBufferRef)pixelBuffer pts:(CMTime)pts {
    self = [super init];
    if (!self) return nil;
    _pixelBuffer = (CVPixelBufferRef)CFRetain(pixelBuffer);
    _pts = pts;
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixelBuffer);
    _surfaceID = (uint32_t)IOSurfaceGetID(surface);
    _seed = IOSurfaceGetSeed(surface);
    _useCountAtCallback = IOSurfaceGetUseCount(surface);
    return self;
}
- (void)dealloc { if (_pixelBuffer) CFRelease(_pixelBuffer); }
@end

@interface ProbeState : NSObject {
@public
    NSMutableArray<DecodedFrame *> *_frames;
    NSMutableArray<NSValue *> *_submittedPTS;
    NSMutableArray<NSNumber *> *_submittedBatches;
    NSMutableArray<NSValue *> *_processedPTS;
    NSMutableArray<NSNumber *> *_processedSurfaceIDs;
    NSMutableArray<NSNumber *> *_processedSeeds;
    NSMutableArray<NSNumber *> *_processedBatchIDs;
    NSLock *_lock;
    unsigned _errors;
    unsigned _dropped;
    unsigned _width;
    unsigned _height;
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _pipeline;
}
@end

@implementation ProbeState
- (instancetype)init {
    self = [super init];
    if (self) {
        _frames = [NSMutableArray new]; _submittedPTS = [NSMutableArray new];
        _submittedBatches = [NSMutableArray new]; _processedPTS = [NSMutableArray new];
        _processedSurfaceIDs = [NSMutableArray new]; _processedSeeds = [NSMutableArray new];
        _processedBatchIDs = [NSMutableArray new]; _lock = [NSLock new];
    }
    return self;
}
@end

static uint64_t expected_marker(IOSurfaceRef surface, uint32_t seed) {
    return ((uint64_t)(uint32_t)IOSurfaceGetID(surface) << 32) | seed;
}

static BOOL surface_marker_matches(IOSurfaceRef surface, uint32_t seed) {
    CFTypeRef value = IOSurfaceCopyValue(surface, P010_POOL_MARKER_KEY);
    if (!value) return NO;
    BOOL matches = NO;
    if (CFGetTypeID(value) == CFNumberGetTypeID()) {
        int64_t encoded = 0;
        matches = CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, &encoded) &&
                  (uint64_t)encoded == expected_marker(surface, seed);
    }
    CFRelease(value);
    return matches;
}

static void output_callback(void *context, void *sourceFrameRefCon, OSStatus status,
                            VTDecodeInfoFlags infoFlags, CVImageBufferRef image,
                            CMTime pts, CMTime duration) {
    (void)sourceFrameRefCon; (void)duration;
    ProbeState *state = (__bridge ProbeState *)context;
    [state->_lock lock];
    if (status) {
        fprintf(stderr, "decode callback status=%d\n", (int)status);
        state->_errors++;
    } else if (!image) {
        state->_dropped += (infoFlags & kVTDecodeInfo_FrameDropped) != 0;
    } else {
        CVPixelBufferRef pixelBuffer = (CVPixelBufferRef)image;
        IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixelBuffer);
        if (!surface || CVPixelBufferGetWidth(pixelBuffer) != state->_width ||
            CVPixelBufferGetHeight(pixelBuffer) != state->_height ||
            CVPixelBufferGetPlaneCount(pixelBuffer) != 2 ||
            !surface_marker_matches(surface, IOSurfaceGetSeed(surface))) {
            fprintf(stderr, "callback output missing matching pool marker or P010 IOSurface\n");
            state->_errors++;
        } else {
            DecodedFrame *frame = [[DecodedFrame alloc] initWithPixelBuffer:pixelBuffer pts:pts];
            [state->_frames addObject:frame];
        }
    }
    [state->_lock unlock];
}

static id<MTLDevice> create_candidate_device(const char *pluginPath) {
    Class cls = NSClassFromString(@"NVMTLDevice");
    SEL selector = NSSelectorFromString(@"initWithAcceleratorPort:");
    require(cls != Nil && class_getInstanceMethod(cls, selector) != NULL,
            "candidate plugin exports NVMTLDevice initializer");
    Method method = class_getInstanceMethod(cls, selector);
    Dl_info origin = {0};
    require(dladdr((const void *)method_getImplementation(method), &origin) != 0 && origin.dli_fname,
            "resolve candidate device implementation image");
    char actual[PATH_MAX];
    require(realpath(origin.dli_fname, actual) != NULL, "resolve loaded Metal plugin path");
    char requested[PATH_MAX];
    require(realpath(pluginPath, requested) != NULL && !strcmp(requested, actual),
            "Metal device implementation comes from the explicit candidate plugin");

    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    require(service != IO_OBJECT_NULL, "find candidate NVAccel service");
    id allocated = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
    id<MTLDevice> device = ((id (*)(id, SEL, mach_port_t))objc_msgSend)(allocated, selector, service);
    IOObjectRelease(service);
    require(device != nil, "initialize candidate NVMTLDevice");
    return device;
}

static void install_candidate_decoder(void *addon, FourCharCode codec) {
    gCandidateFactory = (CandidateFactory)dlsym(addon, "NVDecVT_CreateInstance");
    require(gCandidateFactory != NULL, "candidate addon exports NVDecVT_CreateInstance");

    OSStatus registration = -1;
    typedef OSStatus (*ScopedRegistrar)(int, unsigned);
    typedef OSStatus (*DecoderRegistrar)(int);
    ScopedRegistrar scoped = (ScopedRegistrar)dlsym(addon, "NVEncVT_RegisterCodecs");
    if (scoped) {
        registration = scoped(1100, 1u); // decoder scope only
        printf("addon_registration=NVEncVT_RegisterCodecs(decoders) status=%d\n", (int)registration);
    } else {
        DecoderRegistrar decoders = (DecoderRegistrar)dlsym(addon, "NVEncVT_RegisterDecoders");
        require(decoders != NULL, "candidate addon exposes a process-local decoder registrar");
        registration = decoders(1100);
        printf("addon_registration=NVEncVT_RegisterDecoders status=%d\n", (int)registration);
    }
    require(registration == noErr, "register candidate addon decoders in this process");

    PrivateRegister privateRegister = (PrivateRegister)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
    require(privateRegister != NULL, "VideoToolbox private process-local decoder registrar is present");
    int rating = 1000000;
    CFNumberRef ratingNumber = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &rating);
    const void *keys[] = { CFSTR("CMClassImplementationID"), CFSTR("CMClassImplementationName"),
                           CFSTR("VTRating"), CFSTR("VTIsHardwareAccelerated") };
    const void *values[] = { CFSTR("org.codex.p010.pool-probe.hevc"),
                             CFSTR("NVEncVT isolated P010 probe"), ratingNumber, kCFBooleanTrue };
    CFDictionaryRef info = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 4,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    require(info != NULL && ratingNumber != NULL, "create process-local probe implementation identity");
    const OSStatus result = privateRegister(codec, info, (void *)probe_factory);
    CFRelease(info); CFRelease(ratingNumber);
    printf("probe_registration=VTRegisterVideoDecoderWithInfo codec=%08x status=%d\n", codec, (int)result);
    require(result == noErr, "register candidate factory under probe-only identity");
}

static NSData *hevc_config(CMFormatDescriptionRef format) {
    CFDictionaryRef extensions = CMFormatDescriptionGetExtensions(format);
    CFDictionaryRef atoms = extensions ? CFDictionaryGetValue(extensions,
        kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms) : NULL;
    CFDataRef data = atoms ? CFDictionaryGetValue(atoms, CFSTR("hvcC")) : NULL;
    if (!data) data = atoms ? CFDictionaryGetValue(atoms, CFSTR("HvcC")) : NULL;
    return data ? (__bridge NSData *)data : nil;
}

static void verify_main10(CMFormatDescriptionRef format) {
    require(CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC ||
            CMFormatDescriptionGetMediaSubType(format) == 'hev1', "compressed track is HEVC");
    NSData *record = hevc_config(format);
    require(record.length >= 23, "HEVC decoder configuration record exists");
    const uint8_t *b = record.bytes;
    const unsigned profile = b[1] & 0x1f;
    const unsigned lumaDepth = (b[17] & 7u) + 8u;
    const unsigned chromaDepth = (b[18] & 7u) + 8u;
    printf("hvcC_profile=%u luma_depth=%u chroma_depth=%u\n", profile, lumaDepth, chromaDepth);
    require(profile == 2 && lumaDepth == 10 && chromaDepth == 10,
            "source is verified HEVC Main10, not merely a 4K HEVC file");
}

static id<MTLRenderPipelineState> make_pipeline(id<MTLDevice> device) {
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 v(uint i [[vertex_id]]) { float2 q=float2((i<<1)&2,i&2); return float4(q*2.-1.,0.,1.); }\n"
        "fragment float4 f(float4 p [[position]], texture2d<float,access::read> y [[texture(0)]],"
        "texture2d<float,access::read> uv [[texture(1)]]) { uint2 xy=uint2(p.xy);"
        "return float4(y.read(xy).r,uv.read(xy/2).rg,1.); }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    if (!library) fprintf(stderr, "Metal shader: %s\n", error.localizedDescription.UTF8String);
    require(library != nil, "compile candidate P010 fragment shader");
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"v"];
    descriptor.fragmentFunction = [library newFunctionWithName:@"f"];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Unorm;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!pipeline) fprintf(stderr, "Metal pipeline: %s\n", error.localizedDescription.UTF8String);
    require(pipeline != nil, "create candidate P010 fragment pipeline");
    return pipeline;
}

static void verify_frame_gpu(ProbeState *state, DecodedFrame *frame, unsigned frameIndex) {
    CVPixelBufferRef pb = frame->_pixelBuffer;
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb);
    require(surface && IOSurfaceGetID(surface) == frame->_surfaceID && IOSurfaceGetSeed(surface) == frame->_seed,
            "decoded frame IOSurface ID and seed still match callback capture");
    require(surface_marker_matches(surface, frame->_seed), "decoded pool marker still matches callback frame");
    const int32_t baselineUseCount = IOSurfaceGetUseCount(surface);

    id<MTLTexture> planes[2] = { nil, nil };
    for (unsigned p = 0; p < 2; p++) {
        const MTLPixelFormat format = p ? MTLPixelFormatRG16Unorm : MTLPixelFormatR16Unorm;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
            width:IOSurfaceGetWidthOfPlane(surface, p) height:IOSurfaceGetHeightOfPlane(surface, p) mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        planes[p] = [state->_device newTextureWithDescriptor:td iosurface:surface plane:p];
        require(planes[p] != nil, "wrap decoded IOSurface plane with candidate Metal device");
    }

    enum { ProbeWidth = 128, ProbeHeight = 96 };
    const size_t outputPitch = (ProbeWidth * 8u + 255u) & ~255u;
    MTLTextureDescriptor *targetDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Unorm
        width:ProbeWidth height:ProbeHeight mipmapped:NO];
    targetDescriptor.storageMode = MTLStorageModePrivate;
    targetDescriptor.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [state->_device newTextureWithDescriptor:targetDescriptor];
    id<MTLBuffer> readback = [state->_device newBufferWithLength:outputPitch * ProbeHeight
        options:MTLResourceStorageModeShared];
    require(target && readback && readback.contents, "allocate small Metal pixel verification target");

    id<MTLCommandBuffer> command = [state->_queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
    require(encoder != nil, "create Metal P010 verification encoder");
    [encoder setRenderPipelineState:state->_pipeline];
    [encoder setFragmentTexture:planes[0] atIndex:0];
    const int32_t leaseAfterYBind = IOSurfaceGetUseCount(surface);
    [encoder setFragmentTexture:planes[1] atIndex:1];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
        sourceSize:MTLSizeMake(ProbeWidth,ProbeHeight,1) toBuffer:readback destinationOffset:0
        destinationBytesPerRow:outputPitch destinationBytesPerImage:outputPitch*ProbeHeight];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.error) fprintf(stderr, "Metal command: %s\n", command.error.localizedDescription.UTF8String);
    require(command.status == MTLCommandBufferStatusCompleted, "candidate GPU fragment and readback completed");

    /* A live direct-import lease is observable before fence completion. A fast
       GPU may retire it between the bind call and this sample; record that as
       an observation while always requiring the use count to return to baseline. */
    const BOOL leaseObserved = leaseAfterYBind > baselineUseCount || IOSurfaceGetUseCount(surface) > baselineUseCount;
    require(CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess,
            "lock candidate decoded P010 output for reference samples");
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    const uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    const size_t yPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const size_t uvPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const uint16_t *gpu = readback.contents;
    unsigned mismatches = 0;
    for (unsigned py = 0; py < ProbeHeight; py++) {
        const uint16_t *yr = (const uint16_t *)(y + (size_t)py * yPitch);
        const uint16_t *uvr = (const uint16_t *)(uv + (size_t)(py / 2) * uvPitch);
        const uint16_t *out = (const uint16_t *)((const uint8_t *)gpu + (size_t)py * outputPitch);
        for (unsigned px = 0; px < ProbeWidth; px++) {
            mismatches += out[4 * px + 0] != yr[px];
            mismatches += out[4 * px + 1] != uvr[2 * (px / 2) + 0];
            mismatches += out[4 * px + 2] != uvr[2 * (px / 2) + 1];
            mismatches += out[4 * px + 3] != UINT16_MAX;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const int32_t finalUseCount = IOSurfaceGetUseCount(surface);
    const BOOL released = finalUseCount == baselineUseCount;
    const unsigned long long pixels = (unsigned long long)ProbeWidth * ProbeHeight;
    const unsigned long long channels = pixels * 4u;
    gTotalPixelsChecked += pixels;
    gTotalChannelsChecked += channels;
    gTotalChannelMismatches += mismatches;
    printf("frame=%u pts=%lld/%d surface=%u seed=%u marker=match usecount=%d->%d->%d lease_observed=%d pixels_checked=%llu channels_checked=%llu channel_mismatches=%u\n",
        frameIndex, (long long)frame->_pts.value, frame->_pts.timescale, frame->_surfaceID, frame->_seed,
        baselineUseCount, leaseAfterYBind, finalUseCount, leaseObserved, pixels, channels, mismatches);
    require(mismatches == 0, "GPU fragment samples match CPU Y/UV samples from the same decoded frame");
    require(released, "candidate GPU completion releases the source IOSurface use-count lease");
}

static unsigned drain_completed_frames(ProbeState *state) {
    [state->_lock lock];
    NSArray<DecodedFrame *> *ready = [state->_frames copy];
    [state->_frames removeAllObjects];
    [state->_lock unlock];
    unsigned count = 0;
    for (DecodedFrame *frame in ready) {
        unsigned batch = UINT_MAX;
        BOOL foundPTS = NO;
        for (NSUInteger i = 0; i < state->_submittedPTS.count; i++) {
            CMTime submittedPTS; [state->_submittedPTS[i] getValue:&submittedPTS];
            if (CMTimeCompare(submittedPTS, frame->_pts) == 0) {
                foundPTS = YES;
                batch = state->_submittedBatches[i].unsignedIntValue;
                break;
            }
        }
        require(foundPTS, "decoded callback PTS corresponds to a submitted compressed frame");
        for (NSValue *value in state->_processedPTS) {
            CMTime prior; [value getValue:&prior];
            require(CMTimeCompare(prior, frame->_pts) != 0, "decoded callbacks have unique presentation timestamps");
        }
        [state->_processedPTS addObject:[NSValue valueWithBytes:&frame->_pts objCType:@encode(CMTime)]];
        [state->_processedSurfaceIDs addObject:@(frame->_surfaceID)];
        [state->_processedSeeds addObject:@(frame->_seed)];
        [state->_processedBatchIDs addObject:@(batch)];
        verify_frame_gpu(state, frame, (unsigned)state->_processedPTS.count - 1);
        count++;
    }
    return count;
}

static unsigned count_reused_surfaces_with_new_seed(ProbeState *state) {
    unsigned reused = 0;
    for (NSUInteger i = 0; i < state->_processedSurfaceIDs.count; i++) {
        for (NSUInteger j = 0; j < i; j++) {
            if (state->_processedSurfaceIDs[i].unsignedIntValue == state->_processedSurfaceIDs[j].unsignedIntValue &&
                state->_processedSeeds[i].unsignedIntValue != state->_processedSeeds[j].unsignedIntValue &&
                state->_processedBatchIDs[i].unsignedIntValue != state->_processedBatchIDs[j].unsignedIntValue) {
                reused++;
                break;
            }
        }
    }
    return reused;
}

static CMSampleBufferRef next_compressed_sample(AVAssetReaderTrackOutput *output) {
    CMSampleBufferRef sample = NULL;
    while ((sample = [output copyNextSampleBuffer])) {
        CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
        if (CMSampleBufferGetNumSamples(sample) > 0 && data && CMSampleBufferGetTotalSampleSize(sample) > 0 &&
            CMSampleBufferDataIsReady(sample)) return sample;
        CFRelease(sample); // AVAssetReader may emit empty edit-list marker buffers.
    }
    return NULL;
}

int main(int argc, char **argv) { @autoreleasepool {
    require(argc >= 4 && argc <= 6,
        "usage: vt-main10-pool-probe /candidate/NVMTLDriver /candidate/libnvencvt.dylib input.mov [frames [batch-size]]");
    setvbuf(stdout, NULL, _IOLBF, 0);
    setprogname("WindowServer");
    setenv("NVMTL_PROCESS_ENV", "1", 1);

    void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!plugin) fprintf(stderr, "candidate Metal plugin: %s\n", dlerror());
    require(plugin != NULL, "load explicit candidate Metal plugin");
    id<MTLDevice> device = create_candidate_device(argv[1]);
    void *addon = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    if (!addon) fprintf(stderr, "candidate codec addon: %s\n", dlerror());
    require(addon != NULL, "load explicit candidate NVEncVT addon");

    NSURL *url = [NSURL fileURLWithPath:@(argv[3])];
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:@{ AVURLAssetPreferPreciseDurationAndTimingKey: @YES }];
    NSError *error = nil;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
    if (!reader) fprintf(stderr, "asset reader: %s\n", error.localizedDescription.UTF8String);
    require(reader != nil, "open Main10 source with AVAssetReader");
    AVAssetTrack *track = [[asset tracksWithMediaType:AVMediaTypeVideo] firstObject];
    require(track != nil, "find Main10 video track");
    const unsigned width = (unsigned)llround(track.naturalSize.width);
    const unsigned height = (unsigned)llround(track.naturalSize.height);
    require(width == 3840 && height == 2160, "source video is 3840x2160");
    AVAssetReaderTrackOutput *trackOutput = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
    trackOutput.alwaysCopiesSampleData = NO;
    require([reader canAddOutput:trackOutput], "add compressed HEVC reader output");
    [reader addOutput:trackOutput];
    require([reader startReading], "start compressed Main10 read");
    CMSampleBufferRef firstSample = next_compressed_sample(trackOutput);
    require(firstSample != NULL, "read first compressed Main10 sample");
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(firstSample);
    if (!format) {
        NSArray *descriptions = track.formatDescriptions;
        printf("sample_format_description=NULL track_format_descriptions=%lu\n", (unsigned long)descriptions.count);
        id first = descriptions.firstObject;
        if (first && CFGetTypeID((__bridge CFTypeRef)first) == CMFormatDescriptionGetTypeID())
            format = (__bridge CMFormatDescriptionRef)first;
    }
    require(format != NULL, "read HEVC sample format from sample or track metadata");
    verify_main10(format);
    const FourCharCode codec = CMFormatDescriptionGetMediaSubType(format);
    install_candidate_decoder(addon, codec);

    ProbeState *state = [ProbeState new];
    state->_width = width; state->_height = height; state->_device = device;
    state->_queue = [device newCommandQueue];
    state->_pipeline = make_pipeline(device);
    require(state->_queue != nil, "create candidate Metal command queue");

    NSDictionary *spec = @{ (id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES };
    NSDictionary *attrs = @{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES };
    VTDecompressionOutputCallbackRecord callback = { output_callback, (__bridge void *)state };
    VTDecompressionSessionRef session = NULL;
    OSStatus status = VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)spec,
        (__bridge CFDictionaryRef)attrs, &callback, &session);
    printf("session_create=%d codec=%08x size=%ux%u\n", (int)status, codec, width, height);
    require(status == noErr && session != NULL, "create required-hardware HEVC Main10 session");
    CFTypeRef accelerated = NULL;
    require(VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
        NULL, &accelerated) == noErr && accelerated == kCFBooleanTrue,
        "session reports hardware accelerated decode");
    CFRelease(accelerated);

    unsigned frameLimit = argc >= 5 ? (unsigned)strtoul(argv[4], NULL, 10) : 16;
    unsigned batchSize = argc == 6 ? (unsigned)strtoul(argv[5], NULL, 10) : 4;
    require(frameLimit > 0 && frameLimit <= 32, "bounded frame count is 1 to 32");
    require(batchSize > 0 && batchSize <= frameLimit && batchSize <= 8, "bounded batch size is 1 to 8");
    unsigned submitted = 0;
    unsigned completed = 0;
    unsigned batchIndex = 0;
    CMSampleBufferRef sample = firstSample;
    while (sample && submitted < frameLimit) {
        unsigned submittedThisBatch = 0;
        while (sample && submitted < frameLimit && submittedThisBatch < batchSize) {
            const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
            [state->_submittedPTS addObject:[NSValue valueWithBytes:&pts objCType:@encode(CMTime)]];
            [state->_submittedBatches addObject:@(batchIndex)];
            VTDecodeInfoFlags flags = 0;
            status = VTDecompressionSessionDecodeFrame(session, sample, kVTDecodeFrame_EnableAsynchronousDecompression,
                NULL, &flags);
            CFRelease(sample);
            sample = NULL;
            require(status == noErr, "submit compressed HEVC sample to candidate decoder");
            submitted++;
            submittedThisBatch++;
            if (submitted < frameLimit) sample = next_compressed_sample(trackOutput);
        }
        require(VTDecompressionSessionWaitForAsynchronousFrames(session) == noErr,
            "drain candidate decode callbacks at bounded batch boundary");
        completed += drain_completed_frames(state);
        batchIndex++;
    }
    require(submitted > 0, "submit at least one compressed frame");
    require(submitted == frameLimit, "source supplied the requested bounded frame count");
    [reader cancelReading];
    require(VTDecompressionSessionFinishDelayedFrames(session) == noErr, "finish delayed candidate decode frames");
    require(VTDecompressionSessionWaitForAsynchronousFrames(session) == noErr, "wait for candidate decode callbacks");
    completed += drain_completed_frames(state);
    require(atomic_load_explicit(&gCandidateFactoryCalls, memory_order_acquire) > 0,
        "VideoToolbox selected the explicit candidate NVEncVT factory");
    require(state->_errors == 0 && state->_dropped == 0 && completed == submitted && state->_frames.count == 0,
        "all submitted Main10 frames returned with matching pool markers and no drops");
    const unsigned reused = count_reused_surfaces_with_new_seed(state);
    printf("PASS: candidate_factory_calls=%u submitted=%u output=%u dropped=%u batches=%u batch_size=%u Main10=%ux%u reused_surface_new_seed=%u total_pixels_checked=%llu total_channels_checked=%llu total_channel_mismatches=%llu\n",
        atomic_load_explicit(&gCandidateFactoryCalls, memory_order_relaxed), submitted,
        completed, state->_dropped, batchIndex, batchSize, width, height, reused,
        gTotalPixelsChecked, gTotalChannelsChecked, gTotalChannelMismatches);
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    return 0;
}}
