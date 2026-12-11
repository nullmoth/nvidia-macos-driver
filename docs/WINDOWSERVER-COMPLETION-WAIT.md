# WindowServer GPU completion wait

This is a machine-local diagnostic policy for a reproducible WindowServer
playback or presentation problem. It does not change the shipped default. The
setting applies to WindowServer command buffers that use
`commitAndWaitUntilSubmitted`; it does not turn every Metal command buffer in
every application into a synchronous submission.

## Policy values

| `NVMTL_WS_WAIT_COMPLETION` | WindowServer behavior |
| --- | --- |
| unset | Use the existing kernel surface-mark path when the kernel accepts marks; otherwise wait for GPU completion. |
| `1` | Always wait for GPU completion and skip the kernel writer-mark path. |
| `trace-marks` | Always wait for GPU completion. Retain kernel writer marks only while the per-frame trace gate is enabled and the kernel accepts the mark probe. |

The `trace-marks` value requires a plugin build that implements this explicit
policy. On older builds, any present value only forces completion and bypasses
writer marks; `trace-marks` will not preserve frame lineage there. The
diagnostic mode fails closed: a missing, unreadable, or disabled trace gate
keeps the completion wait but does not publish writer marks.

The kernel trace gate and kernel surface-mark capability are separate. The
trace gate controls whether writer marks are allowed for frame attribution.
`debug.nvaccel_surface_gpu_on` and the `NVAccelSurfaceWait` property describe
the kernel's surface-mark/synchronization support; they are not per-frame trace
gates. A successful read of either capability does not by itself prove that
the current process is emitting frame records or that a frame reached a
physical display latch.

The HighDelay `85661d44` baseline does not define
`debug.nvaccel_nmframe_trace`. A matching diagnostic kernel must provide that
gate for `trace-marks` to retain writer marks. Without it, the policy still
waits for completion but reports no trace-mark attribution. Do not treat that
fallback as a successful frame-lineage test.

## Persistent host configuration

The driver reads `/Library/GPUBundles/nvmtl/nvrm610.conf` during plugin
initialization. Add exactly one value to the existing user block, preserving
other settings:

```text
# --- my settings, kept on update ---
NVMTL_WS_WAIT_COMPLETION=trace-marks
# --- end my settings ---
```

Use `NVMTL_WS_WAIT_COMPLETION=1` when completion waiting is wanted without
writer-mark tracing. Remove the setting to restore the shipped default; do not
set it to `0`, because the older policy treats any present value as a request
for completion waiting. A nonprivileged application that deliberately keeps
its own driver environment with `NVMTL_PROCESS_ENV=1` can override the
configuration file. WindowServer filters inherited driver variables, so use
the host configuration block for this system-wide policy.

The WindowServer policy is cached once per plugin process, and the
configuration file is read once during plugin initialization. The trace gate
and mark-acceptance probe are refreshed at most once per second. Reboot to
apply the configuration reliably, then confirm that WindowServer has a new
process identity and loaded the intended plugin. A logout/login only counts if
it actually creates a new WindowServer process. No driver reinstall or
kernel-cache rebuild is needed for a configuration-only change.

To roll back, remove the `NVMTL_WS_WAIT_COMPLETION` line from the user block and
reboot so the new WindowServer reads the default again.

## Verification and evidence

Before a `trace-marks` run, check that the test kernel exposes the frame-trace
gate and that it is on:

```sh
sysctl -n debug.nvaccel_nmframe_trace
```

If the OID is missing or reads `0`, the mode must stay on completion waiting
without writer marks. The plugin also probes whether NVAccel accepts surface
marks; this is a separate runtime capability check. Record its result and the
frame-trace gate state with the run. Keep per-frame tracing enabled for the
lineage capture, and compare decoder drops, display-queue drops, flips/latches,
and CPU as separate measures.

When diagnostic logging is enabled, the `trace-marks` policy reports
`WindowServer waits for GPU completion` and the writer-mark state. The
`active` state indicates that both the trace gate and kernel mark probe
succeeded. The `off` state indicates an absent or disabled gate, and
`unsupported` indicates that the kernel declined the probe. Recorded
swap/latch events establish whether a particular frame reached a display.

The source policy establishes which wait path is requested; it does not prove
that the forced wait improves frame delivery or CPU use. Treat those as
hardware results from matched runs. Do not infer a performance benefit from a
successful sysctl read, a writer-mark event, or a build alone. This document
records no performance claim for the forced-completion policy.

`NVMTL_DEBUG_WAIT_EACH=1` is a different diagnostic: it serializes all command
buffers and can change the workload. Do not use it as a substitute for this
WindowServer policy comparison.

The implementation and configuration precedence are documented in
[`NVMTLEventSync.m`](../plugin/NVMTLEventSync.m),
[`NVMTLObjects.m`](../plugin/NVMTLObjects.m), and
[`nvmtl_app_profile.h`](../plugin/nvmtl_app_profile.h).
