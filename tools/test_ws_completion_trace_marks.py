#!/usr/bin/env python3
"""Exercise the WindowServer completion/trace-mark policy from production source."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
events = (ROOT / "plugin/NVMTLEventSync.m").read_text()
start = events.index("static _Atomic int nvmtl_ws_marks_on")
end = events.index("static const void *const nvmtl_ws_marks_key", start)
policy = events[start:end]
objects = (ROOT / "plugin/NVMTLObjects.m").read_text()
method_start = objects.index("- (BOOL)commitAndWaitUntilSubmitted {")
method_end = objects.index("\n- (void)commit {", method_start)
commit_wait = objects[method_start:method_end]

fixture = r'''
#import <Foundation/Foundation.h>
#import <mach/mach_time.h>
#include <sys/sysctl.h>
#include <stdatomic.h>
#include <assert.h>
#include <errno.h>

static const char *testProgram;
static uint64_t testNow = 5000000000ull;
static unsigned traceReads, markProbes;
const char *getprogname(void) { return testProgram; }
uint64_t clock_gettime_nsec_np(clockid_t clock) { (void)clock; return testNow; }
static int env_is(const char *key, const char *value) {
    const char *got = getenv(key); return got && !strcmp(got, value);
}
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    (void)newp; (void)newlen;
    assert(!strcmp(name, "debug.nvaccel_nmframe_trace"));
    traceReads++;
    const char *gate = getenv("NMFRAME_GATE");
    if (!gate || !strcmp(gate, "absent")) { errno = ENOENT; return -1; }
    assert(oldp && oldlenp && *oldlenp >= sizeof(int));
    *(int *)oldp = !strcmp(gate, "on"); *oldlenp = sizeof(int); return 0;
}
uint32_t nvmtl_vk_surface_gpu_mark(uint32_t sid, int pending) {
    assert(sid == 0 && pending == 0); markProbes++;
    return env_is("MARK_SUPPORT", "on") ? 0 : 0x80000002u;
}
static void nvlog(const char *format, ...) { (void)format; }
static BOOL nvmtl_compositor_wait_trace_enabled(void) { return NO; }
static uint64_t nvmtl_global_trace_id(id buffer) { (void)buffer; return 0; }
static void nvmtl_compositor_wait_trace_cpu(uint64_t token, uint64_t entry,
                                           uint64_t commit, uint64_t end, const char *mode) {
    (void)token; (void)entry; (void)commit; (void)end; (void)mode;
}

''' + policy + r'''
enum { MTLCommandBufferStatusError = 5 };
@interface NVMTLCommandBuffer : NSObject {
@public unsigned commits, scheduledWaits, completedWaits; BOOL marked;
}
@property(nonatomic) NSInteger status;
- (void)commit;
- (void)waitUntilScheduled;
- (void)waitUntilCompleted;
- (BOOL)commitAndWaitUntilSubmitted;
@end
@implementation NVMTLCommandBuffer
- (void)commit { commits++; marked = nvmtl_ws_kernel_waits(); }
- (void)waitUntilScheduled { scheduledWaits++; }
- (void)waitUntilCompleted { completedWaits++; }
''' + commit_wait + r'''
@end

static int env_bool(const char *key) { return env_is(key, "1"); }
int main(void) { @autoreleasepool {
    testProgram = getenv("TEST_PROGRAM");
    assert(testProgram);
    const BOOL expectedMarks = env_bool("EXPECT_MARKS");
    const BOOL expectedCompletion = env_bool("EXPECT_COMPLETION");
    const BOOL mark = nvmtl_ws_kernel_waits();
    assert(mark == expectedMarks);
    NVMTLCommandBuffer *cb = [NVMTLCommandBuffer new];
    assert([cb commitAndWaitUntilSubmitted]);
    assert(cb->commits == 1 && cb->marked == expectedMarks);
    assert(cb->completedWaits == (expectedCompletion ? 1u : 0u));
    assert(cb->scheduledWaits == (expectedCompletion ? 0u : 1u));
    if (env_bool("EXPECT_TRACE_READ")) assert(traceReads == 1);
    if (env_bool("EXPECT_NO_MARK_PROBE")) assert(markProbes == 0);

    if (env_bool("TEST_TRANSITION")) {
        assert(!expectedMarks && expectedCompletion);
        setenv("NMFRAME_GATE", "on", 1);
        testNow += 500000000ull;
        assert(!nvmtl_ws_kernel_waits()); // cached gate is bounded to one second
        assert(traceReads == 1);
        testNow += 600000000ull;
        assert(nvmtl_ws_kernel_waits());
        assert(traceReads == 2 && markProbes == 1);
        assert(nvmtl_ws_waits_for_gpu_completion());
        setenv("NMFRAME_GATE", "off", 1);
        testNow += 1000000001ull;
        assert(!nvmtl_ws_kernel_waits());
        assert(traceReads == 3 && markProbes == 1);
        assert(nvmtl_ws_waits_for_gpu_completion());
    }
    puts("PASS: WindowServer completion and trace-mark policy");
} }
'''

cases = [
    ("default marks on", {"TEST_PROGRAM": "WindowServer", "MARK_SUPPORT": "on", "NMFRAME_GATE": "off",
                           "EXPECT_MARKS": "1", "EXPECT_COMPLETION": "0"}),
    ("default unsupported marks", {"TEST_PROGRAM": "WindowServer", "MARK_SUPPORT": "off", "NMFRAME_GATE": "on",
                                    "EXPECT_MARKS": "0", "EXPECT_COMPLETION": "1"}),
    ("legacy value zero keeps presence semantics", {"TEST_PROGRAM": "WindowServer", "NVMTL_WS_WAIT_COMPLETION": "0",
        "MARK_SUPPORT": "on", "NMFRAME_GATE": "on", "EXPECT_MARKS": "0", "EXPECT_COMPLETION": "1", "EXPECT_NO_MARK_PROBE": "1"}),
    ("unrecognized value keeps presence semantics", {"TEST_PROGRAM": "WindowServer", "NVMTL_WS_WAIT_COMPLETION": "anything-else",
        "MARK_SUPPORT": "on", "NMFRAME_GATE": "on", "EXPECT_MARKS": "0", "EXPECT_COMPLETION": "1", "EXPECT_NO_MARK_PROBE": "1"}),
    ("empty value keeps presence semantics", {"TEST_PROGRAM": "WindowServer", "NVMTL_WS_WAIT_COMPLETION": "",
        "MARK_SUPPORT": "on", "NMFRAME_GATE": "on", "EXPECT_MARKS": "0", "EXPECT_COMPLETION": "1", "EXPECT_NO_MARK_PROBE": "1"}),
    ("trace-marks gate off", {"TEST_PROGRAM": "WindowServer", "NVMTL_WS_WAIT_COMPLETION": "trace-marks",
        "MARK_SUPPORT": "on", "NMFRAME_GATE": "off", "EXPECT_MARKS": "0", "EXPECT_COMPLETION": "1", "EXPECT_TRACE_READ": "1", "EXPECT_NO_MARK_PROBE": "1"}),
    ("trace-marks gate absent", {"TEST_PROGRAM": "WindowServer", "NVMTL_WS_WAIT_COMPLETION": "trace-marks",
        "MARK_SUPPORT": "on", "NMFRAME_GATE": "absent", "EXPECT_MARKS": "0", "EXPECT_COMPLETION": "1", "EXPECT_TRACE_READ": "1", "EXPECT_NO_MARK_PROBE": "1"}),
    ("trace-marks enabled", {"TEST_PROGRAM": "WindowServer", "NVMTL_WS_WAIT_COMPLETION": "trace-marks",
        "MARK_SUPPORT": "on", "NMFRAME_GATE": "on", "EXPECT_MARKS": "1", "EXPECT_COMPLETION": "1", "EXPECT_TRACE_READ": "1"}),
    ("trace-marks but unsupported kernel marks", {"TEST_PROGRAM": "WindowServer", "NVMTL_WS_WAIT_COMPLETION": "trace-marks",
        "MARK_SUPPORT": "off", "NMFRAME_GATE": "on", "EXPECT_MARKS": "0", "EXPECT_COMPLETION": "1", "EXPECT_TRACE_READ": "1"}),
    ("non-WindowServer ignores new value", {"TEST_PROGRAM": "WindowServerTest", "NVMTL_WS_WAIT_COMPLETION": "trace-marks",
        "MARK_SUPPORT": "on", "NMFRAME_GATE": "on", "EXPECT_MARKS": "0", "EXPECT_COMPLETION": "0", "EXPECT_NO_MARK_PROBE": "1"}),
    ("trace gate transition is bounded", {"TEST_PROGRAM": "WindowServer", "NVMTL_WS_WAIT_COMPLETION": "trace-marks",
        "MARK_SUPPORT": "on", "NMFRAME_GATE": "off", "EXPECT_MARKS": "0", "EXPECT_COMPLETION": "1", "EXPECT_TRACE_READ": "1", "TEST_TRANSITION": "1"}),
]

with tempfile.TemporaryDirectory() as directory:
    source = Path(directory) / "test.m"
    binary = Path(directory) / "test"
    source.write_text(fixture)
    subprocess.run(["clang", "-fobjc-arc", "-fmodules", str(source), "-framework", "Foundation", "-o", str(binary)], check=True)
    for name, overrides in cases:
        env = os.environ.copy()
        for key in ("NVMTL_WS_WAIT_COMPLETION", "TEST_PROGRAM", "MARK_SUPPORT", "NMFRAME_GATE", "EXPECT_MARKS",
                    "EXPECT_COMPLETION", "EXPECT_TRACE_READ", "EXPECT_NO_MARK_PROBE", "TEST_TRANSITION"):
            env.pop(key, None)
        env.update(overrides)
        try:
            subprocess.run([str(binary)], env=env, check=True, capture_output=True, text=True)
        except subprocess.CalledProcessError as error:
            raise SystemExit(f"FAIL {name}:\n{error.stdout}{error.stderr}") from error
        print(f"PASS {name}")
