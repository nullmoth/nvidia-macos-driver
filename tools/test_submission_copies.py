#!/usr/bin/env python3
"""Exercise production copy discovery and byte transfers without a GPU."""
import os
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
events = (root / 'plugin/NVMTLEventSync.m').read_text()
start = events.index('static NSArray<NVMTLBuffer *> *nvmtl_submission_copies(')
prepare_start = events.index('static uint32_t nvmtl_submission_readonly_slots(', start)
helper = events[start:prepare_start]
prepare = events[prepare_start:events.index('- (BOOL)nvmtlSubmitAhead', prepare_start)]
ahead = events[events.index('- (BOOL)nvmtlSubmitAhead'):events.index('static void nvmtl_gsub_ahead_pass1(void);')]
advance = events[events.index('- (BOOL)nvmtlAdvancePart'):events.index('- (void)nvmtlSubmitWithEvents')]
ws = events[events.index('static const void *const nvmtl_ws_marks_key'):events.index('static void nvmtl_surface_finish_writes(')]
removed_start = events.index('static NSError *nvmtl_device_removed_error(void)')
removed_error = events[removed_start:events.index('\n}\n', removed_start) + 3]
objects = (root / 'plugin/NVMTLObjects.m').read_text()
shared_copy_start = objects.index('static inline BOOL nvmtl_shared_host_copy(')
tracked_start = objects.index('static inline BOOL nvmtl_shared_tracked_copy(', shared_copy_start)
shared_copy = objects[shared_copy_start:objects.index('\n}', tracked_start) + 2]
start = objects.index('static os_unfair_lock gSwcLock = OS_UNFAIR_LOCK_INIT;')   # the shared-VRAM working copy and the sync routines that use it
sync = objects[start:]
vk_header = (root / 'plugin/nvmtl_vk.h').read_text()
access = vk_header[vk_header.index('enum { NVMTL_HOST_COPY_TRACK_LIMIT'):
                   vk_header.index('} nvmtl_host_copy_bindings;') + len('} nvmtl_host_copy_bindings;')]
fixture = r'''
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <os/lock.h>
#include "nvmtl_shared_wc.h"
typedef struct { void *map; size_t size; void *buf; } Buffer;
@interface NVMTLBuffer : NSObject { @public
    void *_hostPtr; size_t _hostLen; Buffer _b, _shadow; unsigned _syncOut, _zshadow; void *_swc; BOOL _texSeen;
    MTLStorageMode _storage;
} @end
@implementation NVMTLBuffer @end
@interface NVMTLTexture : NSObject { @public
    NVMTLBuffer *_backBuf; NVMTLTexture *_parent; MTLTextureUsage _usage;
    IOSurfaceRef _surf; NSUInteger _plane; BOOL _vramOn; int _tag;
    struct { void *img; } _surfaceLinear; struct { void *mem; } _vramBuf;
} @end
@implementation NVMTLTexture @end
// a used heap's pin (NVMTLObjects.m): its members with a host copy; none in these fixtures
@interface NVMTLHeapPin : NSObject - (NSArray *)allCopyCandidates; @end
@implementation NVMTLHeapPin - (NSArray *)allCopyCandidates { return @[]; } @end
static unsigned uploads, downloads, managedCopies;
enum { NVP_SYNCIN, NVP_SYNCOUT };
static uint64_t nvmtl_perf_now(void) { return 0; }
static void nvmtl_perf_note(int kind, uint64_t time, size_t size) {
    if (kind == NVP_SYNCIN) uploads++; else downloads++;
}
static void *nvmtl_device_queue(void) { return NULL; }
static void nvmtl_buf_settle(NVMTLBuffer *b) { (void)b; }
static int nvmtl_vk_copy_buffer(void *q, Buffer *from, size_t off,
                               Buffer *to, size_t dst, size_t size) {
    memcpy((char *)to->map + dst, (char *)from->map + off, size); managedCopies++; return 0;
}
typedef struct { Buffer *src; size_t src_off; Buffer *dst; size_t dst_off; size_t size; } nvmtl_copy_op;
static int nvmtl_vk_copy_buffer_batch(void *q, const nvmtl_copy_op *ops, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        if (ops[i].size) memcpy((char *)ops[i].dst->map + ops[i].dst_off, (char *)ops[i].src->map + ops[i].src_off, ops[i].size);
    }
    if (count) managedCopies++;
    return 0;
}
static void nvmtl_buffer_sync_in(NVMTLBuffer *b);
static void nvmtl_buffer_sync_out(NVMTLBuffer *b);
#define nvlog(...) ((void)0)
// what the WindowServer capture path (NVMTLEventSync.m) asks of the kernel. The marks are off until an arm turns them
// on; KERNEL_HALF=1 is an accelerator that publishes NVAccelSurfaceWait, 0 one without it. Every kernel mark is logged
// in events as "m<surface>:<pending>", and every VRAM mark as "d<surface>" and counted in dirtyCalls.
static NSMutableArray *events; static unsigned dirtyCalls; static BOOL wsKernelWaits;
static int nvmtl_vk_surface_dirty(uint32_t s,uint32_t p){(void)p;dirtyCalls++;if(events)[events addObject:[NSString stringWithFormat:@"d%u",s]];return 0;}
static BOOL nvmtl_ws_kernel_waits(void){return wsKernelWaits;}
static uint32_t nvmtl_vk_surface_gpu_mark(uint32_t sid,int pending){if(events)[events addObject:[NSString stringWithFormat:@"m%u:%d",sid,pending]];return 0;}
static int nvmtl_vk_accel_surface_wait(void){return getenv("KERNEL_HALF")&&!strcmp(getenv("KERNEL_HALF"),"1");}
static void nvtrace(const char *f,...){(void)f;}
'''
checks = r'''
int main(void) { @autoreleasepool {
    unsigned char cpu[16]={0}, gpu[16]={0}, shadow[16]={0};
    NVMTLBuffer *buffer=[NVMTLBuffer new];
    buffer->_hostPtr=cpu; buffer->_hostLen=16; buffer->_b=(Buffer){gpu,16};
    NVMTLTexture *texture=[NVMTLTexture new]; texture->_backBuf=buffer;
    texture->_usage=MTLTextureUsageShaderRead;
    NVMTLTexture *view=[NVMTLTexture new]; view->_parent=texture;
    view->_usage=MTLTextureUsageShaderRead;
    NVMTLTexture *ordinary=[NVMTLTexture new];
    NSSet *resources=[NSSet setWithObjects:texture,view,ordinary,nil];
    memset(cpu,71,16); // CPU edits after buffer/texture creation.
    for (NVMTLBuffer *b in nvmtl_submission_copies(resources,NO)) nvmtl_buffer_sync_in(b);
    assert(uploads==1 && !memcmp(cpu,gpu,16));
    memset(cpu,93,16); // Read-only textures must not copy stale GPU pixels back.
    for (NVMTLBuffer *b in nvmtl_submission_copies(resources,YES)) nvmtl_buffer_sync_out(b);
    assert(downloads==0 && cpu[0]==93);
    view->_usage=MTLTextureUsageShaderWrite; memset(gpu,107,16);
    for (NVMTLBuffer *b in nvmtl_submission_copies(resources,YES)) nvmtl_buffer_sync_out(b);
    assert(downloads==1 && !memcmp(cpu,gpu,16));
    view->_usage=MTLTextureUsageUnknown;
    assert(nvmtl_submission_copies(resources,YES).count==1);
    view->_usage=MTLTextureUsageRenderTarget;
    assert(nvmtl_submission_copies(resources,YES).count==1);
    resources=[NSSet setWithObjects:buffer,texture,view,nil];
    assert(nvmtl_submission_copies(resources,NO).count==1);
    assert(nvmtl_submission_copies(resources,YES).count==1);
    NVMTLBuffer *managed=[NVMTLBuffer new];
    managed->_b=(Buffer){gpu,16}; managed->_shadow=(Buffer){shadow,16}; managed->_syncOut=1;
    for (NVMTLBuffer *b in nvmtl_submission_copies([NSSet setWithObject:managed],YES)) nvmtl_buffer_sync_out(b);
    assert(managedCopies==1 && !managed->_syncOut && !memcmp(gpu,shadow,16));
    NVMTLBuffer *imported=[NVMTLBuffer new]; imported->_b=(Buffer){gpu,16};
    assert(!nvmtl_submission_copies([NSSet setWithObjects:imported,ordinary,nil],NO));
    assert(!nvmtl_submission_copies([NSSet set],YES));
    // A Shared buffer with a VRAM working copy (NVMTL_SHARED_VRAM=1): the first submit uploads it whole, later submits only
    // the pages the CPU changed, and the GPU's result comes back into the caller's pages.
    { enum { N = 3 * 4096 };
      static unsigned char host[N], vram[N], stage[N];
      NVMTLBuffer *w=[NVMTLBuffer new]; nvmtl_swc *sw=(nvmtl_swc *)calloc(1,sizeof *sw);
      assert(nvmtl_swc_init(sw,N)==0);
      w->_hostPtr=host; w->_hostLen=N; w->_b=(Buffer){vram,N}; w->_shadow=(Buffer){stage,N}; w->_swc=sw;
      memset(host,5,N); unsigned c0=managedCopies; nvmtl_buffer_sync_in(w);
      assert(!memcmp(host,vram,N) && managedCopies>c0 && "the first submit uploads the buffer");
      c0=managedCopies; nvmtl_buffer_sync_in(w); assert(managedCopies==c0 && "an unchanged buffer uploads nothing");
      host[4096+7]=9; c0=managedCopies; nvmtl_buffer_sync_in(w);
      assert(vram[4096+7]==9 && managedCopies==c0+1 && "one changed page is one copy");
      memset(vram,77,N); nvmtl_buffer_sync_out(w);
      assert(host[0]==77 && host[N-1]==77 && "the GPU's bytes come back into the caller's pages");
      nvmtl_swc_free(sw); free(sw); }
    puts("PASS: post-creation pixels, texture views, one copy per backing, read-only protection, unknown usage, managed writeback, zero-copy exclusion");
} }
'''
submission_fixture = r"""
#import <objc/message.h>
#import <IOSurface/IOSurface.h>
#include <stdatomic.h>
#include <mach/mach_time.h>
#include <time.h>
#include "nvmtl_writer_handoff.h"
@interface NVMTLComputePipelineState : NSObject { @public struct { uint32_t compute_readonly_slots; } _p; } @end
@implementation NVMTLComputePipelineState @end
@interface NVMTLEvent : NSObject @end
@implementation NVMTLEvent @end
@interface NVMTLSharedEvent : NSObject @end
@implementation NVMTLSharedEvent @end
typedef struct { void *cb; uint64_t fx_seq; } Commands;
typedef struct { int unused; } nvmtl_inflight;
@interface NVMTLSubmissionPart : NSObject { @public
    Commands commands; NSSet *resources; NSArray *surfaces, *scratch, *signals;
    id waitEvent, signalEvent; uint64_t value;
    BOOL waitFolded, aheadEmpty, claimed; int aheadFailed; unsigned encoders;
    BOOL queueSubmitted;
    nvmtl_inflight *inflight;
    NSArray<NVMTLBuffer *> *copyInputs; BOOL copyInputsPrepared, hasHostCopies;
    nvmtl_host_copy_bindings copyBindings;
} @end
@implementation NVMTLSubmissionPart @end
@interface NVMTLTexture (Publication)
- (BOOL)nvmtlSurfaceOut;
- (BOOL)nvmtlSurfaceOutDirtied:(BOOL)dirtied;
- (BOOL)nvmtlSurfaceOutDirtied:(BOOL)dirtied confirmedVRAM:(BOOL *)confirmed;
@end
// every publication is logged in events as "o<tag>:<dirtied>" (dirtied: the commit's VRAM mark stands, nothing is asked
// of the kernel again)
@implementation NVMTLTexture (Publication)
- (BOOL)nvmtlSurfaceOut { return [self nvmtlSurfaceOutDirtied:NO]; }
- (BOOL)nvmtlSurfaceOutDirtied:(BOOL)dirtied { if (events) [events addObject:[NSString stringWithFormat:@"o%d:%d",_tag,(int)dirtied]]; return YES; }
- (BOOL)nvmtlSurfaceOutDirtied:(BOOL)dirtied confirmedVRAM:(BOOL *)confirmed {
    if (confirmed) *confirmed = YES;
    return [self nvmtlSurfaceOutDirtied:dirtied];
}
@end
@interface NVMTLCommandBuffer : NSObject { @public
    BOOL _executionDone, _committed, _commitMarking, _partsRetiring, _gpuUsesUncertain; NSError *_cbError;
    NSUInteger _nextSubmit, _nextPart; NSMutableArray *_parts; double _legacyKernelStart; id _queue;
}
- (BOOL)nvmtlSubmitAhead;
- (BOOL)nvmtlAdvancePart;
- (void)nvmtlMarkScheduled;
- (void)nvmtlCollectDeviceTiming:(Commands *)commands;
- (void)nvmtlFinishExecution:(NSError *)error;
@end
static _Atomic unsigned long long gsub_inflight, gsub_peak, gsub_ahead, gEvFold, gEvFoldEmpty, gSkipEmpty;
static NSMutableArray *nvmtl_quarantined_parts;
static unsigned begins, waits, finishes, scheduled;
static int submitResult; static BOOL allocationFails;
static BOOL deviceRemoved;
static int nvmtl_vk_device_removed(void) { return deviceRemoved; }
static unsigned char *testGPU; static unsigned char expectedPixel, writtenPixel;
static int nvmtl_gsub_cap(void) { return 8; }
static BOOL nvmtl_evfold_on(void) { return NO; }
static uint64_t nvmtl_evfold_promised(id event) { return 0; }
static void nvmtl_evfold_census(void *counter, const char *message) {}
static void nvmtl_evfold_promise_part(id part) {}
static void nvmtl_gsub_census(void) {}
static BOOL nvmtl_skip_empty_on(void) { return NO; }
static BOOL nvmtl_native_shared_event(id event) { (void)event; return NO; }
static void nvmtl_request_wait_notification(NVMTLSubmissionPart *part) { (void)part; }
static int nvmtl_compositor_wait_trace_enabled(void) { return 0; }
static uint64_t nvmtl_global_trace_id(id object) { (void)object; return 0; }
enum {
    NVRM_SS_PLANE_GPU_GROUP_BEGIN = 1,
    NVRM_SS_PLANE_GPU_GROUP_JOIN,
    NVRM_SS_PLANE_GPU_GROUP_READY,
    NVRM_SS_PLANE_GPU_GROUP_PUBLISH,
    NVRM_SS_PLANE_GPU_GROUP_ABORT,
};
static BOOL nvmtl_frame_trace_enabled(void) { return NO; }
static BOOL nvmtl_frame_trace_surface_handoff_identity(NVMTLTexture *texture, uint32_t *surfaceID,
        uint32_t *plane, uintptr_t *backing, uint32_t *route) {
    (void)texture;
    if (surfaceID) *surfaceID = 0;
    if (plane) *plane = 0;
    if (backing) *backing = 0;
    if (route) *route = 0;
    return NO;
}
static int nvmtl_vk_surface_gpu_group_supported(void) { return 0; }
static uint32_t nvmtl_vk_surface_gpu_group(uint32_t surfaceID, uint32_t operation,
                                             uint32_t cookie, int pending) {
    (void)surfaceID; (void)operation; (void)cookie; (void)pending;
    return 0;
}
static uint32_t nvmtl_vk_surface_gpu_mark_trace(uint32_t surfaceID, int pending) {
    return nvmtl_vk_surface_gpu_mark(surfaceID, pending);
}
static void nvmtl_frame_trace_mark(NVMTLCommandBuffer *cb, uint32_t surfaceID, uint32_t writer) {
    (void)cb; (void)surfaceID; (void)writer;
}
static void nvmtl_frame_trace_mark_group(NVMTLCommandBuffer *cb, uint32_t surfaceID, uint32_t writer) {
    (void)cb; (void)surfaceID; (void)writer;
}
static uint64_t nvmtl_frame_trace_queue_id(NVMTLCommandBuffer *cb) { (void)cb; return 0; }
static BOOL nvmtl_frame_trace_part_surface_input(NVMTLCommandBuffer *cb, NSUInteger part,
        NVMTLTexture *texture) {
    (void)cb; (void)part; (void)texture;
    return NO;
}
static void nvmtl_frame_trace_writer_handoff(NVMTLCommandBuffer *cb, NSUInteger part,
        uint32_t surfaceID, uint32_t plane, uint32_t seed, uint64_t request, uint64_t queueID,
        uint64_t submitSeq, uint32_t writer, NSUInteger members, uint64_t publishBegin,
        uint64_t publishReturn, uint32_t route) {
    (void)cb; (void)part; (void)surfaceID; (void)plane; (void)seed; (void)request;
    (void)queueID; (void)submitSeq; (void)writer; (void)members; (void)publishBegin;
    (void)publishReturn; (void)route;
}
static void nvmtl_frame_trace_publish(NVMTLCommandBuffer *cb, NSUInteger part,
        NSArray<NVMTLTexture *> *textures) {
    (void)cb; (void)part; (void)textures;
}
static void nvmtl_frame_trace_submit(NVMTLCommandBuffer *cb, NSUInteger part, uint64_t submitSeq) {
    (void)cb; (void)part; (void)submitSeq;
}
static void nvmtl_frame_trace_gpu_done(NVMTLCommandBuffer *cb, NSUInteger part, int result,
        BOOL submitted, uint64_t submitSeq, BOOL published, uint64_t gpuDoneTick) {
    (void)cb; (void)part; (void)result; (void)submitted; (void)submitSeq;
    (void)published; (void)gpuDoneTick;
}
static void nvmtl_frame_trace_gpu_fence(NVMTLCommandBuffer *cb, NSUInteger part, int result,
        uint64_t submitSeq, uint64_t gpuDoneTick) {
    (void)cb; (void)part; (void)result; (void)submitSeq; (void)gpuDoneTick;
}
static void nvmtl_vk_cmd_abandon(Commands *cmd) { cmd->cb=NULL; }
static nvmtl_inflight *nvmtl_vk_inflight_new(void) { return allocationFails ? NULL : calloc(1,sizeof(nvmtl_inflight)); }
static void nvmtl_vk_inflight_free(nvmtl_inflight *f) { free(f); }
static void fakeGPU(void) {
    assert(testGPU[0]==expectedPixel); // Submission must see the latest CPU bytes.
    if (!submitResult) memset(testGPU,writtenPixel,16);
}
static int nvmtl_vk_submit_begin(Commands *cmd, nvmtl_inflight *f) { begins++; fakeGPU(); return submitResult; }
static int nvmtl_vk_submit_begin_observed_at(Commands *cmd, nvmtl_inflight *f, const char *who,
                                               uint64_t cbToken, uint64_t part) {
    (void)who; (void)cbToken; (void)part;
    return nvmtl_vk_submit_begin(cmd, f);
}
static int nvmtl_vk_submit_wait(Commands *cmd) { waits++; fakeGPU(); return submitResult; }
// the part-advance path finishes a begun submission; the ahead lane is off in these fixtures
// finishing waits for the work begin submitted: it counts as the wait and the GPU's write lands
static int nvmtl_vk_submit_finish(nvmtl_inflight *f) { (void)f; waits++; if (!submitResult) memset(testGPU,writtenPixel,16); return submitResult; }
static BOOL nvmtl_gsub_ahead_on(void) { return NO; }
static void nvmtl_ahead_kick(void) {}
static int nvmtl_gsub_finish(NVMTLSubmissionPart *part) {
    finishes++; nvmtl_vk_inflight_free(part->inflight); part->inflight=NULL;
    atomic_fetch_sub(&gsub_inflight,1); return submitResult;
}
@interface TestEvent : NSObject { @public unsigned char *cpu; unsigned char expected; unsigned signals; }
- (void)setSignaledValue:(uint64_t)value;
@end
@implementation TestEvent
- (void)setSignaledValue:(uint64_t)value { assert(cpu[0]==expected); signals++; }
@end
/*WS*/
@implementation NVMTLCommandBuffer
- (void)nvmtlMarkScheduled { assert(begins>finishes && !submitResult); scheduled++; }
- (void)nvmtlCollectDeviceTiming:(Commands *)commands {}
- (void)nvmtlFinishExecution:(NSError *)error { _cbError=error; _executionDone=YES; nvmtl_ws_mark_ready(self); }
"""
submission_checks = r"""
@end
static NSUInteger at(NSString *e) { NSUInteger i=[events indexOfObject:e]; if (i==NSNotFound) { NSLog(@"missing %@ in %@",e,events); abort(); } return i; }
static NSUInteger lastAt(NSString *e) { NSUInteger i=[events indexOfObjectWithOptions:NSEnumerationReverse passingTest:^BOOL(id o,NSUInteger k,BOOL *stop){return [o isEqual:e];}]; assert(i!=NSNotFound); return i; }
static BOOL seen(NSString *e) { return [events containsObject:e]; }
static NSUInteger times(NSString *e) { NSUInteger n=0; for (NSString *o in events) n+=[o isEqual:e]; return n; }
static NSString *mark(IOSurfaceRef s,int pending) { return [NSString stringWithFormat:@"m%u:%d",IOSurfaceGetID(s),pending]; }
static NVMTLTexture *tex(IOSurfaceRef s,int tag,BOOL vram) { NVMTLTexture *t=[NVMTLTexture new]; t->_surf=s; t->_tag=tag; t->_vramOn=vram; return t; }
// a committed command buffer with one part per entry, through the production commit order (nvmtlSubmitWithEvents):
// the VRAM marks, then the pending marks
static NVMTLCommandBuffer *commitParts(NSArray *partSurfaces) {
    NSMutableArray *parts=[NSMutableArray new];
    for (NSArray *surfaces in partSurfaces) {
        NVMTLSubmissionPart *p=[NVMTLSubmissionPart new];
        p->commands.cb=(void *)1; p->encoders=1; p->resources=[NSSet set]; p->surfaces=surfaces; [parts addObject:p];
    }
    NVMTLCommandBuffer *cb=[NVMTLCommandBuffer new]; cb->_committed=YES; cb->_parts=parts;
    nvmtl_ws_mark_pending(cb);
    return cb;
}
static NVMTLCommandBuffer *makeCommand(NSSet *resources, TestEvent *event) {
    NVMTLSubmissionPart *part=[NVMTLSubmissionPart new];
    part->commands.cb=(void *)1; part->resources=resources; part->encoders=1;
    part->signalEvent=event; part->value=1;
    NVMTLCommandBuffer *cb=[NVMTLCommandBuffer new]; cb->_committed=YES;
    cb->_parts=[NSMutableArray arrayWithObject:part]; return cb;
}
int main(void) { @autoreleasepool {
    unsigned char cpu[16]={0}, gpu[16]={0}; testGPU=gpu;
    NVMTLBuffer *b=[NVMTLBuffer new]; b->_hostPtr=cpu; b->_hostLen=16; b->_b=(Buffer){gpu,16};
    NVMTLTexture *t=[NVMTLTexture new]; t->_backBuf=b; t->_usage=MTLTextureUsageShaderWrite;
    NVMTLTexture *v=[NVMTLTexture new]; v->_parent=t; v->_usage=t->_usage;
    NSSet *resources=[NSSet setWithObjects:t,v,nil];
    TestEvent *event=[TestEvent new]; event->cpu=cpu;
    memset(cpu,31,16); expectedPixel=31; writtenPixel=47; event->expected=47;
    NVMTLCommandBuffer *cb=makeCommand(resources,event);
    assert([cb nvmtlAdvancePart]);
    assert(cb->_executionDone && !cb->_cbError && begins==1 && finishes==1 && !waits && scheduled==1 && uploads==1 && downloads==1 && event->signals==1);
    // Failed submissions must neither download untrusted bytes nor signal completion.
    submitResult=-1; expectedPixel=61; memset(cpu,61,16);
    cb=makeCommand(resources,event); assert([cb nvmtlAdvancePart]);
    assert(cb->_cbError && uploads==2 && downloads==1 && event->signals==1 && cpu[0]==61 && scheduled==1);
    submitResult=0; expectedPixel=73; writtenPixel=89; memset(cpu,73,16);
    cb=makeCommand([NSSet setWithObjects:t,v,nil],event); event->expected=89;
    const char *lift=getenv("NVMTL_GSUB_HOSTPTR_LIFT");
    // the part-advance path above begins and finishes its own submissions; these checks count only the ahead pass's
    const unsigned base=begins;
    if (!lift) {
        assert(![cb nvmtlSubmitAhead]); // Texture views retain the default host-pointer hold.
        assert(begins==base && uploads==2 && !cb->_nextSubmit);
    } else {
        allocationFails=YES;
        assert(![cb nvmtlSubmitAhead] && uploads==2 && begins==base && !cb->_nextSubmit);
        allocationFails=NO;
        assert([cb nvmtlSubmitAhead] && begins==base+1 && uploads==3 && downloads==1);
        memset(cpu,101,16); // Finishing an ahead submission must not upload again.
        assert([cb nvmtlAdvancePart]);
        assert(finishes==2 && !waits && uploads==3 && downloads==2 && cpu[0]==89 && event->signals==2 && scheduled==2);
        assert(cb->_executionDone && !cb->_cbError);
        submitResult=-1; expectedPixel=113; memset(cpu,113,16);
        cb=makeCommand([NSSet setWithObject:v],event);
        assert(![cb nvmtlSubmitAhead]); assert([cb nvmtlAdvancePart]);
        assert(cb->_cbError && downloads==2 && event->signals==2 && !atomic_load(&gsub_inflight));
    }
    // A read-only compute part still uploads and only eligible shared buffers
    // elide copyback. A write through another slot, a texture alias, unknown
    // access or multiple pipelines restores the copy before signaling.
    b->_storage=MTLStorageModeShared;
    b->_b.buf=gpu;
    submitResult=0;
    NVMTLComputePipelineState *pipeline=[NVMTLComputePipelineState new];
    pipeline->_p.compute_readonly_slots=1;
    NVMTLComputePipelineState *second=[NVMTLComputePipelineState new];
    second->_p.compute_readonly_slots=2;
    NVMTLComputePipelineState *secondRO=[NVMTLComputePipelineState new];
    secondRO->_p.compute_readonly_slots=1;
    for (unsigned mode=0; mode<7; mode++) {
        memset(cpu,23,16); expectedPixel=23; writtenPixel=57;
        const BOOL elide = (mode == 0 || mode == 6);
        event->expected = elide ? 23 : 57;
        cb=makeCommand(mode==5 ? [NSSet setWithObjects:b,pipeline,second,nil] :
                       mode==6 ? [NSSet setWithObjects:b,pipeline,secondRO,nil] :
                                 [NSSet setWithObjects:b,pipeline,nil],event);
        NVMTLSubmissionPart *part=cb->_parts[0];
        part->copyBindings=(nvmtl_host_copy_bindings){.buffers={b->_b.buf},.slots={1},.count=1};
        if (mode==1) part->copyBindings.slots[0]=3;
        if (mode==2) b->_texSeen=YES;
        if (mode==3) part->copyBindings.count=0;
        if (mode==4) part->copyBindings.buffers[0]=cpu;
        const unsigned uploadsBefore=uploads, downloadsBefore=downloads, signalsBefore=event->signals;
        assert([cb nvmtlAdvancePart] && !cb->_cbError && cb->_executionDone);
        assert(uploads==uploadsBefore+1 && downloads==downloadsBefore+(!elide) && event->signals==signalsBefore+1);
        b->_texSeen=NO;
    }
    // A commit still putting its kernel marks in is not submitted ahead: the GPU would start a write that no mark holds.
    submitResult=0; expectedPixel=gpu[0]; writtenPixel=gpu[0];
    {
        NVMTLSubmissionPart *p=[NVMTLSubmissionPart new]; p->commands.cb=(void *)1; p->encoders=1; p->resources=[NSSet set];
        NVMTLCommandBuffer *marking=[NVMTLCommandBuffer new]; marking->_committed=YES; marking->_commitMarking=YES;
        marking->_parts=[NSMutableArray arrayWithObject:p];
        const unsigned before=begins;
        assert(![marking nvmtlSubmitAhead] && begins==before && !p->inflight);
        marking->_commitMarking=NO;
        marking->_partsRetiring=YES;
        assert(![marking nvmtlSubmitAhead] && begins==before && !p->inflight);
        marking->_partsRetiring=NO;
        assert([marking nvmtlSubmitAhead] && begins==before+1 && p->inflight);
        assert([marking nvmtlAdvancePart] && marking->_executionDone && !marking->_cbError);
    }
    // WindowServer with the kernel marks on. A surface's pending mark holds its swap and any CPU page-off, so it must
    // stay until every write to the surface in flight has landed; with the page-off wait (KERNEL_HALF=1) the commit also
    // marks the VRAM newest, and without it (a plugin paired with an older accelerator) it must not.
    const BOOL half=nvmtl_vk_accel_surface_wait();
    submitResult=0; expectedPixel=gpu[0]; writtenPixel=gpu[0];
    wsKernelWaits=YES; events=[NSMutableArray new]; dirtyCalls=0;
    NSDictionary *props=@{(id)kIOSurfaceWidth:@16,(id)kIOSurfaceHeight:@16,(id)kIOSurfaceBytesPerElement:@4};
    IOSurfaceRef shared=IOSurfaceCreate((__bridge CFDictionaryRef)props), other=IOSurfaceCreate((__bridge CFDictionaryRef)props);
    assert(shared && other);
    // 1. One command buffer whose second part writes the swap surface again.
    NVMTLTexture *swap=tex(shared,1,YES), *overlay=tex(other,2,YES);
    cb=commitParts(@[@[swap,overlay],@[swap]]);
    assert(seen(mark(shared,1)) && seen(mark(other,1)));
    assert(dirtyCalls==(half?2:0));   // VRAM marked newest at commit only when the page-off waits: once per surface,
                                      // though the swap surface is written by two parts
    // and before the pending marks: a page-off of the surface would otherwise wait for this command buffer while its
    // commit waits for the accelerator lock that page-off holds
    if (half) assert(lastAt([NSString stringWithFormat:@"d%u",IOSurfaceGetID(shared)]) < at(mark(shared,1)));
    assert([cb nvmtlAdvancePart] && !cb->_executionDone);
    if (half) {
        // the swap surface is still being written: no release (the swap would present it before the second write
        // landed) and no publication (it would call the surface current with that write in flight)
        assert(!seen(mark(shared,0)) && !seen(@"o1:1") && !seen(@"o1:0"));
        // the overlay is done: released first, then published without asking the kernel again
        assert(at(mark(other,0)) < at(@"o2:1"));
    } else {
        // the old ordering: every part publishes through the full path as it lands, and no mark is released yet
        assert(seen(@"o1:0") && seen(@"o2:0") && !seen(mark(shared,0)) && !seen(mark(other,0)));
    }
    assert([cb nvmtlAdvancePart] && cb->_executionDone && !cb->_cbError);
    if (half) assert(at(mark(shared,0)) < at(@"o1:1") && times(@"o1:1")==1);
    else assert(at(mark(shared,0)) > lastAt(@"o1:0") && at(mark(other,0)) > lastAt(@"o1:0"));
    assert(dirtyCalls==(half?2:0));   // publication never asked the kernel again
    // 2. Two command buffers in flight write the same surface; the older one finishes first.
    [events removeAllObjects];
    NVMTLTexture *older=tex(shared,3,YES), *newer=tex(shared,4,YES);
    NVMTLCommandBuffer *cbOld=commitParts(@[@[older]]), *cbNew=commitParts(@[@[newer]]);
    assert([cbOld nvmtlAdvancePart] && cbOld->_executionDone);
    assert(!seen(mark(shared,0)));   // the newer writer still holds it: a swap or capture now would read it mid-write
    if (half) assert(!seen(@"o3:1"));
    else assert(seen(@"o3:0"));
    assert([cbNew nvmtlAdvancePart] && cbNew->_executionDone && !cbNew->_cbError);
    if (half) assert(at(mark(shared,0)) < at(@"o3:1") && at(mark(shared,0)) < at(@"o4:1"));
    else assert(at(mark(shared,0)) > at(@"o4:0"));
    // 3. The newer writer fails: its holds go with it and the older writer's landed work is still published.
    [events removeAllObjects];
    older=tex(shared,5,YES); newer=tex(shared,6,YES);
    cbOld=commitParts(@[@[older]]); cbNew=commitParts(@[@[newer]]);
    assert([cbOld nvmtlAdvancePart] && cbOld->_executionDone && !seen(mark(shared,0)));
    submitResult=-1; expectedPixel=gpu[0];
    assert([cbNew nvmtlAdvancePart] && cbNew->_executionDone && cbNew->_cbError);
    submitResult=0;
    assert(seen(mark(shared,0)) && !seen(@"o6:0") && !seen(@"o6:1"));
    if (half) assert(at(mark(shared,0)) < at(@"o5:1"));
    else assert(seen(@"o5:0"));
    // 4. A private copy of the surface (no shared VRAM) in the first part, the shared one in the second. Without the page-off
    // wait the private copy is copied out as its part lands, as before. With it, the copy-out locks the surface, and the
    // lock's page-off would wait for the mark the second part holds: it waits for the release like the shared one.
    [events removeAllObjects]; dirtyCalls=0;
    NVMTLTexture *priv=tex(shared,7,NO), *vram=tex(shared,8,YES);
    cb=commitParts(@[@[priv],@[vram]]);
    assert(dirtyCalls==(half?1:0));
    assert([cb nvmtlAdvancePart] && seen(@"o7:0")==!half && !seen(mark(shared,0)));
    assert([cb nvmtlAdvancePart] && cb->_executionDone);
    if (half) assert(at(mark(shared,0)) < at(@"o7:0") && at(mark(shared,0)) < at(@"o8:1"));
    else assert(at(mark(shared,0)) > at(@"o8:0"));
    // 5. Shared, private, shared again on one surface: the shared texture keeps only its latest place, so the private
    // copy-out does not land after the final shared pixels.
    [events removeAllObjects];
    NVMTLTexture *again=tex(shared,9,YES), *between=tex(shared,10,NO);
    cb=commitParts(@[@[again],@[between],@[again]]);
    for (int k=0; k<3; k++) assert([cb nvmtlAdvancePart]);
    assert(cb->_executionDone && !cb->_cbError);
    if (half) assert(at(mark(shared,0)) < at(@"o10:0") && at(@"o10:0") < at(@"o9:1") && times(@"o9:1")==1);
    else assert(at(@"o9:0") < at(@"o10:0") && at(@"o10:0") < lastAt(@"o9:0") && lastAt(@"o9:0") < at(mark(shared,0)));
    assert(!nvmtl_ws_deferred.count && ![nvmtl_ws_pending_holds countForObject:@(IOSurfaceGetID(shared))]);
    // 6. With the marks off (any process but WindowServer, or an accelerator that does not take them) nothing is
    // marked, and every part publishes its surfaces as it lands.
    wsKernelWaits=NO; [events removeAllObjects]; dirtyCalls=0;
    cb=commitParts(@[@[swap],@[swap]]);
    assert([cb nvmtlAdvancePart] && !cb->_executionDone && [events isEqual:@[@"o1:0"]]);
    assert([cb nvmtlAdvancePart] && cb->_executionDone && [events isEqual:(@[@"o1:0",@"o1:0"])] && !dirtyCalls);
    CFRelease(shared); CFRelease(other);
    // Device loss completes the buffer with a Metal error and leaves its writes unreported.
    submitResult=-2; deviceRemoved=YES; expectedPixel=cpu[0];
    const unsigned copiesBeforeLoss=downloads, signalsBeforeLoss=event->signals;
    cb=makeCommand(resources,event);
    assert([cb nvmtlAdvancePart] && cb->_executionDone && cb->_gpuUsesUncertain);
    assert([cb->_cbError.domain isEqualToString:MTLCommandBufferErrorDomain] &&
           cb->_cbError.code==MTLCommandBufferErrorDeviceRemoved);
    assert(downloads==copiesBeforeLoss && event->signals==signalsBeforeLoss);
    printf("PASS (kernel half %s): production submission ordering, failed-submit isolation, event publication, host-pointer "
           "hold / ahead finish, WindowServer marks: %s\n", half?"present":"absent",
           half?"held until every write in flight landed (same buffer, overlapping buffers, failed writer), released "
                "before publication, VRAM marked newest at commit and never again, private copies published as they land"
               :"released after publication at the end of each buffer, counted across overlapping buffers, nothing marked "
                "newest at commit");
} }
"""
with tempfile.TemporaryDirectory() as directory:
    path = pathlib.Path(directory)
    (path / 'test.m').write_text(fixture + helper + sync + checks)
    subprocess.run(['clang', '-fobjc-arc', '-I', str(root / 'plugin'), '-framework', 'Foundation',
                    '-framework', 'Metal', str(path / 'test.m'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)

    (path / 'submission.m').write_text(fixture + access + '\n' + shared_copy + '\n' + helper + sync + removed_error +
                                      submission_fixture.replace('/*WS*/', ws) + prepare + ahead + advance + submission_checks)
    subprocess.run(['clang', '-fobjc-arc', '-I', str(root / 'plugin'), '-framework', 'Foundation', '-framework', 'IOSurface',
                    '-framework', 'Metal', str(path / 'submission.m'), '-o', str(path / 'submission')], check=True)
    for half in ('1', '0'):
        env = dict(os.environ, KERNEL_HALF=half)
        env.pop('NVMTL_GSUB_HOSTPTR_LIFT', None)
        subprocess.run([str(path / 'submission')], check=True, env=env)
        env['NVMTL_GSUB_HOSTPTR_LIFT'] = '1'
        subprocess.run([str(path / 'submission')], check=True, env=env)
