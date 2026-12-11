// Offline source-frame probe for the public AVFoundation route.
//
// Usage: metal-frame-probe /path/to/movie.mov [--frames N]
//
// AVAssetReader may select a decoder different from the player under test. This
// tool does not request a codec or decoder; it records the exact BGRA sample
// surface returned by AVFoundation, then samples that same IOSurface in a
// visible CAMetalLayer drawable. Source records use origin=probe so a capture
// containing NVEncVT records can be filtered with metal_frame_trace.py
// --source probe.

#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreVideo/CVPixelBufferIOSurface.h>
#import <CoreGraphics/CGDirectDisplayMetal.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <os/log.h>
#import <mach/mach_time.h>
#import <stdatomic.h>
#import <signal.h>
#import <unistd.h>
#import <math.h>
#import <stdio.h>
#import <stdlib.h>

static const NSUInteger kDefaultFrameLimit = 300;
static const NSUInteger kMaximumFrameLimit = 1800;
static const double kMaximumPresentationSeconds = 300.0;
static const uint64_t kNvidiaVendorID = 0x10de;

static uint64_t NMNow(void) {
    return mach_absolute_time();
}

static uint64_t NMNewSessionID(void) {
    uint64_t now = NMNow();
    return now ? now : 1;
}

static BOOL NMDeviceHasNvidiaVendor(id<MTLDevice> device) {
    if (!device) return NO;

    io_service_t service = IOServiceGetMatchingService(
        kIOMasterPortDefault,
        IORegistryEntryIDMatching(device.registryID));
    if (service == IO_OBJECT_NULL) {
        return [device.name localizedCaseInsensitiveContainsString:@"NVIDIA"];
    }

    CFTypeRef property = IORegistryEntrySearchCFProperty(
        service,
        kIOServicePlane,
        CFSTR("vendor-id"),
        kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents);
    IOObjectRelease(service);

    uint64_t vendorID = 0;
    BOOL found = NO;
    if (property && CFGetTypeID(property) == CFNumberGetTypeID()) {
        int value = 0;
        found = CFNumberGetValue((CFNumberRef)property, kCFNumberIntType, &value);
        if (found) vendorID = (uint32_t)value;
    } else if (property && CFGetTypeID(property) == CFDataGetTypeID()) {
        CFIndex length = CFDataGetLength((CFDataRef)property);
        const UInt8 *bytes = CFDataGetBytePtr((CFDataRef)property);
        if (length >= 2) {
            vendorID = (uint64_t)bytes[0] | ((uint64_t)bytes[1] << 8);
            found = YES;
        }
    }
    if (property) CFRelease(property);
    return found ? vendorID == kNvidiaVendorID
                 : [device.name localizedCaseInsensitiveContainsString:@"NVIDIA"];
}

static id<MTLDevice> NMDeviceForVisiblePresentation(void) {
    CGDirectDisplayID displayID = 0;
    NSNumber *screenNumber = [NSScreen mainScreen].deviceDescription[@"NSScreenNumber"];
    if ([screenNumber respondsToSelector:@selector(unsignedIntValue)]) {
        displayID = screenNumber.unsignedIntValue;
    }
    id<MTLDevice> displayDevice = displayID ? CGDirectDisplayCopyCurrentMetalDevice(displayID) : nil;

    id<MTLDevice> nvidiaDevice = nil;
    for (id<MTLDevice> candidate in MTLCopyAllDevices()) {
        if (!candidate.isHeadless && NMDeviceHasNvidiaVendor(candidate)) {
            nvidiaDevice = candidate;
            if (displayDevice && candidate.registryID == displayDevice.registryID) break;
        }
    }
    if (nvidiaDevice) return nvidiaDevice;
    if (displayDevice) return displayDevice;
    return MTLCreateSystemDefaultDevice();
}

@interface NMMetalVideoView : NSView
@property(nonatomic, strong) CAMetalLayer *metalLayer;
@end

@implementation NMMetalVideoView
- (CALayer *)makeBackingLayer {
    CAMetalLayer *layer = [CAMetalLayer layer];
    self.metalLayer = layer;
    return layer;
}

- (void)layout {
    [super layout];
    CGFloat scale = self.window.backingScaleFactor ?: NSScreen.mainScreen.backingScaleFactor;
    CGSize size = self.bounds.size;
    self.metalLayer.contentsScale = scale;
    self.metalLayer.drawableSize = CGSizeMake(size.width * scale, size.height * scale);
}
@end

@interface NMMetalRenderer : NSObject
@property(nonatomic, strong, readonly) id<MTLDevice> device;
@property(nonatomic, strong, readonly) CAMetalLayer *layer;
@property(nonatomic, strong) id<MTLCommandQueue> commandQueue;
@property(nonatomic, strong) id<MTLRenderPipelineState> pipeline;
@property(nonatomic) CVMetalTextureCacheRef textureCache;
- (instancetype)initWithLayer:(CAMetalLayer *)layer error:(NSError **)error;
- (BOOL)submitPixelBuffer:(CVPixelBufferRef)pixelBuffer
               completion:(dispatch_semaphore_t __strong *)completion
                    error:(NSError **)error;
@end

@implementation NMMetalRenderer

- (instancetype)initWithLayer:(CAMetalLayer *)layer error:(NSError **)error {
    self = [super init];
    if (!self) return nil;

    _layer = layer;
    _device = NMDeviceForVisiblePresentation();
    if (!_device) {
        if (error) *error = [NSError errorWithDomain:@"MetalFrameProbe" code:1
            userInfo:@{NSLocalizedDescriptionKey: @"No Metal device is available."}];
        return nil;
    }

    _layer.device = _device;
    _layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    _layer.framebufferOnly = YES;
    _layer.presentsWithTransaction = NO;

    _commandQueue = [_device newCommandQueue];
    if (!_commandQueue) {
        if (error) *error = [NSError errorWithDomain:@"MetalFrameProbe" code:2
            userInfo:@{NSLocalizedDescriptionKey: @"Metal command queue creation failed."}];
        return nil;
    }

    CVReturn cacheResult = CVMetalTextureCacheCreate(
        kCFAllocatorDefault, NULL, _device, NULL, &_textureCache);
    if (cacheResult != kCVReturnSuccess || !_textureCache) {
        if (error) *error = [NSError errorWithDomain:@"MetalFrameProbe" code:cacheResult
            userInfo:@{NSLocalizedDescriptionKey: @"CVMetalTextureCache creation failed."}];
        return nil;
    }

    NSString *source = @"#include <metal_stdlib>\n"
                       @"using namespace metal;\n"
                       @"struct NMVertex { float4 position [[position]]; float2 uv; };\n"
                       @"vertex NMVertex nm_vertex(uint id [[vertex_id]]) {\n"
                       @"  const float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
                       @"  const float2 t[3] = { float2(0.0, 1.0), float2(2.0, 1.0), float2(0.0, -1.0) };\n"
                       @"  NMVertex o; o.position = float4(p[id], 0.0, 1.0); o.uv = t[id]; return o;\n"
                       @"}\n"
                       @"fragment float4 nm_fragment(NMVertex in [[stage_in]], texture2d<float> frame [[texture(0)]]) {\n"
                       @"  constexpr sampler s(address::clamp_to_edge, filter::linear);\n"
                       @"  return frame.sample(s, in.uv);\n"
                       @"}\n";
    NSError *compileError = nil;
    id<MTLLibrary> library = [_device newLibraryWithSource:source options:nil error:&compileError];
    id<MTLFunction> vertex = [library newFunctionWithName:@"nm_vertex"];
    id<MTLFunction> fragment = [library newFunctionWithName:@"nm_fragment"];
    if (!library || !vertex || !fragment) {
        if (error) *error = compileError ?: [NSError errorWithDomain:@"MetalFrameProbe" code:3
            userInfo:@{NSLocalizedDescriptionKey: @"Metal shader function creation failed."}];
        return nil;
    }

    MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];
    descriptor.vertexFunction = vertex;
    descriptor.fragmentFunction = fragment;
    descriptor.colorAttachments[0].pixelFormat = _layer.pixelFormat;
    _pipeline = [_device newRenderPipelineStateWithDescriptor:descriptor error:&compileError];
    if (!_pipeline) {
        if (error) *error = compileError ?: [NSError errorWithDomain:@"MetalFrameProbe" code:4
            userInfo:@{NSLocalizedDescriptionKey: @"Metal render pipeline creation failed."}];
        return nil;
    }
    return self;
}

- (void)dealloc {
    if (_textureCache) CVMetalTextureCacheFlush(_textureCache, 0);
    if (_textureCache) CFRelease(_textureCache);
}

- (BOOL)submitPixelBuffer:(CVPixelBufferRef)pixelBuffer
               completion:(dispatch_semaphore_t __strong *)completion
                    error:(NSError **)error {
    if (!pixelBuffer || !completion) return NO;
    *completion = nil;

    size_t width = CVPixelBufferGetWidth(pixelBuffer);
    size_t height = CVPixelBufferGetHeight(pixelBuffer);
    CVMetalTextureRef cvTexture = NULL;
    CVReturn textureResult = CVMetalTextureCacheCreateTextureFromImage(
        kCFAllocatorDefault, self.textureCache, pixelBuffer, NULL,
        MTLPixelFormatBGRA8Unorm, width, height, 0, &cvTexture);
    if (textureResult != kCVReturnSuccess || !cvTexture) {
        if (error) *error = [NSError errorWithDomain:@"MetalFrameProbe" code:textureResult
            userInfo:@{NSLocalizedDescriptionKey: @"Could not create a Metal texture from the decoded surface."}];
        return NO;
    }

    id<MTLTexture> texture = CVMetalTextureGetTexture(cvTexture);
    id<CAMetalDrawable> drawable = [self.layer nextDrawable];
    if (!texture || !drawable) {
        CFRelease(cvTexture);
        if (error) *error = [NSError errorWithDomain:@"MetalFrameProbe" code:5
            userInfo:@{NSLocalizedDescriptionKey: @"No visible CAMetalLayer drawable is available."}];
        return NO;
    }

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    id<MTLCommandBuffer> commandBuffer = [self.commandQueue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commandBuffer renderCommandEncoderWithDescriptor:pass];
    if (!commandBuffer || !encoder) {
        CFRelease(cvTexture);
        if (error) *error = [NSError errorWithDomain:@"MetalFrameProbe" code:6
            userInfo:@{NSLocalizedDescriptionKey: @"Metal command buffer or render encoder creation failed."}];
        return NO;
    }

    CGSize target = self.layer.drawableSize;
    double sourceAspect = height ? (double)width / (double)height : 1.0;
    double targetAspect = target.height > 0 ? target.width / target.height : sourceAspect;
    MTLViewport viewport = {0, 0, target.width, target.height, 0, 1};
    if (sourceAspect > targetAspect && target.width > 0) {
        viewport.height = target.width / sourceAspect;
        viewport.originY = (target.height - viewport.height) * 0.5;
    } else if (sourceAspect > 0 && target.height > 0) {
        viewport.width = target.height * sourceAspect;
        viewport.originX = (target.width - viewport.width) * 0.5;
    }
    [encoder setViewport:viewport];
    [encoder setRenderPipelineState:self.pipeline];
    [encoder setFragmentTexture:texture atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];

    dispatch_semaphore_t gpuDone = dispatch_semaphore_create(0);
    CVMetalTextureRef retainedTexture = (CVMetalTextureRef)CFRetain(cvTexture);
    CVPixelBufferRef retainedPixelBuffer = CVPixelBufferRetain(pixelBuffer);
    [commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> completedBuffer) {
        (void)completedBuffer;
        CFRelease(retainedTexture);
        CVPixelBufferRelease(retainedPixelBuffer);
        dispatch_semaphore_signal(gpuDone);
    }];
    [commandBuffer presentDrawable:drawable];
    [commandBuffer commit];
    CFRelease(cvTexture);
    *completion = gpuDone;
    return YES;
}
@end

@interface NMProbeAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(nonatomic, copy) NSURL *movieURL;
@property(nonatomic) NSUInteger frameLimit;
@property(nonatomic) uint64_t sessionID;
@property(nonatomic) atomic_bool stopped;
@property(nonatomic, strong) NSWindow *window;
@property(nonatomic, strong) NMMetalVideoView *videoView;
@property(nonatomic, strong) NMMetalRenderer *renderer;
@property(nonatomic, strong) AVAssetReader *reader;
@property(nonatomic) int exitCode;
- (instancetype)initWithArguments:(NSArray<NSString *> *)arguments;
@end

@implementation NMProbeAppDelegate

- (instancetype)initWithArguments:(NSArray<NSString *> *)arguments {
    self = [super init];
    if (!self) return nil;

    _frameLimit = kDefaultFrameLimit;
    _sessionID = NMNewSessionID();
    atomic_init(&_stopped, false);

    if (arguments.count < 2 || [arguments[1] isEqualToString:@"--help"] ||
        [arguments[1] isEqualToString:@"-h"]) {
        fprintf(stderr, "Usage: metal-frame-probe MOVIE [--frames N]\\n");
        _exitCode = arguments.count < 2 ? 2 : 0;
        return self;
    }

    NSString *path = arguments[1];
    for (NSUInteger index = 2; index < arguments.count; index++) {
        if (![arguments[index] isEqualToString:@"--frames"] || index + 1 >= arguments.count) {
            fprintf(stderr, "Invalid argument: %s\\n", arguments[index].UTF8String);
            _exitCode = 2;
            return self;
        }
        char *end = NULL;
        unsigned long long value = strtoull(arguments[++index].UTF8String, &end, 10);
        if (!end || *end != '\0' || value == 0 || value > kMaximumFrameLimit) {
            fprintf(stderr, "--frames must be between 1 and %lu.\\n", (unsigned long)kMaximumFrameLimit);
            _exitCode = 2;
            return self;
        }
        _frameLimit = (NSUInteger)value;
    }
    _movieURL = [NSURL fileURLWithPath:path];
    return self;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return YES;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    if (!_movieURL) {
        [NSApp terminate:nil];
        return;
    }

    NSRect contentRect = NSMakeRect(0, 0, 960, 600);
    self.window = [[NSWindow alloc] initWithContentRect:contentRect
        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
        backing:NSBackingStoreBuffered defer:NO];
    self.window.title = [NSString stringWithFormat:@"Metal Frame Probe — %@", self.movieURL.lastPathComponent];
    self.window.delegate = self;
    self.videoView = [[NMMetalVideoView alloc] initWithFrame:NSMakeRect(0, 0, contentRect.size.width, contentRect.size.height)];
    self.videoView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    self.videoView.wantsLayer = YES;
    self.window.contentView = self.videoView;
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [self.window.contentView layoutSubtreeIfNeeded];

    NSError *error = nil;
    self.renderer = [[NMMetalRenderer alloc] initWithLayer:self.videoView.metalLayer error:&error];
    if (!self.renderer) {
        os_log_error(OS_LOG_DEFAULT, "Metal Frame Probe: %{public}@", error.localizedDescription ?: @"Renderer initialization failed.");
        self.exitCode = 1;
        [NSApp terminate:nil];
        return;
    }

    os_log_info(OS_LOG_DEFAULT,
        "NMFRAME event=probe_start origin=probe t=%{public}llu pid=%{public}u session=%{public}llu frames=%{public}lu device=%{public}@",
        NMNow(), getpid(), self.sessionID, (unsigned long)self.frameLimit, self.renderer.device.name);
    [self startReaderWithError:&error];
    if (error) {
        os_log_error(OS_LOG_DEFAULT, "Metal Frame Probe: %{public}@", error.localizedDescription);
        self.exitCode = 1;
        [NSApp terminate:nil];
    }
}

- (BOOL)startReaderWithError:(NSError **)error {
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:self.movieURL options:nil];
    NSArray<AVAssetTrack *> *tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
    AVAssetTrack *track = tracks.firstObject;
    if (!track) {
        if (error) *error = [NSError errorWithDomain:@"MetalFrameProbe" code:7
            userInfo:@{NSLocalizedDescriptionKey: @"The movie has no video track."}];
        return NO;
    }

    self.reader = [[AVAssetReader alloc] initWithAsset:asset error:error];
    if (!self.reader) return NO;
    NSDictionary *settings = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferMetalCompatibilityKey: @YES
    };
    AVAssetReaderTrackOutput *output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:settings];
    output.alwaysCopiesSampleData = NO;
    if (![self.reader canAddOutput:output]) {
        if (error) *error = [NSError errorWithDomain:@"MetalFrameProbe" code:8
            userInfo:@{NSLocalizedDescriptionKey: @"AVAssetReader cannot add the BGRA video output."}];
        return NO;
    }
    [self.reader addOutput:output];
    if (![self.reader startReading]) {
        if (error) *error = self.reader.error ?: [NSError errorWithDomain:@"MetalFrameProbe" code:9
            userInfo:@{NSLocalizedDescriptionKey: @"AVAssetReader could not start."}];
        return NO;
    }

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [self consumeOutput:output];
    });
    return YES;
}

- (void)consumeOutput:(AVAssetReaderTrackOutput *)output {
    NSUInteger frame = 0;
    CMTime firstPTS = kCMTimeInvalid;
    uint64_t firstMachTime = 0;
    while (frame < self.frameLimit && !atomic_load_explicit(&_stopped, memory_order_acquire)) {
        @autoreleasepool {
        CMSampleBufferRef sample = [output copyNextSampleBuffer];
        if (!sample) break;

        CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
        CVPixelBufferRef pixelBuffer = (CVPixelBufferRef)CMSampleBufferGetImageBuffer(sample);
        IOSurfaceRef surface = pixelBuffer ? CVPixelBufferGetIOSurface(pixelBuffer) : NULL;
        IOSurfaceID surfaceID = surface ? IOSurfaceGetID(surface) : 0;
        uint32_t seed = surface ? IOSurfaceGetSeed(surface) : 0;
        BOOL validPTS = CMTIME_IS_NUMERIC(pts) && pts.timescale > 0;
        if (!CMTIME_IS_NUMERIC(firstPTS) && validPTS) {
            firstPTS = pts;
            firstMachTime = NMNow();
        }

        os_log_info(OS_LOG_DEFAULT,
            "NMFRAME event=source origin=probe t=%{public}llu pid=%{public}u session=%{public}llu frame=%{public}llu sid=%{public}u seed=%{public}u pts=%{public}lld scale=%{public}d epoch=%{public}lld",
            NMNow(), getpid(), self.sessionID, (unsigned long long)frame, surfaceID, seed,
            (long long)(validPTS ? pts.value : 0), validPTS ? pts.timescale : 0,
            (long long)(validPTS ? pts.epoch : 0));

        if (validPTS && CMTIME_IS_NUMERIC(firstPTS) && firstMachTime) {
            CMTime relative = CMTimeSubtract(pts, firstPTS);
            double offset = CMTIME_IS_NUMERIC(relative) ? CMTimeGetSeconds(relative) : 0.0;
            if (isfinite(offset) && offset > 0.0) {
                if (offset > kMaximumPresentationSeconds) {
                    os_log_error(OS_LOG_DEFAULT,
                        "Metal Frame Probe: PTS timeline exceeds the 300-second safety bound.");
                    self.exitCode = 1;
                    CFRelease(sample);
                    break;
                }
                mach_timebase_info_data_t timebase;
                mach_timebase_info(&timebase);
                long double targetTicks = (long double)firstMachTime +
                    ((long double)offset * 1000000000.0L * timebase.denom / timebase.numer);
                uint64_t target = targetTicks >= UINT64_MAX ? UINT64_MAX : (uint64_t)targetTicks;
                uint64_t tenMillisecondTicks = timebase.numer
                    ? (uint64_t)((10000000ULL * (uint64_t)timebase.denom) / timebase.numer)
                    : 10000000ULL;
                if (tenMillisecondTicks == 0) tenMillisecondTicks = 1;
                while (!atomic_load_explicit(&_stopped, memory_order_acquire)) {
                    uint64_t now = NMNow();
                    if (now >= target) break;
                    uint64_t remaining = target - now;
                    uint64_t wakeAt = remaining > tenMillisecondTicks
                        ? now + tenMillisecondTicks
                        : target;
                    (void)mach_wait_until(wakeAt);
                }
            }
        }

        __block dispatch_semaphore_t gpuDone = nil;
        __block NSError *renderError = nil;
        if (pixelBuffer && !atomic_load_explicit(&_stopped, memory_order_acquire)) {
            dispatch_sync(dispatch_get_main_queue(), ^{
                [self.videoView layoutSubtreeIfNeeded];
                if (![self.renderer submitPixelBuffer:pixelBuffer completion:&gpuDone error:&renderError]) {
                    os_log_error(OS_LOG_DEFAULT, "Metal Frame Probe: %{public}@",
                        renderError.localizedDescription ?: @"Frame submission failed.");
                }
            });
        }

        if (gpuDone) {
            while (dispatch_semaphore_wait(gpuDone, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0) {
                if (atomic_load_explicit(&_stopped, memory_order_acquire)) break;
            }
        }
        CFRelease(sample);
        frame++;
        if (renderError) {
            self.exitCode = 1;
            break;
        }
        }
    }

    AVAssetReaderStatus status = self.reader.status;
    if (status == AVAssetReaderStatusFailed) {
        os_log_error(OS_LOG_DEFAULT, "Metal Frame Probe: AVAssetReader failed: %{public}@",
            self.reader.error.localizedDescription ?: @"unknown reader error");
        self.exitCode = 1;
    }
    if (!atomic_load_explicit(&_stopped, memory_order_acquire)) {
        os_log_info(OS_LOG_DEFAULT, "NMFRAME event=probe_end origin=probe t=%{public}llu pid=%{public}u session=%{public}llu frames=%{public}lu status=%{public}ld",
            NMNow(), getpid(), self.sessionID, (unsigned long)frame, (long)status);
        dispatch_async(dispatch_get_main_queue(), ^{
            [NSApp terminate:nil];
        });
    }
}

- (void)windowWillClose:(NSNotification *)notification {
    (void)notification;
    atomic_store_explicit(&_stopped, true, memory_order_release);
    [self.reader cancelReading];
}

@end

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        NSMutableArray<NSString *> *arguments = [NSMutableArray arrayWithCapacity:(NSUInteger)argc];
        for (int index = 0; index < argc; index++) {
            [arguments addObject:[NSString stringWithUTF8String:argv[index]] ?: @""];
        }
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NMProbeAppDelegate *delegate = [[NMProbeAppDelegate alloc] initWithArguments:arguments];
        NSApp.delegate = delegate;
        if (delegate.exitCode != 0 || !delegate.movieURL) return delegate.exitCode;
        [NSApp run];
        return delegate.exitCode;
    }
}
