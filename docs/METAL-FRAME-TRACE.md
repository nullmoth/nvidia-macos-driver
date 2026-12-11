# Trace a Metal video frame to a display head

Use a short capture from one boot with the instrumented Metal plugin, NVAccel and NVRMFB. Each observed primary-surface flip has a JSON row for its physical head. A mirrored output can produce a second row for the same source frame. The report also retains copies and source frames with incomplete evidence. Each source carries a media timestamp (`pts / scale`, in seconds, within `epoch`). Event `t` values use `mach_absolute_time()` ticks on the capture machine. Use `mach_timebase_info` to convert differences between those ticks to elapsed time.

## Capture on a test system

Tracing defaults to off. For a later hardware capture, set `NVMTL_FRAME_TRACE=1` in the user settings block of `/Library/GPUBundles/nvmtl/nvrm610.conf` before the compositor and player initialize the plugin. A single test process can instead keep its own setting with `NVMTL_PROCESS_ENV=1`. Enable the kernel records for the capture with `sudo sysctl -w debug.nvaccel_nmframe_trace=1`. Change this sysctl while WindowServer has no pending GPU surface marks. A busy transition returns `EBUSY`. An evicted or timed-out surface remains ineligible until it sends READY. If the overflow table also fills, writer attribution stays unavailable for the rest of that boot. Each kernel trace interval reserves at most 4,096 request cookies, so start the capture just before the segment of interest. Both the rendering process and the compositor must trace to follow an intermediate surface between them.

For a long playback test, set `NVMTL_FRAME_TRACE=kernel` before launching the instrumented compositor and decoder. Both follow `debug.nvaccel_nmframe_trace` during the session. Allow a fraction of a second at each transition for the cached setting to update. Measure steady-state CPU and display-queue drops with the switch at zero, and report intervals with tracing enabled separately.

Capture unified log messages before starting playback, including the info level for the VT source hook.

```sh
log stream --style compact --level info --predicate 'eventMessage CONTAINS "NMFRAME "' > frames.log
```

Build the controlled probe on the test machine and use the path to a movie. The probe draws in a visible window. It prefers a display-capable NVIDIA Metal device, and its start record names the selected device.

```sh
xcrun --sdk macosx clang -fobjc-arc -fmodules -arch x86_64 -mmacosx-version-min=10.15 \
    -Wno-deprecated-declarations tools/video/metal_frame_probe.m -o /tmp/metal-frame-probe \
    -framework AppKit -framework AVFoundation -framework CoreVideo -framework CoreMedia \
    -framework IOSurface -framework Metal -framework QuartzCore -framework IOKit
NVMTL_PROCESS_ENV=1 NVMTL_FRAME_TRACE=1 /tmp/metal-frame-probe /path/to/movie.mov --frames 120
```

With tracing enabled, a display copy can wait up to 250 µs for an already-ready
writer group to publish. The copy keeps the same group cookie across the wait.
Timeout, abort and supersession leave its writer unattributed. GPU readiness
and other IOSurface waiters keep their existing synchronization.

Stop the capture after a short playback segment, disable the kernel trace with `sudo sysctl -w debug.nvaccel_nmframe_trace=0`, and remove the plugin setting before the next launch. An incomplete capture can still identify which stage supplied evidence.

```sh
python3 tools/metal_frame_trace.py frames.log > frames.jsonl
python3 tools/metal_frame_trace.py --source probe frames.log > probe-frames.jsonl
```

## Summarize refresh timing per head

Run the offline report on either a raw `frames.log` or a `postboot` capture directory. Supply each display head's verified panel rate when the trace does not contain physical vblank events:

```sh
python3 tools/metal_frame_deadline.py /path/to/postboot-capture/frames.log \
    --timebase 1/1 \
    --head-refresh 0=60 --head-refresh 1=60 > head-timing.json
```

On macOS, the tool reads the current host's mach timebase when `--timebase` is omitted. For a log captured on another host, pass that capture host's `NUM/DEN` timebase explicitly. A postboot capture directory or `--reachability` file supplies the capture's timebase and phase gates. Neighboring exact-witness JSON files are joined automatically. `--witness` and `--trace-jsonl` accept additional single-frame evidence.

Use `--head-refresh HEAD=HZ` for one GPU or `--head-refresh GPU:HEAD=HZ` when GPU IDs are available. Do not copy the example `1/1` timebase literally unless it matches the capture host's `mach_timebase_info` result.

The report requires matching head, flip, IOSurface, writer and pipe values across copy, swap and latch events. It joins WindowServer's writer handoff to a successful GPU completion by session, command buffer, part and submit sequence. Exact witness rows receive their verified PTS. Full `metal_frame_trace.py` JSONL may add per-endpoint source sets, including multi-source rows. Phase totals remain aggregate counts.

Each head's `late_rows` contains the full extracted set, sorted by observed swap-to-latch delay. Rows preserve unknown PTS attribution when there is no unique source join. The report also gives the paired-flip denominator, valid-copy count, and missing or conflicting evidence counts.

`latch.t` is the observed latch record. A supplied panel rate only estimates whether swap-to-latch exceeded one panel period. `physical_vblank source=hw observation=interrupt_callback` records an interrupt-callback timestamp, not the requested target-vblank timestamp. Matching its count to a swap and latch provides a callback-count proxy; each late row marks the hard deadline as unrecorded. It only joins events within one framebuffer `epoch` (or a locally detected count-reset segment for older logs). Count gaps and timer callbacks never establish elapsed or missed physical refreshes. `source=timer` ticks are summarized separately. P010 fence durations are summarized only when fence events include `wait_ns`; absent events remain unmeasured.

For a single window spanning two displays, capture one fixed layout at a time. To find where the secondary head loses the video input, select the decoder process and the KMS head from that capture:

```sh
python3 tools/metal_frame_frontier.py --raw frames.log --source-pid "$decoder_pid" --origin vt --head "$kms_head"
```

The frontier shows the inputs to paired swaps and latches, their upstream surfaces, and which reads lack a recorded writer. Its topology deliberately ignores timing and generations. An empty intersection locates a missing dependency. For a positive PTS claim, use the generation-checked paths in `metal_frame_trace.py` and match the physical head's copy or writer check, swap and latch. A CoreMedia display clock can identify which screen paces the layer, but carries no per-head frame identity.

The instrumented NVEncVT decoder reads `NVMTL_FRAME_TRACE` from its process environment at session creation. It emits `source origin=vt` for its output sample and IOSurface when its trace setting is enabled. The controlled playback probe emits `origin=probe` for the actual AVAssetReader pixel buffer it displays. This supplies sample timestamps on systems using a decoder without the VT hook. Select one source when both producers describe a surface in the same capture. Other players or decoders need to expose a PTS and surface at their own output boundary for a matching source record.

## Read a frame

- `source` records the source session, frame ID, PTS, IOSurface ID and seed. A positive timescale is required. The source surface can differ from both the WindowServer intermediate and the final scanout surface.
- `edge` names the source and destination surface and plane for a draw or copy. For an already published intermediate, the analyzer checks its generation, successful GPU completion, and publication before consumption. A probe can observe the same version immediately after format conversion. Across processes, use the published surface version as evidence.
- For a standalone, single-plane 2D GPU-private texture, the process and plugin session scope its allocation ID. Within a submitted command-buffer part, a read names the producer draw and content generation. Across command buffers the analyzer accepts a first-generation full texture blit only when the producer GPU fence completed before the consumer bound the texture, both submissions have ordered queue sequences, and the allocation still has that generation at the consumer fence (`tex_read_check`). Unsupported aliases, missing credentials and invalidated contents leave a gap.
- `surface_info` describes an IOSurface backing used by a traced command buffer. It records the surface ID, plane, storage pixel format, full image dimensions and plane count. These fields help distinguish a decoded video plane from an intermediate RGB surface when there is no recorded producer. The analyzer uses resource identities and observed operations to attribute a PTS.
- WindowServer can bind an intermediate before its producer has published the new IOSurface seed. In this case the edge captures the pending producer's command buffer and part from the backing used by the consumer. `gpu_done` and `write` carry the Vulkan queue and submission sequence. Compare sequences within one process and plugin session. A failed submit, ambiguous writer or intervening overwrite leaves a gap. Command-buffer IDs alone do not establish GPU execution order.
- The final WindowServer `mark` ties a surface and kernel writer token to its command buffer. A true `swap` records NVKMS acceptance for a physical head. `latch` records the CPU observation that this head's primary plane finished the same request. Match both to the same flip cookie, final surface and writer. In the direct path the writer must survive through latch. `pipe` identifies the originating accelerator pipe, which may drive a different numbered KMS head or several mirrored heads.
- The GeekAudio private-buffer presenter records its copy interval, the source writer checked across that copy, and the destination head and cookie. The source contribution is evaluated when the private copy reads it. A subsequent write to the original surface cannot become part of an earlier copy. The result row includes the original `copy_begin`, `buffered_copy` and `copy_check` records. `op=private_vram_copy` identifies the completed GPU transfer and `op=private_cpu_mapped_copy` identifies the mapped CPU copy. The destination still needs a matching accepted swap and latch. A copy into an already active aperture has no separate flip. Its `copy_without_flip` row retains the copy observation, pipe, and available head mapping.
- `physical_vblank` records a per-head NVKMS vblank callback observed while a traced flip cookie is live. `source=hw observation=interrupt_callback` is the registered hardware callback; `t` is sampled with `mach_absolute_time()` inside the callback after the tracked-slot check. NVKMS also passes a timestamp argument, but this build has no ABI definition for its clock domain, so it is not used. The record proves a hardware callback was observed at that Mach tick; it does not claim an exact raster edge or panel scanout time. `source=timer observation=timer_callback` marks software fallback pacing and is not hardware-refresh evidence. Match by `gpu`, KMS `head`, and `epoch`; `count` is a monotonic callback sequence while traced slots are live, within that framebuffer object's lifetime. The deferred worker can coalesce records, and callbacks outside an active traced slot are not counted or logged, so count gaps do not provide missing timestamps. Duplicate kernel log sinks are deduplicated by the event identity. The per-framebuffer trace is capped at 4,096 vblank records. A `latch` remains the time the CPU observed the primary plane as no longer pending; it must not be treated as a hardware vblank target.
- `linked` identifies one source frame. `partial` retains a proven source path and gaps on other inputs. `multiple_sources` retains distinct source frames that contributed bound inputs. The paths describe GPU bindings and completions. Occlusion, overwrites and shader selection affect which pixels are visible. `incomplete` retains a flip without a demonstrated PTS path. An `unlinked_source` row can still contain `direct_reads` from the player or compositor. Missing events and unsupported upload or composition paths should remain visible in the report.

Use `writer_handoff` to verify a shared-VRAM output that had multiple WindowServer writers. The event identifies the final published part and submission sequence. A managed aperture copy reports its measured copy interval and the framebuffer's KMS head as `copy_without_flip`. The buffered copy path requires a matching physical swap and latch.

During a traced WindowServer upload, join `p010_upload` to the decoder’s `source` record by IOSurface ID, seed and event order. The upload route distinguishes direct reads of a leased decoder-pool surface from an owned pixel snapshot. Keep the source session, media timestamp and time epoch when following this input through each head’s independent copy, swap and latch.

## Time the P010 upload fence

Set `NVMTL_P010_FENCE_TRACE=1` in the plugin's user settings to collect P010 upload waits continuously. Set it to `kernel` to follow `debug.nvaccel_nmframe_trace`, or to `0` to disable it. The option defaults to off and the `kernel` setting is sampled at most once every 200 ms through a shared gate. For a process launched from a shell, use `NVMTL_PROCESS_ENV=1 NVMTL_P010_FENCE_TRACE=1` or `NVMTL_PROCESS_ENV=1 NVMTL_P010_FENCE_TRACE=kernel`. Capture the same `NMFRAME` log while feeding actual 10-bit bi-planar input to the plugin.

`p010_fence` records carry the process, IOSurface ID, seed, and plane observed at upload. The plugin recognizes the two-plane 10-bit video-range (`x420`) and full-range (`xf20`) formats. `t` is in Mach ticks. `wait_ns` counts elapsed nanoseconds inside the Vulkan fence wait calls for that upload. `calls` includes retries. Allocation, CPU copies, queue submission and waits for other work have their own costs outside this interval. The paired host upload reports one `pair` record for its single shared fence. A fallback to individual uploads reports `y` and `uv` separately. A deferred staging submit has zero calls at submission and reports the measured wait when the transfer is retired.

```sh
python3 tools/p010_fence_trace.py frames.log
python3 tools/p010_fence_trace.py --pid 123 frames.log
```

The `pool_async` and `snapshot_async` routes retire on a background worker. Their fence timing measures resource lifetime on that worker. To measure caller blocking, time the texture binding on the calling thread.

The report groups results by transfer route and plane. It lists outcome counts and fence calls, and reports total, median, 95th percentile and maximum duration for successful waits. Percentiles use nearest rank. A capture with no observed waits has no measured latency. Use the per-record surface identity when looking up a corresponding frame in the raw trace.

Run the offline presentation and timing checks with these commands.

```sh
python3 -B tools/test_metal_frame_trace.py
python3 -B tools/test_metal_frame_sources.py
python3 -B tools/test_metal_frame_frontier.py
python3 -B tools/test_metal_frame_private_handoff.py
python3 -B tools/test_p010_fence_trace.py
python3 -B tools/test_p010_fence_summary.py
```
