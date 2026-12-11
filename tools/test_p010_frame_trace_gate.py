#!/usr/bin/env python3
"""Exercise NVEncVT's opt-in kernel trace gate without touching host sysctls."""
from pathlib import Path
import os
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
DECODER_PATH = Path(os.environ.get("NVENCVT_DECODER_SOURCE", ROOT / "vendor/nvenc/vt/nvencvt_dec.c"))
DEC_HEADER_PATH = Path(os.environ.get("NVENCVT_DECODER_HEADER", ROOT / "vendor/nvenc/src/dec.h"))
DECODER = DECODER_PATH.read_text()
DEC_HEADER = DEC_HEADER_PATH.read_text()
OVERLAY = (ROOT / "video/nvenc-turing.patch").read_text()


def extract_function(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for end in range(brace, len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[start : end + 1]
    raise AssertionError(f"unterminated function: {signature}")


trace_start = DECODER.index("enum { FRAME_TRACE_OFF")
mode_function = extract_function(DECODER, "static int frame_trace_mode(void)")
kernel_function = extract_function(DECODER, "static bool frame_trace_kernel_enabled(void)")
trace_end = DECODER.index(kernel_function, trace_start) + len(kernel_function)
trace_definitions = DECODER[trace_start:trace_end]
if mode_function not in trace_definitions:
    raise AssertionError("production trace mode helper was not included")

decode_gate = "(!s->traceKernel || frame_trace_kernel_enabled())"
if decode_gate not in DECODER:
    raise AssertionError("the always-on mode must short-circuit the sysctl poll")
if "DecSource source = { .trace = trace };" not in DECODER:
    raise AssertionError("decode input must snapshot its trace state into DecSource")
if "if (!j->source.trace ||" not in DECODER:
    raise AssertionError("queued output logging must follow the input frame snapshot")
for overlay_contract in (
    '+    if (v && !strcmp(v, "1")) return FRAME_TRACE_ALWAYS;',
    '+    if (v && !strcmp(v, "kernel")) return FRAME_TRACE_KERNEL;',
    "+    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW_APPROX);",
    "+                       (!s->traceKernel || frame_trace_kernel_enabled());",
    "+    DecSource source = { .trace = trace };",
    "+    if (!j->source.trace ||",
):
    if overlay_contract not in OVERLAY:
        raise AssertionError(f"generated NVEncVT overlay is missing trace contract: {overlay_contract}")
dec_source = next((line for line in DEC_HEADER.splitlines() if line.startswith("typedef struct { int64_t pts_value") and "DecSource" in line), None)
if not dec_source or "bool trace" not in dec_source:
    raise AssertionError("DecSource must carry the per-input trace snapshot")

harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define CLOCK_MONOTONIC_RAW 1
#define CLOCK_UPTIME_RAW_APPROX CLOCK_MONOTONIC_RAW
static uint64_t fake_now_ns;
static int fake_sysctl_value;
static unsigned fake_sysctl_calls;
uint64_t clock_gettime_nsec_np(int clock_id) {
    assert(clock_id == CLOCK_MONOTONIC_RAW);
    return fake_now_ns;
}
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    assert(strcmp(name, "debug.nvaccel_nmframe_trace") == 0);
    assert(oldp && oldlenp && *oldlenp == sizeof(int));
    assert(newp == NULL && newlen == 0);
    fake_sysctl_calls++;
    *(int *)oldp = fake_sysctl_value;
    return 0;
}

typedef struct { int64_t pts_value, pts_epoch; int32_t pts_timescale; bool trace; } DecSource;
typedef struct { DecSource source; } TestOutJob;
''' + trace_definitions + r'''

static bool frame_decision(bool enabled, bool kernel_mode) {
    return enabled && (!kernel_mode || frame_trace_kernel_enabled());
}

int main(void) {
    unsetenv("NVMTL_FRAME_TRACE");
    assert(frame_trace_mode() == FRAME_TRACE_OFF);
    assert(!frame_decision(frame_trace_mode() != FRAME_TRACE_OFF, false));
    assert(fake_sysctl_calls == 0);

    // The legacy explicit opt-in remains unconditional and never polls sysctl.
    setenv("NVMTL_FRAME_TRACE", "1", 1);
    assert(frame_trace_mode() == FRAME_TRACE_ALWAYS);
    assert(frame_decision(true, false));
    assert(fake_sysctl_calls == 0);
    fake_sysctl_value = 0;
    assert(frame_decision(true, false));
    assert(fake_sysctl_calls == 0);

    // Kernel mode samples the mock gate immediately, then follows changes once
    // the production 250 ms polling window expires.
    setenv("NVMTL_FRAME_TRACE", "kernel", 1);
    assert(frame_trace_mode() == FRAME_TRACE_KERNEL);
    fake_now_ns = 1000000000ull;
    fake_sysctl_value = 0;
    const bool first_frame_trace = frame_decision(true, true);
    assert(!first_frame_trace && fake_sysctl_calls == 1);
    DecSource first = { .trace = first_frame_trace };
    TestOutJob queued = { .source = first };

    fake_sysctl_value = 1;
    fake_now_ns += FRAME_TRACE_POLL_NS + 1;
    const bool second_frame_trace = frame_decision(true, true);
    assert(second_frame_trace && fake_sysctl_calls == 2);
    DecSource second = { .trace = second_frame_trace };
    assert(!queued.source.trace && second.trace); // queued frame retains input-time decision

    fake_sysctl_value = 0;
    assert(frame_decision(true, true)); // cached through the throttle interval
    assert(fake_sysctl_calls == 2);
    fake_now_ns += FRAME_TRACE_POLL_NS + 1;
    assert(!frame_decision(true, true));
    assert(fake_sysctl_calls == 3);

    puts("NVEncVT kernel frame trace gate: PASS");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as temporary:
    source = Path(temporary) / "test.c"
    executable = Path(temporary) / "test"
    source.write_text(harness)
    subprocess.run(["clang", "-std=c11", str(source), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
