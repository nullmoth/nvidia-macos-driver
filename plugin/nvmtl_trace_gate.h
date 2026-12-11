/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef NVMTL_TRACE_GATE_H
#define NVMTL_TRACE_GATE_H

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    NVMTL_TRACE_GATE_OFF = 0,
    NVMTL_TRACE_GATE_ALWAYS = 1,
    NVMTL_TRACE_GATE_KERNEL = 2,
} nvmtl_trace_gate_mode;

typedef struct {
    _Atomic uint64_t next_poll_ns;
    _Atomic int enabled;
} nvmtl_trace_gate_state;

typedef int (*nvmtl_trace_gate_query)(void *context, int *enabled);

static inline nvmtl_trace_gate_mode nvmtl_trace_gate_parse(const char *value)
{
    if (!value) return NVMTL_TRACE_GATE_OFF;
    if (!strcmp(value, "1")) return NVMTL_TRACE_GATE_ALWAYS;
    if (!strcmp(value, "kernel")) return NVMTL_TRACE_GATE_KERNEL;
    return NVMTL_TRACE_GATE_OFF;
}

static inline int nvmtl_trace_gate_mode_enabled(nvmtl_trace_gate_mode mode, int kernel_enabled)
{
    return mode == NVMTL_TRACE_GATE_ALWAYS ||
        (mode == NVMTL_TRACE_GATE_KERNEL && kernel_enabled);
}

/* Share one throttled kernel-state sample across every trace consumer. */
static inline int nvmtl_trace_gate_poll(nvmtl_trace_gate_state *state, uint64_t now_ns,
                                        nvmtl_trace_gate_query query, void *context)
{
    if (!state || !query) return 0;

    uint64_t next = atomic_load_explicit(&state->next_poll_ns, memory_order_relaxed);
    if (now_ns >= next) {
        const uint64_t deadline = now_ns + UINT64_C(200000000);
        if (atomic_compare_exchange_strong_explicit(&state->next_poll_ns, &next, deadline,
                                                    memory_order_relaxed, memory_order_relaxed)) {
            int enabled = 0;
            const int queried = query(context, &enabled);
            atomic_store_explicit(&state->enabled, queried && enabled != 0,
                                  memory_order_release);
        }
    }
    return atomic_load_explicit(&state->enabled, memory_order_acquire);
}

/* Implemented once in the plugin's amalgamated Vulkan translation unit. */
int nvmtl_shared_kernel_trace_enabled(void);

#endif
