#!/usr/bin/env python3
"""Exercise the production utilization admission and retry code with a fake clock."""
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / "kexts/NVRM/NVRM.cpp").read_text()
function_start = source.index("IOReturn NVRM::callPlatformFunction(")
body_start = source.index(
    "        if (!sample || sample->version != NVRM_UTILIZATION_ABI_VERSION)",
    function_start,
)
body_end = source.index("\n    }", body_start)
body = source[body_start:body_end]


def declaration(name: str) -> str:
    match = re.search(rf"^[ \t]*static const [^;\n]*\b{name}\s*=\s*[^;]+;", source, re.MULTILINE)
    if not match:
        raise RuntimeError(f"Missing production declaration for {name}")
    return match.group(0)


constants = "\n".join(
    declaration(name) for name in ("kUtilSlowNs", "kUtilStopNs", "kUtilRetrySeconds")
)
fixture = r"""
#include <cstdint>
#include <cstdio>
#include <initializer_list>
using SInt32 = int32_t;
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnIOError, kIOReturnNotReady, kIOReturnBadArgument,
       kGpuPmSuspended, kGpuPmRunning };
static constexpr uint32_t NVRM_UTILIZATION_ABI_VERSION = 1;
static constexpr uint32_t kSecondScale = 1000000000u;
static constexpr uint64_t kSecondNs = 1000000000ull;
struct Sample { uint32_t version = NVRM_UTILIZATION_ABI_VERSION; };

static uint64_t clockTicks, queryDurationNs;
static bool queryAnswer = true, pmGateOpen = true;
static unsigned queryCount, lockDepth, pmAdmissions, pmExits, deadlineCalls;
static unsigned runtimeErrors, failures;

static void IOLockLock(void *) { ++lockDepth; }
static void IOLockUnlock(void *) {
    if (lockDepth == 0) ++runtimeErrors;
    else --lockDepth;
}
static SInt32 OSAddAtomic(SInt32, volatile SInt32 *value) { return *value; }
static bool OSCompareAndSwap(SInt32 oldValue, SInt32 newValue, volatile SInt32 *value) {
    if (*value != oldValue) return false;
    *value = newValue;
    return true;
}
static uint64_t mach_absolute_time() { return clockTicks; }
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *nanoseconds) {
    *nanoseconds = ticks;
}
[[maybe_unused]] static void clock_interval_to_deadline(uint32_t seconds, uint32_t scale,
                                                        uint64_t *deadline) {
    if (scale != kSecondScale) ++runtimeErrors;
    *deadline = clockTicks + static_cast<uint64_t>(seconds) * scale;
    ++deadlineCalls;
}
static bool nv_xnu_pm_try_enter(int *counted) {
    *counted = 0;
    if (!pmGateOpen) return false;
    *counted = 1;
    ++pmAdmissions;
    return true;
}
static void nv_xnu_pm_exit(int counted) {
    if (lockDepth || counted != 1) ++runtimeErrors;
    ++pmExits;
}
static bool nvrm_query_utilization(unsigned, void **, Sample *) {
    if (lockDepth != 1) ++runtimeErrors;
    ++queryCount;
    clockTicks += queryDurationNs;
    return queryAnswer;
}

#define LOG(...) ((void)0)
@@CONSTANTS@@
struct Device {
    volatile SInt32 fUtilizationStopping = 0;
    uint64_t fUtilizationRetryAfter = 0;
    bool inactive = false, fAdapter = true;
    uint32_t fPassDone = 2;
    volatile SInt32 fGpuPm = kGpuPmRunning;
    void *fUtilizationLock;
    void *fUtilizationState = nullptr;
    struct { unsigned gpu_id = 1; } fNv;

    Device() : fUtilizationLock(this) {}
    bool isInactive() { return inactive; }
    IOReturn query(Sample *sample) {
@@BODY@@
    }
};

static void check(bool ok, const char *message) {
    if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", message); }
}
static IOReturn query(Device &device, Sample *sample, IOReturn expected, const char *message) {
    IOReturn actual = device.query(sample);
    check(actual == expected, message);
    return actual;
}
static void no_rm(Device &device, Sample *sample, const char *message) {
    unsigned before = queryCount;
    query(device, sample, kIOReturnNotReady, message);
    check(queryCount == before, "blocked sample does not call RM");
}

static void moderate_slow_sequence(bool answer, const uint64_t *durations, unsigned count) {
    Device device;
    Sample sample;
    const IOReturn expected = answer ? kIOReturnSuccess : kIOReturnIOError;
    uint64_t previousDeadline = 0;
    for (unsigned i = 0; i < count; ++i) {
        queryAnswer = answer;
        queryDurationNs = durations[i];
        unsigned before = queryCount;
        query(device, &sample, expected, "moderate slow query keeps its success or error result");
        uint64_t completion = clockTicks;
        uint64_t deadline = completion + static_cast<uint64_t>(kUtilRetrySeconds) * kSecondNs;
        check(device.fUtilizationRetryAfter == deadline &&
              OSAddAtomic(0, &device.fUtilizationStopping) == 0,
              "moderate slow query schedules cooldown 30 s after completion");
        check(queryCount == before + 1 && deadline > previousDeadline,
              "repeated moderate slows extend cooldown without a permanent stop");
        no_rm(device, &sample, "cooldown blocks an immediate retry");
        clockTicks = deadline - 1;
        no_rm(device, &sample, "cooldown remains active one tick before deadline");
        clockTicks = deadline;
        previousDeadline = deadline;
    }

    queryAnswer = true;
    queryDurationNs = 100000000ull;
    unsigned before = queryCount;
    query(device, &sample, kIOReturnSuccess, "valid fast sample resumes at exact deadline");
    check(queryCount == before + 1 && device.fUtilizationRetryAfter == 0 &&
          OSAddAtomic(0, &device.fUtilizationStopping) == 0,
          "fast valid sample clears cooldown");

    clockTicks += kSecondNs;
    before = queryCount;
    query(device, &sample, kIOReturnSuccess, "normal 1 s poll follows recovery");
    check(queryCount == before + 1 && device.fUtilizationRetryAfter == 0,
          "normal polling remains available after recovery");
}

int main() {
    static_assert(kUtilSlowNs == 500000000ull, "unexpected slow-query boundary");
    static_assert(kUtilStopNs == 3000000000ull, "unexpected hard-stop boundary");
    static_assert(kUtilRetrySeconds == 30, "unexpected cooldown length");
    Sample sample;

    Device normal;
    queryAnswer = true;
    queryDurationNs = kUtilSlowNs;
    unsigned before = queryCount;
    query(normal, &sample, kIOReturnSuccess, "exactly 500 ms succeeds");
    query(normal, &sample, kIOReturnSuccess, "exactly 500 ms remains retryable");
    check(queryCount == before + 2 && normal.fUtilizationRetryAfter == 0 &&
          OSAddAtomic(0, &normal.fUtilizationStopping) == 0,
          "exactly 500 ms does not cool down or stop sampling");

    Device fastFailure;
    queryAnswer = false;
    queryDurationNs = 100000000ull;
    before = queryCount;
    query(fastFailure, &sample, kIOReturnIOError, "fast failure keeps its error result");
    query(fastFailure, &sample, kIOReturnIOError, "fast failure remains retryable");
    check(queryCount == before + 2 && fastFailure.fUtilizationRetryAfter == 0 &&
          OSAddAtomic(0, &fastFailure.fUtilizationStopping) == 0,
          "fast failures do not cool down or stop sampling");

    const uint64_t moderateDurations[] = {505000000ull, 548000000ull, 596000000ull};
    moderate_slow_sequence(true, moderateDurations, 3);
    moderate_slow_sequence(false, moderateDurations, 3);

    for (uint64_t duration : {kUtilStopNs, kUtilStopNs + 1}) {
        Device stopped;
        queryAnswer = duration == kUtilStopNs;
        queryDurationNs = duration;
        before = queryCount;
        IOReturn expected = queryAnswer ? kIOReturnSuccess : kIOReturnIOError;
        query(stopped, &sample, expected, "hard-stop query returns its actual result");
        check(queryCount == before + 1 && OSAddAtomic(0, &stopped.fUtilizationStopping) == 1,
              "queries lasting at least 3 s set the hard stop");
        no_rm(stopped, &sample, "hard stop blocks subsequent RM calls");
    }

    Device inactive;
    inactive.inactive = true;
    no_rm(inactive, &sample, "inactive service does not call RM");
    Device suspended;
    suspended.fGpuPm = kGpuPmSuspended;
    no_rm(suspended, &sample, "suspended GPU does not call RM");
    Device stopping;
    stopping.fUtilizationStopping = 1;
    no_rm(stopping, &sample, "stopping service does not call RM");
    Device closedGate;
    pmGateOpen = false;
    no_rm(closedGate, &sample, "closed PM gate does not call RM");
    pmGateOpen = true;

    check(runtimeErrors == 0 && lockDepth == 0 && pmAdmissions == pmExits,
          "locks and PM references are released on every admitted path");
    check(deadlineCalls >= 6, "moderate slow queries schedule cooldown deadlines");
    std::printf("%u failures\n", failures);
    return failures ? 1 : 0;
}
"""
fixture = fixture.replace("@@CONSTANTS@@", constants).replace("@@BODY@@", body)


def compile_and_run(directory: Path, name: str, snippet: str) -> subprocess.CompletedProcess[str]:
    cpp = directory / f"{name}.cpp"
    binary = directory / name
    cpp.write_text(fixture.replace(body, snippet))
    subprocess.run(
        ["xcrun", "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(binary)],
        check=True,
    )
    return subprocess.run([str(binary)], capture_output=True, text=True)


legacy_body, replacements = re.subn(
    r"\} else if \(elapsedNs > kUtilSlowNs\) \{.*?\n            \}",
    "} else if (elapsedNs > kUtilSlowNs) {\n"
    "                OSCompareAndSwap(0, 1, &fUtilizationStopping);\n"
    "            }",
    body,
    count=1,
    flags=re.DOTALL,
)
if replacements != 1:
    raise RuntimeError("Could not build the original 500 ms cutoff control")

with tempfile.TemporaryDirectory(prefix="utilization-recovery-") as temporary:
    temporary = Path(temporary)
    production = compile_and_run(temporary, "production", body)
    if production.returncode != 0:
        raise AssertionError(production.stdout + production.stderr)
    print("PASS: production cooldown, recovery, and hard-stop policy")

    control = compile_and_run(temporary, "original-500ms-cutoff", legacy_body)
    if control.returncode == 0 or "FAIL: moderate slow query schedules cooldown" not in control.stderr:
        raise AssertionError(control.stdout + control.stderr)
    print("PASS: original 500 ms cutoff is rejected by regression control")
