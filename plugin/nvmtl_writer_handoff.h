/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once
#include <stdint.h>
#include <stddef.h>

/* A bounded, testable qualification record for one IOSurface writer epoch.
 * Kernel cookies are supplied by the caller; this header only decides whether
 * producer evidence is strong enough to publish that cookie as a writer. */
#define NVMTL_WRITER_HANDOFF_MAX_MEMBERS 32u

typedef struct {
    uintptr_t command_buffer;
    uintptr_t queue;
    uintptr_t backing;
    uint64_t submit_seq;
    uint32_t part;
    uint8_t final_part;
    uint8_t submitted;
    uint8_t ready;
    uint8_t successful;
} nvmtl_writer_handoff_member;

typedef struct {
    uint32_t surface_id;
    uint32_t plane;
    uint32_t cookie;
    uintptr_t queue;
    uintptr_t backing;
    uint32_t route;
    uint32_t member_count;
    uint8_t invalid;
    uint8_t closed;
    uint8_t output_seen;
    uintptr_t output_command_buffer;
    uintptr_t output_queue;
    uintptr_t output_backing;
    uint64_t output_submit_seq;
    uint32_t output_part;
    uint32_t output_plane;
    nvmtl_writer_handoff_member members[NVMTL_WRITER_HANDOFF_MAX_MEMBERS];
} nvmtl_writer_handoff_group;

static inline int nvmtl_writer_handoff_init(nvmtl_writer_handoff_group *g,
        uint32_t sid, uint32_t plane, uint32_t cookie, uintptr_t queue,
        uintptr_t backing, uint32_t route) {
    if (!g) return 0;
    *g = (nvmtl_writer_handoff_group){0};
    g->surface_id = sid; g->plane = plane; g->cookie = cookie;
    g->queue = queue; g->backing = backing; g->route = route;
    if (!sid || !cookie || !queue || !backing) g->invalid = 1;
    return !g->invalid;
}

static inline int nvmtl_writer_handoff_join(nvmtl_writer_handoff_group *g,
        uintptr_t cb, uint32_t sid, uint32_t plane, uintptr_t queue,
        uintptr_t backing, uint32_t route) {
    if (!g || !cb || g->member_count >= NVMTL_WRITER_HANDOFF_MAX_MEMBERS) {
        if (g) g->invalid = 1;
        return -1;
    }
    /* A writer arriving after the surface hold closed is still counted against
     * the aborted kernel cookie, but can never reopen that publication epoch. */
    if (g->closed) g->invalid = 1;
    for (uint32_t i = 0; i < g->member_count; ++i) {
        if (g->members[i].command_buffer == cb) { g->invalid = 1; return -1; }
    }
    const uint32_t i = g->member_count++;
    g->members[i].command_buffer = cb;
    g->members[i].queue = queue;
    g->members[i].backing = backing;
    if (sid != g->surface_id || plane != g->plane || queue != g->queue ||
        backing != g->backing || route != g->route) g->invalid = 1;
    return (int)i;
}

static inline int nvmtl_writer_handoff_final_part(nvmtl_writer_handoff_group *g,
        uintptr_t cb, uint32_t part, uint64_t submit_seq, int submitted,
        int successful) {
    if (!g || !cb) return 0;
    for (uint32_t i = 0; i < g->member_count; ++i) {
        nvmtl_writer_handoff_member *m = &g->members[i];
        if (m->command_buffer != cb) continue;
        if (m->final_part && m->part == part && m->submit_seq == submit_seq && m->submitted && m->successful) return 1;
        if (m->final_part || !submitted || !successful || !submit_seq) {
            g->invalid = 1;
            return 0;
        }
        m->part = part; m->submit_seq = submit_seq;
        m->final_part = 1; m->submitted = 1; m->successful = 1;
        return 1;
    }
    g->invalid = 1;
    return 0;
}

static inline int nvmtl_writer_handoff_ready(nvmtl_writer_handoff_group *g,
        uintptr_t cb, int successful) {
    if (!g || !cb) return 0;
    for (uint32_t i = 0; i < g->member_count; ++i) {
        nvmtl_writer_handoff_member *m = &g->members[i];
        if (m->command_buffer != cb) continue;
        if (m->ready) { g->invalid = 1; return 0; }
        m->ready = 1;
        if (!successful) { m->successful = 0; g->invalid = 1; }
        return 1;
    }
    g->invalid = 1;
    return 0;
}

static inline void nvmtl_writer_handoff_close(nvmtl_writer_handoff_group *g) {
    if (g) g->closed = 1;
}

static inline int nvmtl_writer_handoff_output(nvmtl_writer_handoff_group *g,
        uintptr_t cb, uint32_t part, uint32_t plane, uintptr_t queue,
        uintptr_t backing, int surface_out_succeeded, int final_input_recorded) {
    if (!g || !cb) return 0;
    if (!surface_out_succeeded || !final_input_recorded || plane != g->plane ||
        queue != g->queue || backing != g->backing) {
        g->invalid = 1;
        return 0;
    }
    for (uint32_t i = 0; i < g->member_count; ++i) {
        nvmtl_writer_handoff_member *m = &g->members[i];
        if (m->command_buffer != cb) continue;
        if (!m->final_part || m->part != part || !m->submitted) {
            g->invalid = 1;
            return 0;
        }
        if (g->output_seen) {
            if (m->submit_seq < g->output_submit_seq) return 1;
            if (m->submit_seq == g->output_submit_seq) {
                if (g->output_command_buffer == cb && g->output_part == part) return 1;
                g->invalid = 1;
                return 0;
            }
        }
        g->output_seen = 1; g->output_command_buffer = cb;
        g->output_queue = queue; g->output_backing = backing;
        g->output_submit_seq = m->submit_seq;
        g->output_part = part; g->output_plane = plane;
        return 1;
    }
    g->invalid = 1;
    return 0;
}

/* Return 1 and selected member index only when the final successful output is
 * the unique last submitted member of a closed, fully READY group. */
static inline int nvmtl_writer_handoff_qualify(const nvmtl_writer_handoff_group *g,
        uint32_t *selected_index) {
    if (!g || g->invalid || !g->closed || !g->output_seen || !g->member_count) return 0;
    uint32_t last = 0;
    for (uint32_t i = 0; i < g->member_count; ++i) {
        const nvmtl_writer_handoff_member *m = &g->members[i];
        if (!m->final_part || !m->submitted || !m->ready || !m->successful || !m->submit_seq ||
            m->queue != g->queue || m->backing != g->backing) return 0;
        for (uint32_t j = 0; j < i; ++j)
            if (g->members[j].submit_seq == m->submit_seq) return 0;
        if (m->submit_seq > g->members[last].submit_seq) last = i;
    }
    const nvmtl_writer_handoff_member *m = &g->members[last];
    if (g->output_command_buffer != m->command_buffer || g->output_part != m->part ||
        g->output_submit_seq != m->submit_seq || g->output_queue != m->queue ||
        g->output_backing != m->backing || g->output_plane != g->plane) return 0;
    if (selected_index) *selected_index = last;
    return 1;
}
