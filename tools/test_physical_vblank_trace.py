#!/usr/bin/env python3
"""Host fixture for bounded physical-vblank NMFRAME records and callback provenance."""
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
FB = ROOT / "kexts/NVRMFB/fb/nvrm-fb.cpp"
fb = FB.read_text()


def extract_function(source: str, marker: str) -> str:
    start = source.index(marker)
    opening = source.index("{", start)
    depth = 0
    state = "code"
    escaped = False
    for i in range(opening, len(source)):
        c = source[i]
        n = source[i + 1] if i + 1 < len(source) else ""
        if state == "line_comment":
            if c == "\n":
                state = "code"
        elif state == "block_comment":
            if c == "*" and n == "/":
                state = "code"
        elif state in ("string", "char"):
            if escaped:
                escaped = False
            elif c == "\\":
                escaped = True
            elif (state == "string" and c == '"') or (state == "char" and c == "'"):
                state = "code"
        elif c == "/" and n == "/":
            state = "line_comment"
        elif c == "/" and n == "*":
            state = "block_comment"
        elif c == '"':
            state = "string"
        elif c == "'":
            state = "char"
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return source[start:i + 1]
    raise AssertionError(f"unterminated function: {marker}")


slot_start = fb.index("struct NVRMFrameTraceSlot {")
slot_end = fb.index("// The traced flip path holds", slot_start)
vblank_helpers = fb[slot_start:slot_end]
hw_intr = extract_function(fb, "void NVRMNVDAFramebuffer::hwVblIntr(")
hw_deliver = extract_function(fb, "void NVRMNVDAFramebuffer::hwVblDeliver(")
timer = extract_function(fb, "void NVRMNVDAFramebuffer::vblFire(")
schedule = extract_function(fb, "void NVRMNVDAFramebuffer::scheduleCall(")
waiter = extract_function(fb, "bool NVRMNVDAFramebuffer::waitFlipDone(")

assert "NMFRAME event=physical_vblank t=%llu gpu=%u head=%u count=%llu epoch=%llu source=%s observation=%s" in vblank_helpers
assert "kNmFrameTraceVblankMax = 4096" in vblank_helpers
assert "if (!slots || head >= 8) return false;" in vblank_helpers
assert "traceActive ? mach_absolute_time() : 0" in hw_intr
assert "const UInt64 traceCount = traceActive" in hw_intr and ": 0;" in hw_intr
assert "nvrmFrameTraceVblankEmit" not in hw_intr and "IOLog(" not in hw_intr and "kprintf(" not in hw_intr, \
    "interrupt callback must only timestamp and queue; log emission belongs to deferred context"
assert "fHwVblTracePending = true" in schedule and schedule.index("fHwVblTracePending = true") < schedule.index("thread_call_enter")
assert "IOSimpleLockLockDisableInterrupt(me->fFlipCacheLock)" in hw_deliver
assert "nvrmFrameTraceVblankEmit" in hw_deliver and "\"hw\", \"interrupt_callback\"" in hw_deliver
fallback = timer[timer.index("if (!hwLive && me->fVbl.proc)"):]
assert "nvrmFrameTraceVblankEmit" in fallback and "\"timer\", \"timer_callback\"" in fallback
assert "nvrmFrameTraceVblankEmit" not in waiter, "latch polling time is not a physical-vblank observation"
assert "fHwVblTraceEpoch = (UInt64)OSAddAtomic64(1, &gNmFrameTraceVblankEpoch)" in fb

compiler = shutil.which("clang++") or shutil.which("c++")
if not compiler:
    raise SystemExit("physical vblank trace fixture requires clang++ or c++ on PATH")
harness = r'''#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
using UInt64 = unsigned long long;
using UInt32 = unsigned int;
using SInt32 = int;
using SInt64 = long long;
static SInt32 OSAddAtomic(SInt32 delta, volatile SInt32 *value) {
    return __atomic_fetch_add(value, delta, __ATOMIC_ACQ_REL);
}
static bool OSCompareAndSwap(UInt32 oldValue, UInt32 newValue, volatile UInt32 *value) {
    return __atomic_compare_exchange_n(value, &oldValue, newValue, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static void IOLog(const char *format, ...) {
    va_list args; va_start(args, format); std::vprintf(format, args); va_end(args);
}
static void kprintf(const char *, ...) {}
''' + vblank_helpers + r'''
int main() {
    NVRMFrameTraceSlot slots[8] = {};
    volatile SInt32 lines = 0;
    assert(!nvrmFrameTraceSlotActive(slots, 2));
    slots[2].flip = ~0ull;
    assert(!nvrmFrameTraceSlotActive(slots, 2));
    slots[2].flip = 101;
    assert(nvrmFrameTraceSlotActive(slots, 2));
    assert(!nvrmFrameTraceSlotActive(slots, 8));
    nvrmFrameTraceVblankEmit(&lines, 1000, 4, 2, 11, 7, "hw", "interrupt_callback");
    nvrmFrameTraceVblankEmit(&lines, 2000, 4, 2, 3, 7, "timer", "timer_callback");
    assert(lines == 2);
    assert(!nvrmFrameTraceClaimVblankLine(nullptr));
    lines = kNmFrameTraceVblankMax - 1;
    assert(nvrmFrameTraceClaimVblankLine(&lines));
    assert(lines == kNmFrameTraceVblankMax);
    assert(!nvrmFrameTraceClaimVblankLine(&lines) && "line count must saturate");
    assert(lines == kNmFrameTraceVblankMax);
}
'''
with tempfile.TemporaryDirectory(prefix="physical-vblank-") as directory:
    cpp = Path(directory) / "fixture.cpp"
    binary = Path(directory) / "fixture"
    cpp.write_text(harness)
    subprocess.run([compiler, "-std=c++17", "-O0", str(cpp), "-o", str(binary)], check=True)
    output = subprocess.run([str(binary)], check=True, capture_output=True, text=True).stdout

rows = [dict(part.split("=", 1) for part in line.split()[1:])
        for line in output.splitlines() if line.startswith("NMFRAME event=")]
assert rows == [
    {"event": "physical_vblank", "t": "1000", "gpu": "4", "head": "2", "count": "11",
     "epoch": "7", "source": "hw", "observation": "interrupt_callback"},
    {"event": "physical_vblank", "t": "2000", "gpu": "4", "head": "2", "count": "3",
     "epoch": "7", "source": "timer", "observation": "timer_callback"},
], f"unexpected vblank evidence rows: {rows!r}"
print("PASS per-head bounded hw/timer vblank records, callback provenance, and latch separation")
