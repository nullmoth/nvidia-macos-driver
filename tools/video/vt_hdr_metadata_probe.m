/* SPDX-License-Identifier: MIT
 * Decode an HDR HEVC asset through the registered VideoToolbox decoder and
 * verify that format-description color/HDR extensions reach each decoded
 * IOSurface. --fallback selects the VideoToolbox-session-pool path.
 *
 * Build:
 *   clang -fobjc-arc -framework Foundation -framework AVFoundation \
 *     -framework CoreMedia -framework CoreVideo -framework VideoToolbox \
 *     -framework IOSurface tools/video/vt_hdr_metadata_probe.m \
 *     -o vt-hdr-metadata-probe
 * Run:
 *   NVENCVT_LOG=1 ./vt-hdr-metadata-probe /path/to/libnvencvt.dylib /path/to/hdr-main10.mov
 *   NVENCVT_LOG=1 ./vt-hdr-metadata-probe --fallback /path/to/libnvencvt.dylib /path/to/hdr-main10.mov
 * Check the NVEncVT log for an hvc1 decoder instance and "startSession: HEVC".
 */
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef OSStatus (*RegisterDecoder)(int);

static const char *const kNames[] = {
    "color-primaries", "transfer-function", "ycbcr-matrix",
    "mastering-display", "content-light",
};

static void require(BOOL condition, NSString *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message.UTF8String);
        exit(1);
    }
}

static NSString *describe(CFTypeRef value)
{
    if (!value) return @"<missing>";
    CFStringRef string = CFCopyDescription(value);
    return CFBridgingRelease(string);
}

static BOOL compareMetadata(CMFormatDescriptionRef format, CVImageBufferRef image)
{
    const CFStringRef formatKeys[] = {
        kCMFormatDescriptionExtension_ColorPrimaries,
        kCMFormatDescriptionExtension_TransferFunction,
        kCMFormatDescriptionExtension_YCbCrMatrix,
        kCMFormatDescriptionExtension_MasteringDisplayColorVolume,
        kCMFormatDescriptionExtension_ContentLightLevelInfo,
    };
    const CFStringRef bufferKeys[] = {
        kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey,
        kCVImageBufferYCbCrMatrixKey, kCVImageBufferMasteringDisplayColorVolumeKey,
        kCVImageBufferContentLightLevelInfoKey,
    };
    BOOL matches = YES;
    for (unsigned i = 0; i < sizeof(formatKeys) / sizeof(formatKeys[0]); ++i) {
        CFTypeRef expected = CMFormatDescriptionGetExtension(format, formatKeys[i]);
        CFTypeRef actual = CVBufferCopyAttachment(image, bufferKeys[i], NULL);
        BOOL equal = expected && actual && CFEqual(expected, actual);
        if (!equal) {
            fprintf(stderr, "  metadata %s expected=%s actual=%s\n", kNames[i],
                describe(expected).UTF8String, describe(actual).UTF8String);
            matches = NO;
        }
        if (actual) CFRelease(actual);
    }
    return matches;
}

static void verifyExpectedHDRMetadata(CMFormatDescriptionRef format)
{
    const CFTypeRef primaries = CMFormatDescriptionGetExtension(format,
        kCMFormatDescriptionExtension_ColorPrimaries);
    const CFTypeRef transfer = CMFormatDescriptionGetExtension(format,
        kCMFormatDescriptionExtension_TransferFunction);
    const CFTypeRef matrix = CMFormatDescriptionGetExtension(format,
        kCMFormatDescriptionExtension_YCbCrMatrix);
    const CFTypeRef mastering = CMFormatDescriptionGetExtension(format,
        kCMFormatDescriptionExtension_MasteringDisplayColorVolume);
    const CFTypeRef light = CMFormatDescriptionGetExtension(format,
        kCMFormatDescriptionExtension_ContentLightLevelInfo);
    static const uint8_t expectedMastering[] = {
        0x33,0xc2,0x86,0xc4, 0x1d,0x4c,0x0b,0xb8, 0x84,0xd0,0x3e,0x80,
        0x3d,0x13,0x40,0x42, 0x00,0x98,0x96,0x80, 0x00,0x00,0x00,0x32,
    };
    static const uint8_t expectedLight[] = { 0x03,0xe8,0x01,0x90 };
    require(primaries && CFEqual(primaries, kCVImageBufferColorPrimaries_ITU_R_2020),
        @"fixture declares BT.2020 primaries");
    require(transfer && CFEqual(transfer, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ),
        @"fixture declares SMPTE ST 2084 PQ transfer");
    require(matrix && CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_2020),
        @"fixture declares BT.2020 non-constant-luminance matrix");
    require(mastering && CFGetTypeID(mastering) == CFDataGetTypeID() &&
        CFDataGetLength((CFDataRef)mastering) == sizeof(expectedMastering) &&
        memcmp(CFDataGetBytePtr((CFDataRef)mastering), expectedMastering, sizeof(expectedMastering)) == 0,
        @"fixture declares the expected mastering display metadata");
    require(light && CFGetTypeID(light) == CFDataGetTypeID() &&
        CFDataGetLength((CFDataRef)light) == sizeof(expectedLight) &&
        memcmp(CFDataGetBytePtr((CFDataRef)light), expectedLight, sizeof(expectedLight)) == 0,
        @"fixture declares MaxCLL=1000 and MaxFALL=400");
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        bool fallback = false;
        int argument = 1;
        if (argc > 1 && !strcmp(argv[1], "--fallback")) { fallback = true; argument++; }
        require(argc == argument + 2, @"usage: probe [--fallback] libnvencvt.dylib hdr-main10.mov");
        if (fallback) require(setenv("NVDEC_NOOWNPOOL", "1", 1) == 0, @"select VideoToolbox's decoder-session pool");
        void *library = dlopen(argv[argument], RTLD_NOW | RTLD_LOCAL);
        require(library != NULL, [NSString stringWithFormat:@"load NVEncVT library: %s", dlerror() ?: "unknown"]);
        RegisterDecoder registerDecoder = (RegisterDecoder)dlsym(library, "NVEncVT_Register");
        require(registerDecoder != NULL, @"find NVEncVT_Register");
        const OSStatus registration = registerDecoder(1200);
        require(registration == noErr, [NSString stringWithFormat:@"register decoder (status %d)", (int)registration]);

        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[argument + 1]]];
        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
        dispatch_semaphore_t tracksReady = dispatch_semaphore_create(0);
        __block NSArray<AVAssetTrack *> *tracks = nil;
        __block NSError *trackError = nil;
        [asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *loaded, NSError *error) {
            tracks = loaded; trackError = error; dispatch_semaphore_signal(tracksReady);
        }];
        dispatch_semaphore_wait(tracksReady, DISPATCH_TIME_FOREVER);
        require(trackError == nil && tracks.count == 1,
            [NSString stringWithFormat:@"load exactly one video track: %@", trackError]);
        NSArray *formatObjects = tracks.firstObject.formatDescriptions;
        require(formatObjects.count == 1, @"asset track has one stable HEVC format description");
        CMFormatDescriptionRef format = (__bridge CMFormatDescriptionRef)formatObjects.firstObject;
        require(CFGetTypeID(format) == CMFormatDescriptionGetTypeID(), @"track format description is a CoreMedia format");
        NSError *error = nil;
        AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
        require(reader != nil, [NSString stringWithFormat:@"create asset reader: %@", error]);
        NSDictionary *outputSettings = @{
            (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
            (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
            AVVideoDecompressionPropertiesKey : @{
                (id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder : @YES,
            },
        };
        AVAssetReaderTrackOutput *output = [[AVAssetReaderTrackOutput alloc]
            initWithTrack:tracks.firstObject outputSettings:outputSettings];
        output.alwaysCopiesSampleData = NO;
        require([reader canAddOutput:output], @"asset reader accepts required hardware P010 output");
        [reader addOutput:output];
        require([reader startReading], [NSString stringWithFormat:@"start asset reader: %@", reader.error]);

        const CFStringRef formatKeys[] = {
            kCMFormatDescriptionExtension_ColorPrimaries,
            kCMFormatDescriptionExtension_TransferFunction,
            kCMFormatDescriptionExtension_YCbCrMatrix,
            kCMFormatDescriptionExtension_MasteringDisplayColorVolume,
            kCMFormatDescriptionExtension_ContentLightLevelInfo,
        };
        for (unsigned i = 0; i < sizeof(formatKeys) / sizeof(formatKeys[0]); ++i) {
            CFTypeRef extension = CMFormatDescriptionGetExtension(format, formatKeys[i]);
            require(extension != NULL, [NSString stringWithFormat:@"asset format has %s metadata", kNames[i]]);
            printf("format-metadata %s=%s\n", kNames[i], describe(extension).UTF8String);
        }
        verifyExpectedHDRMetadata(format);
        const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
        require(dimensions.width > 0 && dimensions.height > 0 && !(dimensions.width & 1) && !(dimensions.height & 1),
            @"HEVC Main10 dimensions are nonzero and even");
        printf("source=%s dimensions=%dx%d pool-mode=%s decoder=required-hardware\n",
            argv[argument + 1], dimensions.width, dimensions.height,
            fallback ? "VideoToolbox-session-pool" : "NVEncVT-own-pool");
        unsigned submitted = 0, errors = 0;
        CMSampleBufferRef sample = NULL;
        while ((sample = [output copyNextSampleBuffer])) {
            CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
            BOOL valid = image != NULL && CVPixelBufferGetPixelFormatType((CVPixelBufferRef)image) ==
                kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange &&
                CVPixelBufferGetIOSurface((CVPixelBufferRef)image) != NULL;
            BOOL metadata = image && compareMetadata(format, image);
            CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
            require(pts.timescale == 6000 && pts.value == (int64_t)submitted * 1000,
                @"fixture PTS values are ordered at six frames per second");
            printf("frame=%u pts=%lld/%d pixel-format=x420 iosurface=%d metadata=%s\n",
                submitted, (long long)pts.value, pts.timescale,
                image && CVPixelBufferGetIOSurface((CVPixelBufferRef)image) != NULL,
                metadata ? "match" : "mismatch");
            if (!valid || !metadata) errors++;
            submitted++;
            CFRelease(sample);
        }
        require([reader status] == AVAssetReaderStatusCompleted,
            [NSString stringWithFormat:@"asset reader completed: %@", reader.error]);
        require(submitted != 0, @"asset reader produced decoded Main10 frames");
        require(submitted == 12, @"fixture produced all 12 expected Main10 frames");
        printf("%s decoded=%u errors=%u hardware-required=1 pixel-format=x420\n",
            errors ? "FAIL" : "PASS", submitted, errors);
        return errors ? 1 : 0;
    }
}
