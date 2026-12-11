/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#import <mach/mach_time.h>
#include "nvmtl_writer_handoff.h"
#include "../kexts/NVRM/nvrm_surfshare_abi.h"
#include <sys/sysctl.h>

@interface NVMTLQueueReservation : NSObject { @public __weak NVMTLCommandBuffer *buffer; } @end
@implementation NVMTLQueueReservation @end
@interface NVMTLSubmissionPart : NSObject {
@public
    nvk_cmdbuf commands;
    NSSet *resources, *surfaces;
    NSArray *scratch;
    id waitEvent, signalEvent;
    uint64_t value;
    unsigned encoders;
    NSArray *signals;
    nvmtl_inflight *inflight;
    int aheadFailed;
    BOOL queueSubmitted;
    BOOL waitFolded;
    BOOL waitNotificationRequested;
    BOOL aheadEmpty;
    BOOL claimed;
    NSArray<NVMTLBuffer *> *copyInputs;
    BOOL copyInputsPrepared, hasHostCopies;
    nvmtl_host_copy_bindings copyBindings;
}
@end
static _Atomic unsigned gsub_inflight;
static _Atomic unsigned long long gsub_ahead, gsub_peak;
static NSMutableArray *nvmtl_quarantined_parts;
static int nvmtl_gsub_finish(NVMTLSubmissionPart *part) {
    nvmtl_inflight *const f = part->inflight;
    part->inflight = NULL;
    const int r = nvmtl_vk_submit_finish(f);
    atomic_fetch_sub(&gsub_inflight, 1);
    if (r == 0) nvmtl_vk_inflight_free(f);
    return r;
}
@interface NVMTLPendingSurfaceWrite : NSObject {
@public __weak NVMTLCommandBuffer *buffer; __weak NVMTLTexture *texture; uint32_t seed, part;
}
@end
@implementation NVMTLPendingSurfaceWrite @end
// Queue keys and command-buffer references are weak. An abandoned recording is
// never registered; completion removes committed entries without retaining VRAM.
static NSMapTable *nvmtl_surface_writers;
// surface id and plane in one tagged NSNumber: no allocation on the per-bind path (it was a formatted string)
static id nvmtl_surface_writer_key(NVMTLTexture *t) {
    return @(((unsigned long long)IOSurfaceGetID(t->_surf) << 8) | ((unsigned long long)t->_plane & 0xff));
}
static BOOL nvmtl_surface_pending_write(NVMTLCommandBuffer *cb, NVMTLTexture *t) {
    if (!cb || !t || !t->_surf) return NO;
    @synchronized ([NVMTLCommandBuffer class]) {
        id key = nvmtl_surface_writer_key(t);
        for (id queue in nvmtl_surface_writers.keyEnumerator) {
            NSDictionary *writes = [nvmtl_surface_writers objectForKey:queue];
            NVMTLPendingSurfaceWrite *write = writes[key];
            NVMTLCommandBuffer *writer = write ? write->buffer : nil;
            NVMTLTexture *backing = write ? write->texture : nil;
            const BOOL sameBacking = backing && (backing == t || (backing->_vramOn && t->_vramOn && !backing->_surfaceLinear.img && !t->_surfaceLinear.img));
            if (writer && writer != cb && sameBacking && write->seed == IOSurfaceGetSeed(t->_surf)) return YES;
        }
        return NO;
    }
}
#ifndef nvtrace
static void nvtrace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#endif
static void nvmtl_surface_register_writes(NVMTLCommandBuffer *cb) {
    // The same lock as pending_write and finish_writes, taken here too: the map is shared with the completion thread, and
    // its one caller holding this (recursive) lock today must not be what keeps WindowServer's heap intact.
    @synchronized ([NVMTLCommandBuffer class]) {
        if (!nvmtl_surface_writers) nvmtl_surface_writers = [NSMapTable weakToStrongObjectsMapTable];
        NSMutableDictionary *writes = [nvmtl_surface_writers objectForKey:cb->_queue];
        for (NSUInteger partIndex = 0; partIndex < cb->_parts.count; partIndex++) {
            NVMTLSubmissionPart *part = cb->_parts[partIndex];
            if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
            for (NVMTLTexture *t in part->surfaces) {
                if (!t->_surf) continue;
                if (!writes) { writes = [NSMutableDictionary new]; [nvmtl_surface_writers setObject:writes forKey:cb->_queue]; }
                NVMTLPendingSurfaceWrite *write = [NVMTLPendingSurfaceWrite new];
                write->buffer = cb; write->texture = t; write->seed = IOSurfaceGetSeed(t->_surf); write->part = (uint32_t)partIndex;
                writes[nvmtl_surface_writer_key(t)] = write;
            }
        }
    }
}
// A source edge is recorded while Metal encodes the consumer, before the consumer has a submit sequence. Capture a
// committed same-backing writer here so the offline trace can later join this exact producer part to its accepted Vk
// queue sequence and GPU fence. A missing or ambiguous candidate stays missing; timestamps never fill it in.
BOOL nvmtl_frame_trace_source_writer_lookup(NVMTLCommandBuffer *consumer, NVMTLTexture *source, uint32_t sourceSeed, nvmtl_frame_source_writer *out) {
    if (out) memset(out, 0, sizeof *out);
    if (!nvmtl_frame_trace_enabled() || !consumer || !source || !source->_surf || !out) return NO;
    const id key = nvmtl_surface_writer_key(source);
    @synchronized ([NVMTLCommandBuffer class]) {
        // The seed was sampled by the caller for the edge record. If it changed
        // while this lookup waited for the map lock, no producer was captured
        // for that exact source snapshot.
        if (IOSurfaceGetSeed(source->_surf) != sourceSeed) { out->seedChanged = 1; return NO; }
        for (id queue in nvmtl_surface_writers.keyEnumerator) {
            NSDictionary *writes = [nvmtl_surface_writers objectForKey:queue];
            NVMTLPendingSurfaceWrite *write = writes[key];
            NVMTLCommandBuffer *writer = write ? write->buffer : nil;
            NVMTLTexture *backing = write ? write->texture : nil;
            const BOOL sameBacking = backing && (backing == source ||
                (backing->_vramOn && source->_vramOn && !backing->_surfaceLinear.img && !source->_surfaceLinear.img));
            if (!writer || writer == consumer || !sameBacking || write->seed != sourceSeed) continue;
            out->matches++;
            if (out->matches == 1) {
                out->cb = nvmtl_frame_trace_command_buffer_id(writer);
                out->part = write->part;
                out->seed = write->seed;
            }
        }
    }
    if (out->matches != 1) { out->cb = 0; out->part = 0; out->seed = 0; }
    return out->matches != 0;
}
// WindowServer frame completion, with NVAccel's nvSurfGpuEscape: each surface a WindowServer command buffer renders is
// marked pending when it commits and ready when the GPU has finished it, and the swap waits for that in the kernel, off
// WindowServer's thread (NVIDIA completes flips on the display's flip event, never in the compositor). The marks go
// through NVK's surface escape because WindowServer's sandbox denies sysctl writes. A mark the kernel does not take (an
// older NVAccel, debug.nvaccel_surface_gpu_on=0) keeps WindowServer's own wait; that answer is re-read every second.
static _Atomic int nvmtl_ws_marks_on = -1;
static _Atomic uint64_t nvmtl_ws_marks_checked;
enum { NVMTL_WS_WAIT_DEFAULT, NVMTL_WS_WAIT_COMPLETION, NVMTL_WS_WAIT_TRACE_MARKS };
static dispatch_once_t nvmtl_ws_config_once;
static int nvmtl_ws_process_is_server, nvmtl_ws_policy_value;
static void nvmtl_ws_configure(void) {
    dispatch_once(&nvmtl_ws_config_once, ^{
        const char *process = getprogname();
        nvmtl_ws_process_is_server = process && !strcmp(process, "WindowServer");
        const char *value = getenv("NVMTL_WS_WAIT_COMPLETION");
        // Preserve the historical presence-means-completion contract for every value except this explicit WindowServer mode.
        nvmtl_ws_policy_value = !value ? NVMTL_WS_WAIT_DEFAULT : !strcmp(value, "trace-marks")
            ? NVMTL_WS_WAIT_TRACE_MARKS : NVMTL_WS_WAIT_COMPLETION;
    });
}
static BOOL nvmtl_ws_is_windowserver(void) {
    nvmtl_ws_configure();
    return nvmtl_ws_process_is_server;
}
static int nvmtl_ws_wait_policy(void) {
    nvmtl_ws_configure();
    return nvmtl_ws_policy_value;
}
static BOOL nvmtl_ws_nmframe_trace_enabled(void) {
    int enabled = 0;
    size_t size = sizeof enabled;
    // A missing or unreadable trace gate is deliberately off: normal playback must retain the completion wait.
    return sysctlbyname("debug.nvaccel_nmframe_trace", &enabled, &size, NULL, 0) == 0 &&
        size == sizeof enabled && enabled != 0;
}
static BOOL nvmtl_ws_kernel_waits(void) {
    if (!nvmtl_ws_is_windowserver()) return NO;
    const int policy = nvmtl_ws_wait_policy();
    if (policy == NVMTL_WS_WAIT_COMPLETION) return NO;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (atomic_load(&nvmtl_ws_marks_on) < 0 || now - atomic_load(&nvmtl_ws_marks_checked) > 1000000000ull) {
        // trace-marks keeps WindowServer's completion wait, but opts into kernel writer marks only while NMFRAME is
        // explicitly enabled. Both probes share this one-second gate; unsupported/missing sysctls fail closed.
        const int trace = policy != NVMTL_WS_WAIT_TRACE_MARKS || nvmtl_ws_nmframe_trace_enabled();
        const int on = trace && nvmtl_vk_surface_gpu_mark(0, 0) == 0;   // surface 0: a probe the kernel answers and ignores
        if (on != atomic_exchange(&nvmtl_ws_marks_on, on)) {
            if (policy == NVMTL_WS_WAIT_TRACE_MARKS)
                nvlog("WindowServer waits for GPU completion; trace writer marks %s",
                      on ? "active" : trace ? "unsupported" : "off");
            else
                nvlog("WindowServer frame completion: %s", on ? "the swap waits in NVAccel (no composite wait here)" : "waiting for each composite here");
        }
        atomic_store(&nvmtl_ws_marks_checked, now);
    }
    return atomic_load(&nvmtl_ws_marks_on) == 1;
}
static BOOL nvmtl_ws_waits_for_gpu_completion(void) {
    if (!nvmtl_ws_is_windowserver()) return NO;
    const int policy = nvmtl_ws_wait_policy();
    // This mode always waits for actual GPU completion, even while the sampled trace gate changes. Marks add attribution;
    // they never decide whether WindowServer returns after scheduled or completed.
    if (policy != NVMTL_WS_WAIT_DEFAULT) return YES;
    return !nvmtl_ws_kernel_waits();
}
static const void *const nvmtl_ws_marks_key = &nvmtl_ws_marks_key;
static void nvmtl_ws_mark(uint32_t sid, BOOL pending) { (void)nvmtl_vk_surface_gpu_mark(sid, pending); }
// Marking WindowServer's surfaces newest in VRAM at commit is only safe when NVAccel's page-off waits for a pending
// surface (NVAccelSurfaceWait). Without that wait a CPU lock or a copied present pages the surface off while the GPU
// is still drawing it: blank window panes, a torn band, a Dock without its icons. Such an accelerator (a package that
// pairs this plugin with an older one) keeps the ordering it was built for: the surface is marked newest after the GPU
// has finished, and the pending marks are released when the whole command buffer has. Read once per process.
static BOOL nvmtl_ws_surface_wait(void) {
    static int on = -1;
    if (on < 0) {
        on = nvmtl_vk_accel_surface_wait() ? 1 : 0;
        nvlog("WindowServer surfaces: %s", on ? "marked newest in VRAM at commit (NVAccel's page-off waits for the GPU)"
                                              : "marked newest after the GPU finishes (NVAccel's page-off does not wait)");
    }
    return on == 1;
}
@class NVMTLWSWriterGroup, NVMTLWSWriterGroupMember, NVMTLDeferredPublication;
@interface NVMTLWSWriterGroupMember : NSObject {
@public __weak NVMTLCommandBuffer *owner; __weak NVMTLWSWriterGroup *group; uint32_t surfaceID, cookie;
    NSUInteger stateIndex; BOOL kernelJoined, readyRequested, readySuccess, readySent, surfaceReleased, finalPartRecorded;
}
@end
@implementation NVMTLWSWriterGroupMember @end
@interface NVMTLWSWriterGroup : NSObject {
@public nvmtl_writer_handoff_group evidence; uint32_t surfaceID, plane, cookie, route;
    uintptr_t backing; uint64_t request; NSUInteger kernelMembers, kernelReady, unjoinedHolds;
    BOOL aborted, closed, surfaceSettled, surfaceOutFailed, published, emitted, traceFlushed, legacyFallbackPending;
    NVMTLDeferredPublication *finalOutput; NSMutableArray *finalOutputs, *members;
    uint32_t finalSeed; uint64_t publishBegin, publishReturn;
}
@end
@implementation NVMTLWSWriterGroup @end
// What one WindowServer command buffer holds: surfaces and (when the traced group
// ABI is available) one producer epoch membership per eligible BGRA surface.
@interface NVMTLSurfaceHolds : NSObject { @public NSMutableSet *ids; NSSet *dirtied; BOOL early;
    NSMutableDictionary *writerGroups, *writerMembers;
} @end
@implementation NVMTLSurfaceHolds @end
// A texture whose part has landed while its surface is still held, published by the holder that releases it last.
// dirtied: the commit marked its VRAM newest, so publication is bookkeeping only (nvmtlSurfaceOutDirtied:).
@interface NVMTLDeferredPublication : NSObject { @public NVMTLTexture *texture; BOOL dirtied; __weak NVMTLCommandBuffer *owner;
    NSUInteger part; uint64_t submitSeq; uintptr_t queue, backing; uint32_t plane, route; BOOL finalPart;
    NVMTLWSWriterGroupMember *groupMember;
} @end
@implementation NVMTLDeferredPublication @end
// The kernel keeps one pending bit per surface, with no owner. WindowServer commits overlapping command buffers that
// write the same surface, so the holders are counted here and the kernel mark is released only when the last of them has
// finished with it; an older command buffer finishing first would otherwise release a surface the newer one still writes.
// With the early ordering nothing is published while its surface is still held. A dirtied texture's bookkeeping would
// call the surface current with another write in flight; a full publication (a private copy, or a texture whose commit
// mark was refused) locks the surface, and that lock's page-off would wait for a mark only this completion thread can
// release. Those textures wait in nvmtl_ws_deferred for the holder that releases the surface last.
// The lock is its own, never the command-buffer class lock, and nothing that can wait for the accelerator runs under it:
// a page-off waiting for a mark holds the accelerator lock, and the release it waits for must always get through.
static NSCountedSet *nvmtl_ws_pending_holds;
static NSMutableDictionary<NSNumber *, NSMutableArray<NVMTLDeferredPublication *> *> *nvmtl_ws_deferred;
static NSMutableDictionary<NSNumber *, NVMTLWSWriterGroup *> *nvmtl_ws_writer_groups;
static _Atomic uint64_t nvmtl_ws_next_writer_request;
static BOOL nvmtl_ws_group_resolve_locked(NVMTLWSWriterGroup *group);
static NSObject *nvmtl_ws_lock(void) {
    static NSObject *lock; static dispatch_once_t once;
    dispatch_once(&once, ^{ lock = [NSObject new]; });
    return lock;
}
static NVMTLTexture *nvmtl_ws_root_texture(NVMTLTexture *texture) {
    while (texture && texture->_parent) texture = texture->_parent;
    return texture;
}
static BOOL nvmtl_ws_surface_handoff_info(NVMTLCommandBuffer *cb, uint32_t sid,
        uint32_t *plane, uintptr_t *backing, uint32_t *route) {
    BOOL found = NO, direct = YES, same = YES;
    uint32_t foundPlane = 0, foundRoute = 0;
    uintptr_t foundBacking = 0;
    for (NVMTLSubmissionPart *part in cb->_parts) {
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        for (NVMTLTexture *texture in part->surfaces) {
            NVMTLTexture *root = nvmtl_ws_root_texture(texture);
            if (!root->_surf || IOSurfaceGetID(root->_surf) != sid) continue;
            uint32_t candidateSid = 0, candidatePlane = (uint32_t)root->_plane, candidateRoute = 0;
            uintptr_t candidateBacking = 0;
            const BOOL eligible = nvmtl_frame_trace_surface_handoff_identity(root, &candidateSid, &candidatePlane,
                                                                              &candidateBacking, &candidateRoute);
            if (!eligible || candidateSid != sid) direct = NO;
            if (!found) {
                found = YES; foundPlane = candidatePlane;
                foundBacking = eligible ? candidateBacking : 0;
                foundRoute = eligible ? candidateRoute : 0;
            } else if (foundPlane != candidatePlane || !eligible || candidateBacking != foundBacking ||
                       candidateRoute != foundRoute) same = NO;
        }
    }
    if (plane) *plane = foundPlane;
    if (backing) *backing = foundBacking;
    if (route) *route = foundRoute;
    return found && direct && same && foundBacking != 0;
}
static void nvmtl_ws_group_abort_locked(NVMTLWSWriterGroup *group) {
    if (!group) return;
    group->evidence.invalid = 1;
    if (group->aborted) return;
    group->aborted = YES;
    (void)nvmtl_vk_surface_gpu_group(group->surfaceID, NVRM_SS_PLANE_GPU_GROUP_ABORT, group->cookie, NO);
}
// Called with nvmtl_ws_lock held. Every accepted JOIN is paired with one READY
// at command-buffer completion, including members of an aborted epoch.
static NVMTLWSWriterGroupMember *nvmtl_ws_group_join_locked(NVMTLCommandBuffer *cb,
        NVMTLSurfaceHolds *holds, uint32_t sid, uint32_t plane, uintptr_t backing,
        uint32_t route, BOOL eligible) {
    if (!nvmtl_frame_trace_enabled() || !nvmtl_vk_surface_gpu_group_supported()) return nil;
    if (!nvmtl_ws_writer_groups) nvmtl_ws_writer_groups = [NSMutableDictionary new];
    NSNumber *key = @(sid);
    NVMTLWSWriterGroup *group = nvmtl_ws_writer_groups[key];
    uintptr_t queue = (uintptr_t)(__bridge void *)cb->_queue;
    const uintptr_t candidateBacking = eligible ? backing : 0;
    const uint32_t candidateRoute = eligible ? route : 0;
    if (group && group->kernelReady == group->kernelMembers && !group->unjoinedHolds) {
        // A drained but unpublished epoch cannot lend its cookie to a successor.
        nvmtl_ws_group_abort_locked(group);
        [nvmtl_ws_writer_groups removeObjectForKey:key];
        group = nil;
    }
    BOOL began = NO;
    if (!group) {
        if (!eligible) return nil;
        const uint32_t cookie = nvmtl_vk_surface_gpu_group(sid, NVRM_SS_PLANE_GPU_GROUP_BEGIN, 0, YES);
        if (!cookie || (cookie & 0x80000000u)) return nil;
        group = [NVMTLWSWriterGroup new];
        group->surfaceID = sid; group->plane = plane; group->cookie = cookie;
        group->backing = backing; group->route = route; group->members = [NSMutableArray new]; group->finalOutputs = [NSMutableArray new];
        group->request = atomic_fetch_add_explicit(&nvmtl_ws_next_writer_request, 1, memory_order_relaxed) + 1;
        if (!group->request) group->request = atomic_fetch_add_explicit(&nvmtl_ws_next_writer_request, 1, memory_order_relaxed) + 1;
        if (!nvmtl_writer_handoff_init(&group->evidence, sid, plane, cookie, queue, backing, route)) {
            (void)nvmtl_vk_surface_gpu_group(sid, NVRM_SS_PLANE_GPU_GROUP_ABORT, cookie, NO);
            (void)nvmtl_vk_surface_gpu_group(sid, NVRM_SS_PLANE_GPU_GROUP_READY, cookie, NO);
            return nil;
        }
        nvmtl_ws_writer_groups[key] = group;
        began = YES;
    } else if (group->closed || !eligible || group->plane != plane || group->backing != backing ||
               group->route != route || group->evidence.queue != queue) {
        nvmtl_ws_group_abort_locked(group);
    }
    const uint32_t joined = began ? group->cookie :
        nvmtl_vk_surface_gpu_group(sid, NVRM_SS_PLANE_GPU_GROUP_JOIN, group->cookie, YES);
    NVMTLWSWriterGroupMember *member = [NVMTLWSWriterGroupMember new];
    member->owner = cb; member->group = group; member->surfaceID = sid; member->cookie = group->cookie;
    member->stateIndex = NSUIntegerMax;
    if (!joined || (joined & 0x80000000u) || joined != group->cookie) {
        nvmtl_ws_group_abort_locked(group);
        (void)nvmtl_vk_surface_gpu_mark(sid, YES);
        group->legacyFallbackPending = YES;
        member->kernelJoined = NO;
        group->unjoinedHolds++;
    } else {
        member->kernelJoined = YES;
        const int index = nvmtl_writer_handoff_join(&group->evidence, (uintptr_t)(__bridge void *)cb,
            sid, plane, queue, candidateBacking, candidateRoute);
        if (index >= 0) member->stateIndex = (NSUInteger)index;
        else nvmtl_ws_group_abort_locked(group);
        group->kernelMembers++;
    }
    [group->members addObject:member];
    if (!holds->writerGroups) holds->writerGroups = [NSMutableDictionary new];
    if (!holds->writerMembers) holds->writerMembers = [NSMutableDictionary new];
    holds->writerGroups[key] = group; holds->writerMembers[key] = member;
    return member;
}
static void nvmtl_ws_defer(NVMTLCommandBuffer *owner, NSUInteger part, NVMTLTexture *t, BOOL dirtied,
        uint32_t sid, BOOL finalPart, NVMTLWSWriterGroupMember *member) {
    @synchronized (nvmtl_ws_lock()) {
        if (!nvmtl_ws_deferred) nvmtl_ws_deferred = [NSMutableDictionary new];
        NSMutableArray *waiting = nvmtl_ws_deferred[@(sid)];
        if (!waiting) nvmtl_ws_deferred[@(sid)] = waiting = [NSMutableArray new];
        // a texture written again keeps only its latest place in the order: published at its earlier place, a private
        // copy written between the two would be copied out after it and leave the older pixels current
        for (NSUInteger i = 0; i < waiting.count; i++) if (((NVMTLDeferredPublication *)waiting[i])->texture == t) { [waiting removeObjectAtIndex:i]; break; }
        NVMTLDeferredPublication *d = [NVMTLDeferredPublication new];
        d->texture = t; d->dirtied = dirtied; d->owner = owner; d->part = part;
        if (member) {
            NVMTLTexture *root = nvmtl_ws_root_texture(t);
            NVMTLSubmissionPart *submission = part < owner->_parts.count && [owner->_parts[part] isKindOfClass:[NVMTLSubmissionPart class]]
                ? owner->_parts[part] : nil;
            d->submitSeq = submission && submission->queueSubmitted ? submission->commands.fx_seq : 0;
            d->queue = (uintptr_t)(__bridge void *)owner->_queue; d->plane = (uint32_t)root->_plane;
            d->route = root->_vramOn && !root->_surfaceLinear.img ? 1u : 0u;
            d->backing = d->route ? (uintptr_t)root->_vramBuf.mem : 0;
            d->finalPart = finalPart; d->groupMember = member;
        }
        [waiting addObject:d];
    }
}
static void nvmtl_ws_group_drain_ready_locked(NVMTLWSWriterGroup *group) {
    if (!group || group->unjoinedHolds) return;
    for (NVMTLWSWriterGroupMember *member in group->members) {
        if (!member->kernelJoined || !member->readyRequested || member->readySent) continue;
        NVMTLCommandBuffer *owner = member->owner;
        if (!owner) nvmtl_ws_group_abort_locked(group);
        // One attempt per accepted member: an RPC error can be ambiguous about
        // whether the kernel consumed READY, so retrying could decrement a peer.
        member->readySent = YES;
        const uint32_t status = nvmtl_vk_surface_gpu_group(member->surfaceID,
            NVRM_SS_PLANE_GPU_GROUP_READY, member->cookie, NO);
        if (status == member->cookie) {
            if (owner && member->stateIndex != NSUIntegerMax &&
                !nvmtl_writer_handoff_ready(&group->evidence, (uintptr_t)(__bridge void *)owner, member->readySuccess))
                nvmtl_ws_group_abort_locked(group);
            group->kernelReady++;
        } else nvmtl_ws_group_abort_locked(group);
    }
}
static void nvmtl_ws_group_ready_locked(NVMTLWSWriterGroupMember *member, BOOL successful) {
    NVMTLWSWriterGroup *group = member ? member->group : nil;
    if (!member || !group || member->readySent) return;
    member->readyRequested = YES;
    member->readySuccess = successful && member->finalPartRecorded;
    if (!member->readySuccess) nvmtl_ws_group_abort_locked(group);
    if (!member->kernelJoined) { member->readySent = YES; return; }
    nvmtl_ws_group_drain_ready_locked(group);
}
// One holder lets go of a surface. The last one releases the kernel mark and moves the textures waiting for it to settled.
static void nvmtl_ws_release(NVMTLSurfaceHolds *holds, uint32_t sid, NSMutableArray *settled, BOOL successful) {
    NSNumber *n = @(sid);
    @synchronized (nvmtl_ws_lock()) {
        if (![holds->ids containsObject:n]) return;
        NVMTLWSWriterGroupMember *member = holds->writerMembers[n];
        if (member) nvmtl_ws_group_ready_locked(member, successful);
        [holds->ids removeObject:n];
        [nvmtl_ws_pending_holds removeObject:n];
        if (member && !member->surfaceReleased) {
            member->surfaceReleased = YES;
            if (!member->kernelJoined && member->group && member->group->unjoinedHolds)
                member->group->unjoinedHolds--;
            if (member->group) nvmtl_ws_group_drain_ready_locked(member->group);
        }
        if ([nvmtl_ws_pending_holds countForObject:n]) return;
        NVMTLWSWriterGroup *group = holds->writerGroups[n];
        if (group) {
            group->closed = YES;
            nvmtl_writer_handoff_close(&group->evidence);
            nvmtl_ws_group_drain_ready_locked(group);
            if (group->legacyFallbackPending && !group->unjoinedHolds) {
                nvmtl_ws_mark(sid, NO);
                group->legacyFallbackPending = NO;
            }
        } else nvmtl_ws_mark(sid, NO);
        NSArray *waiting = nvmtl_ws_deferred[n];
        if (waiting.count) { [settled addObjectsFromArray:waiting]; [nvmtl_ws_deferred removeObjectForKey:n]; }
        else if (group) {
            group->surfaceSettled = YES; group->surfaceOutFailed = YES;
            nvmtl_ws_group_abort_locked(group);
            (void)nvmtl_ws_group_resolve_locked(group);
        }
    }
}
// Publishes what was waiting, after the marks are released. Returns NO when one of cb's own textures could not be
// published (its command buffer fails, as before); another command buffer's has already completed, so that is logged.
static BOOL nvmtl_ws_trace_unambiguous_owner(NVMTLDeferredPublication *d, NSArray *settled) {
    NVMTLCommandBuffer *owner = d->owner;
    if (!owner || !d->texture->_surf) return NO;
    const uint64_t key = ((uint64_t)IOSurfaceGetID(d->texture->_surf) << 8) | (uint64_t)(d->texture->_plane & 0xff);
    for (NVMTLDeferredPublication *other in settled) {
        if (other == d || !other->texture->_surf) continue;
        const uint64_t otherKey = ((uint64_t)IOSurfaceGetID(other->texture->_surf) << 8) | (uint64_t)(other->texture->_plane & 0xff);
        if (otherKey != key) continue;
        if (!other->owner || other->owner != owner || other->part != d->part) return NO;
    }
    return YES;
}
static void nvmtl_ws_group_note_final_part(NVMTLWSWriterGroupMember *member, NVMTLCommandBuffer *cb,
        NSUInteger partIndex, NVMTLSubmissionPart *part) {
    if (!member || !member->kernelJoined || !member->group || !part) return;
    @synchronized (nvmtl_ws_lock()) {
        if (member->finalPartRecorded) return; // same surface and final part through another texture view
        if (!nvmtl_writer_handoff_final_part(&member->group->evidence, (uintptr_t)(__bridge void *)cb,
                (uint32_t)partIndex, part->commands.fx_seq, part->queueSubmitted, 1))
            nvmtl_ws_group_abort_locked(member->group);
        else member->finalPartRecorded = YES;
    }
}
static NVMTLWSWriterGroupMember *nvmtl_ws_group_member_at(NVMTLWSWriterGroup *group, NSUInteger stateIndex) {
    if (!group) return nil;
    for (NVMTLWSWriterGroupMember *member in group->members)
        if (member->kernelJoined && member->stateIndex == stateIndex) return member;
    return nil;
}
static BOOL nvmtl_ws_group_record_output_locked(NVMTLWSWriterGroup *group, NVMTLDeferredPublication *d) {
    if (!group || group->aborted || !d || !d->groupMember || d->groupMember->group != group || !d->finalPart) return NO;
    NVMTLCommandBuffer *owner = d->owner;
    if (!owner || !d->submitSeq || d->queue != group->evidence.queue || d->backing != group->backing ||
        d->plane != group->plane || d->route != group->route) { nvmtl_ws_group_abort_locked(group); return NO; }
    const BOOL finalInput = nvmtl_frame_trace_part_surface_input(owner, d->part, d->texture);
    if (!nvmtl_writer_handoff_output(&group->evidence, (uintptr_t)(__bridge void *)owner, (uint32_t)d->part,
            d->plane, d->queue, d->backing, 1, finalInput)) {
        nvmtl_ws_group_abort_locked(group);
        return NO;
    }
    if (!group->finalOutputs) group->finalOutputs = [NSMutableArray new];
    if (![group->finalOutputs containsObject:d]) [group->finalOutputs addObject:d];
    if (group->evidence.output_command_buffer == (uintptr_t)(__bridge void *)owner &&
        group->evidence.output_part == d->part && group->evidence.output_submit_seq == d->submitSeq)
        group->finalOutput = d;
    return YES;
}
static BOOL nvmtl_ws_group_try_publish_locked(NVMTLWSWriterGroup *group) {
    if (!group || group->published || group->aborted || !group->closed || !group->surfaceSettled ||
        group->surfaceOutFailed || group->kernelReady != group->kernelMembers || group->unjoinedHolds ||
        !group->finalOutput || !group->finalOutputs.count) return NO;
    NSNumber *key = @(group->surfaceID);
    if (nvmtl_ws_writer_groups[key] != group) { nvmtl_ws_group_abort_locked(group); return NO; }
    uint32_t selected = UINT32_MAX;
    if (!nvmtl_writer_handoff_qualify(&group->evidence, &selected)) {
        nvmtl_ws_group_abort_locked(group);
        return NO;
    }
    NVMTLWSWriterGroupMember *member = nvmtl_ws_group_member_at(group, selected);
    NVMTLCommandBuffer *owner = member ? member->owner : nil;
    NVMTLDeferredPublication *d = group->finalOutput;
    if (!owner || d->owner != owner || !nvmtl_frame_trace_part_surface_input(owner, d->part, d->texture)) {
        nvmtl_ws_group_abort_locked(group);
        return NO;
    }
    group->publishBegin = mach_absolute_time();
    const uint32_t published = nvmtl_vk_surface_gpu_group(group->surfaceID,
        NVRM_SS_PLANE_GPU_GROUP_PUBLISH, group->cookie, NO);
    group->publishReturn = mach_absolute_time();
    if (published != group->cookie) { nvmtl_ws_group_abort_locked(group); return NO; }
    group->finalSeed = d->texture->_surf ? IOSurfaceGetSeed(d->texture->_surf) : 0;
    group->published = YES;
    [nvmtl_ws_writer_groups removeObjectForKey:key];
    return YES;
}
static BOOL nvmtl_ws_group_resolve_locked(NVMTLWSWriterGroup *group) {
    if (!group || !group->closed || !group->surfaceSettled ||
        group->kernelReady != group->kernelMembers || group->unjoinedHolds) return NO;
    if (nvmtl_ws_group_try_publish_locked(group)) return YES;
    nvmtl_ws_group_abort_locked(group);
    NSNumber *key = @(group->surfaceID);
    if (nvmtl_ws_writer_groups[key] == group) [nvmtl_ws_writer_groups removeObjectForKey:key];
    if (!group->traceFlushed) { group->traceFlushed = YES; return YES; }
    return NO;
}
static void nvmtl_ws_group_emit(NVMTLWSWriterGroup *group) {
    if (!group || !group->finalOutputs.count || !nvmtl_frame_trace_enabled()) return;
    if (group->published && !group->emitted) {
        NVMTLDeferredPublication *d = group->finalOutput;
        NVMTLCommandBuffer *owner = d->owner;
        if (owner) nvmtl_frame_trace_writer_handoff(owner, d->part, group->surfaceID, group->plane,
            group->finalSeed, group->request, nvmtl_frame_trace_queue_id(owner), d->submitSeq,
            group->cookie, group->kernelMembers, group->publishBegin, group->publishReturn, group->route);
        for (NVMTLDeferredPublication *output in group->finalOutputs) {
            NVMTLCommandBuffer *outputOwner = output->owner;
            if (outputOwner) nvmtl_frame_trace_publish(outputOwner, output->part, @[output->texture]);
        }
        group->emitted = YES;
        return;
    }
    if (group->traceFlushed && !group->emitted) {
        for (NVMTLDeferredPublication *output in group->finalOutputs) {
            NVMTLCommandBuffer *owner = output->owner;
            if (owner) nvmtl_frame_trace_publish(owner, output->part, @[output->texture]);
        }
        group->emitted = YES;
    }
}
static BOOL nvmtl_ws_publish_settled(NSArray *settled, NVMTLCommandBuffer *cb) {
    BOOL ok = YES;
    NSMutableSet<NVMTLWSWriterGroup *> *groups = nil;
    for (NVMTLDeferredPublication *d in settled) {
        NVMTLTexture *r = d->texture->_parent ?: d->texture;
        const BOOL tryDirty = d->dirtied || (r->_vramOn && r->_surfaceLinear.img != NULL);
        NVMTLWSWriterGroup *group = d->groupMember ? d->groupMember->group : nil;
        if (group) { if (!groups) groups = [NSMutableSet new]; [groups addObject:group]; }
        BOOL confirmed = NO;
        const BOOL published = group
            ? [d->texture nvmtlSurfaceOutDirtied:d->dirtied confirmedVRAM:&confirmed]
            : tryDirty ? [d->texture nvmtlSurfaceOutDirtied:YES] : [d->texture nvmtlSurfaceOut];
        if (published) {
            // The last holder may be a different command buffer from the writer. Publish trace evidence under the
            // original writer and part, and only when that owner is still live and no competing owner names the same
            // surface version. If ownership has disappeared, the pixels still publish but attribution stays missing.
            BOOL delayedForHandoff = NO;
            if (group) {
                @synchronized (nvmtl_ws_lock()) {
                    if (!confirmed) nvmtl_ws_group_abort_locked(group);
                    else if (d->finalPart) delayedForHandoff = nvmtl_ws_group_record_output_locked(group, d);
                }
            }
            if (!delayedForHandoff && nvmtl_frame_trace_enabled() && nvmtl_ws_trace_unambiguous_owner(d, settled)) {
                NVMTLCommandBuffer *owner = d->owner;
                if (owner) nvmtl_frame_trace_publish(owner, d->part, @[d->texture]);
            }
            continue;
        }
        if (group) {
            @synchronized (nvmtl_ws_lock()) { group->surfaceOutFailed = YES; nvmtl_ws_group_abort_locked(group); }
        }
        if (cb && d->owner == cb) ok = NO;
        else nvlog("WindowServer surface %u: publication after its last write refused", (unsigned)IOSurfaceGetID(d->texture->_surf));
    }
    for (NVMTLWSWriterGroup *group in groups) {
        BOOL flush = NO;
        @synchronized (nvmtl_ws_lock()) {
            group->surfaceSettled = YES;
            flush = nvmtl_ws_group_resolve_locked(group);
        }
        if (flush) nvmtl_ws_group_emit(group);
    }
    return ok;
}
// Commit, OUTSIDE the command-buffer class lock and before the pending-write records are stamped: the surfaces this
// command buffer writes are marked pending in the kernel before commit returns, so WindowServer's swap that follows finds
// the marks; with the early ordering their shared VRAM is first marked newest.
// A normal IOSurfaceLock waits for GPU work still in flight on the surface (only kIOSurfaceLockAvoidSync skips that),
// and WindowServer relies on it: a window capture locks the surface it is still drawing (SkyLight's
// do_finish_and_clear_capture_state). The VRAM copy was marked newest only after the GPU finished, so a lock that came
// first found the system copy current and read zeros (black screenshots, blank Dock thumbnails, black lock screen).
// Marked here, the lock pages the surface off, and the page-off waits for the pending mark to clear.
// The VRAM mark takes the accelerator lock, which a page-off waiting for a pending surface holds until the completion
// thread releases that surface. So it runs outside the class lock (the completion thread takes that one between command
// buffers), and before this command buffer's own pending marks: with those in first, a page-off of a surface this
// command buffer writes would wait for it, and it cannot complete while its commit waits here. Either way only the
// kernel's 100 ms bound would end the wait, and the page-off would then copy unfinished pixels.
// The VRAM mark moves the IOSurface seed, so the pending-write records are stamped after it
// (nvmtl_surface_register_writes): a record stamped before the move matched nothing, every frame's read of the surface
// still in flight took the CPU path (page-off, wait, 8 MB upload) on the compositor's thread, and a 144 Hz desktop ran
// at 90 frames a second.
static void nvmtl_ws_mark_pending(NVMTLCommandBuffer *cb) {
    if (!nvmtl_ws_kernel_waits()) return;
    NSMutableSet *ids = nil;
    for (NVMTLSubmissionPart *part in cb->_parts) {
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        for (NVMTLTexture *t in part->surfaces) if (t->_surf) {
            if (!ids) ids = [NSMutableSet new];
            [ids addObject:@(IOSurfaceGetID(t->_surf))];
        }
    }
    if (!ids) return;
    NVMTLSurfaceHolds *holds = [NVMTLSurfaceHolds new];
    holds->ids = ids; holds->early = nvmtl_ws_surface_wait();
    const BOOL groupTrace = holds->early && nvmtl_frame_trace_enabled() && nvmtl_vk_surface_gpu_group_supported();
    if (holds->early) {
        // One kernel mark per surface plane per commit. A surface that several parts of this command buffer write, or
        // that several textures (views, planes' wrappers) share, was marked once for each of them, back to back with no
        // GPU or CPU work between: each mark is an ioctl that takes the accelerator lock, and WindowServer pays them on
        // every composite (#566). The first mark's answer stands for the rest of this loop.
        NSMutableSet *dirtied = [NSMutableSet new];
        NSMutableDictionary<NSNumber *, NSNumber *> *marked = [NSMutableDictionary new];
        for (NVMTLSubmissionPart *part in cb->_parts) {
            if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
            for (NVMTLTexture *t in part->surfaces) {
                if (!t->_surf || !t->_vramOn || t->_surfaceLinear.img) continue;
                const uint32_t sid = (uint32_t)IOSurfaceGetID(t->_surf), plane = (uint32_t)t->_plane;
                NSNumber *key = @(((uint64_t)sid << 32) | plane), *done = marked[key];
                if (!done) { done = @(nvmtl_vk_surface_dirty(sid, plane)); marked[key] = done; }
                if (!done.intValue) [dirtied addObject:t];
            }
        }
        holds->dirtied = dirtied;
    }
    @synchronized (nvmtl_ws_lock()) {
        if (!nvmtl_ws_pending_holds) nvmtl_ws_pending_holds = [NSCountedSet new];
        for (NSNumber *n in ids) {
            [nvmtl_ws_pending_holds addObject:n];
            if (nvmtl_frame_trace_enabled()) {
                const uint32_t sid = n.unsignedIntValue;
                uint32_t plane = 0, route = 0; uintptr_t backing = 0;
                const BOOL eligible = groupTrace && nvmtl_ws_surface_handoff_info(cb, sid, &plane, &backing, &route);
                NVMTLWSWriterGroupMember *member = groupTrace
                    ? nvmtl_ws_group_join_locked(cb, holds, sid, plane, backing, route, eligible) : nil;
                if (member) nvmtl_frame_trace_mark(cb, sid, 0);
                else nvmtl_frame_trace_mark(cb, sid, nvmtl_vk_surface_gpu_mark_trace(sid, YES));
            } else nvmtl_ws_mark(n.unsignedIntValue, YES);
        }
    }
    objc_setAssociatedObject(cb, nvmtl_ws_marks_key, holds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
// The GPU has finished part index of cb. Without the early ordering, returns every texture of the part for nvmtlSurfaceOut
// and keeps the marks until the end of the command buffer (nvmtl_ws_mark_ready), as before. With it, returns nothing:
// this command buffer's mark on a surface is released after the last of its parts that writes the surface, and settled
// receives what the releases freed, to be published after them (a CPU lock waiting in the page-off for a mark holds the
// surface's lock, which publication takes). Released earlier, the swap or a capture would read the surface with a later
// part's write still in flight.
static NSArray *nvmtl_ws_part_landed(NVMTLCommandBuffer *cb, NSUInteger index, NSMutableArray *settled) {
    NVMTLSubmissionPart *part = cb->_parts[index];
    NVMTLSurfaceHolds *holds = objc_getAssociatedObject(cb, nvmtl_ws_marks_key);
    NSMutableArray *publish = [NSMutableArray new];
    if (!holds || !holds->early) { for (NVMTLTexture *t in part->surfaces) [publish addObject:t]; return publish; }
    NSMutableArray *last = [NSMutableArray new];
    for (NVMTLTexture *t in part->surfaces) {
        if (!t->_surf) { [publish addObject:t]; continue; }
        const uint32_t sid = (uint32_t)IOSurfaceGetID(t->_surf);
        BOOL later = NO;
        for (NSUInteger i = index + 1; i < cb->_parts.count && !later; i++) {
            NVMTLSubmissionPart *next = cb->_parts[i];
            if (![next isKindOfClass:[NVMTLSubmissionPart class]]) continue;
            for (NVMTLTexture *other in next->surfaces) if (other->_surf && (uint32_t)IOSurfaceGetID(other->_surf) == sid) { later = YES; break; }
        }
        NVMTLWSWriterGroupMember *member = holds->writerMembers[@(sid)];
        // defer before the release below, so the release that turns out to be the last one publishes it
        nvmtl_ws_defer(cb, index, t, [holds->dirtied containsObject:t], sid, !later, member);
        if (!later) nvmtl_ws_group_note_final_part(member, cb, index, part);
        if (!later) [last addObject:@(sid)];
    }
    for (NSNumber *n in last) nvmtl_ws_release(holds, n.unsignedIntValue, settled, YES);
    return publish;
}
// The command buffer has finished (or failed): every hold it still has is released, and what was waiting is published.
static void nvmtl_ws_mark_ready(NVMTLCommandBuffer *cb) {
    NVMTLSurfaceHolds *holds = objc_getAssociatedObject(cb, nvmtl_ws_marks_key);
    if (!holds) return;
    NSArray *ids; @synchronized (nvmtl_ws_lock()) { ids = holds->ids.allObjects; }
    NSMutableArray *settled = [NSMutableArray new];
    for (NSNumber *n in ids) nvmtl_ws_release(holds, n.unsignedIntValue, settled, NO);
    objc_setAssociatedObject(cb, nvmtl_ws_marks_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    (void)nvmtl_ws_publish_settled(settled, nil);
}
static void nvmtl_surface_finish_writes(NVMTLCommandBuffer *cb) {
    nvmtl_ws_mark_ready(cb);
    @synchronized ([NVMTLCommandBuffer class]) {
        NSMutableDictionary *writes = [nvmtl_surface_writers objectForKey:cb->_queue];
        for (id key in [writes.allKeys copy]) {
            NVMTLPendingSurfaceWrite *write = writes[key];
            if (!write->buffer || write->buffer == cb) [writes removeObjectForKey:key];
        }
        if (!writes.count) [nvmtl_surface_writers removeObjectForKey:cb->_queue];
    }
}

@implementation NVMTLSubmissionPart
- (void)dealloc {
    if (inflight) {
        nvlog("commit: G-SUB BUG - a part submitted ahead reached dealloc unfinished; finishing it now");
        if (nvmtl_gsub_finish(self) != 0) {
            (void)CFBridgingRetain(resources); (void)CFBridgingRetain(surfaces); (void)CFBridgingRetain(scratch);
            memset(&commands, 0, sizeof commands);
            return;
        }
    }
    if (commands.cb) nvmtl_vk_cmd_abandon(&commands);
}
@end

static NSMutableArray<NVMTLCommandBuffer *> *nvmtl_pending_buffers;
static BOOL nvmtl_pumping;
static void nvmtl_pump_buffers(void);
static BOOL nvmtl_native_shared_event(id event) {
    return [event respondsToSelector:@selector(notifyListener:atValue:block:)] &&
        ![event isKindOfClass:[NVMTLSharedEvent class]];
}
static void nvmtl_request_wait_notification(NVMTLSubmissionPart *part) {
    if (part->waitNotificationRequested) return;
    static dispatch_once_t once;
    static MTLSharedEventListener *listener;
    dispatch_once(&once, ^{ listener = [MTLSharedEventListener new]; });
    part->waitNotificationRequested = YES;
    // A signal from Metal or another process does not wake the NVMTL worker directly.
    [(id<MTLSharedEvent>)part->waitEvent notifyListener:listener atValue:part->value
        block:^(__unused id<MTLSharedEvent> event, __unused uint64_t value) {
            nvmtl_pump_buffers();
        }];
}
static BOOL nvmtl_async_commit_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_ASYNC_COMMIT"); on = !(e && e[0] == '0');
        nvlog("commit: %s (NVMTL_ASYNC_COMMIT=%s)", on ? "ASYNC (default) - execution worker, submit ahead, queue capacity enforced" : "synchronous (NVMTL_ASYNC_COMMIT=0)", e ? e : "unset"); }
    return on;
}
static _Atomic unsigned long long gSkipEmpty;
static int nvmtl_skip_empty_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SKIP_EMPTY"); on = !(e && e[0] == '0');
        nvlog("commit: empty submission parts %s (NVMTL_SKIP_EMPTY=%s)", on ? "are NOT submitted" : "are submitted as before b78", e ? e : "unset"); }
    return on;
}

// MTLResourceSPI's isComplete (Apple's OpenGL asks it before it changes a texture from the CPU) answers for command
// buffers that were committed: a use only encoded does not make a resource busy, and a command buffer that is never
// committed never holds it. A commit raises the count of every buffer and texture its last part holds - each earlier
// part's resources are put back into the recording (nvmtlSealPartWithSignal restart), so the last part names them all -
// on the texture that owns the storage, and on the buffer under a texture made over one, which the GPU reads too.
static void nvmtl_gpu_uses_adjust(NSSet *resources, int delta) {
    for (id o in (NVMTLResSet *)resources) {
        NVMTLBuffer *b = nil;
        if ([o isKindOfClass:[NVMTLTexture class]]) {
            NVMTLTexture *t = o, *own = t->_parent ?: t;
            __atomic_add_fetch(&own->_gpuRefs, delta, __ATOMIC_ACQ_REL);
            b = own->_backBuf ?: t->_backBuf;
        } else if ([o isKindOfClass:[NVMTLBuffer class]]) b = o;
        if (b) __atomic_add_fetch(&b->_gpuRefs, delta, __ATOMIC_ACQ_REL);
    }
}
static void nvmtl_gpu_uses_raise(NVMTLCommandBuffer *cb, NVMTLSubmissionPart *last) {
    if (![last isKindOfClass:[NVMTLSubmissionPart class]] || !last->resources.count) return;
    cb->_gpuUses = last->resources;
    nvmtl_gpu_uses_adjust(cb->_gpuUses, 1);
}
// at completion, after the status says so: a waitUntilComplete that returns finds the command buffer completed
static void nvmtl_gpu_uses_lower(NVMTLCommandBuffer *cb) {
    NSSet *uses = cb->_gpuUses; cb->_gpuUses = nil;
    if (cb->_gpuUsesUncertain && uses) {
        // A timed-out fence may still have a writer. Match the existing in-flight quarantine: keep its resources
        // busy and alive rather than allowing a GL CPU update to overwrite memory the GPU could still touch.
        static NSMutableArray *quarantined;
        @synchronized ([NVMTLCommandBuffer class]) {
            if (!quarantined) quarantined = [NSMutableArray new];
            [quarantined addObject:uses];
        }
        return;
    }
    nvmtl_gpu_uses_adjust(uses, -1);
}

static NSError *nvmtl_device_removed_error(void)
{
    return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorDeviceRemoved
        userInfo:@{NSLocalizedDescriptionKey: @"The GPU stopped accepting work."}];
}

@implementation NVMTLCommandBuffer (EventSubmission)
- (void)nvmtlReserveQueue {
    if (_reservation) return;
    NVMTLQueueReservation *r = [NVMTLQueueReservation new]; r->buffer = self;
    _reservation = r;
    if (!_queue->_reservations) _queue->_reservations = [NSMutableArray new];
    [_queue->_reservations addObject:r];
}
- (void)nvmtlReleaseReservation {
    if (_reservation) [_queue->_reservations removeObjectIdenticalTo:_reservation];
    _reservation = nil;
}
- (void)nvmtlSealPartWithSignal:(id)event value:(uint64_t)value restart:(BOOL)restart {
    nvmtl_flush_surfin_batch(self);
    if (!_parts) _parts = [NSMutableArray new];
    nvmtl_g79_flush(self);
    NVMTLSubmissionPart *part = [NVMTLSubmissionPart new];
    part->commands = _c;
    memset(&_c, 0, sizeof(_c));
    __atomic_fetch_add(&_sealGen, 1u, __ATOMIC_RELEASE);
    part->resources = [(NVMTLResSet *)_resources nvmtlTakeAll]; part->surfaces = [_surfDirty copy];
    part->scratch = [_scratch copy]; part->signalEvent = event; part->value = value;
    part->encoders = _nEnc - _nEncSealed; _nEncSealed = _nEnc;
    nvmtl_vk_get_host_copy_bindings(&part->commands, part->encoders, &part->copyBindings);
    if (_g79Sig.count) { part->signals = [_g79Sig copy]; [_g79Sig removeAllObjects]; }
    [_parts addObject:part];
    [_surfDirty removeAllObjects]; [_scratch removeAllObjects];
    // The repeated-setBytes cache points at ring chunks without owning them; the part now owns those chunks and frees
    // them when it completes, which can happen while this command buffer is still being encoded. A cache entry that
    // outlived its chunk was bound and retained again by the next identical setBytes, and the compute encoder's binding
    // table later released a freed object (mediaanalysisd under MPS convolution, endEncoding / .cxx_destruct).
    memset(_g79BRing, 0, sizeof _g79BRing); memset(_g79BLen, 0, sizeof _g79BLen);
    // Recording goes on after this seal, and the encoders' binding tables still name these resources by raw Vulkan
    // handle: a later dispatch snapshots them again without rebinding. The command buffer keeps holding them until it
    // completes, as Metal's do. WAS: only the part held them, so a texture the app had released died when that part
    // completed and the next dispatch wrote its destroyed image view (NVK abort in get_sampled_image_view_desc under
    // nvk_UpdateDescriptorSets: mediaanalysisd, Safari, wallpapers).
    if (restart) for (id o in (NVMTLResSet *)part->resources) [(NVMTLResSet *)_resources addObject:o];
    if (restart && nvmtl_vk_cmd_begin(&_queue->_q, &_c)) {
        _recordingUnavailable = YES;
        _cbError = nvmtl_vk_device_removed() ? nvmtl_device_removed_error() :
            [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorOutOfMemory
                userInfo:@{NSLocalizedDescriptionKey:@"Could not allocate recording after event boundary"}];
    }
    // An encoder spanning the split is absent from the next part's count.
    if (restart && _nEnc != _nEnd) _c.host_copy_untracked = 1;
}
- (void)nvmtlRecordWait:(id)event value:(uint64_t)value {
    if (!event || _committed || _recordingUnavailable) return;
    if (nvmtl_g79_on(NVMTL_G79_EV)) {
        BOOL self_ = NO;
        for (NSArray *p in _g79Promised) if (p[0] == event && [p[1] unsignedLongLongValue] >= value) { self_ = YES; break; }
        BOOL held = !self_ && [event respondsToSelector:@selector(signaledValue)]
            && ((uint64_t(*)(id,SEL))objc_msgSend)(event, @selector(signaledValue)) >= value;
        if (self_ || held) {
            if (_g79C2C && nvmtl_g79_on(NVMTL_G79_WFOLD)) { _g79Owed = YES; nvmtl_g79_count(G79C_WAITFOLD); }
            else if (_c.cb) { nvmtl_vk_cmd_barrier(&_c); _g79Owed = NO; _g79C2C = NO; }
            nvmtl_g79_count(self_ ? G79C_WAITSELF : G79C_WAITHELD);
            return;
        }
        nvmtl_g79_count(G79C_WAITSPLIT);
    }
    [self nvmtlSealPartWithSignal:nil value:0 restart:YES];
    NVMTLSubmissionPart *part = [NVMTLSubmissionPart new];
    part->waitEvent = event; part->value = value; [_parts addObject:part];
}
- (void)nvmtlRecordSignal:(id)event value:(uint64_t)value {
    if (!event || _committed || _recordingUnavailable) return;
    // Publish signals at their own boundary when another GPU can observe the event.
    if (nvmtl_g79_on(NVMTL_G79_EV) && !nvmtl_native_shared_event(event)) {
        if (!_g79Sig) _g79Sig = [NSMutableArray new];
        if (!_g79Promised) _g79Promised = [NSMutableArray new];
        [_g79Sig addObject:@[event, @(value)]]; [_g79Promised addObject:@[event, @(value)]];
        nvmtl_g79_count(G79C_SIGRIDE);
        return;
    }
    [self nvmtlSealPartWithSignal:event value:value restart:YES];
}
static BOOL nvmtl_surface_schedule_after_publish(NVMTLCommandBuffer *cb) {
    // A scheduled callback hands an IOSurface to another process, whose queue
    // cannot wait on our Vulkan fence. Shared VRAM alone is not a fence: only
    // WindowServer currently has kernel pending-write marks, and even there a
    // refused early dirty mark leaves the old CPU copy visible. Keep scheduling
    // asynchronous only for surfaces actually covered by that kernel protocol.
    // Private images and unprotected shared images publish before the handoff.
    // Drawable presentation already runs after completion on its serial queue.
    NVMTLSurfaceHolds *holds = objc_getAssociatedObject(cb, nvmtl_ws_marks_key);
    NVMTLTexture *drawable = cb->_present ? (cb->_present->_parent ?: cb->_present) : nil;
    static int policy = -1;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *e = getenv("NVMTL_SCHEDULE_AFTER_SURFACE_WRITES");
        policy = e && e[0] >= '0' && e[0] <= '3' && !e[1] ? e[0] - '0' : -1;
    });
    for (NVMTLSubmissionPart *part in cb->_parts) for (NVMTLTexture *s in part->surfaces) {
        NVMTLTexture *r = s->_parent ?: s;
        if (!r->_surf || r == drawable) continue;
        // Retain explicit diagnostic overrides; the normal policy follows the
        // actual protection of each surface, rather than a global completion wait.
        if (policy >= 0) {
            if (policy == 1 || (policy >= 2 && !r->_vramOn &&
                (policy == 2 || IOSurfaceGetPlaneCount(r->_surf) > 1))) return YES;
            continue;
        }
        if (!r->_vramOn || !holds || !holds->early ||
            ![holds->ids containsObject:@(IOSurfaceGetID(r->_surf))] ||
            ![holds->dirtied containsObject:s]) return YES;
    }
    return NO;
}
- (void)nvmtlDispatchHandlers:(NSArray *)handlers scheduled:(BOOL)scheduled {
    if (!handlers.count) return;
    dispatch_queue_t order;
    dispatch_queue_t target;
    // the class, not the queue: apps may hold @synchronized(queue) while they wait for this command buffer
    @synchronized ([NVMTLCommandQueue class]) {
        if (!_queue->_callbackOrderQueue)
            _queue->_callbackOrderQueue = dispatch_queue_create("com.nvmtl.command-callbacks", DISPATCH_QUEUE_SERIAL);
        order = _queue->_callbackOrderQueue;
        target = _queue->_completionQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    }
    for (NSUInteger i = 0; i < handlers.count; ++i) {
        dispatch_group_enter(_callbackGroup);
        if (scheduled) dispatch_group_enter(_scheduledGroup);
    }
    dispatch_async(order, ^{
        dispatch_sync(target, ^{
            for (MTLCommandBufferHandler handler in handlers) {
                handler(self);
                if (scheduled) dispatch_group_leave(self->_scheduledGroup);
                dispatch_group_leave(self->_callbackGroup);
            }
        });
    });
}
- (void)nvmtlMarkScheduled {
    if (_scheduleAfterPublish) return;
    [_completionCondition lock];
    if (!_wasScheduled) {
        _wasScheduled = YES; _cbstatus = MTLCommandBufferStatusScheduled;
        NSArray *handlers = [_scheduledHandlers copy]; [_scheduledHandlers removeAllObjects];
        [self nvmtlDispatchHandlers:handlers scheduled:YES];
        [_completionCondition broadcast];
    }
    [_completionCondition unlock];
}
- (void)nvmtlCollectDeviceTiming:(nvk_cmdbuf *)commands {
    if (!commands->timing.valid) { _gpuTimingInvalid = YES; return; }
    if (!_gpuTimingSeen) { _gpuTiming = commands->timing; _gpuTimingSeen = YES; }
    else {
        _gpuTiming.end_tick = commands->timing.end_tick;
        _gpuTiming.host_after_ns = commands->timing.host_after_ns;
    }
}
- (void)nvmtlFinishExecution:(NSError *)error {
    // The ahead pass can run on another thread (nvmtl_ahead_kick). Close the parts to it first, so it cannot submit a
    // part this loop has already passed: that part's fence and its in-flight slot would never come back.
    @synchronized ([NVMTLCommandBuffer class]) { _partsRetiring = YES; }
    if (_scheduleAfterPublish) {
        _scheduleAfterPublish = NO;
        if (!error) [self nvmtlMarkScheduled];
    }
    for (NSUInteger i = _nextPart; i < _parts.count; i++) {
        NVMTLSubmissionPart *p = _parts[i];
        if (![p isKindOfClass:[NVMTLSubmissionPart class]] || !p->inflight) continue;
        int result = nvmtl_gsub_finish(p);
        if (!result) [self nvmtlCollectDeviceTiming:&p->commands];
        else _gpuTimingInvalid = YES;
        if (result == -2) {
            _gpuUsesUncertain = YES;
            if (!nvmtl_quarantined_parts) nvmtl_quarantined_parts = [NSMutableArray new];
            [nvmtl_quarantined_parts addObject:p];
        }
    }
    nvmtl_vk_image_upload_reap();
    if (!error && _presentations.count) {
        // Present on a serial queue of its own, in order, not on the execution queue: -[CAMetalDrawable present] takes the
        // layer's lock, which -[CAMetalLayer nextDrawable] holds on the app's thread, and a hook inside nextDrawable (the
        // Metal HUD creating its font texture) waits for a command buffer queued behind this one. WAS: inline here, a
        // deadlock (No Man's Sky with MetalForceHudEnabled: white window, main thread in waitUntilCompleted, the execution
        // queue in present). NVMTL_PRESENT_INLINE=1: the old inline presents.
        if (_present) nvmtl_present_dump(_present->_parent ?: _present);   // the finished drawable, before it is handed over
        static dispatch_queue_t presentQ; static int inl = -1; static dispatch_once_t once;
        dispatch_once(&once, ^{
            const char *e = getenv("NVMTL_PRESENT_INLINE"); inl = e && *e && *e != '0';
            presentQ = dispatch_queue_create("nvmtl.present", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        });
        if (inl) { for (dispatch_block_t action in _presentations) action(); }
        else { NSArray *actions = [_presentations copy]; dispatch_async(presentQ, ^{ for (dispatch_block_t action in actions) action(); }); }
    }
    [_presentations removeAllObjects]; _present = nil;
    double deviceStart = 0, deviceEnd = 0;
    if (!error && _gpuTimingSeen && !_gpuTimingInvalid)
        (void)nvmtl_vk_interval_seconds(&_gpuTiming, &deviceStart, &deviceEnd);
    nvmtl_surface_finish_writes(self);
    [_completionCondition lock];
    _gpuStart = deviceStart; _gpuEnd = deviceEnd;
    _legacyKernelEnd = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
    _cbError = error; _cbstatus = error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
    _executionDone = YES;
    [_completionCondition unlock];
    @synchronized ([NVMTLCommandBuffer class]) {
        nvmtl_gpu_uses_lower(self);
        [_parts removeAllObjects];
    }
    // A finished command buffer lets go of everything only its GPU work needed: the setBytes ring and the scratch
    // buffers it filled, and any resources still listed on it. Apple's command buffers do the same. An app's
    // autorelease pool can keep thousands of finished command buffers alive during a long loop (Geekbench 7 does),
    // and holding these until the command buffer itself died filled VRAM until allocations were refused.
    [_scratch removeAllObjects]; _e78Ring = nil; _e78RingOff = 0; memset(_g79BRing, 0, sizeof _g79BRing);
    __atomic_fetch_add(&_sealGen, 1u, __ATOMIC_RELEASE);
    [(NVMTLResSet *)_resources removeAllObjects]; [_stTwins removeAllObjects];
    // Applications may retain completed command buffers. Pending overwrite
    // bookkeeping must not keep their IOSurfaces and VRAM alive indefinitely.
    [_surfOverwrites removeAllObjects]; _surfOverwrites = nil;
    [_surfInPending removeAllObjects]; _surfInPending = nil;
    if (!error) nvmtl_res2_cb_done(self);
    [self nvmtlReleaseCapacity];
}
- (void)nvmtlFinishCallbacks {
    if (nvmtl_cbt_on() && _cbtSeq)
        // C seq create commit firstSubmit gpuStart gpuEnd fenceSeen done nDispatch firstKernel (ns, CLOCK_UPTIME_RAW)
        nvmtl_cbt_line("C %llu %llu %llu %llu %llu %llu %llu %llu %u %s\n", (unsigned long long)_cbtSeq,
            (unsigned long long)_cbtCreate, (unsigned long long)_cbtCommit, (unsigned long long)(_legacyKernelStart * 1e9),
            (unsigned long long)(_gpuStart * 1e9), (unsigned long long)(_gpuEnd * 1e9),
            (unsigned long long)(_gpuTimingSeen ? _gpuTiming.host_after_ns : 0), (unsigned long long)nvmtl_cbt_now(),
            _cbtND, _cbtK[0] ? _cbtK : "-");
    [_completionCondition lock];
    NSArray *handlers = [_handlers copy]; [_handlers removeAllObjects];
    [self nvmtlDispatchHandlers:handlers scheduled:NO];
    _completionReady = YES;
    [_completionCondition broadcast]; [_completionCondition unlock];
}
static unsigned nvmtl_gsub_cap(void) {
    static int cap = -1;
    if (cap < 0) { const char *e = getenv("NVMTL_GSUB_INFLIGHT"); int v = e ? atoi(e) : 16;
        cap = v < 1 ? 1 : v > 32 ? 32 : v;
        nvlog("commit: G-SUB submit-ahead %s, at most %d parts in flight (NVMTL_GSUB_INFLIGHT=%s)",
              nvmtl_async_commit_on() && nvmtl_g79_on(NVMTL_G79_SUB) ? "ON" : "off", cap, e ? e : "unset"); }
    return (unsigned)cap;
}
static BOOL nvmtl_gsub_ahead_on(void) { return nvmtl_async_commit_on() && nvmtl_g79_on(NVMTL_G79_SUB) && nvmtl_gsub_cap(); }
static NSMapTable *nvmtl_evfold_submitted;
static _Atomic unsigned long long gEvFold, gEvFoldEmpty;
static BOOL nvmtl_evfold_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_EVFOLD"); on = !(e && e[0] == '0');
        nvlog("commit: sub1 EVFOLD %s - an event wait whose signal is already in the channel %s (NVMTL_EVFOLD=%s)",
              on ? "ON" : "off", on ? "is ordered by the channel, no CPU hold" : "is held until the CPU reads the signal", e ? e : "unset"); }
    return on;
}
static uint64_t nvmtl_evfold_promised(id event) {
    return event ? [[nvmtl_evfold_submitted objectForKey:event] unsignedLongLongValue] : 0;
}
static void nvmtl_evfold_promise(id event, uint64_t value) {
    if (!event || !nvmtl_evfold_on()) return;
    if (!nvmtl_evfold_submitted) nvmtl_evfold_submitted = [NSMapTable weakToStrongObjectsMapTable];
    if (value > nvmtl_evfold_promised(event)) [nvmtl_evfold_submitted setObject:@(value) forKey:event];
}
static void nvmtl_evfold_promise_part(NVMTLSubmissionPart *part) {
    if (part->signalEvent) nvmtl_evfold_promise(part->signalEvent, part->value);
    for (NSArray *s in part->signals) nvmtl_evfold_promise(s[0], [s[1] unsignedLongLongValue]);
}
static void nvmtl_evfold_census(_Atomic unsigned long long *c, const char *what) {
    const unsigned long long k = atomic_fetch_add(c, 1) + 1;
    if (!(k & (k - 1))) nvlog("commit: sub1 EVFOLD %llu %s", k, what);
}
static void nvmtl_gsub_census(void) {
    const unsigned long long k = atomic_load(&gsub_ahead);
    if (k & (k - 1)) return;
    uint64_t s[9]; nvmtl_vk_gsub_nvk_stats(s, 9);
    nvlog("commit: G-SUB %llu parts submitted ahead, peak %llu in flight | NVK %s submits %llu acquires %llu cpuwaits %llu slotwaits %llu fifowaits %llu deferred %llu reaped %llu waits %llu",
          k, (unsigned long long)atomic_load(&gsub_peak), s[0] == ~0ull ? "G-SUB ABSENT" : s[0] ? "async" : "SYNC (NVRM_ASYNC=0)",
          (unsigned long long)s[1], (unsigned long long)s[2], (unsigned long long)s[3], (unsigned long long)s[4],
          (unsigned long long)s[5], (unsigned long long)s[6], (unsigned long long)s[7], (unsigned long long)s[8]);
}
// A texture over a copy-backed buffer must refresh the same bytes as a direct
// buffer binding. Keep direct managed-buffer writeback and copy each backing once.
static NSArray<NVMTLBuffer *> *nvmtl_submission_copies(NSSet *resources, BOOL writtenOnly) {
    NSMutableSet<NVMTLBuffer *> *copies = nil;
    for (id resource in resources) {
        if ([resource isKindOfClass:[NVMTLHeapPin class]]) {   // a used heap: its members with a host copy
            NVMTLHeapPin *pin = resource;
            NSArray *nested = nvmtl_submission_copies([NSSet setWithArray:[pin allCopyCandidates]], writtenOnly);
            if (nested.count) { if (!copies) copies = [NSMutableSet new]; [copies addObjectsFromArray:nested]; }
            continue;
        }
        NVMTLBuffer *buffer = nil;
        if ([resource isKindOfClass:[NVMTLBuffer class]]) buffer = resource;
        else if ([resource isKindOfClass:[NVMTLTexture class]]) {
            NVMTLTexture *texture = resource;
            if (writtenOnly && texture->_usage != MTLTextureUsageUnknown &&
                !(texture->_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))) continue;
            buffer = texture->_backBuf ?: (texture->_parent ? texture->_parent->_backBuf : nil);
        }
        if (!buffer || (!buffer->_hostPtr && !buffer->_shadow.map)) continue;
        if (!copies) copies = [NSMutableSet new];
        [copies addObject:buffer];
    }
    return copies.allObjects;
}
static uint32_t nvmtl_submission_readonly_slots(NVMTLSubmissionPart *part) {
    if (!part->copyBindings.count) return 0;
    uint32_t readonly = 0;
    BOOL seen = NO;
    for (id resource in part->resources) {
        if (![resource isKindOfClass:[NVMTLComputePipelineState class]]) continue;
        uint32_t slots = ((NVMTLComputePipelineState *)resource)->_p.compute_readonly_slots;
        if (!slots) return 0;
        readonly = seen ? (readonly & slots) : slots;
        seen = YES;
        if (!readonly) return 0;
    }
    return readonly;
}
static BOOL nvmtl_submission_needs_copyback(const nvmtl_host_copy_bindings *access, NVMTLBuffer *buffer,
                                            uint32_t readonly) {
    if (!readonly || !nvmtl_shared_tracked_copy(buffer) || __atomic_load_n(&buffer->_texSeen, __ATOMIC_ACQUIRE)) return YES;
    for (unsigned i = 0; i < access->count; i++)
        if (access->buffers[i] == buffer->_b.buf) return (access->slots[i] & ~readonly) != 0;
    return YES;
}
static void nvmtl_prepare_submission_copies(NVMTLSubmissionPart *part) {
    if (part->copyInputsPrepared) return;
    // A sealed part's membership and its buffers' backing modes do not change.
    // The ahead pass can retry a held part many times: discover its upload
    // backings once, but refresh their bytes only when it actually submits.
    part->copyInputs = nvmtl_submission_copies(part->resources, NO);
    for (NVMTLBuffer *buffer in part->copyInputs) {
        if (buffer->_hostPtr) { part->hasHostCopies = YES; break; }
    }
    part->copyInputsPrepared = YES;
}
- (BOOL)nvmtlSubmitAhead {
    // a commit still putting its kernel marks in (nvmtlSubmitWithEvents) must not reach the GPU before them
    if (_executionDone || _partsRetiring || _cbError || !_committed || _commitMarking) return NO;
    if (_nextSubmit < _nextPart) _nextSubmit = _nextPart;
    while (_nextSubmit < _parts.count) {
        if (atomic_load(&gsub_inflight) >= nvmtl_gsub_cap()) return NO;
        const NSUInteger submitPartIndex = _nextSubmit;
        NVMTLSubmissionPart *part = _parts[submitPartIndex];
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) return NO;
        if (part->claimed) return NO;
        if (part->waitEvent) {
            if (nvmtl_native_shared_event(part->waitEvent) || !nvmtl_evfold_on() ||
                nvmtl_evfold_promised(part->waitEvent) < part->value) return NO;
            part->waitFolded = YES; _nextSubmit++; nvmtl_evfold_census(&gEvFold, "event waits ordered by the channel (no CPU hold)");
            continue;
        }
        if (!part->commands.cb) return NO;
        if (!part->encoders && !part->resources.count && !part->surfaces.count && !part->scratch.count && nvmtl_skip_empty_on()) {
            if (!nvmtl_evfold_on() || (_nextSubmit + 1 >= _parts.count && (part->signalEvent || part->signals.count))) return NO;
            [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
            nvmtl_vk_cmd_abandon(&part->commands);
            part->aheadEmpty = YES; _nextSubmit++;
            nvmtl_evfold_promise_part(part);
            nvmtl_evfold_census(&gEvFoldEmpty, "empty split parts retired by the ahead pass");
            continue;
        }
        nvmtl_prepare_submission_copies(part);
        {
            static int hold = -1;
            if (hold < 0) { const char *e = getenv("NVMTL_GSUB_HOSTPTR_LIFT"); hold = (e && *e && *e != '0') ? 0 : 1; }
            if (hold && part->hasHostCopies) return NO;
        }
        nvmtl_inflight *f = nvmtl_vk_inflight_new();
        if (!f) return NO;
        nvmtl_buffers_sync_in(part->copyInputs);
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        const int r = nvmtl_compositor_wait_trace_enabled()
            ? nvmtl_vk_submit_begin_observed_at(&part->commands, f, __func__,
                                               nvmtl_global_trace_id(self), submitPartIndex)
            : nvmtl_vk_submit_begin(&part->commands, f);
        _nextSubmit++;
        if (r) {
            nvmtl_vk_inflight_free(f);
            part->aheadFailed = r;
            return NO;
        }
        part->inflight = f;
        part->queueSubmitted = YES;
        nvmtl_frame_trace_submit(self, submitPartIndex, part->commands.fx_seq);
        [self nvmtlMarkScheduled]; // vkQueueSubmit accepted the work
        nvmtl_evfold_promise_part(part);
        const unsigned long long n = atomic_fetch_add(&gsub_inflight, 1) + 1;
        if (n > atomic_load(&gsub_peak)) atomic_store(&gsub_peak, n);
        atomic_fetch_add(&gsub_ahead, 1);
        nvmtl_gsub_census();
    }
    return YES;
}
static void nvmtl_ahead_kick(void);
static void nvmtl_gsub_ahead_pass1(void);
static void nvmtl_gsub_ahead_pass(void) {
    for (int round = 0; round < 64; round++) {
        const unsigned long long before = atomic_load(&gEvFold);
        nvmtl_gsub_ahead_pass1();
        if (atomic_load(&gEvFold) == before) break;
    }
}
static void nvmtl_gsub_ahead_pass1(void) {
    NSMutableSet *queues = [NSMutableSet new];
    for (NVMTLCommandBuffer *cb in nvmtl_pending_buffers) {
        id q = cb->_queue;
        if (!q || [queues containsObject:q]) continue;
        [queues addObject:q];
        for (NVMTLQueueReservation *r in [cb->_queue->_reservations copy]) {
            NVMTLCommandBuffer *b = r->buffer;
            if (!b) continue;
            if (![b nvmtlSubmitAhead]) break;
        }
    }
}
- (BOOL)nvmtlAdvancePart {
    if (_executionDone) return NO;
    if (_cbError) { [self nvmtlFinishExecution:_cbError]; return YES; }
    if (_nextPart >= _parts.count) { [self nvmtlFinishExecution:nil]; return YES; }
    NVMTLSubmissionPart *part = _parts[_nextPart];
    BOOL ahead;   // claimed under the class lock: the commit-time pass stops at a claimed part
    @synchronized ([NVMTLCommandBuffer class]) { ahead = part->inflight || part->aheadFailed; part->claimed = YES; }
    if (part->waitEvent && !ahead && !part->waitFolded) {
        if (![part->waitEvent respondsToSelector:@selector(signaledValue)]) {
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot wait on an event from another backend"}]];
            return YES;
        }
        uint64_t have = ((uint64_t(*)(id,SEL))objc_msgSend)(part->waitEvent,@selector(signaledValue));
        if (have < part->value) {
            if (nvmtl_native_shared_event(part->waitEvent)) nvmtl_request_wait_notification(part);
            else if (![part->waitEvent isKindOfClass:[NVMTLEvent class]] &&
                ![part->waitEvent isKindOfClass:[NVMTLSharedEvent class]]) {
                [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                    userInfo:@{NSLocalizedDescriptionKey:@"An external wait requires a shared event"}]];
                return YES;
            }
            @synchronized ([NVMTLCommandBuffer class]) { part->claimed = NO; }
            return NO;
        }
    }
    if (!ahead && part->commands.cb && !part->encoders && !part->resources.count && !part->surfaces.count && !part->scratch.count && nvmtl_skip_empty_on()) {
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        nvmtl_vk_cmd_abandon(&part->commands);
        [self nvmtlMarkScheduled];
        const unsigned long long k = atomic_fetch_add(&gSkipEmpty, 1);
        if (!k || ((k + 1) & 0xFFF) == 0) nvlog("commit: %llu empty submission parts NOT submitted (no encoder, no resources) - each WAS a full submit + wait", k + 1);
    }
    if (part->commands.cb || ahead) {
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        int result;
        if (part->inflight) result = nvmtl_gsub_finish(part);
        else if (part->aheadFailed) result = part->aheadFailed;
        else {
            nvmtl_prepare_submission_copies(part);
            nvmtl_buffers_sync_in(part->copyInputs);
            nvmtl_inflight *f = nvmtl_vk_inflight_new();
            result = -1;
            if (f) {
                result = nvmtl_compositor_wait_trace_enabled()
                    ? nvmtl_vk_submit_begin_observed_at(&part->commands, f, __func__,
                                                       nvmtl_global_trace_id(self), _nextPart)
                    : nvmtl_vk_submit_begin(&part->commands, f);
            }
            if (result) nvmtl_vk_inflight_free(f);
            else {
                part->inflight = f;
                part->queueSubmitted = YES;
                nvmtl_frame_trace_submit(self, _nextPart, part->commands.fx_seq);
                atomic_fetch_add(&gsub_inflight, 1);
                [self nvmtlMarkScheduled];
                // Publish accepted work before waiting so the ahead lane can
                // submit later parts. Keep this part's inflight owner and the
                // fork's scheduled/publication and uncertain-work policy.
                @synchronized ([NVMTLCommandBuffer class]) {
                    if (_nextSubmit <= _nextPart) _nextSubmit = _nextPart + 1;
                    nvmtl_evfold_promise_part(part);
                }
                if (nvmtl_gsub_ahead_on()) nvmtl_ahead_kick();
                result = nvmtl_gsub_finish(part);
            }
        }
        const uint64_t gpuDoneTick = nvmtl_frame_trace_enabled() ? mach_absolute_time() : 0;
        const uint64_t submitSeq = part->queueSubmitted ? part->commands.fx_seq : 0;
        nvmtl_frame_trace_gpu_fence(self, _nextPart, result, submitSeq, gpuDoneTick);
        if (result == -2) {
            _gpuUsesUncertain = YES;
            if (!nvmtl_quarantined_parts) nvmtl_quarantined_parts = [NSMutableArray new];
            [nvmtl_quarantined_parts addObject:part];
        }
        if (result == 0) [self nvmtlCollectDeviceTiming:&part->commands];
        BOOL published = result == 0;
        if (published) {
            // the GPU has finished this part: its surfaces' kernel marks are released (nvmtl_ws_part_landed) before the
            // surface work below, which takes the surface's own lock
            NSMutableArray *settled = [NSMutableArray new];
            NSMutableArray *tracePublished = nvmtl_frame_trace_enabled() ? [NSMutableArray new] : nil;
            for (NVMTLTexture *texture in nvmtl_ws_part_landed(self, _nextPart, settled)) {
                if (![texture nvmtlSurfaceOut]) published = NO;
                else if (tracePublished) [tracePublished addObject:texture];
            }
            if (!nvmtl_ws_publish_settled(settled, self)) published = NO;
            nvmtl_frame_trace_publish(self, _nextPart, tracePublished);
            // the written copy-backed buffers are a subset of the part's copy inputs, prepared before every submission
            if (part->copyInputs.count) {
                const uint32_t readonly = nvmtl_submission_readonly_slots(part);
                NSMutableArray<NVMTLBuffer *> *syncOut = nil;
                for (NVMTLBuffer *buffer in nvmtl_submission_copies(part->resources, YES))
                    if (nvmtl_submission_needs_copyback(&part->copyBindings, buffer, readonly)) {
                        if (!syncOut) syncOut = [NSMutableArray array];
                        [syncOut addObject:buffer];
                    }
                if (syncOut.count) nvmtl_buffer_sync_out_batch(syncOut);
            }
        }
        nvmtl_frame_trace_gpu_done(self, _nextPart, result, part->queueSubmitted, submitSeq, published, gpuDoneTick);
        if (!published) {
            [self nvmtlFinishExecution:result == -2 && nvmtl_vk_device_removed() ? nvmtl_device_removed_error() :
                [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:result ? @"GPU event segment submission failed" : @"Could not publish event segment writes"}]];
            return YES;
        }
    }
    if (part->signalEvent) {
        if (![part->signalEvent respondsToSelector:@selector(setSignaledValue:)]) {
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot signal an event from another backend"}]];
            return YES;
        }
        ((void(*)(id,SEL,uint64_t))objc_msgSend)(part->signalEvent,@selector(setSignaledValue:),part->value);
    }
    for (NSArray *s in part->signals) {
        id event = s[0];
        if (![event respondsToSelector:@selector(setSignaledValue:)]) {
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot signal an event from another backend"}]];
            return YES;
        }
        ((void(*)(id,SEL,uint64_t))objc_msgSend)(event, @selector(setSignaledValue:), [s[1] unsignedLongLongValue]);
    }
    @synchronized ([NVMTLCommandBuffer class]) { _parts[_nextPart++] = [NSNull null]; }
    if (_nextPart == _parts.count) { nvtrace("COMPLETE cb %p t=%llu", (__bridge void *)self, (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000));
        [self nvmtlFinishExecution:nil]; }
    return YES;
}
- (void)nvmtlSubmitWithEvents {
    nvmtl_flush_surfin_batch(self);
    @synchronized ([NVMTLCommandBuffer class]) {
        if (_committed) return;
        [self nvmtlReserveQueue];
        _committed = YES; _commitMarking = YES;
        if (!__atomic_load_n(&_rep, __ATOMIC_ACQUIRE)) __atomic_store_n(&_rep, nvmtl_ep_enter(), __ATOMIC_RELEASE);
        [_completionCondition lock]; _cbstatus = MTLCommandBufferStatusCommitted; [_completionCondition unlock];
        if (!_recordingUnavailable) {
            [self nvmtlSealPartWithSignal:nil value:0 restart:NO];
            nvmtl_gpu_uses_raise(self, _parts.lastObject);
        }
    }
    // the commit's kernel marks can wait for the accelerator lock, so they go in outside the class lock (see
    // nvmtl_ws_mark_pending). This command buffer is committed and holds its queue reservation, but nothing submits it
    // (_commitMarking stops the submit-ahead pass) or completes it (it is not pending yet) before its marks are in.
    nvmtl_ws_mark_pending(self);
    _scheduleAfterPublish = nvmtl_surface_schedule_after_publish(self);
    @synchronized ([NVMTLCommandBuffer class]) {
        _commitMarking = NO;
        nvmtl_surface_register_writes(self);
        if (!nvmtl_pending_buffers) nvmtl_pending_buffers = [NSMutableArray new];
        [nvmtl_pending_buffers addObject:self];
        nvmtl_pump_buffers();
    }
}
@end

static void nvmtl_pump_buffers_sync(void) {
    @synchronized ([NVMTLCommandBuffer class]) {
        if (nvmtl_pumping) return;
        nvmtl_pumping = YES;
        BOOL progress;
        do {
            progress = NO;
            for (NVMTLCommandBuffer *cb in [nvmtl_pending_buffers copy]) {
                NSMutableArray *reservations = cb->_queue->_reservations;
                while (reservations.count && !((NVMTLQueueReservation *)reservations.firstObject)->buffer)
                    [reservations removeObjectAtIndex:0];
                if (reservations.firstObject != cb->_reservation) continue;
                if ([cb nvmtlAdvancePart]) progress = YES;
                if (cb->_executionDone) {
                    [cb nvmtlReleaseReservation];
                    [nvmtl_pending_buffers removeObjectIdenticalTo:cb];
                    [cb nvmtlFinishCallbacks];
                }
            }
        } while (progress);
        nvmtl_pumping = NO;
    }
}

static uint64_t nvmtl_pump_generation;
static BOOL nvmtl_commit_ahead_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_COMMIT_AHEAD"); on = !(e && e[0] == '0');
        nvlog("commit: submit-ahead %s (NVMTL_COMMIT_AHEAD=%s)", on ? "also runs at commit while the worker waits" : "runs on the worker only", e ? e : "unset"); }
    return on;
}
// The commit-time ahead pass submits (host copies in, vkQueueSubmit) with the class lock held. On the committing thread
// that stalled WindowServer's window drags on the 2.3.6 kexts within a few thousand flips (I-069, N-160 against N-166),
// so a commit only asks for a pass and returns; one pass at a time runs on nvmtl.ahead. A request that arrives while a
// pass runs makes it run once more, so no commit is left waiting for the worker.
static atomic_int nvmtl_ahead_state; // 0 idle, 1 running, 2 running and asked again
static void nvmtl_ahead_kick(void) {
    static dispatch_once_t once; static dispatch_queue_t ahead;
    dispatch_once(&once, ^{ ahead = dispatch_queue_create("nvmtl.ahead", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0)); });
    if (atomic_exchange(&nvmtl_ahead_state, 2) != 0) return;
    dispatch_async(ahead, ^{
        do {
            atomic_store(&nvmtl_ahead_state, 1);
            @autoreleasepool { @synchronized ([NVMTLCommandBuffer class]) { if (nvmtl_pumping) nvmtl_gsub_ahead_pass(); } }
            int running = 1;
            if (atomic_compare_exchange_strong(&nvmtl_ahead_state, &running, 0)) break;
        } while (1);
    });
}
static void nvmtl_pump_buffers(void) {
    static dispatch_once_t once; static dispatch_queue_t worker;
    const BOOL async = nvmtl_async_commit_on();
    if (async) dispatch_once(&once, ^{
        dispatch_queue_attr_t attributes = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        worker = dispatch_queue_create("nvmtl.execution", attributes);
    });
    if (!async) { nvmtl_vk_clock_refresh(); nvmtl_pump_buffers_sync(); return; }
    @synchronized ([NVMTLCommandBuffer class]) {
        if (!nvmtl_pending_buffers.count) return;
        ++nvmtl_pump_generation;
        if (nvmtl_pumping) {
            // the worker may be blocked on an earlier part; without this the commit is scheduled only after that wait
            if (nvmtl_commit_ahead_on() && nvmtl_gsub_ahead_on()) nvmtl_ahead_kick();
            return;
        }
        nvmtl_pumping = YES;
        dispatch_async(worker, ^{
            for (;;) { @autoreleasepool {
                nvmtl_vk_clock_refresh();
                NSArray *batch; uint64_t generation;
                @synchronized ([NVMTLCommandBuffer class]) {
                    if (nvmtl_gsub_ahead_on()) nvmtl_gsub_ahead_pass();
                    batch = [nvmtl_pending_buffers copy]; generation = nvmtl_pump_generation;
                }
                BOOL progress = NO;
                for (NVMTLCommandBuffer *cb in batch) {
                    BOOL eligible;
                    @synchronized ([NVMTLCommandBuffer class]) {
                        NSMutableArray *reservations = cb->_queue->_reservations;
                        while (reservations.count && !((NVMTLQueueReservation *)reservations.firstObject)->buffer)
                            [reservations removeObjectAtIndex:0];
                        eligible = reservations.firstObject == cb->_reservation;
                    }
                    if (!eligible) continue;
                    if ([cb nvmtlAdvancePart]) progress = YES;
                    @synchronized ([NVMTLCommandBuffer class]) {
                        if (cb->_executionDone) {
                            [cb nvmtlReleaseReservation];
                            [nvmtl_pending_buffers removeObjectIdenticalTo:cb];
                            [cb nvmtlFinishCallbacks];
                        }
                    }
                }
                @synchronized ([NVMTLCommandBuffer class]) {
                    if (!progress && generation == nvmtl_pump_generation) {
                        nvmtl_pumping = NO; return;
                    }
                }
            } }
        });
    }
}

static uint64_t nvmtl_event_read(NSCondition *condition, uint64_t *storage) {
    [condition lock]; uint64_t value = *storage; [condition unlock]; return value;
}
static void nvmtl_event_signal(id event, NSCondition *condition, uint64_t *storage,
                              NSMutableArray *notifications, uint64_t value) {
    NSMutableArray *ready = [NSMutableArray new];
    [condition lock];
    if (value > *storage) *storage = value;
    value = *storage;
    for (NSArray *notification in notifications)
        if ([notification[1] unsignedLongLongValue] <= value) [ready addObject:notification];
    [notifications removeObjectsInArray:ready];
    [condition broadcast]; [condition unlock];
    for (NSArray *notification in ready) {
        MTLSharedEventListener *listener = notification[0];
        MTLSharedEventNotificationBlock block = notification[2];
        dispatch_async(listener.dispatchQueue, ^{ block(event, value); });
    }
    nvmtl_pump_buffers();
}
static void nvmtl_event_notify(id event, NSCondition *condition, uint64_t *storage,
                              NSMutableArray *notifications, MTLSharedEventListener *listener,
                              uint64_t wanted, MTLSharedEventNotificationBlock block) {
    if (!listener || !block) return;
    [condition lock]; uint64_t value = *storage;
    if (value < wanted) [notifications addObject:@[listener, @(wanted), [block copy]]];
    [condition unlock];
    if (value >= wanted) dispatch_async(listener.dispatchQueue, ^{ block(event, value); });
}
static BOOL nvmtl_event_wait(NSCondition *condition, uint64_t *storage, uint64_t wanted, uint64_t milliseconds) {
    NSDate *deadline = milliseconds == UINT64_MAX ? nil : [NSDate dateWithTimeIntervalSinceNow:(double)milliseconds / 1000.0];
    [condition lock];
    while (*storage < wanted) {
        if (!milliseconds) break;
        if (deadline) { if (![condition waitUntilDate:deadline]) break; }
        else [condition wait];
    }
    BOOL done = *storage >= wanted; [condition unlock]; return done;
}
