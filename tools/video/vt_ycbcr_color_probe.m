/* SPDX-License-Identifier: MIT
 * Exercise CoreVideo YCbCr range/matrix metadata through CoreAnimation and
 * VideoToolbox pixel transfer. Also check the decoder's five color/HDR
 * attachments on both pool-backed and individually allocated IOSurfaces.
 *
 * Build:
 *   clang -fobjc-arc -framework Foundation -framework CoreVideo \
 *     -framework CoreMedia -framework VideoToolbox -framework QuartzCore \
 *     -framework CoreGraphics \
 *     -framework IOSurface -framework Metal tools/video/vt_ycbcr_color_probe.m -o vt-ycbcr-color-probe
 * Run with an optional Metal device-name substring.
 */
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { kSize = 64, kPatchCount = 4, kMatrixCount = 3, kFormatCount = 4 };
static const double kPatchErrorTolerance = 0.006;

typedef struct { unsigned y, cb, cr; } YCbCr;
typedef struct { double r, g, b; } RGB;
typedef struct {
    OSType pixelFormat;
    const char *name;
    unsigned depth;
    bool fullRange;
} PixelFormat;
typedef struct {
    const char *name;
    double kr, kb;
} Matrix;

static const PixelFormat kFormats[kFormatCount] = {
    { kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, "NV12-video", 8, false },
    { kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, "NV12-full", 8, true },
    { kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, "P010-video", 10, false },
    { kCVPixelFormatType_420YpCbCr10BiPlanarFullRange, "P010-full", 10, true },
};
static const Matrix kMatrices[kMatrixCount] = {
    { "BT.601", 0.2990, 0.1140 },
    { "BT.709", 0.2126, 0.0722 },
    { "BT.2020", 0.2627, 0.0593 },
};

static CFStringRef matrixTag(unsigned matrix)
{
    switch (matrix) {
        case 0: return kCVImageBufferYCbCrMatrix_ITU_R_601_4;
        case 1: return kCVImageBufferYCbCrMatrix_ITU_R_709_2;
        default: return kCVImageBufferYCbCrMatrix_ITU_R_2020;
    }
}

/* These code triplets are deliberately held constant as the matrix tag changes. */
static const YCbCr kPatches[kPatchCount] = {
    { 100, 128, 128 }, { 154, 128, 128 }, { 48, 128, 240 }, { 172, 108, 60 },
};
static void require(bool ok, const char *message)
{
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static id<MTLDevice> selectDevice(const char *wanted)
{
    NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
    for (id<MTLDevice> device in devices) {
        if (!wanted || !*wanted || strcasestr(device.name.UTF8String, wanted)) return device;
    }
    fprintf(stderr, "Metal device '%s' was not found. Available devices:", wanted ?: "");
    for (id<MTLDevice> device in devices) fprintf(stderr, " [%s]", device.name.UTF8String);
    fputc('\n', stderr);
    exit(2);
}

static unsigned colorValue(const PixelFormat *format, unsigned patch, unsigned component)
{
    const YCbCr value = kPatches[patch];
    unsigned code = component == 0 ? value.y : component == 1 ? value.cb : value.cr;
    if (format->fullRange && patch == 2 && component == 2) code = 255;
    if (format->depth == 10) code *= 4;
    return code;
}

static void setSample(uint8_t *row, unsigned x, unsigned code, unsigned depth)
{
    if (depth == 8) row[x] = (uint8_t)code;
    else ((uint16_t *)row)[x] = (uint16_t)(code << 6);
}

static CFDictionaryRef makeColorExtensions(unsigned matrix, bool hdr, bool managed)
{
    CFMutableDictionaryRef extensions = CFDictionaryCreateMutable(NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (hdr || managed) {
        CFDictionarySetValue(extensions, kCMFormatDescriptionExtension_ColorPrimaries,
            hdr ? kCVImageBufferColorPrimaries_ITU_R_2020 : kCVImageBufferColorPrimaries_ITU_R_709_2);
        CFDictionarySetValue(extensions, kCMFormatDescriptionExtension_TransferFunction,
            hdr ? kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ : kCVImageBufferTransferFunction_ITU_R_709_2);
    }
    CFDictionarySetValue(extensions, kCMFormatDescriptionExtension_YCbCrMatrix, matrixTag(matrix));
    if (hdr) {
        const uint8_t mastering[] = { 0x33,0xc2,0x86,0xc4, 0x1d,0x4c,0x0b,0xb8,
                                      0x84,0xd0,0x3e,0x80, 0x3d,0x13,0x40,0x42,
                                      0x00,0x98,0x96,0x80, 0x00,0x00,0x00,0x32 };
        const uint8_t light[] = { 0x03,0xe8,0x01,0x90 };
        CFDataRef masteringData = CFDataCreate(NULL, mastering, sizeof(mastering));
        CFDataRef lightData = CFDataCreate(NULL, light, sizeof(light));
        CFDictionarySetValue(extensions, kCMFormatDescriptionExtension_MasteringDisplayColorVolume, masteringData);
        CFDictionarySetValue(extensions, kCMFormatDescriptionExtension_ContentLightLevelInfo, lightData);
        CFRelease(masteringData); CFRelease(lightData);
    }
    return extensions;
}

static void attachFormatDescriptionColor(CVPixelBufferRef buffer, unsigned matrix, bool hdr, bool managed)
{
    CFDictionaryRef extensions = makeColorExtensions(matrix, hdr, managed);
    CMVideoFormatDescriptionRef format = NULL;
    OSStatus status = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCMVideoCodecType_HEVC,
        kSize, kSize, extensions, &format);
    CFRelease(extensions);
    require(status == noErr && format != NULL, "create HEVC format description with color metadata");

    CFMutableDictionaryRef attachments = CFDictionaryCreateMutable(NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const CFStringRef extensionKeys[] = {
        kCMFormatDescriptionExtension_ColorPrimaries,
        kCMFormatDescriptionExtension_TransferFunction,
        kCMFormatDescriptionExtension_YCbCrMatrix,
        kCMFormatDescriptionExtension_MasteringDisplayColorVolume,
        kCMFormatDescriptionExtension_ContentLightLevelInfo,
    };
    const CFStringRef attachmentKeys[] = {
        kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey,
        kCVImageBufferYCbCrMatrixKey, kCVImageBufferMasteringDisplayColorVolumeKey,
        kCVImageBufferContentLightLevelInfoKey,
    };
    for (unsigned i = 0; i < sizeof(extensionKeys) / sizeof(extensionKeys[0]); ++i) {
        CFTypeRef value = CMFormatDescriptionGetExtension(format, extensionKeys[i]);
        if (value) CFDictionarySetValue(attachments, attachmentKeys[i], value);
    }
    CVBufferSetAttachments(buffer, attachments, kCVAttachmentMode_ShouldPropagate);
    CFRelease(attachments);
    CFRelease(format);
}

static CVPixelBufferRef makePixelBuffer(const PixelFormat *format, const Matrix *matrix,
                                        bool fromPool, bool hdr, bool managed)
{
    NSDictionary *attributes = @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} };
    CVPixelBufferRef buffer = NULL;
    if (fromPool) {
        CFNumberRef pixelType = CFNumberCreate(NULL, kCFNumberSInt32Type, &format->pixelFormat);
        int width = kSize, height = kSize;
        CFNumberRef w = CFNumberCreate(NULL, kCFNumberIntType, &width);
        CFNumberRef h = CFNumberCreate(NULL, kCFNumberIntType, &height);
        const void *keys[] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey,
                               kCVPixelBufferHeightKey, kCVPixelBufferIOSurfacePropertiesKey };
        const void *values[] = { pixelType, w, h, (__bridge CFDictionaryRef)attributes };
        CFDictionaryRef poolAttributes = CFDictionaryCreate(NULL, keys, values, 4,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CVPixelBufferPoolRef pool = NULL;
        const CVReturn poolStatus = CVPixelBufferPoolCreate(NULL, NULL, poolAttributes, &pool);
        const CVReturn bufferStatus = poolStatus == kCVReturnSuccess
            ? CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &buffer) : poolStatus;
        if (pool) CVPixelBufferPoolRelease(pool);
        CFRelease(poolAttributes); CFRelease(pixelType); CFRelease(w); CFRelease(h);
        if (bufferStatus != kCVReturnSuccess) return NULL;
    } else if (CVPixelBufferCreate(NULL, kSize, kSize, format->pixelFormat,
                                   (__bridge CFDictionaryRef)attributes, &buffer) != kCVReturnSuccess) {
        return NULL;
    }

    if (CVPixelBufferLockBaseAddress(buffer, 0) != kCVReturnSuccess) {
        CVPixelBufferRelease(buffer);
        return NULL;
    }
    const unsigned bytesPerSample = format->depth == 10 ? 2 : 1;
    uint8_t *yPlane = CVPixelBufferGetBaseAddressOfPlane(buffer, 0);
    uint8_t *uvPlane = CVPixelBufferGetBaseAddressOfPlane(buffer, 1);
    const size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(buffer, 0);
    const size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(buffer, 1);
    for (unsigned y = 0; y < kSize; ++y) {
        uint8_t *row = yPlane + y * yStride;
        for (unsigned x = 0; x < kSize; ++x) {
            unsigned p = (y >= kSize / 2 ? 2 : 0) + (x >= kSize / 2 ? 1 : 0);
            unsigned code = colorValue(format, p, 0);
            setSample(row, x, code, format->depth);
        }
    }
    for (unsigned y = 0; y < kSize / 2; ++y) {
        uint8_t *row = uvPlane + y * uvStride;
        for (unsigned x = 0; x < kSize / 2; ++x) {
            unsigned p = (y >= kSize / 4 ? 2 : 0) + (x >= kSize / 4 ? 1 : 0);
            unsigned cb = colorValue(format, p, 1);
            unsigned cr = colorValue(format, p, 2);
            setSample(row, 2 * x, cb, format->depth);
            setSample(row, 2 * x + 1, cr, format->depth);
        }
    }
    CVPixelBufferUnlockBaseAddress(buffer, 0);

    attachFormatDescriptionColor(buffer, (unsigned)(matrix - kMatrices), hdr, managed);
    return buffer;
}

static RGB expectedRGB(const PixelFormat *format, const Matrix *matrix, unsigned patch)
{
    double y, cb, cr;
    if (format->fullRange) {
        const double max = format->depth == 10 ? 1023.0 : 255.0;
        const double center = format->depth == 10 ? 512.0 : 128.0;
        y = colorValue(format, patch, 0) / max;
        cb = (colorValue(format, patch, 1) - center) / max;
        cr = (colorValue(format, patch, 2) - center) / max;
    } else {
        const double yOffset = format->depth == 10 ? 64.0 : 16.0;
        const double ySpan = format->depth == 10 ? 876.0 : 219.0;
        const double chromaOffset = format->depth == 10 ? 512.0 : 128.0;
        const double chromaSpan = format->depth == 10 ? 896.0 : 224.0;
        y = (colorValue(format, patch, 0) - yOffset) / ySpan;
        cb = (colorValue(format, patch, 1) - chromaOffset) / chromaSpan;
        cr = (colorValue(format, patch, 2) - chromaOffset) / chromaSpan;
    }
    RGB result;
    result.r = y + 2.0 * (1.0 - matrix->kr) * cr;
    result.b = y + 2.0 * (1.0 - matrix->kb) * cb;
    result.g = (y - matrix->kr * result.r - matrix->kb * result.b) / (1.0 - matrix->kr - matrix->kb);
    result.r = fmin(1.0, fmax(0.0, result.r));
    result.g = fmin(1.0, fmax(0.0, result.g));
    result.b = fmin(1.0, fmax(0.0, result.b));
    return result;
}

static bool convertWithVideoToolbox(CVPixelBufferRef source, float colors[kPatchCount][3])
{
    VTPixelTransferSessionRef session = NULL;
    if (VTPixelTransferSessionCreate(NULL, &session) != noErr) return false;
    NSDictionary *attributes = @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} };
    CVPixelBufferRef target = NULL;
    CVReturn createStatus = CVPixelBufferCreate(NULL, kSize, kSize,
        kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)attributes, &target);
    OSStatus status = createStatus == kCVReturnSuccess
        ? VTPixelTransferSessionTransferImage(session, source, target) : createStatus;
    VTPixelTransferSessionInvalidate(session);
    CFRelease(session);
    if (status != noErr) {
        if (target) CVPixelBufferRelease(target);
        return false;
    }
    if (CVPixelBufferLockBaseAddress(target, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        CVPixelBufferRelease(target);
        return false;
    }
    const uint8_t *base = CVPixelBufferGetBaseAddress(target);
    size_t stride = CVPixelBufferGetBytesPerRow(target);
    for (unsigned p = 0; p < kPatchCount; ++p) {
        const unsigned x = p & 1 ? 48 : 16;
        const unsigned y = p & 2 ? 48 : 16;
        const uint8_t *pixel = base + y * stride + x * 4;
        colors[p][0] = pixel[2] / 255.0f;
        colors[p][1] = pixel[1] / 255.0f;
        colors[p][2] = pixel[0] / 255.0f;
    }
    CVPixelBufferUnlockBaseAddress(target, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferRelease(target);
    return true;
}

static bool convertWithCoreAnimation(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                     CVPixelBufferRef source, bool managed,
                                     float colors[kPatchCount][3])
{
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:kSize height:kSize mipmapped:NO];
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:descriptor];
    if (!target) return false;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 1, 1);
    id<MTLCommandBuffer> clear = [queue commandBuffer];
    [[clear renderCommandEncoderWithDescriptor:pass] endEncoding];
    [clear commit]; [clear waitUntilCompleted];

    NSMutableDictionary *rendererOptions = [@{ kCARendererMetalCommandQueue : queue } mutableCopy];
    CGColorSpaceRef srgb = NULL;
    if (managed) {
        srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        rendererOptions[kCARendererColorSpace] = (__bridge id)srgb;
    }
    CARenderer *renderer = [CARenderer rendererWithMTLTexture:target options:rendererOptions];
    if (srgb) CGColorSpaceRelease(srgb);
    if (!renderer) return false;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *layer = [CALayer layer];
    layer.frame = CGRectMake(0, 0, kSize, kSize);
    layer.contents = (__bridge id)CVPixelBufferGetIOSurface(source);
    layer.contentsGravity = kCAGravityResize;
    renderer.layer = layer;
    renderer.bounds = CGRectMake(0, 0, kSize, kSize);
    [CATransaction commit];
    [CATransaction flush];
    [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
    [renderer addUpdateRect:renderer.bounds];
    [renderer render];
    [renderer endFrame];

    id<MTLBuffer> readback = [device newBufferWithLength:kSize * kSize * 4
                                                 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> copy = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [copy blitCommandEncoder];
    [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(kSize, kSize, 1) toBuffer:readback destinationOffset:0
     destinationBytesPerRow:kSize * 4 destinationBytesPerImage:kSize * kSize * 4];
    [blit endEncoding]; [copy commit]; [copy waitUntilCompleted];
    const uint8_t *bytes = readback.contents;
    for (unsigned p = 0; p < kPatchCount; ++p) {
        const unsigned x = p & 1 ? 48 : 16;
        const unsigned y = p & 2 ? 16 : 48;
        const uint8_t *pixel = bytes + (y * kSize + x) * 4;
        colors[p][0] = pixel[2] / 255.0f;
        colors[p][1] = pixel[1] / 255.0f;
        colors[p][2] = pixel[0] / 255.0f;
    }
    return true;
}

static double maxError(const float got[kPatchCount][3], const PixelFormat *format, const Matrix *matrix)
{
    double error = 0;
    for (unsigned p = 0; p < kPatchCount; ++p) {
        RGB expected = expectedRGB(format, matrix, p);
        error = fmax(error, fabs(got[p][0] - expected.r));
        error = fmax(error, fabs(got[p][1] - expected.g));
        error = fmax(error, fabs(got[p][2] - expected.b));
    }
    return error;
}

static double minAlternativeMatrixError(const float got[kPatchCount][3], const PixelFormat *format,
                                        unsigned selectedMatrix)
{
    double error = INFINITY;
    for (unsigned candidate = 0; candidate < kMatrixCount; ++candidate) {
        if (candidate != selectedMatrix)
            error = fmin(error, maxError(got, format, &kMatrices[candidate]));
    }
    return error;
}

static void verifyHDRAttachments(CVPixelBufferRef buffer)
{
    const CFStringRef attachmentKeys[] = {
        kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey,
        kCVImageBufferYCbCrMatrixKey, kCVImageBufferMasteringDisplayColorVolumeKey,
        kCVImageBufferContentLightLevelInfoKey,
    };
    const CFStringRef expected[] = {
        kCVImageBufferColorPrimaries_ITU_R_2020,
        kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ,
        kCVImageBufferYCbCrMatrix_ITU_R_2020,
    };
    for (unsigned i = 0; i < 3; ++i) {
        CFTypeRef actual = CVBufferCopyAttachment(buffer, attachmentKeys[i], NULL);
        require(actual && CFEqual(actual, expected[i]), "HDR color primaries, transfer, and matrix tags preserved");
        CFRelease(actual);
    }
    const uint8_t mastering[] = { 0x33,0xc2,0x86,0xc4, 0x1d,0x4c,0x0b,0xb8,
                                  0x84,0xd0,0x3e,0x80, 0x3d,0x13,0x40,0x42,
                                  0x00,0x98,0x96,0x80, 0x00,0x00,0x00,0x32 };
    const uint8_t light[] = { 0x03,0xe8,0x01,0x90 };
    CFTypeRef m = CVBufferCopyAttachment(buffer, attachmentKeys[3], NULL);
    CFTypeRef c = CVBufferCopyAttachment(buffer, attachmentKeys[4], NULL);
    require(m && CFGetTypeID(m) == CFDataGetTypeID() && CFDataGetLength(m) == sizeof(mastering) &&
            memcmp(CFDataGetBytePtr((CFDataRef)m), mastering, sizeof(mastering)) == 0,
            "mastering display metadata preserved byte for byte");
    require(c && CFGetTypeID(c) == CFDataGetTypeID() && CFDataGetLength(c) == sizeof(light) &&
            memcmp(CFDataGetBytePtr((CFDataRef)c), light, sizeof(light)) == 0,
            "content light metadata preserved byte for byte");
    CFRelease(m); CFRelease(c);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        bool diagnostic = false, managed = false;
        const char *deviceName = NULL;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--diagnostic")) diagnostic = true;
            else if (!strcmp(argv[i], "--managed")) managed = true;
            else if (!deviceName) deviceName = argv[i];
            else { fprintf(stderr, "usage: %s [--diagnostic] [--managed] [Metal-device-substring]\n", argv[0]); return 2; }
        }
        id<MTLDevice> device = selectDevice(deviceName);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        printf("device=\"%s\" unified=%d diagnostic=%d color-managed=%d\n", device.name.UTF8String,
            device.hasUnifiedMemory, diagnostic, managed);
        unsigned passed = 0, failures = 0;
        float caSamples[kFormatCount][kMatrixCount][2][kPatchCount][3] = {0};
        for (unsigned f = 0; f < kFormatCount; ++f) {
            for (unsigned m = 0; m < kMatrixCount; ++m) {
                for (unsigned allocation = 0; allocation < 2; ++allocation) {
                    const bool hdr = f >= 2 && m == 2;
                    CVPixelBufferRef source = makePixelBuffer(&kFormats[f], &kMatrices[m], allocation == 0, hdr, managed);
                    if (!source) {
                        printf("SKIP format=%s matrix=%s backing=%s reason=pixel-buffer-allocation\n",
                            kFormats[f].name, kMatrices[m].name, allocation ? "fallback" : "pool");
                        continue;
                    }
                    require(CVPixelBufferGetIOSurface(source) != NULL, "source is IOSurface backed");
                    if (hdr) verifyHDRAttachments(source);
                    float vt[kPatchCount][3] = {{0}}, ca[kPatchCount][3] = {{0}};
                    const bool vtOK = convertWithVideoToolbox(source, vt);
                    const bool caOK = convertWithCoreAnimation(device, queue, source, managed, ca);
                    if (!vtOK || !caOK) {
                        printf("SKIP format=%s matrix=%s backing=%s vt=%d ca=%d\n",
                            kFormats[f].name, kMatrices[m].name, allocation ? "fallback" : "pool", vtOK, caOK);
                        CVPixelBufferRelease(source);
                        continue;
                    }
                    for (unsigned p = 0; p < kPatchCount; ++p)
                        for (unsigned c = 0; c < 3; ++c) caSamples[f][m][allocation][p][c] = ca[p][c];
                    const bool compareSDR = !hdr && !managed;
                    double vtError = compareSDR ? maxError(vt, &kFormats[f], &kMatrices[m]) : 0;
                    double caError = compareSDR ? maxError(ca, &kFormats[f], &kMatrices[m]) : 0;
                    double vtWrongMatrix = compareSDR ? minAlternativeMatrixError(vt, &kFormats[f], m) : 0;
                    double caWrongMatrix = compareSDR ? minAlternativeMatrixError(ca, &kFormats[f], m) : 0;
                    printf("format=%s matrix=%s backing=%s hdr=%d managed=%d VT.max_error=",
                        kFormats[f].name, kMatrices[m].name, allocation ? "fallback" : "pool", hdr, managed);
                    if (!compareSDR) printf("not-compared(%s) CA.max_error=not-compared(%s)\n",
                        hdr ? "PQ-transfer" : "709-to-sRGB", hdr ? "PQ-to-BGRA8-needs-tone-map" : "sRGB-color-managed-output");
                    else printf("%.4f VT.wrong_matrix_min_error=%.4f CA.max_error=%.4f CA.wrong_matrix_min_error=%.4f\n",
                        vtError, vtWrongMatrix, caError, caWrongMatrix);
                    if (!hdr && !managed && caError > kPatchErrorTolerance) {
                        fprintf(stdout, "  CA alternative-matrix errors");
                        for (unsigned candidate = 0; candidate < kMatrixCount; ++candidate)
                            fprintf(stdout, " %s=%.4f", kMatrices[candidate].name,
                                maxError(ca, &kFormats[f], &kMatrices[candidate]));
                        fputc('\n', stdout);
                        for (unsigned p = 0; p < kPatchCount; ++p) {
                            RGB want = expectedRGB(&kFormats[f], &kMatrices[m], p);
                            printf("  patch=%u expected=%.3f,%.3f,%.3f CA=%.3f,%.3f,%.3f\n", p,
                                want.r, want.g, want.b, ca[p][0], ca[p][1], ca[p][2]);
                        }
                        CFTypeRef surfaceTag = IOSurfaceCopyValue(CVPixelBufferGetIOSurface(source), CFSTR("IOSurfaceYCbCrMatrix"));
                        fprintf(stdout, "  IOSurface matrix tag=%s\n", surfaceTag ? CFStringGetCStringPtr(surfaceTag, kCFStringEncodingUTF8) : "(missing)");
                        if (surfaceTag) CFRelease(surfaceTag);
                    }
                    if (compareSDR) require(vtError <= kPatchErrorTolerance,
                        "VideoToolbox RGB patches match matrix-only range and matrix");
                    if (compareSDR) require(vtWrongMatrix >= 0.04 && caWrongMatrix >= 0.04,
                        "VideoToolbox and Core Animation distinguish the selected matrix from alternatives");
                    if (!hdr && !managed && caError > kPatchErrorTolerance) {
                        failures++;
                        if (!diagnostic) require(false, "CoreAnimation RGB patches match the tagged range and matrix");
                    }
                    passed++;
                    CVPixelBufferRelease(source);
                }
            }
        }
        require(passed == kFormatCount * kMatrixCount * 2, "all pixel formats, matrices, and backing paths exercised");
        if (managed) {
            double matrixDelta = 0;
            for (unsigned f = 0; f < kFormatCount; ++f) {
                for (unsigned allocation = 0; allocation < 2; ++allocation) {
                    for (unsigned p = 0; p < kPatchCount; ++p) {
                        for (unsigned c = 0; c < 3; ++c) {
                            matrixDelta = fmax(matrixDelta, fabs(caSamples[f][0][allocation][p][c] -
                                caSamples[f][1][allocation][p][c]));
                        }
                    }
                }
            }
            printf("managed BT.601-vs-BT.709 max-delta=%.4f\n", matrixDelta);
            require(matrixDelta > 0.05, "managed BT.601 and BT.709 tags produce distinct sRGB color output");
        } else {
            double smallestCaseMatrixDelta = INFINITY;
            for (unsigned f = 0; f < kFormatCount; ++f) {
                for (unsigned allocation = 0; allocation < 2; ++allocation) {
                    double caseDelta = 0;
                    for (unsigned p = 0; p < kPatchCount; ++p) {
                        for (unsigned c = 0; c < 3; ++c) {
                            caseDelta = fmax(caseDelta, fabs(caSamples[f][0][allocation][p][c] -
                                caSamples[f][1][allocation][p][c]));
                        }
                    }
                    smallestCaseMatrixDelta = fmin(smallestCaseMatrixDelta, caseDelta);
                }
            }
            printf("matrix-only BT.601-vs-BT.709 minimum-case max-delta=%.4f\n", smallestCaseMatrixDelta);
            require(smallestCaseMatrixDelta > 0.07,
                "Core Animation distinguishes BT.601 and BT.709 in every SDR range and backing case");
        }
        printf("%s cases=%u CA_mismatches=%u range=video+full formats=NV12+P010 matrices=601+709+2020 HDR=PQ+mastering+content-light\n",
            failures ? "OBSERVED_MISMATCH" : "PASS", passed, failures);
        if (failures && !diagnostic) return 1;
    }
    return 0;
}
