#!/usr/bin/env python3
"""Compile the production P010 IOSurface bind helpers against a small host stub."""
from pathlib import Path
import os
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def extract_function(source: str, signature: str) -> str:
    """Return one C/Objective-C function, skipping a possible forward declaration."""
    search_from = 0
    while True:
        start = source.find(signature, search_from)
        if start < 0:
            raise AssertionError(f"missing production function: {signature}")
        brace = source.find("{", start)
        semicolon = source.find(";", start)
        if brace < 0 or (semicolon >= 0 and semicolon < brace):
            search_from = semicolon + 1
            continue
        depth = 0
        for end in range(brace, len(source)):
            if source[end] == "{":
                depth += 1
            elif source[end] == "}":
                depth -= 1
                if depth == 0:
                    return source[start : end + 1]
        raise AssertionError(f"unterminated production function: {signature}")


def extract_class(source: str, class_name: str) -> str:
    interface = source.index(f"@interface {class_name}")
    implementation = source.index(f"@implementation {class_name}", interface)
    interface_end = source.index("\n@end", interface) + len("\n@end")
    implementation_end = source.index("\n@end", implementation) + len("\n@end")
    return source[interface:interface_end] + "\n" + source[implementation:implementation_end]


OBJECTS = (ROOT / "plugin/NVMTLObjects.m").read_text()
DEVICE = (ROOT / "plugin/NVMTLDevice.m").read_text()
TRACE_HEADER = (ROOT / "plugin/nvmtl_p010_fence_trace.h").read_text()

stats_start = OBJECTS.index("static _Atomic uint64_t g_p010_host_import_bytes")
stats_end = OBJECTS.index("static int nvmtl_p010_host_budget_reserve", stats_start)
P010_MAPPING_STATS = OBJECTS[stats_start:stats_end]

binding = extract_function(OBJECTS, "static void nvmtl_surface_in_for_cb(")
# nvmtl_surfin_batch_on reads the once-guard and flag statics declared directly
# above it, so the compiled fixture needs that prelude beside the function.
_batch_fn = extract_function(OBJECTS, "static int nvmtl_surfin_batch_on(")
_batch_start = OBJECTS.index("static pthread_once_t g_surfin_batch_once")
batch_on = OBJECTS[_batch_start:OBJECTS.index(_batch_fn) + len(_batch_fn)]
P010_HELPERS = [
    extract_function(OBJECTS, "BOOL nvmtl_p010_windowserver_texture("),
    extract_function(OBJECTS, "static NVMTLTexture *nvmtl_p010_binding_root("),
    extract_function(OBJECTS, "static BOOL nvmtl_p010_plane_source("),
    extract_function(OBJECTS, "static BOOL nvmtl_p010_pool_marker_matches("),
    extract_function(OBJECTS, "static BOOL nvmtl_p010_current("),
    extract_function(OBJECTS, "static BOOL nvmtl_p010_already_current("),
    extract_function(OBJECTS, "static void nvmtl_p010_note_queued("),
    extract_function(OBJECTS, "static nvmtl_p010_upload_result nvmtl_p010_upload_locked("),
    extract_function(OBJECTS, "static void nvmtl_p010_trace_binding("),
    extract_function(OBJECTS, "static nvmtl_p010_upload_result nvmtl_upload_p010_binding("),
]
P010_HOST_IMPORT_CAP = next(
    (line for line in OBJECTS.splitlines() if line.startswith("#define NVMTL_P010_HOST_IMPORT_CAP ")),
    None,
)
if P010_HOST_IMPORT_CAP is None:
    raise AssertionError("missing production NVMTL_P010_HOST_IMPORT_CAP")
pair_registration = extract_function(DEVICE, "static void nvmtl_pair_biplanar_textures(")
legacy_pair_upload = extract_function(OBJECTS, "static BOOL nvmtl_upload_biplanar_pair(")
surfin_import = extract_function(OBJECTS, "static bool nvmtl_surfin_import(")
frame_lease = extract_class(OBJECTS, "NVMTLP010FrameLease")
frame_lease_release = extract_function(OBJECTS, "static void nvmtl_p010_source_lease_release(")

direct_route_pos = binding.find("nvmtl_upload_p010_binding(cb, t)")
legacy_route_pos = binding.find("nvmtl_upload_biplanar_pair(cb, r)")
if direct_route_pos < 0 or legacy_route_pos <= direct_route_pos:
    raise AssertionError("a safe direct-path refusal must reach the GeekAudio paired fallback")
if "nvmtl_vk_image_write_host_pair_traced" not in legacy_pair_upload:
    raise AssertionError("GeekAudio's existing paired upload must retain its traced host-pair API")

fixture = r'''
#import <Foundation/Foundation.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <stdlib.h>
#include <string.h>

typedef struct __IOSurface {
    uint32_t id, seed, pixel_format, plane_count;
    uint32_t width[2], height[2];
    size_t row_bytes[2], plane_offset[2], alloc_size;
    unsigned char *allocation;
    int marker_present, mutate_seed_on_increment, use_count;
    uint64_t marker_value;
    struct { uint32_t type; int64_t value; } marker_number;
} Surface;
typedef struct { void *buf, *map; size_t size; int imported; } nvk_buffer;
typedef struct { int marker; } nvk_queue;
typedef struct { unsigned w, h, bpp, mtl_type, mips, layers, samples, usage, bw, bh, layout; void *img; } FakeImage;
typedef FakeImage nvk_image;
typedef struct { int marker; } NVMTLHostPages;
#define CFNumberGetTypeID() 1u
#define CFGetTypeID(v) ((v) ? ((const typeof(((Surface *)0)->marker_number) *)(v))->type : 0u)
#define CFNumberGetValue(v, t, out) test_number_get((const void *)(v), (t), (out))
#define CFRetain(v) (v)
#define CFRelease(v) ((void)0)
#define kIOSurfaceLockReadOnly 1
enum { MTLTextureUsageShaderRead = 1, MTLTextureUsageRenderTarget = 4 };
enum { MTLPixelFormatR8Unorm = 10, MTLPixelFormatRG8Unorm = 30, MTLPixelFormatR16Unorm = 25, MTLPixelFormatRG16Unorm = 65 };
enum { MTLTextureType2D = 2, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL = 5 };
enum { NVMTL_SURFACE_UPLOAD_QUEUED = 0, NVMTL_SURFACE_UPLOAD_FALLBACK = 1, NVMTL_SURFACE_UPLOAD_FAILED = -1 };
#define NVMTL_P010_HOST_IMPORT_CAP (128ull << 20)
#define NVMTL_P010_MAPPING_CACHE_COUNT 8u
#define NVMTL_P010_MAPPING_IDLE_NS (500ull * 1000 * 1000)
#define NVMTL_P010_POOL_RING_IMPORT_CAP (384ull << 20)
#define NVMTL_P010_POOL_RING_CACHE_COUNT 16u
#define NVMTL_P010_POOL_RING_IDLE_NS (1000ull * 1000 * 1000)
typedef enum { NVMTL_P010_UPLOAD_FATAL = -1, NVMTL_P010_UPLOAD_FALLBACK = 0, NVMTL_P010_UPLOAD_HANDLED = 1 } nvmtl_p010_upload_result;
typedef NSUInteger MTLPixelFormat;

static const char *p010_test_process = "WindowServer";
static const char *test_progname(void) { return p010_test_process; }
#define getprogname test_progname
static size_t host_import_alignment = 4096;
static BOOL test_number_get(const void *number, int type, int64_t *out) {
    (void)type;
    if (!number) return NO;
    *out = ((const typeof(((Surface *)0)->marker_number) *)number)->value;
    return YES;
}
static uint32_t IOSurfaceGetID(IOSurfaceRef s) { return s->id; }
static uint32_t IOSurfaceGetSeed(IOSurfaceRef s) { return s->seed; }
static uint32_t IOSurfaceGetPlaneCount(IOSurfaceRef s) { return s->plane_count; }
static uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef s) { return s->pixel_format; }
static size_t IOSurfaceGetWidthOfPlane(IOSurfaceRef s, size_t p) { return s->width[p]; }
static size_t IOSurfaceGetHeightOfPlane(IOSurfaceRef s, size_t p) { return s->height[p]; }
static size_t IOSurfaceGetBytesPerElementOfPlane(IOSurfaceRef s, size_t p) { (void)s; return p ? 4u : 2u; }
static void *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef s, uint32_t p) { return s->allocation + s->plane_offset[p]; }
static size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef s, uint32_t p) { return s->row_bytes[p]; }
static size_t IOSurfaceGetAllocSize(IOSurfaceRef s) { return s->alloc_size; }
static void *IOSurfaceGetBaseAddress(IOSurfaceRef s) { return s->allocation; }
static int32_t IOSurfaceGetUseCount(IOSurfaceRef s) { return s->use_count; }
static void IOSurfaceIncrementUseCount(IOSurfaceRef s) {
    s->use_count++;
    if (s->mutate_seed_on_increment) { s->seed++; s->mutate_seed_on_increment=0; }
}
static void IOSurfaceDecrementUseCount(IOSurfaceRef s) { assert(s->use_count > 0); s->use_count--; }
static CFTypeRef IOSurfaceCopyValue(IOSurfaceRef s, CFStringRef key) {
    (void)key;
    return s->marker_present ? (CFTypeRef)&s->marker_number : NULL;
}
static size_t nvmtl_vk_host_import_align(void) { return host_import_alignment; }
static IOReturn IOSurfaceLock(IOSurfaceRef s, uint32_t flags, uint32_t *seed) {
    (void)flags;
    if (seed) *seed = s->seed;
    return kIOReturnSuccess;
}
static IOReturn IOSurfaceUnlock(IOSurfaceRef s, uint32_t flags, uint32_t *seed) {
    (void)flags;
    if (seed) *seed = s->seed;
    return kIOReturnSuccess;
}

static unsigned sync_uploads, async_uploads, async_planes, pending_checks;
static unsigned direct_uploads, mapping_requests, traced_uploads, frame_upload_events;
static void nvmtl_p010_mapping_log(const char *kind, const char *details) {
    (void)kind; (void)details;
}
static nvk_queue test_queue;
static nvk_image *submitted_images[2];
static int async_result, direct_result, mapping_enabled=1;
static size_t mapped_import_size, direct_offsets[2], direct_rows[2];
static NSMutableArray *test_mapping_owners;
static void *pending_lease_context, *quarantined_lease_context;
static void (*pending_lease_release)(void *);
static __strong id test_mapping_owner;
static nvmtl_surface_upload_trace last_upload_trace;
static char last_frame_route[32];
static uint32_t last_frame_seed;
typedef struct {
    const nvk_buffer *buffer;
    size_t offsets[2];
    size_t row_bytes[2];
    void *context;
    void (*release)(void *);
} nvmtl_p010_source_lease;

@interface NVMTLP010HostMapping : NSObject {
@public nvk_buffer _buffer; uint32_t _surfaceID; uintptr_t _base; size_t _size;
}
@end
@implementation NVMTLP010HostMapping @end

@interface NVMTLTexture : NSObject {
@public
    IOSurfaceRef _surf;
    NSUInteger _plane;
    uint32_t _surfSeed, _surfGen;
    BOOL _surfSynced, _vramOn, _fbo;
    NSUInteger _usage, _fmt;
    uint64_t _ropt;
    FakeImage _i, _surfaceLinear;
    nvk_queue *_q;
    NVMTLHostPages _hostPages;
    NVMTLTexture *_parent, *_viewParent, *_tbView;
    __weak NVMTLTexture *_biplanarCompanion;
    NSUInteger _baseLevel, _baseSlice, _relativeLevel, _relativeSlice, _mips, _viewType, _viewSlices;
    BOOL _hasSwz;
    id _monitor;
    __weak id _p010HostMapping;
}
- (BOOL)nvmtlSurfaceCopyable;
- (void)nvmtlSurfaceIn;
- (nvk_image *)nvi;
@end
@implementation NVMTLTexture
- (BOOL)nvmtlSurfaceCopyable { return YES; }
- (void)nvmtlSurfaceIn { sync_uploads++; _surfSynced=YES; _surfSeed=IOSurfaceGetSeed(_surf); }
- (nvk_image *)nvi { return _parent ? (nvk_image *)&_parent->_i : (nvk_image *)&_i; }
@end

static int nvmtl_p010_fence_trace_on(void) { return 1; }
static void nvmtl_frame_p010_upload(NVMTLTexture *texture, uint32_t seed,
        nvmtl_surface_upload_plane plane, const char *route, const uint32_t generations[2], const char *stage) {
    (void)texture; (void)plane; (void)generations; (void)stage;
    frame_upload_events++; last_frame_seed=seed;
    strlcpy(last_frame_route,route ? route : "",sizeof last_frame_route);
}

static unsigned reuse_events;
static unsigned binding_events;
static bool binding_trace_enabled;
static uint32_t binding_sid, binding_seed;
static uint64_t binding_cb;
static uint64_t nvmtl_global_trace_id(id cb) { assert(cb); return 19; }
static bool nvmtl_compositor_wait_trace_enabled(void) { return binding_trace_enabled; }
static void nvmtl_compositor_wait_trace_p010_bind(uint64_t cb, uint32_t sid, uint32_t seed) {
    binding_events++;
    binding_cb = cb;
    binding_sid = sid;
    binding_seed = seed;
}
static BOOL last_reuse_pair;
static NSUInteger last_reuse_plane;
static void nvmtl_frame_p010_cache_use(NVMTLTexture *texture, uint32_t seed, BOOL pair,
                                       const char *route, const char *stage) {
    assert(texture && seed == IOSurfaceGetSeed(texture->_surf));
    assert(route && !strcmp(stage,"reused"));
    reuse_events++;
    last_reuse_pair=pair;
    last_reuse_plane=texture->_plane;
}

@interface NVMTLCommandBuffer : NSObject {
@public NSMutableSet *_surfOverwrites, *_pendingWrites;
    NSMutableArray *_surfInPending;
}
@end
@implementation NVMTLCommandBuffer
- (instancetype)init { if ((self=[super init])) { _surfOverwrites=[NSMutableSet new]; _pendingWrites=[NSMutableSet new]; } return self; }
@end

static unsigned legacy_pair_uploads;
static int legacy_pair_result=1;
static BOOL nvmtl_upload_biplanar_pair(NVMTLCommandBuffer *cb, NVMTLTexture *t) {
    assert(cb && t && t->_biplanarCompanion);
    legacy_pair_uploads++;
    return legacy_pair_result;
}

static void nvlog(const char *fmt, ...) { (void)fmt; }
static id nvmtl_surface_sync(NVMTLTexture *t) { return t->_monitor ?: t; }
static BOOL nvmtl_surface_pending_write(NVMTLCommandBuffer *cb, NVMTLTexture *t) {
    pending_checks++;
    return cb && [cb->_pendingWrites containsObject:t];
}
static uint32_t nvmtl_vram_gen(IOSurfaceRef s, NSUInteger p) { (void)s; return (uint32_t)(20 + p); }
static int nvmtl_vram_tag_current(IOSurfaceRef s, NSUInteger p, uint32_t seed) { (void)s; (void)p; (void)seed; return 0; }
static void nvmtl_vram_tag_set(IOSurfaceRef s, NSUInteger p, uint32_t seed) { (void)s; (void)p; (void)seed; }
static NVMTLP010HostMapping *nvmtl_p010_mapping_get(NVMTLTexture *root, NVMTLTexture *companion,
        IOSurfaceRef surface, void *base, size_t size, BOOL *warm) {
    mapping_requests++;
    mapped_import_size=size;
    if (warm) *warm=NO;
    if (!mapping_enabled) return nil;
    NVMTLP010HostMapping *mapping=(NVMTLP010HostMapping *)root->_p010HostMapping;
    if (mapping && (mapping->_surfaceID != IOSurfaceGetID(surface) || mapping->_base != (uintptr_t)base || mapping->_size != size))
        mapping=nil;
    if (!mapping && companion) {
        mapping=(NVMTLP010HostMapping *)companion->_p010HostMapping;
        if (mapping && (mapping->_surfaceID != IOSurfaceGetID(surface) || mapping->_base != (uintptr_t)base || mapping->_size != size))
            mapping=nil;
    }
    if (!mapping) {
        for (NVMTLP010HostMapping *candidate in test_mapping_owners) {
            if (candidate->_surfaceID == IOSurfaceGetID(surface) && candidate->_base == (uintptr_t)base &&
                candidate->_size == size && candidate->_buffer.buf && candidate->_buffer.map == base &&
                candidate->_buffer.size == size) { mapping=candidate; if (warm) *warm=YES; break; }
        }
    }
    if (!mapping) {
        mapping=[NVMTLP010HostMapping new];
        mapping->_buffer.buf=base; mapping->_buffer.map=base; mapping->_buffer.imported=1;
        mapping->_surfaceID=IOSurfaceGetID(surface); mapping->_base=(uintptr_t)base; mapping->_size=size;
        if (!test_mapping_owners) test_mapping_owners=[NSMutableArray new];
        [test_mapping_owners addObject:mapping];
    }
    mapping->_buffer.size=size; mapping->_size=size;
    root->_p010HostMapping=mapping;
    if (companion) companion->_p010HostMapping=mapping;
    return mapping;
}
static nvmtl_p010_source_lease last_direct_lease;
static int nvmtl_vk_image_copy_p010_source_planes_async(nvk_queue *q, nvk_image *const images[2],
        uint32_t count, nvmtl_p010_source_lease lease) {
    (void)q;
    direct_uploads++;
    async_planes=count;
    submitted_images[0]=count>0?images[0]:NULL; submitted_images[1]=count>1?images[1]:NULL;
    direct_offsets[0]=lease.offsets[0]; direct_offsets[1]=lease.offsets[1];
    direct_rows[0]=lease.row_bytes[0]; direct_rows[1]=lease.row_bytes[1];
    last_direct_lease=lease;
    // Mirror the direct backend's Vulkan transfer alignment refusal. The
    // production upload helper must release the lease and use its snapshot path.
    if ((count > 0 && (lease.offsets[0] & 3u)) || (count > 1 && (lease.offsets[1] & 3u))) {
        lease.release(lease.context);
        last_direct_lease=(nvmtl_p010_source_lease){0};
        return NVMTL_SURFACE_UPLOAD_FALLBACK;
    }
    if (direct_result==NVMTL_SURFACE_UPLOAD_FALLBACK) {
        lease.release(lease.context);
        last_direct_lease=(nvmtl_p010_source_lease){0};
        return direct_result;
    }
    if (direct_result==NVMTL_SURFACE_UPLOAD_QUEUED) {
        pending_lease_context=lease.context; pending_lease_release=lease.release;
    } else {
        quarantined_lease_context=lease.context;
    }
    return direct_result;
}
static int nvmtl_vk_image_copy_p010_source_planes_async_traced(nvk_queue *q, nvk_image *const images[2],
        uint32_t count, nvmtl_p010_source_lease lease, const nvmtl_surface_upload_trace *trace) {
    assert(trace && trace->format==NVMTL_SURFACE_UPLOAD_P010);
    traced_uploads++; last_upload_trace=*trace;
    return nvmtl_vk_image_copy_p010_source_planes_async(q,images,count,lease);
}
static int nvmtl_vk_image_write_host_planes_async(nvk_queue *q, nvk_image *const images[2],
        const void *const bases[2], const size_t rows[2], const size_t sizes[2], uint32_t count) {
    (void)q; (void)bases; (void)rows; (void)sizes;
    async_uploads++;
    async_planes = count;
    submitted_images[0] = count > 0 ? images[0] : NULL;
    submitted_images[1] = count > 1 ? images[1] : NULL;
    return async_result;
}
static int nvmtl_vk_image_write_host_planes_async_traced(nvk_queue *q, nvk_image *const images[2],
        const void *const bases[2], const size_t rows[2], const size_t sizes[2], uint32_t count,
        const nvmtl_surface_upload_trace *trace) {
    assert(trace && trace->format==NVMTL_SURFACE_UPLOAD_P010);
    traced_uploads++; last_upload_trace=*trace;
    return nvmtl_vk_image_write_host_planes_async(q,images,bases,rows,sizes,count);
}
typedef struct { nvk_image *image; void *plane; size_t row_bytes; } nvmtl_host_plane;
static int nvmtl_vk_image_write_host_pair(nvk_queue *q, const nvmtl_host_plane planes[2], void *base,
        size_t bytes, nvk_buffer *cache) {
    (void)q; (void)planes; (void)base; (void)bytes; (void)cache;
    return 0;
}
static int nvmtl_vk_image_write_host_pair_traced(nvk_queue *q, const nvmtl_host_plane planes[2], void *base,
        size_t bytes, nvk_buffer *cache, const nvmtl_surface_upload_trace *trace) {
    assert(trace && trace->format==NVMTL_SURFACE_UPLOAD_P010 && trace->plane==NVMTL_SURFACE_UPLOAD_PAIR);
    traced_uploads++; last_upload_trace=*trace;
    return nvmtl_vk_image_write_host_pair(q,planes,base,bytes,cache);
}
static void complete_direct_upload(void) {
    assert(pending_lease_context && pending_lease_release);
    void *context=pending_lease_context;
    void (*release)(void *)=pending_lease_release;
    pending_lease_context=NULL; pending_lease_release=NULL;
    release(context);
}
'''

checks = r'''
static void reset_counts(void) {
    sync_uploads=async_uploads=async_planes=pending_checks=legacy_pair_uploads=0;
    direct_uploads=mapping_requests=traced_uploads=frame_upload_events=0; mapped_import_size=0;
    binding_events=0; binding_trace_enabled=false;
    memset(&last_upload_trace,0,sizeof last_upload_trace); last_frame_route[0]=0; last_frame_seed=0;
    submitted_images[0]=submitted_images[1]=NULL;
    direct_offsets[0]=direct_offsets[1]=direct_rows[0]=direct_rows[1]=0;
    async_result=direct_result=NVMTL_SURFACE_UPLOAD_QUEUED;
    mapping_enabled=1; host_import_alignment=4096; last_direct_lease=(nvmtl_p010_source_lease){0};
}
static NVMTLTexture *make_texture(IOSurfaceRef s, NSUInteger plane, NSUInteger fmt, NSUInteger usage) {
    NVMTLTexture *t=[NVMTLTexture new];
    t->_surf=s; t->_plane=plane; t->_fmt=fmt; t->_usage=usage;
    t->_q=&test_queue; t->_i=(FakeImage){.w=s->width[plane],.h=s->height[plane],.bpp=plane ? 4 : 2,
        .mtl_type=MTLTextureType2D,.mips=1,.layers=1,.samples=1};
    t->_monitor=[NSObject new];
    return t;
}
static Surface make_surface(void) {
    Surface s={.id=42,.seed=100,.pixel_format=0x78343230u,.plane_count=2,.alloc_size=8192,
        .width={4,2},.height={4,2},.row_bytes={16,16},.plane_offset={0,4096}};
    assert(posix_memalign((void **)&s.allocation,4096,s.alloc_size)==0);
    memset(s.allocation,0,s.alloc_size);
    s.marker_number.type=1;
    s.width[0]=4; s.height[0]=4; s.row_bytes[0]=16;
    s.width[1]=2; s.height[1]=2; s.row_bytes[1]=16;
    memset(s.allocation+s.plane_offset[0],0x11,s.row_bytes[0]*s.height[0]);
    memset(s.allocation+s.plane_offset[1],0x22,s.row_bytes[1]*s.height[1]);
    return s;
}
static Surface make_import_misaligned_surface(void) {
    Surface s=make_surface(); void *raw=NULL;
    free(s.allocation);
    assert(posix_memalign(&raw,8192,s.alloc_size+4096)==0);
    s.allocation=(unsigned char *)raw+4096; // page aligned, deliberately not 8 KiB aligned
    memset(s.allocation,0,s.alloc_size);
    s.marker_number.type=1;
    return s;
}
static void mark_pool_frame(Surface *s) {
    s->marker_present=1;
    s->marker_value=((uint64_t)s->id<<32)|s->seed;
    s->marker_number.value=(int64_t)s->marker_value;
}
static void mark_pool_frame_for_id(Surface *s, uint32_t id) {
    s->marker_present=1;
    s->marker_value=((uint64_t)id<<32)|s->seed;
    s->marker_number.value=(int64_t)s->marker_value;
}
static Surface make_geometry_surface(void) {
    Surface s={.id=900,.seed=700,.pixel_format=0x78343230u,.plane_count=2,
        .width={3840,1920},.height={2160,1080},.row_bytes={7680,7680},
        .plane_offset={64,16588864},.alloc_size=24891904};
    assert(posix_memalign((void **)&s.allocation,4096,s.alloc_size)==0);
    memset(s.allocation,0,s.alloc_size);
    s.marker_number.type=1;
    mark_pool_frame(&s);
    return s;
}
static Surface make_uncovered_tail_surface(void) {
    Surface s={.id=901,.seed=701,.pixel_format=0x78343230u,.plane_count=2,
        .width={1,1},.height={1,1},.row_bytes={2,4},
        .plane_offset={24891392+508,0},.alloc_size=24891904};
    assert(posix_memalign((void **)&s.allocation,4096,s.alloc_size)==0);
    memset(s.allocation,0,s.alloc_size);
    s.marker_number.type=1;
    mark_pool_frame(&s);
    return s;
}
static NSMapTable *make_pair_cache_for(NVMTLTexture *target, NVMTLTexture *sibling) {
    NSMapTable *cache=[NSMapTable strongToWeakObjectsMapTable];
    const NSUInteger plane=target->_plane == 0 ? 1 : 0;
    const MTLPixelFormat fmt=plane == 0 ? MTLPixelFormatR16Unorm : MTLPixelFormatRG16Unorm;
    uint64_t key[7]={IOSurfaceGetID(target->_surf), plane, IOSurfaceGetWidthOfPlane(target->_surf,(uint32_t)plane),
        IOSurfaceGetHeightOfPlane(target->_surf,(uint32_t)plane), fmt, target->_ropt, 0};
    [cache setObject:sibling forKey:[NSData dataWithBytes:key length:sizeof key]];
    return cache;
}
static NSMapTable *make_pair_cache(IOSurfaceRef s, NVMTLTexture *sibling) {
    NVMTLTexture *target=[NVMTLTexture new]; target->_surf=s; target->_plane=sibling->_plane == 0 ? 1 : 0;
    target->_ropt=sibling->_ropt;
    return make_pair_cache_for(target,sibling);
}
static void test_pool_producer_format(NVMTLCommandBuffer *cb, uint32_t format) {
    Surface surface=make_surface(); surface.pixel_format=format; mark_pool_frame(&surface);
    NVMTLTexture *y=make_texture(&surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    NVMTLTexture *uv=make_texture(&surface,1,MTLPixelFormatRG16Unorm,MTLTextureUsageShaderRead);
    y->_biplanarCompanion=uv; uv->_biplanarCompanion=y;
    reset_counts();
    assert(nvmtl_p010_windowserver_texture(y) && nvmtl_p010_windowserver_texture(uv));
    nvmtl_surface_in_for_cb(cb,y);
    assert(direct_uploads==1 && async_uploads==0 && sync_uploads==0 && async_planes==2);
    assert(traced_uploads==1 && last_upload_trace.sid==surface.id && last_upload_trace.seed==surface.seed &&
        last_upload_trace.plane==NVMTL_SURFACE_UPLOAD_PAIR);
    assert(frame_upload_events==1 && last_frame_seed==surface.seed &&
        (!strcmp(last_frame_route,"pool_cold") || !strcmp(last_frame_route,"pool_warm")));
    assert(mapped_import_size==surface.alloc_size && direct_offsets[0]==surface.plane_offset[0] &&
        direct_offsets[1]==surface.plane_offset[1] && direct_rows[0]==surface.row_bytes[0] &&
        direct_rows[1]==surface.row_bytes[1]);
    assert(last_direct_lease.buffer && last_direct_lease.buffer->buf && last_direct_lease.buffer->map==surface.allocation &&
        last_direct_lease.buffer->imported && last_direct_lease.buffer->size==surface.alloc_size);
    assert(surface.use_count==1 && pending_lease_context && pending_lease_release);
    complete_direct_upload();
    assert(surface.use_count==0 && !pending_lease_context && !pending_lease_release);
}

static void test_legacy_paired_fallback(NVMTLCommandBuffer *cb) {
    Surface surface=make_surface();
    surface.pixel_format=0x34323076u; // kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
    NVMTLTexture *y=make_texture(&surface,0,MTLPixelFormatR8Unorm,MTLTextureUsageShaderRead);
    NVMTLTexture *uv=make_texture(&surface,1,MTLPixelFormatRG8Unorm,MTLTextureUsageShaderRead);
    y->_biplanarCompanion=uv; uv->_biplanarCompanion=y;
    legacy_pair_result=YES;
    reset_counts();
    nvmtl_surface_in_for_cb(cb,y);
    assert(direct_uploads==0 && legacy_pair_uploads==1 && sync_uploads==0);
}

int main(int argc, char **argv) { @autoreleasepool {
    unsetenv("NVMTL_SURFIN_UPLOAD");
    if (argc > 1 && !strcmp(argv[1], "--cpu-gate")) {
        setenv("NVMTL_SURFIN_UPLOAD", "cpu", 1);
        Surface gated_surface=make_surface(); mark_pool_frame(&gated_surface);
        NVMTLTexture *gated=make_texture(&gated_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
        NVMTLCommandBuffer *gated_cb=[NVMTLCommandBuffer new]; reset_counts();
        assert(!nvmtl_surfin_import());
        nvmtl_surface_in_for_cb(gated_cb,gated);
        assert(direct_uploads==0 && async_uploads==0 && mapping_requests==0 && sync_uploads==1);
        puts("P010 surface-in CPU flag: PASS");
        return 0;
    }
    assert(nvmtl_surfin_import());  // default keeps imported surface-in enabled
    // The production cache-pair helper must link only the matching P010 plane.
    Surface surface=make_surface();
    NVMTLCommandBuffer *cb=[NVMTLCommandBuffer new];
    NVMTLTexture *uv=make_texture(&surface,1,MTLPixelFormatRG16Unorm,MTLTextureUsageShaderRead);
    NVMTLTexture *y=make_texture(&surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    NSMapTable *cache=make_pair_cache(&surface,uv);
    nvmtl_pair_biplanar_textures(y,cache);
    assert(y->_biplanarCompanion==uv && uv->_biplanarCompanion==y);

    // Pair registration must reject same-shape candidates from another IOSurface,
    // another resource-options identity, or an ineligible producer texture.
    Surface other_surface=make_surface(); other_surface.id++;
    NVMTLTexture *wrong_surface_uv=make_texture(&other_surface,1,MTLPixelFormatRG16Unorm,MTLTextureUsageShaderRead);
    y->_biplanarCompanion=nil; uv->_biplanarCompanion=nil;
    nvmtl_pair_biplanar_textures(y,make_pair_cache_for(y,wrong_surface_uv));
    assert(!y->_biplanarCompanion && !wrong_surface_uv->_biplanarCompanion);
    NVMTLTexture *wrong_options_uv=make_texture(&surface,1,MTLPixelFormatRG16Unorm,MTLTextureUsageShaderRead);
    wrong_options_uv->_ropt=1;
    y->_biplanarCompanion=nil;
    uint64_t wrong_options_key[7]={IOSurfaceGetID(y->_surf),1,IOSurfaceGetWidthOfPlane(y->_surf,1),
        IOSurfaceGetHeightOfPlane(y->_surf,1),MTLPixelFormatRG16Unorm,wrong_options_uv->_ropt,0};
    NSMapTable *wrong_options_cache=[NSMapTable strongToWeakObjectsMapTable];
    [wrong_options_cache setObject:wrong_options_uv forKey:[NSData dataWithBytes:wrong_options_key length:sizeof wrong_options_key]];
    nvmtl_pair_biplanar_textures(y,wrong_options_cache);
    assert(!y->_biplanarCompanion && !wrong_options_uv->_biplanarCompanion);
    NVMTLTexture *wrong_plane_y=make_texture(&surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    y->_biplanarCompanion=nil;
    uint64_t wrong_plane_key[7]={IOSurfaceGetID(y->_surf),0,IOSurfaceGetWidthOfPlane(y->_surf,0),
        IOSurfaceGetHeightOfPlane(y->_surf,0),MTLPixelFormatR16Unorm,wrong_plane_y->_ropt,0};
    NSMapTable *wrong_plane_cache=[NSMapTable strongToWeakObjectsMapTable];
    [wrong_plane_cache setObject:wrong_plane_y forKey:[NSData dataWithBytes:wrong_plane_key length:sizeof wrong_plane_key]];
    nvmtl_pair_biplanar_textures(y,wrong_plane_cache);
    assert(!y->_biplanarCompanion && !wrong_plane_y->_biplanarCompanion);
    NVMTLTexture *wrong_usage_uv=make_texture(&surface,1,MTLPixelFormatRG16Unorm,
        MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget);
    y->_biplanarCompanion=nil;
    nvmtl_pair_biplanar_textures(y,make_pair_cache_for(y,wrong_usage_uv));
    assert(!y->_biplanarCompanion && !wrong_usage_uv->_biplanarCompanion);
    // Reconnect the exact alias before the upload tests below.
    nvmtl_pair_biplanar_textures(y,cache);
    test_legacy_paired_fallback(cb);
    assert(y->_biplanarCompanion==uv && uv->_biplanarCompanion==y);

    // Both supported producer FourCCs must use the real pooled direct path and
    // keep the IOSurface lease until the mocked upload fence callback completes.
    test_pool_producer_format(cb,0x78343230u); // x420
    test_pool_producer_format(cb,0x78663230u); // xf20

    // The pool marker binds producer identity to both IOSurface ID and frame seed.
    Surface stale_sid_surface=make_surface(); mark_pool_frame_for_id(&stale_sid_surface,stale_sid_surface.id+1);
    NVMTLTexture *stale_sid=make_texture(&stale_sid_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); nvmtl_surface_in_for_cb(cb,stale_sid);
    assert(direct_uploads==0 && mapping_requests==0 && async_uploads==1 && sync_uploads==0 && stale_sid_surface.use_count==0);
    Surface stale_marker_seed_surface=make_surface(); mark_pool_frame(&stale_marker_seed_surface); stale_marker_seed_surface.seed++;
    NVMTLTexture *stale_marker_seed=make_texture(&stale_marker_seed_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); nvmtl_surface_in_for_cb(cb,stale_marker_seed);
    assert(direct_uploads==0 && mapping_requests==0 && async_uploads==1 && sync_uploads==0 && stale_marker_seed_surface.use_count==0);

    // A producer seed change while acquiring the use-count lease releases that
    // lease and refuses direct upload before falling back to the established path.
    Surface changed_seed_surface=make_surface(); mark_pool_frame(&changed_seed_surface);
    changed_seed_surface.mutate_seed_on_increment=1;
    NVMTLTexture *changed_seed=make_texture(&changed_seed_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); nvmtl_surface_in_for_cb(cb,changed_seed);
    assert(direct_uploads==0 && mapping_requests==1 && async_uploads==0 && sync_uploads==1 && changed_seed_surface.use_count==0);

    // Host-import alignment must hold for the whole allocation, and the import
    // byte count is capped. Both safely use the staged snapshot path.
    Surface misaligned_surface=make_import_misaligned_surface(); mark_pool_frame(&misaligned_surface);
    NVMTLTexture *misaligned=make_texture(&misaligned_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); host_import_alignment=8192; nvmtl_surface_in_for_cb(cb,misaligned);
    assert(direct_uploads==0 && mapping_requests==0 && async_uploads==1 && sync_uploads==0);
    Surface capped_surface=make_surface(); capped_surface.alloc_size=(size_t)NVMTL_P010_HOST_IMPORT_CAP+4096;
    mark_pool_frame(&capped_surface);
    NVMTLTexture *capped=make_texture(&capped_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); nvmtl_surface_in_for_cb(cb,capped);
    assert(direct_uploads==0 && mapping_requests==0 && async_uploads==1 && sync_uploads==0);

    // Realistic 4K surface offsets stay inside the aligned import prefix;
    // a plane whose last byte lies only in the unimported tail is refused.
    Surface geometry_surface=make_geometry_surface();
    NVMTLTexture *geometry=make_texture(&geometry_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); nvmtl_surface_in_for_cb(cb,geometry);
    assert(direct_uploads==1 && mapping_requests==1 && async_uploads==0 && mapped_import_size==24891392);
    assert(geometry_surface.use_count==1); complete_direct_upload(); assert(geometry_surface.use_count==0);
    Surface tail_surface=make_uncovered_tail_surface();
    NVMTLTexture *tail=make_texture(&tail_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); nvmtl_surface_in_for_cb(cb,tail);
    assert(direct_uploads==0 && mapping_requests==0 && async_uploads==1 && sync_uploads==0);

    // A backend's definite pre-submit refusal calls the real lease callback,
    // then the producer binding falls back to the owned snapshot. An uncertain
    // submit result retains the lease and must not retry via CPU/snapshot upload.
    Surface direct_refusal_surface=make_surface(); mark_pool_frame(&direct_refusal_surface);
    NVMTLTexture *direct_refusal=make_texture(&direct_refusal_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); direct_result=NVMTL_SURFACE_UPLOAD_FALLBACK;
    nvmtl_surface_in_for_cb(cb,direct_refusal);
    assert(direct_uploads==1 && async_uploads==1 && sync_uploads==0 && direct_refusal_surface.use_count==0);
    Surface direct_uncertain_surface=make_surface(); mark_pool_frame(&direct_uncertain_surface);
    NVMTLTexture *direct_uncertain=make_texture(&direct_uncertain_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); direct_result=NVMTL_SURFACE_UPLOAD_FAILED;
    binding_trace_enabled=true;
    nvmtl_surface_in_for_cb(cb,direct_uncertain);
    assert(direct_uploads==1 && async_uploads==0 && sync_uploads==0 && !direct_uncertain->_surfSynced);
    assert(binding_events==0);
    assert(direct_uncertain_surface.use_count==1 && quarantined_lease_context);

    Surface unknown_format_surface=make_surface(); unknown_format_surface.pixel_format=0x62616466u;
    NVMTLTexture *unknown_format=make_texture(&unknown_format_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); nvmtl_surface_in_for_cb(cb,unknown_format);
    // WindowServer now defaults to surface-in batching: a non-P010 shader-read
    // surface is queued with its post-upload layout, not synchronously uploaded.
    assert(!nvmtl_p010_windowserver_texture(unknown_format) && direct_uploads==0 && async_uploads==0 && sync_uploads==0);
    assert(cb->_surfInPending.count==1 && cb->_surfInPending.firstObject==unknown_format);
    assert(unknown_format->_i.layout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    reset_counts();
    nvmtl_surface_in_for_cb(cb,uv);  // exercise the pair when UV is bound first
    assert(async_uploads==1 && async_planes==2 && sync_uploads==0);
    assert(y->_surfSynced && uv->_surfSynced && y->_surfSeed==surface.seed && uv->_surfSeed==surface.seed);
    assert(y->_surfGen==20 && uv->_surfGen==21);
    assert(binding_events==0);
    binding_trace_enabled=true;
    reuse_events=0;
    nvmtl_surface_in_for_cb(cb,y);  // the second plane bind for this seed must deduplicate
    assert(async_uploads==1 && sync_uploads==0);
    assert(reuse_events==1 && last_reuse_pair);
    assert(binding_events==1 && binding_cb==nvmtl_global_trace_id(cb) &&
        binding_sid==surface.id && binding_seed==surface.seed);

    // A changed IOSurface seed queues a new snapshot and republishes both planes together.
    surface.seed++;
    nvmtl_surface_in_for_cb(cb,uv);
    assert(async_uploads==2 && async_planes==2 && sync_uploads==0);
    assert(y->_surfSeed==surface.seed && uv->_surfSeed==surface.seed);
    assert(binding_events==2 && binding_seed==surface.seed);
    assert(y->_surfGen==20 && uv->_surfGen==21);

    // If one plane is already current, enqueue only the stale plane.
    uv->_surfSynced=NO;
    reset_counts();
    reuse_events=0;
    nvmtl_surface_in_for_cb(cb,y);
    assert(async_uploads==1 && async_planes==1 && submitted_images[0]==(nvk_image *)&uv->_i);
    assert(reuse_events==1 && !last_reuse_pair && last_reuse_plane==0);
    assert(y->_surfGen==20 && uv->_surfGen==21 && y->_surfSynced && uv->_surfSynced);
    y->_surfSynced=NO;
    reset_counts();
    nvmtl_surface_in_for_cb(cb,uv);
    assert(async_uploads==1 && async_planes==1 && submitted_images[0]==(nvk_image *)&y->_i);
    assert(reuse_events==2 && !last_reuse_pair && last_reuse_plane==1);
    assert(y->_surfGen==20 && uv->_surfGen==21 && y->_surfSynced && uv->_surfSynced);

    // No matching companion uses a one-plane snapshot.
    Surface solo_surface=make_surface();
    NVMTLTexture *solo=make_texture(&solo_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts();
    nvmtl_surface_in_for_cb(cb,solo);
    assert(async_uploads==1 && async_planes==1 && sync_uploads==0);

    // Safe refusal is the only async result that may take the established synchronous fallback.
    Surface fallback_surface=make_surface();
    NVMTLTexture *fallback=make_texture(&fallback_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); async_result=NVMTL_SURFACE_UPLOAD_FALLBACK;
    nvmtl_surface_in_for_cb(cb,fallback);
    assert(async_uploads==1 && sync_uploads==1);

    // Uncertain queue completion must not immediately retry by synchronous upload or publish the seed.
    Surface failed_surface=make_surface();
    NVMTLTexture *failed=make_texture(&failed_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    reset_counts(); async_result=NVMTL_SURFACE_UPLOAD_FAILED;
    nvmtl_surface_in_for_cb(cb,failed);
    assert(async_uploads==1 && sync_uploads==0 && !failed->_surfSynced);

    // A writer or recorded overwrite of the currently bound plane is protected before upload.
    Surface protected_surface=make_surface();
    NVMTLTexture *protected_y=make_texture(&protected_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    NVMTLTexture *protected_uv=make_texture(&protected_surface,1,MTLPixelFormatRG16Unorm,MTLTextureUsageShaderRead);
    protected_y->_biplanarCompanion=protected_uv; protected_uv->_biplanarCompanion=protected_y;
    reset_counts(); [cb->_pendingWrites addObject:protected_y];
    nvmtl_surface_in_for_cb(cb,protected_y);
    assert(async_uploads==0 && sync_uploads==0);
    [cb->_pendingWrites removeAllObjects]; [cb->_surfOverwrites addObject:protected_y];
    nvmtl_surface_in_for_cb(cb,protected_y);
    assert(async_uploads==0 && sync_uploads==0);

    // A pending writer/overwrite on the companion may not enter the two-plane transfer.
    // The current Y plane remains eligible for an independent one-plane upload.
    [cb->_surfOverwrites removeAllObjects]; [cb->_pendingWrites addObject:protected_uv];
    reset_counts();
    nvmtl_surface_in_for_cb(cb,protected_y);
    assert(async_uploads==1 && async_planes==1 && sync_uploads==0);
    [cb->_pendingWrites removeAllObjects]; [cb->_surfOverwrites addObject:protected_uv];
    protected_y->_surfSynced=NO; protected_uv->_surfSynced=NO;
    reset_counts();
    nvmtl_surface_in_for_cb(cb,protected_y);
    assert(async_uploads==1 && async_planes==1 && sync_uploads==0);

    // Views and renderable textures are ineligible for the P010 fast path.
    Surface view_surface=make_surface();
    NVMTLTexture *view_root=make_texture(&view_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    NVMTLTexture *cache_alias=make_texture(&view_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    cache_alias->_parent=view_root; // direct same-plane cache alias shares [nvi] with root
    cache_alias->_mips=1; cache_alias->_viewType=MTLTextureType2D; cache_alias->_viewSlices=1;
    reset_counts();
    nvmtl_surface_in_for_cb(cb,cache_alias);
    assert(async_uploads==1 && async_planes==1 && submitted_images[0]==(nvk_image *)&view_root->_i);

    NVMTLTexture *partial_view=make_texture(&view_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead);
    partial_view->_parent=view_root; partial_view->_viewParent=view_root; partial_view->_baseLevel=1;
    reset_counts();
    nvmtl_surface_in_for_cb(cb,partial_view);
    assert(async_uploads==0 && sync_uploads==1);

    Surface writable_surface=make_surface();
    NVMTLTexture *writable=make_texture(&writable_surface,0,MTLPixelFormatR16Unorm,MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget);
    reset_counts();
    nvmtl_surface_in_for_cb(cb,writable);
    assert(async_uploads==0 && sync_uploads==0 && [cb->_surfInPending containsObject:writable]);
    assert(writable->_i.layout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    puts("P010 surface binding gates: PASS");
} }
'''

P010_SYSCTL_STUB = r'''
static int p010_test_gate_value;
static unsigned p010_test_gate_calls;
int nvmtl_shared_kernel_trace_enabled(void) {
    p010_test_gate_calls++;
    return p010_test_gate_value;
}
'''
P010_STATS_GATE_TEST = r'''
static void reset_mapping_profile(void) {
    atomic_store(&g_p010_mapping_profile, -1);
}
static void test_mapping_profile(void) {
    unsetenv("NVMTL_P010_MAPPING_PROFILE");
    reset_mapping_profile();
    assert(!strcmp(nvmtl_p010_mapping_policy_current()->name, "default"));
    assert(nvmtl_p010_mapping_import_cap() == NVMTL_P010_HOST_IMPORT_CAP);
    assert(nvmtl_p010_mapping_cache_limit() == NVMTL_P010_MAPPING_CACHE_COUNT);
    assert(nvmtl_p010_mapping_idle_ns() == NVMTL_P010_MAPPING_IDLE_NS);

    setenv("NVMTL_P010_MAPPING_PROFILE", "pool-ring", 1);
    reset_mapping_profile();
    assert(!strcmp(nvmtl_p010_mapping_policy_current()->name, "pool-ring"));
    assert(nvmtl_p010_mapping_import_cap() == NVMTL_P010_POOL_RING_IMPORT_CAP);
    assert(nvmtl_p010_mapping_cache_limit() == NVMTL_P010_POOL_RING_CACHE_COUNT);
    assert(nvmtl_p010_mapping_idle_ns() == NVMTL_P010_POOL_RING_IDLE_NS);

    setenv("NVMTL_P010_MAPPING_PROFILE", "dual-pool-ring", 1);
    reset_mapping_profile();
    assert(!strcmp(nvmtl_p010_mapping_policy_current()->name, "dual-pool-ring"));
    assert(nvmtl_p010_mapping_import_cap() == (768ull << 20));
    assert(nvmtl_p010_mapping_cache_limit() == 32);
    assert(nvmtl_p010_mapping_idle_ns() == NVMTL_P010_POOL_RING_IDLE_NS);

    p010_test_process = "UnrelatedProcess";
    reset_mapping_profile();
    assert(!strcmp(nvmtl_p010_mapping_policy_current()->name, "default"));
    assert(nvmtl_p010_mapping_import_cap() == NVMTL_P010_HOST_IMPORT_CAP);
    assert(nvmtl_p010_mapping_cache_limit() == NVMTL_P010_MAPPING_CACHE_COUNT);
    p010_test_process = "WindowServer";

    setenv("NVMTL_P010_MAPPING_PROFILE", "unknown", 1);
    reset_mapping_profile();
    assert(!strcmp(nvmtl_p010_mapping_policy_current()->name, "default"));
    unsetenv("NVMTL_P010_MAPPING_PROFILE");
    reset_mapping_profile();
}
static void reset_mapping_stats_gate(void) {
    atomic_store(&g_p010_mapping_stats_mode, -1);
}
static void test_mapping_stats_gate(void) {
    unsetenv("NVMTL_P010_MAPPING_STATS");
    reset_mapping_stats_gate();
    p010_test_gate_calls = 0;
    assert(!nvmtl_p010_mapping_stats_on() && p010_test_gate_calls == 0);

    setenv("NVMTL_P010_MAPPING_STATS", "kernel", 1);
    reset_mapping_stats_gate();
    p010_test_gate_value = 0;
    assert(!nvmtl_p010_mapping_stats_on() && p010_test_gate_calls == 1);
    p010_test_gate_value = 1;
    assert(nvmtl_p010_mapping_stats_on() && p010_test_gate_calls == 2);
    p010_test_gate_value = 0;
    assert(!nvmtl_p010_mapping_stats_on() && p010_test_gate_calls == 3);

    setenv("NVMTL_P010_MAPPING_STATS", "1", 1);
    reset_mapping_stats_gate();
    assert(nvmtl_p010_mapping_stats_on() && p010_test_gate_calls == 3);
    unsetenv("NVMTL_P010_MAPPING_STATS");
    reset_mapping_stats_gate();
}
'''

checks = checks.replace(
    'int main(int argc, char **argv) { @autoreleasepool {',
    'int main(int argc, char **argv) { @autoreleasepool {\n    test_mapping_profile();\n    test_mapping_stats_gate();',
    1,
)
source = (ROOT / "plugin/nvmtl_trace_gate.h").read_text() + "\n" + TRACE_HEADER + "\n" + fixture + "\n" + P010_SYSCTL_STUB + "\n" + P010_MAPPING_STATS + "\n" + \
    P010_STATS_GATE_TEST + "\n" + surfin_import + "\n" + frame_lease + "\n" + \
    frame_lease_release + "\n" + "\n".join(P010_HELPERS) + "\n" + pair_registration + "\n" + batch_on + "\n" + binding + "\n" + checks
source = source.replace("#define NVMTL_P010_HOST_IMPORT_CAP (128ull << 20)", P010_HOST_IMPORT_CAP, 1)
with tempfile.TemporaryDirectory() as temporary:
    test_source = Path(temporary) / "test.m"
    executable = Path(temporary) / "test"
    test_source.write_text(source)
    subprocess.run(
        ["clang", "-fobjc-arc", "-framework", "Foundation", str(test_source), "-o", str(executable)],
        check=True,
    )
    test_env = os.environ.copy()
    test_env.pop("NVMTL_SURFIN_UPLOAD", None)
    test_env.pop("NVMTL_SURFIN_BATCH", None)
    subprocess.run([str(executable)], check=True, env=test_env)
    subprocess.run([str(executable), "--cpu-gate"], check=True, env=test_env)
