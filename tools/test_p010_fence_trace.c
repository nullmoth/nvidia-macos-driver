/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../plugin/nvmtl_p010_fence_trace.h"
#include "../plugin/nvmtl_trace_gate.h"
#include <stdio.h>
#include <string.h>

static int check(int condition, const char *name)
{
    if (!condition) { fprintf(stderr, "FAIL: %s\n", name); return 0; }
    return 1;
}

typedef struct {
    int calls;
    int available;
    int enabled;
} mock_kernel_gate;

static int query_kernel_gate(void *context, int *enabled)
{
    mock_kernel_gate *mock = context;
    mock->calls++;
    if (!mock->available) return 0;
    *enabled = mock->enabled;
    return 1;
}

int main(int argc, char **argv)
{
    int ok = 1;
    ok &= check(nvmtl_trace_gate_parse(NULL) == NVMTL_TRACE_GATE_OFF &&
                nvmtl_trace_gate_parse("0") == NVMTL_TRACE_GATE_OFF &&
                nvmtl_trace_gate_parse("1") == NVMTL_TRACE_GATE_ALWAYS &&
                nvmtl_trace_gate_parse("kernel") == NVMTL_TRACE_GATE_KERNEL &&
                nvmtl_trace_gate_parse("Kernel") == NVMTL_TRACE_GATE_OFF,
                "trace gate preserves 0/1 and accepts only the kernel selector");
    ok &= check(nvmtl_trace_gate_mode_enabled(NVMTL_TRACE_GATE_OFF, 1) == 0 &&
                nvmtl_trace_gate_mode_enabled(NVMTL_TRACE_GATE_ALWAYS, 0) == 1 &&
                nvmtl_trace_gate_mode_enabled(NVMTL_TRACE_GATE_KERNEL, 1) == 1 &&
                nvmtl_trace_gate_mode_enabled(NVMTL_TRACE_GATE_KERNEL, 0) == 0,
                "static and kernel-gated modes have independent semantics");

    nvmtl_trace_gate_state gate = {0};
    mock_kernel_gate mock = { .calls = 0, .available = 1, .enabled = 1 };
    const uint64_t first_sample_ns = 1000;
    ok &= check(nvmtl_trace_gate_poll(&gate, first_sample_ns, query_kernel_gate, &mock) == 1 &&
                mock.calls == 1, "first kernel-gated call samples the live sysctl value");
    mock.enabled = 0;
    ok &= check(nvmtl_trace_gate_poll(&gate, first_sample_ns + UINT64_C(199999999),
                                      query_kernel_gate, &mock) == 1 && mock.calls == 1,
                "kernel gate reuses one shared sample within its polling interval");
    ok &= check(nvmtl_trace_gate_poll(&gate, first_sample_ns + UINT64_C(200000000),
                                      query_kernel_gate, &mock) == 0 && mock.calls == 2,
                "kernel gate observes a later sysctl disable at the next sample");
    mock.available = 0;
    ok &= check(nvmtl_trace_gate_poll(&gate, first_sample_ns + UINT64_C(400000000),
                                      query_kernel_gate, &mock) == 0 && mock.calls == 3,
                "a failed sysctl query closes the trace gate");

    ok &= check(NVMTL_SURFACE_UPLOAD_NV12 == 1 && NVMTL_SURFACE_UPLOAD_P010 == 2,
                "format tags stay distinct and stable");
    ok &= check(NVMTL_SURFACE_UPLOAD_Y == 0 && NVMTL_SURFACE_UPLOAD_UV == 1 &&
                NVMTL_SURFACE_UPLOAD_PAIR == 2, "plane tags stay stable");
    ok &= check(!strcmp(nvmtl_surface_upload_plane_name(NVMTL_SURFACE_UPLOAD_Y), "y") &&
                !strcmp(nvmtl_surface_upload_plane_name(NVMTL_SURFACE_UPLOAD_UV), "uv") &&
                !strcmp(nvmtl_surface_upload_plane_name(NVMTL_SURFACE_UPLOAD_PAIR), "pair"),
                "plane output uses stable labels");
    ok &= check(!strcmp(nvmtl_p010_fence_result_name(NVMTL_P010_FENCE_SUCCESS), "success") &&
                !strcmp(nvmtl_p010_fence_result_name(NVMTL_P010_FENCE_DEFERRED), "deferred") &&
                !strcmp(nvmtl_p010_fence_result_name(NVMTL_P010_FENCE_NOT_SUBMITTED), "not_submitted") &&
                !strcmp(nvmtl_p010_fence_result_name(NVMTL_P010_FENCE_SUBMIT_ERROR), "submit_error") &&
                !strcmp(nvmtl_p010_fence_result_name(NVMTL_P010_FENCE_WAIT_ERROR), "wait_error") &&
                !strcmp(nvmtl_p010_fence_result_name(NVMTL_P010_FENCE_TIMEOUT_GIVEUP), "timeout_giveup"),
                "result output uses stable labels");
    nvmtl_fence_wait_measure m = {0};
    nvmtl_fence_wait_measure_add(&m, 100, 135);
    nvmtl_fence_wait_measure_add(&m, 1000, 1080);
    ok &= check(m.wait_ns == 115 && m.calls == 2,
                "sum only time inside each wait call and count both calls");
    nvmtl_fence_wait_measure_add(&m, 2000, 1990);
    ok &= check(m.wait_ns == 115 && m.calls == 3,
                "a backwards clock sample adds no negative duration but records the call");
    const int emit_pair = argc == 2 && !strcmp(argv[1], "--emit-pair-event");
    if (emit_pair || (argc == 2 && !strcmp(argv[1], "--emit-event"))) {
        const nvmtl_p010_fence_event event = {
            .t = 123456789, .pid = 4242, .sid = 77, .seed = 99,
            .plane = emit_pair ? NVMTL_SURFACE_UPLOAD_PAIR : NVMTL_SURFACE_UPLOAD_Y,
            .wait_ns = m.wait_ns, .calls = m.calls,
            .result = NVMTL_P010_FENCE_SUCCESS, .route = NVMTL_P010_FENCE_ROUTE_HOST,
            .vk_result = 0, .rc = 0,
        };
        char line[512];
        const int length = nvmtl_p010_fence_format_event(line, sizeof line, &event);
        if (length <= 0 || (size_t)length >= sizeof line) return 2;
        puts(line);
        return 0;
    }
    puts(ok ? "PASS: P010 fence trace contract" : "FAIL: P010 fence trace contract");
    return ok ? 0 : 1;
}
