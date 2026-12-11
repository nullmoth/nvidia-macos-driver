/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef NVMTL_P010_FENCE_TRACE_H
#define NVMTL_P010_FENCE_TRACE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    NVMTL_SURFACE_UPLOAD_NV12 = 1,
    NVMTL_SURFACE_UPLOAD_P010 = 2,
} nvmtl_surface_upload_format;

typedef enum {
    NVMTL_SURFACE_UPLOAD_Y = 0,
    NVMTL_SURFACE_UPLOAD_UV = 1,
    NVMTL_SURFACE_UPLOAD_PAIR = 2,
} nvmtl_surface_upload_plane;

typedef struct {
    uint32_t sid;
    uint32_t seed;
    nvmtl_surface_upload_format format;
    nvmtl_surface_upload_plane plane;
} nvmtl_surface_upload_trace;

typedef struct {
    uint64_t wait_ns;
    uint32_t calls;
} nvmtl_fence_wait_measure;

typedef enum {
    NVMTL_P010_FENCE_SUCCESS = 0,
    NVMTL_P010_FENCE_DEFERRED = 1,
    NVMTL_P010_FENCE_NOT_SUBMITTED = 2,
    NVMTL_P010_FENCE_SUBMIT_ERROR = 3,
    NVMTL_P010_FENCE_WAIT_ERROR = 4,
    NVMTL_P010_FENCE_TIMEOUT_GIVEUP = 5,
} nvmtl_p010_fence_result;

typedef enum {
    NVMTL_P010_FENCE_ROUTE_HOST = 1,
    NVMTL_P010_FENCE_ROUTE_STAGING_SYNC = 2,
    NVMTL_P010_FENCE_ROUTE_STAGING_ASYNC = 3,
    NVMTL_P010_FENCE_ROUTE_POOL_ASYNC = 4,
    NVMTL_P010_FENCE_ROUTE_SNAPSHOT_ASYNC = 5,
} nvmtl_p010_fence_route;

typedef struct {
    uint64_t t;
    int32_t pid;
    uint32_t sid, seed;
    nvmtl_surface_upload_plane plane;
    uint64_t wait_ns;
    uint32_t calls;
    nvmtl_p010_fence_result result;
    nvmtl_p010_fence_route route;
    int32_t vk_result, rc;
} nvmtl_p010_fence_event;

static inline const char *nvmtl_p010_fence_result_name(nvmtl_p010_fence_result result)
{
    switch (result) {
    case NVMTL_P010_FENCE_SUCCESS: return "success";
    case NVMTL_P010_FENCE_DEFERRED: return "deferred";
    case NVMTL_P010_FENCE_NOT_SUBMITTED: return "not_submitted";
    case NVMTL_P010_FENCE_SUBMIT_ERROR: return "submit_error";
    case NVMTL_P010_FENCE_WAIT_ERROR: return "wait_error";
    case NVMTL_P010_FENCE_TIMEOUT_GIVEUP: return "timeout_giveup";
    default: return "unknown";
    }
}

static inline const char *nvmtl_p010_fence_route_name(nvmtl_p010_fence_route route)
{
    switch (route) {
    case NVMTL_P010_FENCE_ROUTE_HOST: return "host";
    case NVMTL_P010_FENCE_ROUTE_STAGING_SYNC: return "staging_sync";
    case NVMTL_P010_FENCE_ROUTE_STAGING_ASYNC: return "staging_async";
    case NVMTL_P010_FENCE_ROUTE_POOL_ASYNC: return "pool_async";
    case NVMTL_P010_FENCE_ROUTE_SNAPSHOT_ASYNC: return "snapshot_async";
    default: return "unknown";
    }
}

static inline const char *nvmtl_surface_upload_plane_name(nvmtl_surface_upload_plane plane)
{
    switch (plane) {
    case NVMTL_SURFACE_UPLOAD_Y: return "y";
    case NVMTL_SURFACE_UPLOAD_UV: return "uv";
    case NVMTL_SURFACE_UPLOAD_PAIR: return "pair";
    default: return "unknown";
    }
}

/* This exact formatter is shared by the producer and the offline parser regression. */
static inline int nvmtl_p010_fence_format_event(char *out, size_t capacity, const nvmtl_p010_fence_event *event)
{
    if (!out || !capacity || !event) return -1;
    return snprintf(out, capacity,
                    "NMFRAME event=p010_fence t=%llu pid=%d sid=%u seed=%u plane=%s wait_ns=%llu calls=%u result=%s route=%s vk_result=%d rc=%d",
                    (unsigned long long)event->t, event->pid, event->sid, event->seed,
                    nvmtl_surface_upload_plane_name(event->plane),
                    (unsigned long long)event->wait_ns, event->calls,
                    nvmtl_p010_fence_result_name(event->result),
                    nvmtl_p010_fence_route_name(event->route), event->vk_result, event->rc);
}

/* Add only the time inside one vkWaitForFences call; callers sample immediately before and after it. */
static inline void nvmtl_fence_wait_measure_add(nvmtl_fence_wait_measure *m, uint64_t before_ns, uint64_t after_ns)
{
    if (!m) return;
    if (after_ns >= before_ns) m->wait_ns += after_ns - before_ns;
    if (m->calls != UINT32_MAX) m->calls++;
}

#endif
