/* SPDX-License-Identifier: MIT
 * Exercise the driver's exact H.264 Main and HEVC Main/Main10 encoder IDs,
 * measure VideoToolbox rate control and first-output latency, then hardware
 * decode the resulting packets and compare them with the IOSurface inputs.
 *
 * Build:
 *   clang -fobjc-arc -O2 -Wall -Wextra -Werror tools/video/vt_roundtrip_probe.m \
 *     -framework AVFoundation -framework CoreMedia -framework CoreVideo \
 *     -framework Foundation -framework IOSurface -framework Metal \
 *     -framework VideoToolbox -o /tmp/vt-roundtrip-probe
 * Run: /tmp/vt-roundtrip-probe [--movie input.mov] [--frames N] [--movie-step N]
 *
 * The encoder must report the requested com.nvmtl encoder ID, hardware use,
 * and the requested RTX 3080 registry ID. An unavailable profile is reported
 * explicitly; VideoToolbox's system encoder is never accepted as a substitute.
 * Movie sampling keeps source PTS values. Missing sample durations are derived
 * from adjacent selected PTS values and counted. Rate output separates the
 * initial second from later full one-second windows; observed packet bytes are
 * reported independently from VideoToolbox property set/readback status.
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#include <mach/mach_time.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { DefaultFrames = 120, MaximumFrames = 300, Width = 1280, Height = 720,
       FrameRate = 30, TargetBitRate = 8000000, DataRateLimitBytes = 1000000 };

typedef enum { ProfileH264Main, ProfileHEVCMain, ProfileHEVCMain10 } ProfileKind;

typedef struct {
    ProfileKind kind;
    CMVideoCodecType codec;
    CFStringRef encoderID;
    OSType pixelFormat;
    unsigned bitDepth;
    const char *name;
} Profile;

static const Profile Profiles[] = {
    { ProfileH264Main, kCMVideoCodecType_H264, CFSTR("com.nvmtl.videoencoder.avc.nvenc"),
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 8, "H264-Main" },
    { ProfileHEVCMain, kCMVideoCodecType_HEVC, CFSTR("com.nvmtl.videoencoder.hevc.nvenc"),
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 8, "HEVC-Main" },
    { ProfileHEVCMain10, kCMVideoCodecType_HEVC, CFSTR("com.nvmtl.videoencoder.hevc.nvenc"),
      kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 10, "HEVC-Main10" },
};

static CFStringRef profile_level(const Profile *profile) {
    switch (profile->kind) {
        case ProfileH264Main: return kVTProfileLevel_H264_Main_AutoLevel;
        case ProfileHEVCMain: return kVTProfileLevel_HEVC_Main_AutoLevel;
        case ProfileHEVCMain10: return kVTProfileLevel_HEVC_Main10_AutoLevel;
    }
    return NULL;
}

@interface ProbeFrame : NSObject {
@public
    CVPixelBufferRef pixelBuffer;
    IOSurfaceRef surface;
    CMTime pts;
    CMTime duration;
    uint32_t surfaceID;
    uint32_t surfaceSeed;
    int32_t baselineUseCount;
    int32_t peakUseCount;
    BOOL copiedToIOSurface;
    BOOL durationDerived;
}
@end
@implementation ProbeFrame
- (void)dealloc {
    if (pixelBuffer) CVPixelBufferRelease(pixelBuffer);
    if (surface) CFRelease(surface);
}
@end

@interface EncodedUnit : NSObject {
@public
    CMSampleBufferRef sample;
    CMTime pts;
    CMTime dts;
    CMTime duration;
    size_t bytes;
    unsigned sourceIndex;
    BOOL syncFrame;
}
@end
@implementation EncodedUnit
- (void)dealloc { if (sample) CFRelease(sample); }
@end

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    NSMutableArray<ProbeFrame *> *inputs;
    NSMutableArray<EncodedUnit *> *encoded;
    NSMutableIndexSet *encodedIndexes;
    unsigned submitted;
    unsigned callbacks;
    unsigned outputFrames;
    unsigned dropped;
    unsigned errors;
    uint64_t firstSubmitTicks;
    uint64_t firstOutputTicks;
    bool haveFirstSubmit;
    bool haveFirstOutput;
} RunState;

static double ticks_to_ms(uint64_t ticks) {
    mach_timebase_info_data_t tb = {0};
    mach_timebase_info(&tb);
    return (double)ticks * (double)tb.numer / (double)tb.denom / 1000000.0;
}

static NSString *cf_string(CFTypeRef value) {
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return @"<unavailable>";
    return (__bridge NSString *)value;
}

static BOOL video_encoder_is_registered(CFStringRef wanted) {
    CFArrayRef list = NULL;
    if (VTCopyVideoEncoderList(NULL, &list) != noErr || !list) return NO;
    BOOL found = NO;
    for (id entry in (__bridge NSArray *)list) {
        id identifier = entry[(id)kVTVideoEncoderList_EncoderID];
        if ([identifier isKindOfClass:[NSString class]] && CFEqual((__bridge CFTypeRef)identifier, wanted)) {
            found = YES;
            break;
        }
    }
    CFRelease(list);
    return found;
}

static id<MTLDevice> find_rtx3080(void) {
    NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
    for (id<MTLDevice> device in devices) {
        NSString *name = device.name.lowercaseString;
        if ([name containsString:@"nvidia"] && [name containsString:@"rtx 3080"]) return device;
    }
    return nil;
}

static uint16_t clamp_sample(int value, int depth) {
    const int maximum = (1 << depth) - 1;
    if (value < 0) value = 0;
    if (value > maximum) value = maximum;
    return (uint16_t)value;
}

static BOOL fill_iosurface(CVPixelBufferRef pb, unsigned index, unsigned depth) {
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return NO;
    const size_t width = CVPixelBufferGetWidth(pb);
    const size_t height = CVPixelBufferGetHeight(pb);
    const unsigned bytesPerSample = depth > 8 ? 2 : 1;
    const int lumaLow = depth == 8 ? 16 : 64;
    const int lumaSpan = depth == 8 ? 220 : 876;
    const int chromaMid = depth == 8 ? 128 : 512;
    const int chromaSpan = depth == 8 ? 112 : 448;
    uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    const size_t yPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const size_t uvPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const size_t uvHeight = CVPixelBufferGetHeightOfPlane(pb, 1);
    if (!y || !uv || yPitch < width * bytesPerSample || uvPitch < ((width + 1) / 2) * 2 * bytesPerSample) {
        CVPixelBufferUnlockBaseAddress(pb, 0);
        return NO;
    }
    for (size_t row = 0; row < height; row++) {
        if (depth == 8) {
            uint8_t *line = y + row * yPitch;
            for (size_t x = 0; x < width; x++)
                line[x] = (uint8_t)(lumaLow + ((x * 7 + row * 13 + index * 17 + (x / 31) * 29) % lumaSpan));
        } else {
            uint16_t *line = (uint16_t *)(y + row * yPitch);
            for (size_t x = 0; x < width; x++) {
                uint16_t value = clamp_sample(lumaLow + (int)((x * 7 + row * 13 + index * 17 + (x / 31) * 29) % lumaSpan), depth);
                line[x] = (uint16_t)(value << 6);
            }
        }
    }
    for (size_t row = 0; row < uvHeight; row++) {
        if (depth == 8) {
            uint8_t *line = uv + row * uvPitch;
            for (size_t x = 0; x < width; x += 2) {
                const int u = chromaMid + (int)((x * 3 + row * 5 + index * 11) % chromaSpan) - chromaSpan / 2;
                const int v = chromaMid + (int)((x * 13 + row * 7 + index * 19) % chromaSpan) - chromaSpan / 2;
                line[x] = (uint8_t)clamp_sample(u, depth);
                line[x + 1] = (uint8_t)clamp_sample(v, depth);
            }
        } else {
            uint16_t *line = (uint16_t *)(uv + row * uvPitch);
            for (size_t x = 0; x < width; x += 2) {
                const int u = chromaMid + (int)((x * 3 + row * 5 + index * 11) % chromaSpan) - chromaSpan / 2;
                const int v = chromaMid + (int)((x * 13 + row * 7 + index * 19) % chromaSpan) - chromaSpan / 2;
                line[x] = (uint16_t)(clamp_sample(u, depth) << 6);
                line[x + 1] = (uint16_t)(clamp_sample(v, depth) << 6);
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return YES;
}

static ProbeFrame *make_input_frame(OSType format, unsigned depth, unsigned index,
                                    unsigned width, unsigned height, CMTime pts, CMTime duration) {
    NSDictionary *attrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(format),
        (id)kCVPixelBufferWidthKey: @(width),
        (id)kCVPixelBufferHeightKey: @(height),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferCreate(kCFAllocatorDefault, width, height, format, (__bridge CFDictionaryRef)attrs, &pb) != kCVReturnSuccess || !pb)
        return nil;
    if (!CVPixelBufferGetIOSurface(pb) || !fill_iosurface(pb, index, depth)) {
        CVPixelBufferRelease(pb);
        return nil;
    }
    ProbeFrame *frame = [ProbeFrame new];
    frame->pixelBuffer = pb;
    frame->surface = CVPixelBufferGetIOSurface(pb);
    CFRetain(frame->surface);
    frame->pts = pts;
    frame->duration = duration;
    frame->surfaceID = (uint32_t)IOSurfaceGetID(frame->surface);
    frame->surfaceSeed = IOSurfaceGetSeed(frame->surface);
    frame->baselineUseCount = IOSurfaceGetUseCount(frame->surface);
    frame->peakUseCount = frame->baselineUseCount;
    return frame;
}

static ProbeFrame *capture_movie_frame(CVPixelBufferRef source, CMTime pts, CMTime duration,
                                       OSType format) {
    CVPixelBufferRef pb = source;
    BOOL copied = NO;
    if (!CVPixelBufferGetIOSurface(source)) {
        const size_t width = CVPixelBufferGetWidth(source), height = CVPixelBufferGetHeight(source);
        NSDictionary *attrs = @{
            (id)kCVPixelBufferPixelFormatTypeKey: @(format),
            (id)kCVPixelBufferWidthKey: @(width),
            (id)kCVPixelBufferHeightKey: @(height),
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        };
        CVPixelBufferRef target = NULL;
        if (CVPixelBufferCreate(kCFAllocatorDefault, width, height, format, (__bridge CFDictionaryRef)attrs, &target) != kCVReturnSuccess || !target)
            return nil;
        if (CVPixelBufferLockBaseAddress(source, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            CVPixelBufferRelease(target);
            return nil;
        }
        if (CVPixelBufferLockBaseAddress(target, 0) != kCVReturnSuccess) {
            CVPixelBufferUnlockBaseAddress(source, kCVPixelBufferLock_ReadOnly);
            CVPixelBufferRelease(target);
            return nil;
        }
        const size_t sourcePlanes = CVPixelBufferGetPlaneCount(source);
        const size_t targetPlanes = CVPixelBufferGetPlaneCount(target);
        const size_t bytesPerSample = format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ? 2 : 1;
        BOOL copyOK = sourcePlanes == 2 && targetPlanes == 2;
        for (size_t plane = 0; copyOK && plane < 2; plane++) {
            const size_t planeWidth = CVPixelBufferGetWidthOfPlane(source, plane);
            const size_t planeHeight = CVPixelBufferGetHeightOfPlane(source, plane);
            const size_t components = plane == 0 ? 1 : 2;
            const size_t activeBytes = planeWidth * components * bytesPerSample;
            const size_t sourcePitch = CVPixelBufferGetBytesPerRowOfPlane(source, plane);
            const size_t targetPitch = CVPixelBufferGetBytesPerRowOfPlane(target, plane);
            const uint8_t *from = CVPixelBufferGetBaseAddressOfPlane(source, plane);
            uint8_t *to = CVPixelBufferGetBaseAddressOfPlane(target, plane);
            copyOK = from && to && activeBytes <= sourcePitch && activeBytes <= targetPitch &&
                     planeHeight <= CVPixelBufferGetHeightOfPlane(target, plane);
            for (size_t row = 0; copyOK && row < planeHeight; row++)
                memcpy(to + row * targetPitch, from + row * sourcePitch, activeBytes);
        }
        CVPixelBufferUnlockBaseAddress(target, 0);
        CVPixelBufferUnlockBaseAddress(source, kCVPixelBufferLock_ReadOnly);
        if (!copyOK || !CVPixelBufferGetIOSurface(target)) {
            CVPixelBufferRelease(target);
            return nil;
        }
        pb = target;
        copied = YES;
    }
    ProbeFrame *frame = [ProbeFrame new];
    frame->pixelBuffer = pb;
    CVPixelBufferRetain(pb);
    frame->surface = CVPixelBufferGetIOSurface(pb);
    CFRetain(frame->surface);
    frame->pts = pts;
    frame->duration = duration;
    frame->surfaceID = (uint32_t)IOSurfaceGetID(frame->surface);
    frame->surfaceSeed = IOSurfaceGetSeed(frame->surface);
    frame->baselineUseCount = IOSurfaceGetUseCount(frame->surface);
    frame->peakUseCount = frame->baselineUseCount;
    frame->copiedToIOSurface = copied;
    if (copied) CVPixelBufferRelease(pb);
    return frame;
}

static NSArray<ProbeFrame *> *read_movie_frames(NSString *path, const Profile *profile, unsigned limit, unsigned step) {
    NSURL *url = [NSURL fileURLWithPath:path];
    NSError *error = nil;
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:@{ AVURLAssetPreferPreciseDurationAndTimingKey: @YES }];
    __block NSArray<AVAssetTrack *> *tracks = nil;
    __block NSError *trackError = nil;
    dispatch_semaphore_t trackLoad = dispatch_semaphore_create(0);
    [asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *loaded, NSError *loadError) {
        tracks = loaded;
        trackError = loadError;
        dispatch_semaphore_signal(trackLoad);
    }];
    if (dispatch_semaphore_wait(trackLoad, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0) {
        fprintf(stderr, "UNAVAILABLE %s: timed out loading video track\n", path.UTF8String);
        return nil;
    }
    if (tracks.count == 0) {
        fprintf(stderr, "UNAVAILABLE %s: movie has no video track (%s)\n", path.UTF8String,
                trackError.localizedDescription.UTF8String ?: "no details");
        return nil;
    }
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
    if (!reader) {
        fprintf(stderr, "UNAVAILABLE %s: AVAssetReader: %s\n", path.UTF8String, error.localizedDescription.UTF8String);
        return nil;
    }
    NSDictionary *settings = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(profile->pixelFormat),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    AVAssetReaderTrackOutput *output = [[AVAssetReaderTrackOutput alloc] initWithTrack:tracks[0] outputSettings:settings];
    output.alwaysCopiesSampleData = NO;
    if (![reader canAddOutput:output]) {
        fprintf(stderr, "UNAVAILABLE %s: AVAssetReader rejected pixel format %u\n", path.UTF8String, profile->pixelFormat);
        return nil;
    }
    [reader addOutput:output];
    if (![reader startReading]) {
        fprintf(stderr, "UNAVAILABLE %s: AVAssetReader start: %s\n", path.UTF8String, reader.error.localizedDescription.UTF8String);
        return nil;
    }
    NSMutableArray<ProbeFrame *> *frames = [NSMutableArray arrayWithCapacity:limit];
    unsigned sourceIndex = 0;
    while (frames.count < limit) {
        CMSampleBufferRef sample = [output copyNextSampleBuffer];
        if (!sample) break;
        const unsigned currentSourceIndex = sourceIndex++;
        if (currentSourceIndex % step != 0) { CFRelease(sample); continue; }
        CVPixelBufferRef pb = (CVPixelBufferRef)CMSampleBufferGetImageBuffer(sample);
        CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
        CMTime duration = CMSampleBufferGetDuration(sample);
        ProbeFrame *frame = nil;
        if (pb && CMTIME_IS_NUMERIC(pts) &&
            CVPixelBufferGetPixelFormatType(pb) == profile->pixelFormat) {
            frame = capture_movie_frame(pb, pts, duration, profile->pixelFormat);
        }
        if (!frame) {
            const OSType actualFormat = pb ? CVPixelBufferGetPixelFormatType(pb) : 0;
            fprintf(stderr, "movie-frame-diagnostic frame=%lu image=%s pts=%s:%.6f duration=%s:%.6f actual_format=%c%c%c%c expected_format=%c%c%c%c iosurface=%s\n",
                    (unsigned long)currentSourceIndex, pb ? "yes" : "no",
                    CMTIME_IS_NUMERIC(pts) ? "numeric" : "invalid", CMTIME_IS_NUMERIC(pts) ? CMTimeGetSeconds(pts) : -1.0,
                    CMTIME_IS_NUMERIC(duration) ? "numeric" : "invalid", CMTIME_IS_NUMERIC(duration) ? CMTimeGetSeconds(duration) : -1.0,
                    (actualFormat >> 24) & 255, (actualFormat >> 16) & 255, (actualFormat >> 8) & 255, actualFormat & 255,
                    (profile->pixelFormat >> 24) & 255, (profile->pixelFormat >> 16) & 255,
                    (profile->pixelFormat >> 8) & 255, profile->pixelFormat & 255,
                    pb && CVPixelBufferGetIOSurface(pb) ? "yes" : "no");
        }
        CFRelease(sample);
        if (!frame) {
            fprintf(stderr, "UNAVAILABLE %s: frame %lu did not produce expected %s pixel format with IOSurface copy\n",
                    path.UTF8String, (unsigned long)currentSourceIndex, profile->bitDepth == 10 ? "P010" : "NV12");
            [reader cancelReading];
            return nil;
        }
        [frames addObject:frame];
    }
    if (reader.status == AVAssetReaderStatusFailed) {
        fprintf(stderr, "UNAVAILABLE %s: AVAssetReader: %s\n", path.UTF8String, reader.error.localizedDescription.UTF8String);
        return nil;
    }
    [reader cancelReading];
    if (frames.count < 2) {
        fprintf(stderr, "UNAVAILABLE %s: need at least two decodable frames\n", path.UTF8String);
        return nil;
    }
    for (NSUInteger i = 0; i < frames.count; i++) {
        ProbeFrame *frame = frames[i];
        if (CMTIME_IS_NUMERIC(frame->duration) && frame->duration.value > 0) continue;
        CMTime derived = i + 1 < frames.count
            ? CMTimeSubtract(frames[i + 1]->pts, frame->pts)
            : CMTimeSubtract(frame->pts, frames[i - 1]->pts);
        if (!CMTIME_IS_NUMERIC(derived) || derived.value <= 0) {
            fprintf(stderr, "UNAVAILABLE %s: cannot derive positive duration for frame %lu\n",
                    path.UTF8String, (unsigned long)i);
            return nil;
        }
        frame->duration = derived;
        frame->durationDerived = YES;
    }
    return frames;
}

static void encoded(void *context, void *sourceFrameRefcon, OSStatus status,
                    VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    (void)flags;
    RunState *run = context;
    pthread_mutex_lock(&run->lock);
    const uintptr_t encodedIndex = (uintptr_t)sourceFrameRefcon;
    if (!encodedIndex || encodedIndex > run->inputs.count) {
        run->errors++;
    } else if ([run->encodedIndexes containsIndex:(NSUInteger)(encodedIndex - 1)]) {
        run->errors++;
    } else {
        [run->encodedIndexes addIndex:(NSUInteger)(encodedIndex - 1)];
    }
    if (status != noErr || !sample || !CMSampleBufferDataIsReady(sample)) {
        run->errors++;
    } else {
        EncodedUnit *unit = [EncodedUnit new];
        unit->sample = (CMSampleBufferRef)CFRetain(sample);
        unit->pts = CMSampleBufferGetPresentationTimeStamp(sample);
        unit->dts = CMSampleBufferGetDecodeTimeStamp(sample);
        unit->duration = CMSampleBufferGetDuration(sample);
        unit->bytes = CMSampleBufferGetTotalSampleSize(sample);
        unit->sourceIndex = (unsigned)(encodedIndex - 1);
        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
        CFDictionaryRef attachment = attachments && CFArrayGetCount(attachments)
            ? CFArrayGetValueAtIndex(attachments, 0) : NULL;
        CFTypeRef notSync = attachment ? CFDictionaryGetValue(attachment, kCMSampleAttachmentKey_NotSync) : NULL;
        unit->syncFrame = notSync != kCFBooleanTrue;
        if (!run->haveFirstOutput) {
            run->firstOutputTicks = mach_absolute_time();
            run->haveFirstOutput = true;
        }
        [run->encoded addObject:unit];
        run->outputFrames++;
    }
    run->callbacks++;
    pthread_cond_broadcast(&run->cond);
    pthread_mutex_unlock(&run->lock);
}

static NSUInteger input_index_for_pts(NSArray<ProbeFrame *> *inputs, CMTime pts) {
    if (!CMTIME_IS_NUMERIC(pts)) return NSNotFound;
    for (NSUInteger i = 0; i < inputs.count; i++)
        if (CMTimeCompare(inputs[i]->pts, pts) == 0) return i;
    return NSNotFound;
}

typedef struct {
    pthread_mutex_t lock;
    NSArray<ProbeFrame *> *inputs;
    NSMutableIndexSet *seen;
    unsigned returned;
    unsigned dropped;
    unsigned errors;
    double squaredError;
    uint64_t samples;
    unsigned bitDepth;
    OSType pixelFormat;
    unsigned width;
    unsigned height;
} DecodeResult;

static void decoded(void *context, void *sourceFrameRefcon, OSStatus status,
                    VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts, CMTime duration) {
    (void)sourceFrameRefcon;
    (void)duration;
    DecodeResult *result = context;
    pthread_mutex_lock(&result->lock);
    const NSUInteger index = input_index_for_pts(result->inputs, pts);
    if (status != noErr || !image) {
        if ((flags & kVTDecodeInfo_FrameDropped) || !image) result->dropped++;
        result->errors++;
        pthread_mutex_unlock(&result->lock);
        return;
    }
    if (index == NSNotFound || [result->seen containsIndex:index] ||
        CVPixelBufferGetWidth((CVPixelBufferRef)image) != result->width ||
        CVPixelBufferGetHeight((CVPixelBufferRef)image) != result->height ||
        CVPixelBufferGetPixelFormatType((CVPixelBufferRef)image) != result->pixelFormat ||
        !CVPixelBufferGetIOSurface((CVPixelBufferRef)image)) {
        result->errors++;
        pthread_mutex_unlock(&result->lock);
        return;
    }
    CVPixelBufferRef actual = (CVPixelBufferRef)image;
    CVPixelBufferRef expected = result->inputs[index]->pixelBuffer;
    if (CVPixelBufferLockBaseAddress(expected, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        result->errors++;
        pthread_mutex_unlock(&result->lock);
        return;
    }
    if (CVPixelBufferLockBaseAddress(actual, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        CVPixelBufferUnlockBaseAddress(expected, kCVPixelBufferLock_ReadOnly);
        result->errors++;
        pthread_mutex_unlock(&result->lock);
        return;
    }
    const unsigned bytesPerSample = result->bitDepth > 8 ? 2 : 1;
    const size_t width = result->width, height = result->height;
    double squared = 0.0;
    uint64_t count = 0;
    for (unsigned plane = 0; plane < 2; plane++) {
        const size_t planeWidth = plane ? (width + 1) / 2 : width;
        const size_t planeHeight = plane ? (height + 1) / 2 : height;
        const size_t components = plane ? 2 : 1;
        const size_t refPitch = CVPixelBufferGetBytesPerRowOfPlane(expected, plane);
        const size_t gotPitch = CVPixelBufferGetBytesPerRowOfPlane(actual, plane);
        const uint8_t *ref = CVPixelBufferGetBaseAddressOfPlane(expected, plane);
        const uint8_t *got = CVPixelBufferGetBaseAddressOfPlane(actual, plane);
        if (!ref || !got || refPitch < planeWidth * components * bytesPerSample ||
            gotPitch < planeWidth * components * bytesPerSample ||
            CVPixelBufferGetHeightOfPlane(expected, plane) < planeHeight ||
            CVPixelBufferGetHeightOfPlane(actual, plane) < planeHeight) {
            result->errors++;
            continue;
        }
        for (size_t row = 0; row < planeHeight; row++) {
            for (size_t column = 0; column < planeWidth * components; column++) {
                unsigned a, b;
                if (bytesPerSample == 1) {
                    a = ref[row * refPitch + column];
                    b = got[row * gotPitch + column];
                } else {
                    a = ((const uint16_t *)(ref + row * refPitch))[column] >> 6;
                    b = ((const uint16_t *)(got + row * gotPitch))[column] >> 6;
                }
                const double delta = (double)a - (double)b;
                squared += delta * delta;
                count++;
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(actual, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferUnlockBaseAddress(expected, kCVPixelBufferLock_ReadOnly);
    [result->seen addIndex:index];
    result->returned++;
    result->squaredError += squared;
    result->samples += count;
    pthread_mutex_unlock(&result->lock);
}

static NSComparisonResult compare_packet_times(id left, id right, void *context) {
    (void)context;
    EncodedUnit *a = left, *b = right;
    CMTime at = CMTIME_IS_NUMERIC(a->dts) ? a->dts : a->pts;
    CMTime bt = CMTIME_IS_NUMERIC(b->dts) ? b->dts : b->pts;
    return CMTimeCompare(at, bt) < 0 ? NSOrderedAscending : CMTimeCompare(at, bt) > 0 ? NSOrderedDescending : NSOrderedSame;
}

static CMTime packet_clock(EncodedUnit *unit, BOOL useDTS) {
    return useDTS ? unit->dts : unit->pts;
}

static void print_rate_metrics(NSArray<EncodedUnit *> *packets, NSArray<ProbeFrame *> *inputs,
                               CMTime limitDuration, uint64_t limitBytes) {
    if (packets.count == 0) { printf("rate=unavailable reason=no-packets\n"); return; }
    NSArray<EncodedUnit *> *ordered = [packets sortedArrayUsingFunction:compare_packet_times context:NULL];
    BOOL useDTS = YES;
    for (EncodedUnit *unit in ordered) if (!CMTIME_IS_NUMERIC(unit->dts)) { useDTS = NO; break; }
    uint64_t totalBytes = 0;
    NSUInteger totalKeyframes = 0;
    for (EncodedUnit *unit in ordered) {
        CMTime t = packet_clock(unit, useDTS);
        if (!CMTIME_IS_NUMERIC(t)) { printf("rate=unavailable reason=missing-DTS-and-PTS\n"); return; }
        totalBytes += unit->bytes;
        totalKeyframes += unit->syncFrame;
    }
    CMTime first = inputs.firstObject->pts;
    ProbeFrame *lastInput = inputs.lastObject;
    CMTime end = CMTimeAdd(lastInput->pts, lastInput->duration);
    CMTime span = CMTimeSubtract(end, first);
    const double seconds = CMTimeGetSeconds(span);
    if (!isfinite(seconds) || seconds <= 0.0) { printf("rate=unavailable reason=invalid-input-span\n"); return; }
    const double averageBps = (double)totalBytes * 8.0 / seconds;

    if (seconds < CMTimeGetSeconds(limitDuration)) {
        printf("rate_clock=%s average_bps=%.0f peak_1s=unavailable reason=clip-shorter-than-window bytes=%llu seconds=%.3f keyframes=%lu\n",
               useDTS ? "DTS" : "PTS(no-DTS; reordering-requested-off)", averageBps,
               (unsigned long long)totalBytes, seconds, (unsigned long)totalKeyframes);
        return;
    }
    CMTime firstWindowStart = first;
    CMTime timelineEnd = end;
    CMTime steadyThreshold = CMTimeAdd(first, limitDuration);
    uint64_t initialBytes = 0, peakBytes = 0, steadyPeakBytes = 0;
    NSUInteger initialKeyframes = 0, peakKeyframes = 0, steadyKeyframes = 0;
    CMTime peakStart = kCMTimeInvalid, steadyPeakStart = kCMTimeInvalid;
    CMTime firstWindowEnd = CMTimeAdd(firstWindowStart, limitDuration);
    for (EncodedUnit *unit in ordered) {
        CMTime t = packet_clock(unit, useDTS);
        if (CMTimeCompare(t, firstWindowStart) >= 0 && CMTimeCompare(t, firstWindowEnd) < 0) {
            initialBytes += unit->bytes;
            initialKeyframes += unit->syncFrame;
        }
    }
    for (NSUInteger candidate = 0; candidate <= ordered.count; candidate++) {
        CMTime start = candidate == 0 ? first : packet_clock(ordered[candidate - 1], useDTS);
        CMTime windowEnd = CMTimeAdd(start, limitDuration);
        if (CMTimeCompare(windowEnd, timelineEnd) > 0) continue;
        uint64_t windowBytes = 0;
        NSUInteger windowKeyframes = 0;
        for (EncodedUnit *unit in ordered) {
            CMTime t = packet_clock(unit, useDTS);
            if (CMTimeCompare(t, start) >= 0 && CMTimeCompare(t, windowEnd) < 0) {
                windowBytes += unit->bytes;
                windowKeyframes += unit->syncFrame;
            }
        }
        if (windowBytes > peakBytes) {
            peakBytes = windowBytes;
            peakStart = start;
            peakKeyframes = windowKeyframes;
        }
        if (CMTimeCompare(start, steadyThreshold) >= 0 && windowBytes > steadyPeakBytes) {
            steadyPeakBytes = windowBytes;
            steadyPeakStart = start;
            steadyKeyframes = windowKeyframes;
        }
    }
    const double windowSeconds = CMTimeGetSeconds(limitDuration);
    printf("rate_clock=%s total_bytes=%llu span_s=%.3f average_bps=%.0f initial_1s_bytes=%llu initial_1s_bps=%.0f initial_1s_keyframes=%lu peak_1s_bytes=%llu peak_1s_bps=%.0f peak_1s_start=%.6f peak_1s_keyframes=%lu steady_peak_1s_bytes=",
           useDTS ? "DTS" : "PTS(no-DTS; reordering-requested-off)", (unsigned long long)totalBytes, seconds,
           averageBps, (unsigned long long)initialBytes, (double)initialBytes * 8.0 / windowSeconds,
           (unsigned long)initialKeyframes, (unsigned long long)peakBytes, (double)peakBytes * 8.0 / windowSeconds,
           CMTimeGetSeconds(peakStart), (unsigned long)peakKeyframes);
    if (CMTIME_IS_NUMERIC(steadyPeakStart))
        printf("%llu steady_peak_1s_bps=%.0f steady_peak_1s_start=%.6f steady_peak_1s_keyframes=%lu",
               (unsigned long long)steadyPeakBytes, (double)steadyPeakBytes * 8.0 / windowSeconds,
               CMTimeGetSeconds(steadyPeakStart), (unsigned long)steadyKeyframes);
    else
        printf("unavailable steady_peak_1s_reason=no-full-window-after-initial-second");
    printf(" data_rate_limit_bytes=%llu data_rate_limit_s=%.3f observed_cap=%s\n",
           (unsigned long long)limitBytes, windowSeconds,
           peakBytes <= limitBytes ? "within-cap" : "over-cap");
}

typedef enum { RunPassed, RunUnavailable, RunFailed } RunStatus;

static RunStatus run_profile(const Profile *profile, id<MTLDevice> device,
                             NSString *moviePath, unsigned movieStep, unsigned frameCount,
                             unsigned width, unsigned height,
                             uint64_t averageBitRate, uint64_t dataLimitBytes) {
    printf("\nprofile=%s encoder_id=%s gpu=%s registry_id=0x%llx input=%s movie_step=%u\n", profile->name,
           ((__bridge NSString *)profile->encoderID).UTF8String, device.name.UTF8String, device.registryID,
           moviePath ? "movie-iosurface" : "synthetic-iosurface", movieStep);
    if (!video_encoder_is_registered(profile->encoderID)) {
        printf("UNAVAILABLE profile=%s reason=exact-driver-encoder-id-not-registered\n", profile->name);
        return RunUnavailable;
    }
    NSArray<ProbeFrame *> *inputs = nil;
    if (moviePath) {
        inputs = read_movie_frames(moviePath, profile, frameCount, movieStep);
        if (!inputs) return RunUnavailable;
        width = (unsigned)CVPixelBufferGetWidth(inputs[0]->pixelBuffer);
        height = (unsigned)CVPixelBufferGetHeight(inputs[0]->pixelBuffer);
    } else {
        NSMutableArray<ProbeFrame *> *made = [NSMutableArray arrayWithCapacity:frameCount];
        for (unsigned i = 0; i < frameCount; i++) {
            CMTime pts = CMTimeMake(i, FrameRate), duration = CMTimeMake(1, FrameRate);
            ProbeFrame *frame = make_input_frame(profile->pixelFormat, profile->bitDepth, i, width, height, pts, duration);
            if (!frame) {
                fprintf(stderr, "FAIL %s: could not allocate and fill IOSurface input %u\n", profile->name, i);
                return RunFailed;
            }
            [made addObject:frame];
        }
        inputs = made;
    }
    if (inputs.count < 2) return RunUnavailable;
    NSUInteger copiedToIOSurface = 0;
    NSUInteger derivedDurations = 0;
    NSMutableSet<NSNumber *> *surfaceIDs = [NSMutableSet setWithCapacity:inputs.count];
    for (ProbeFrame *frame in inputs) {
        copiedToIOSurface += frame->copiedToIOSurface;
        derivedDurations += frame->durationDerived;
        [surfaceIDs addObject:@(frame->surfaceID)];
    }
    if (surfaceIDs.count != inputs.count) {
        printf("UNAVAILABLE profile=%s reason=input-frames-share-iosurface distinct=%lu frames=%lu\n",
               profile->name, (unsigned long)surfaceIDs.count, (unsigned long)inputs.count);
        return RunUnavailable;
    }
    for (NSUInteger i = 1; i < inputs.count; i++) {
        if (!CMTIME_IS_NUMERIC(inputs[i]->pts) || CMTimeCompare(inputs[i]->pts, inputs[i - 1]->pts) <= 0) {
            fprintf(stderr, "UNAVAILABLE %s: source timestamps are not strictly increasing\n", profile->name);
            return RunUnavailable;
        }
    }

    NSDictionary *attributes = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(profile->pixelFormat),
        (id)kCVPixelBufferWidthKey: @(width),
        (id)kCVPixelBufferHeightKey: @(height),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    NSDictionary *spec = @{
        (id)kVTVideoEncoderSpecification_EncoderID: (__bridge NSString *)profile->encoderID,
        (id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES,
        (id)kVTVideoEncoderSpecification_RequiredEncoderGPURegistryID: @(device.registryID),
    };
    RunState run = {0};
    pthread_mutex_init(&run.lock, NULL);
    pthread_cond_init(&run.cond, NULL);
    run.inputs = [inputs mutableCopy];
    run.encoded = [NSMutableArray arrayWithCapacity:inputs.count];
    run.encodedIndexes = [NSMutableIndexSet indexSet];
    VTCompressionSessionRef encoder = NULL;
    OSStatus status = VTCompressionSessionCreate(NULL, width, height, profile->codec,
        (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)attributes, NULL,
        encoded, &run, &encoder);
    if (status != noErr || !encoder) {
        printf("UNAVAILABLE profile=%s reason=session-create status=%d exact_id=%s required_gpu=0x%llx\n",
               profile->name, (int)status, ((__bridge NSString *)profile->encoderID).UTF8String, device.registryID);
        pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunUnavailable;
    }
    CFTypeRef selectedID = NULL, hardware = NULL;
    status = VTSessionCopyProperty(encoder, kVTCompressionPropertyKey_EncoderID, NULL, &selectedID);
    BOOL exactID = status == noErr && selectedID && CFEqual(selectedID, profile->encoderID);
    if (!exactID) {
        printf("FAIL profile=%s reason=selected-encoder-id-mismatch status=%d selected=%s expected=%s\n",
               profile->name, (int)status, cf_string(selectedID).UTF8String, ((__bridge NSString *)profile->encoderID).UTF8String);
        if (selectedID) CFRelease(selectedID);
        VTCompressionSessionInvalidate(encoder); CFRelease(encoder);
        pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunFailed;
    }
    if (selectedID) CFRelease(selectedID);
    status = VTSessionCopyProperty(encoder, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hardware);
    BOOL isHardware = status == noErr && hardware == kCFBooleanTrue;
    if (hardware) CFRelease(hardware);
    if (!isHardware) {
        printf("FAIL profile=%s reason=encoder-not-hardware status=%d\n", profile->name, (int)status);
        VTCompressionSessionInvalidate(encoder); CFRelease(encoder);
        pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunFailed;
    }
    CFTypeRef selectedGPU = NULL;
    OSStatus selectedGPUStatus = VTSessionCopyProperty(encoder, kVTCompressionPropertyKey_UsingGPURegistryID, NULL, &selectedGPU);
    BOOL encoderGPUExact = NO;
    if (selectedGPU && CFGetTypeID(selectedGPU) == CFNumberGetTypeID()) {
        uint64_t registryID = 0;
        encoderGPUExact = CFNumberGetValue((CFNumberRef)selectedGPU, kCFNumberSInt64Type, &registryID) && registryID == device.registryID;
    }
    printf("encoder_required_gpu=0x%llx readback=%s status=%d\n", device.registryID,
           encoderGPUExact ? "matches" : selectedGPU ? "different" : "unavailable", (int)selectedGPUStatus);
    if (selectedGPU && !encoderGPUExact) {
        printf("FAIL profile=%s reason=encoder-gpu-mismatch\n", profile->name);
        CFRelease(selectedGPU);
        VTCompressionSessionInvalidate(encoder); CFRelease(encoder);
        pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunFailed;
    }
    if (selectedGPU) CFRelease(selectedGPU);

    NSNumber *average = @(averageBitRate);
    NSNumber *limitBytes = @(dataLimitBytes);
    NSArray *limits = @[limitBytes, @1];
    struct { CFStringRef key; CFTypeRef value; const char *label; } properties[] = {
        { kVTCompressionPropertyKey_ProfileLevel, profile_level(profile), "profile" },
        { kVTCompressionPropertyKey_RealTime, kCFBooleanTrue, "real-time" },
        { kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse, "frame-reordering" },
        { kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)average, "average-bitrate" },
        { kVTCompressionPropertyKey_DataRateLimits, (__bridge CFArrayRef)limits, "data-rate-limits" },
    };
    for (size_t i = 0; i < sizeof(properties) / sizeof(properties[0]); i++) {
        status = VTSessionSetProperty(encoder, properties[i].key, properties[i].value);
        if (status != noErr) {
            printf("UNAVAILABLE profile=%s reason=property-%s status=%d\n", profile->name, properties[i].label, (int)status);
            VTCompressionSessionInvalidate(encoder); CFRelease(encoder);
            pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
            return RunUnavailable;
        }
    }
    const OSStatus dataLimitsSetStatus = status;
    CFTypeRef actualProfile = NULL, actualLimits = NULL;
    status = VTSessionCopyProperty(encoder, kVTCompressionPropertyKey_ProfileLevel, NULL, &actualProfile);
    BOOL profileApplied = status == noErr && actualProfile && CFEqual(actualProfile, profile_level(profile));
    if (actualProfile) CFRelease(actualProfile);
    OSStatus limitsReadbackStatus = VTSessionCopyProperty(encoder, kVTCompressionPropertyKey_DataRateLimits, NULL, &actualLimits);
    BOOL limitsReadbackMatches = limitsReadbackStatus == noErr && actualLimits && CFEqual(actualLimits, (__bridge CFTypeRef)limits);
    BOOL limitsReadbackPresent = actualLimits != NULL;
    if (actualLimits) CFRelease(actualLimits);
    if (!profileApplied) {
        printf("UNAVAILABLE profile=%s reason=profile-readback profile=%s\n",
               profile->name, profileApplied ? "applied" : "not-applied");
        VTCompressionSessionInvalidate(encoder); CFRelease(encoder);
        pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunUnavailable;
    }
    CFTypeRef actualAverage = NULL;
    OSStatus averageReadbackStatus = VTSessionCopyProperty(encoder, kVTCompressionPropertyKey_AverageBitRate, NULL, &actualAverage);
    long long averageReadback = -1;
    BOOL averageReadbackPresent = actualAverage && CFGetTypeID(actualAverage) == CFNumberGetTypeID() &&
        CFNumberGetValue((CFNumberRef)actualAverage, kCFNumberLongLongType, &averageReadback);
    if (actualAverage) CFRelease(actualAverage);
    const char *limitsReadback = limitsReadbackMatches ? "matches" : limitsReadbackPresent ? "different" : "unavailable";
    printf("rate_control average_bitrate_set=%llu average_bitrate_readback=%s average_readback_value=%lld average_readback_status=%d data_limits_set=%llu/1s data_limits_set_status=%d data_limits_readback=%s data_limits_readback_status=%d\n",
           (unsigned long long)averageBitRate, averageReadbackPresent ? "available" : "unavailable",
           averageReadback, (int)averageReadbackStatus, (unsigned long long)dataLimitBytes,
           (int)dataLimitsSetStatus, limitsReadback, (int)limitsReadbackStatus);
    status = VTCompressionSessionPrepareToEncodeFrames(encoder);
    if (status != noErr) {
        printf("UNAVAILABLE profile=%s reason=prepare status=%d\n", profile->name, (int)status);
        VTCompressionSessionInvalidate(encoder); CFRelease(encoder);
        pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunUnavailable;
    }

    for (unsigned i = 0; i < inputs.count; i++) {
        ProbeFrame *frame = inputs[i];
        if (IOSurfaceGetID(frame->surface) != frame->surfaceID || IOSurfaceGetSeed(frame->surface) != frame->surfaceSeed) {
            fprintf(stderr, "FAIL %s: IOSurface identity changed before submit at frame %u\n", profile->name, i);
            pthread_mutex_lock(&run.lock); run.errors++; pthread_mutex_unlock(&run.lock);
            break;
        }
        const uint64_t begin = mach_absolute_time();
        pthread_mutex_lock(&run.lock);
        if (!run.haveFirstSubmit) { run.firstSubmitTicks = begin; run.haveFirstSubmit = true; }
        run.submitted++;
        pthread_mutex_unlock(&run.lock);
        VTEncodeInfoFlags flags = 0;
        status = VTCompressionSessionEncodeFrame(encoder, frame->pixelBuffer, frame->pts, frame->duration,
            NULL, (void *)(uintptr_t)(i + 1), &flags);
        const int32_t uses = IOSurfaceGetUseCount(frame->surface);
        if (uses > frame->peakUseCount) frame->peakUseCount = uses;
        if (status != noErr) {
            fprintf(stderr, "FAIL %s: VTCompressionSessionEncodeFrame[%u]=%d\n", profile->name, i, (int)status);
            pthread_mutex_lock(&run.lock); run.errors++; pthread_mutex_unlock(&run.lock);
            break;
        }
    }
    const unsigned submitted = run.submitted;
    OSStatus completeStatus = VTCompressionSessionCompleteFrames(encoder, kCMTimeInvalid);
    if (completeStatus != noErr) {
        fprintf(stderr, "FAIL %s: CompleteFrames=%d\n", profile->name, (int)completeStatus);
        pthread_mutex_lock(&run.lock); run.errors++; pthread_mutex_unlock(&run.lock);
    }
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 30;
    pthread_mutex_lock(&run.lock);
    while (run.callbacks < submitted) {
        int waitStatus = pthread_cond_timedwait(&run.cond, &run.lock, &deadline);
        if (waitStatus == ETIMEDOUT) { run.errors++; break; }
    }
    pthread_mutex_unlock(&run.lock);
    int32_t maximumBaselineUseCount = 0, maximumPeakUseCount = 0, maximumFinalUseCount = 0;
    BOOL identityStable = YES;
    for (ProbeFrame *frame in inputs) {
        const int32_t useCount = IOSurfaceGetUseCount(frame->surface);
        if (useCount > frame->peakUseCount) frame->peakUseCount = useCount;
        if (IOSurfaceGetID(frame->surface) != frame->surfaceID || IOSurfaceGetSeed(frame->surface) != frame->surfaceSeed)
            identityStable = NO;
        if (frame->baselineUseCount > maximumBaselineUseCount) maximumBaselineUseCount = frame->baselineUseCount;
        if (frame->peakUseCount > maximumPeakUseCount) maximumPeakUseCount = frame->peakUseCount;
    }
    VTCompressionSessionInvalidate(encoder);
    CFRelease(encoder);

    BOOL useCountsReturned = YES;
    for (ProbeFrame *frame in inputs) {
        const int32_t finalUses = IOSurfaceGetUseCount(frame->surface);
        if (finalUses > maximumFinalUseCount) maximumFinalUseCount = finalUses;
        if (finalUses != frame->baselineUseCount) useCountsReturned = NO;
        if (finalUses > frame->peakUseCount) frame->peakUseCount = finalUses;
    }
    printf("encoder_id=%s hardware=1 gpu=%s registry_id=0x%llx profile=%s size=%ux%u bit_depth=%u input_frames=%lu submitted=%u encoded=%u callbacks=%u encode_errors=%u first_packet_ms=%.3f iosurface_frames=%lu distinct_iosurfaces=%lu source_frames_copied_to_iosurface=%lu derived_input_durations=%lu iosurface_use_count_max=%d/%d/%d identity_stable=%s lifecycle=%s average_target_bps=%llu data_rate_limit_bytes=%llu/1s\n",
           ((__bridge NSString *)profile->encoderID).UTF8String, device.name.UTF8String, device.registryID, profile->name, width, height, profile->bitDepth,
           (unsigned long)inputs.count, submitted, run.outputFrames, run.callbacks, run.errors,
           run.haveFirstOutput && run.haveFirstSubmit ? ticks_to_ms(run.firstOutputTicks - run.firstSubmitTicks) : -1.0,
           (unsigned long)inputs.count, (unsigned long)surfaceIDs.count, (unsigned long)copiedToIOSurface, (unsigned long)derivedDurations,
           maximumBaselineUseCount, maximumPeakUseCount, maximumFinalUseCount, identityStable ? "yes" : "no",
           useCountsReturned ? "use-count-returned-to-baseline" : "use-count-or-identity-mismatch",
           (unsigned long long)averageBitRate, (unsigned long long)dataLimitBytes);
    print_rate_metrics(run.encoded, inputs, CMTimeMake(1, 1), dataLimitBytes);
    if (!useCountsReturned || !identityStable) run.errors++;

    if (run.errors || run.outputFrames != inputs.count || run.callbacks != submitted || run.encodedIndexes.count != submitted) {
        printf("FAIL profile=%s reason=encoded-output-count-or-lifecycle encoded=%u expected=%lu callbacks=%u submitted=%u errors=%u indexes=%lu\n",
               profile->name, run.outputFrames, (unsigned long)inputs.count, run.callbacks, submitted, run.errors,
               (unsigned long)run.encodedIndexes.count);
        pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunFailed;
    }

    DecodeResult result = {0};
    pthread_mutex_init(&result.lock, NULL);
    result.inputs = inputs;
    result.seen = [NSMutableIndexSet indexSet];
    result.bitDepth = profile->bitDepth;
    result.pixelFormat = profile->pixelFormat;
    result.width = width;
    result.height = height;
    VTDecompressionOutputCallbackRecord output = { decoded, &result };
    NSDictionary *decoderSpec = @{
        (id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES,
    };
    VTDecompressionSessionRef decoder = NULL;
    EncodedUnit *first = run.encoded.firstObject;
    status = VTDecompressionSessionCreate(NULL, CMSampleBufferGetFormatDescription(first->sample),
        (__bridge CFDictionaryRef)decoderSpec, (__bridge CFDictionaryRef)attributes, &output, &decoder);
    if (status != noErr || !decoder) {
        printf("UNAVAILABLE profile=%s reason=hardware-roundtrip-decoder-create status=%d\n", profile->name, (int)status);
        pthread_mutex_destroy(&result.lock); pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunUnavailable;
    }
    CFTypeRef decoderHardware = NULL;
    status = VTSessionCopyProperty(decoder, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &decoderHardware);
    BOOL decodeHardware = status == noErr && decoderHardware == kCFBooleanTrue;
    if (decoderHardware) CFRelease(decoderHardware);
    if (!decodeHardware) {
        printf("FAIL profile=%s reason=roundtrip-decoder-not-hardware status=%d\n", profile->name, (int)status);
        VTDecompressionSessionInvalidate(decoder); CFRelease(decoder);
        pthread_mutex_destroy(&result.lock); pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunFailed;
    }
    CFTypeRef decodeGPU = NULL;
    OSStatus decodeGPUStatus = VTSessionCopyProperty(decoder, kVTDecompressionPropertyKey_UsingGPURegistryID, NULL, &decodeGPU);
    BOOL decodeGPUExact = NO;
    if (decodeGPU && CFGetTypeID(decodeGPU) == CFNumberGetTypeID()) {
        uint64_t registryID = 0;
        decodeGPUExact = CFNumberGetValue((CFNumberRef)decodeGPU, kCFNumberSInt64Type, &registryID) && registryID == device.registryID;
    }
    printf("roundtrip_decoder_required_gpu=0x%llx readback=%s status=%d\n", device.registryID,
           decodeGPUExact ? "matches" : decodeGPU ? "different" : "unavailable", (int)decodeGPUStatus);
    if (decodeGPU && !decodeGPUExact) {
        printf("FAIL profile=%s reason=roundtrip-decoder-gpu-mismatch\n", profile->name);
        CFRelease(decodeGPU);
        VTDecompressionSessionInvalidate(decoder); CFRelease(decoder);
        pthread_mutex_destroy(&result.lock); pthread_cond_destroy(&run.cond); pthread_mutex_destroy(&run.lock);
        return RunFailed;
    }
    if (decodeGPU) CFRelease(decodeGPU);
    for (EncodedUnit *unit in run.encoded) {
        VTDecodeInfoFlags flags = 0;
        status = VTDecompressionSessionDecodeFrame(decoder, unit->sample,
            kVTDecodeFrame_EnableAsynchronousDecompression, NULL, &flags);
        if (status != noErr) {
            fprintf(stderr, "FAIL %s: decode packet %u status=%d\n", profile->name, unit->sourceIndex, (int)status);
            pthread_mutex_lock(&result.lock); result.errors++; pthread_mutex_unlock(&result.lock);
        }
    }
    OSStatus finish = VTDecompressionSessionFinishDelayedFrames(decoder);
    OSStatus wait = VTDecompressionSessionWaitForAsynchronousFrames(decoder);
    if (finish != noErr || wait != noErr) { pthread_mutex_lock(&result.lock); result.errors++; pthread_mutex_unlock(&result.lock); }
    VTDecompressionSessionInvalidate(decoder);
    CFRelease(decoder);
    const double maxSample = profile->bitDepth == 10 ? 1023.0 : 255.0;
    const double mse = result.samples ? result.squaredError / (double)result.samples : INFINITY;
    const double psnr = mse > 0.0 && isfinite(mse) ? 10.0 * log10(maxSample * maxSample / mse) : INFINITY;
    const BOOL decodeOK = result.errors == 0 && result.returned == inputs.count && result.seen.count == inputs.count;
    printf("roundtrip_decoder_hardware=1 decoded=%u expected=%lu dropped=%u decode_errors=%u psnr_db=%.2f decode_result=%s\n",
           result.returned, (unsigned long)inputs.count, result.dropped, result.errors, psnr,
           decodeOK && psnr >= 30.0 ? "PASS" : "FAIL");
    pthread_mutex_destroy(&result.lock);
    pthread_cond_destroy(&run.cond);
    pthread_mutex_destroy(&run.lock);
    return decodeOK && psnr >= 30.0 ? RunPassed : RunFailed;
}

int main(int argc, char **argv) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    unsigned frameCount = DefaultFrames, width = Width, height = Height, movieStep = 1;
    uint64_t averageBitRate = TargetBitRate, dataLimitBytes = DataRateLimitBytes;
    NSString *movie = nil;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--movie") && i + 1 < argc) movie = @(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frameCount = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--movie-step") && i + 1 < argc) movieStep = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--width") && i + 1 < argc) width = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--height") && i + 1 < argc) height = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--average-bps") && i + 1 < argc) averageBitRate = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--data-limit-bytes") && i + 1 < argc) dataLimitBytes = strtoull(argv[++i], NULL, 10);
        else {
            fprintf(stderr, "usage: %s [--movie input.mov] [--frames 2..%u] [--movie-step N] [--width N --height N] [--average-bps N] [--data-limit-bytes N]\n",
                    argv[0], MaximumFrames);
            return 2;
        }
    }
    if (frameCount < 2 || frameCount > MaximumFrames || !movieStep || !width || !height || !averageBitRate || !dataLimitBytes) {
        fprintf(stderr, "FAIL: frame count must be 2..%u and sizes/rates must be positive\n", MaximumFrames);
        return 2;
    }
    id<MTLDevice> device = find_rtx3080();
    if (!device) {
        puts("UNAVAILABLE: no RTX 3080 Metal device; no other GPU or system encoder will be substituted");
        return 2;
    }
    printf("device=%s registry_id=0x%llx\n", device.name.UTF8String, device.registryID);
    unsigned passed = 0, unavailable = 0, failed = 0;
    for (size_t i = 0; i < sizeof(Profiles) / sizeof(Profiles[0]); i++) {
        @autoreleasepool {
            RunStatus status = run_profile(&Profiles[i], device, movie, movieStep, frameCount, width, height,
                                           averageBitRate, dataLimitBytes);
            passed += status == RunPassed;
            unavailable += status == RunUnavailable;
            failed += status == RunFailed;
        }
    }
    printf("SUMMARY roundtrip_pass=%u unavailable=%u fail=%u rate_limit_result=observed-only target_gpu=RTX-3080 target_encoders=com.nvmtl.*.nvenc\n",
           passed, unavailable, failed);
    return failed ? 1 : passed ? 0 : 2;
}}
