#!/usr/bin/env python3
"""Offline checks for the opt-in P010 fence-only timer and its event contract."""
import pathlib
import json
import shutil
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / "plugin/nvmtl_vk.c").read_text()
header = (root / "plugin/nvmtl_p010_fence_trace.h").read_text()
vk_header = (root / "plugin/nvmtl_vk.h").read_text()
gate_header = (root / "plugin/nvmtl_trace_gate.h").read_text()
failed = 0


def check(name, ok):
    global failed
    print(("ok   " if ok else "FAIL ") + name)
    failed += not ok


check("P010 tracing preserves 0/1 and can follow the kernel trace selector",
      'nvmtl_trace_gate_parse(getenv("NVMTL_P010_FENCE_TRACE"))' in source and
      "value == NVMTL_TRACE_GATE_KERNEL" in source and
      "nvmtl_shared_kernel_trace_enabled()" in source)
check("all kernel trace consumers share the throttled P010 sysctl sampler",
      "int nvmtl_shared_kernel_trace_enabled(void)" in source and
      "nvmtl_trace_gate_poll(&g_nvmtl_kernel_trace_gate" in source and
      'sysctlbyname("debug.nvaccel_nmframe_trace"' in source)
check("only explicit P010 tags enter the P010 event path",
      "tag->format != NVMTL_SURFACE_UPLOAD_P010" in source)
check("the public submit helper accepts the shared tag and route contract",
      "nvmtl_vk_submit_wait_traced_at" in vk_header and
      "const nvmtl_surface_upload_trace *trace, nvmtl_p010_fence_route route" in vk_header)
check("generic submits cannot inherit a P010 thread-local tag",
      "return nvmtl_vk_submit_wait_context_at(c, who, NULL);" in
      source[source.index("int nvmtl_vk_submit_wait_at("):source.index("static int nvmtl_vk_upload_submit_wait_at(")] and
      "static int nvmtl_vk_upload_submit_wait_at(nvk_cmdbuf *c, const char *who, nvmtl_p010_fence_context *trace)" in source)
check("the shared producer formatter is emitted as an NMFRAME OS log event",
      'nvmtl_p010_fence_format_event(line, sizeof line, &event)' in source and
      'os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT, "%{public}s", line)' in source)
check("both single-plane host and staging APIs preserve the old untagged APIs",
      "nvmtl_vk_image_write_host_traced" in vk_header and
      "nvmtl_vk_image_write_traced" in vk_header and
      "nvmtl_vk_image_write_host(q, img, base, row_bytes, bytes, cache);" in source and
      "nvmtl_vk_image_write(q, img, src, row_bytes);" in source)
pair_impl_start = source.index("static int nvmtl_vk_image_write_host_pair_impl(")
pair_impl_end = source.index("int nvmtl_vk_image_write_host_pair(", pair_impl_start)
pair_impl = source[pair_impl_start:pair_impl_end]
check("the paired host path records both planes and has one shared fence wait",
      pair_impl.count("nvmtl_vk_submit_wait_context_at(&cmd") == 1 and
      pair_impl.count("nvmtl_vk_submit_wait_at(&cmd") == 1 and
      "for (unsigned i = 0; i < 2; ++i)" in pair_impl)
legacy_pair = source[source.index("int nvmtl_vk_image_write_host_pair("):source.index("int nvmtl_vk_image_write_host_pair_traced(")]
traced_pair = source[source.index("int nvmtl_vk_image_write_host_pair_traced("):source.index("// A CPU-written IOSurface")]
check("the legacy pair API remains untagged while traced pre-submit failures are explicit",
      "nvmtl_vk_image_write_host_pair_impl(q, planes, base, bytes, cache, NULL)" in legacy_pair and
      "NVMTL_P010_FENCE_ROUTE_HOST" in traced_pair and
      "NVMTL_P010_FENCE_NOT_SUBMITTED" in traced_pair)
objc = (root / "plugin/NVMTLObjects.m").read_text()
pair_objc_start = objc.index("static BOOL nvmtl_upload_biplanar_pair(NVMTLCommandBuffer *cb, NVMTLTexture *t) {")
pair_objc_end = objc.index("\n}\n", pair_objc_start) + 3
pair_objc = objc[pair_objc_start:pair_objc_end]
pair_fallback_start = objc.index("static void nvmtl_surface_in_for_cb(")
pair_fallback_end = objc.index("\n}", pair_fallback_start) + 2
pair_fallback = objc[pair_fallback_start:pair_fallback_end]
check("paired tracing requires exact x420/xf20 and two planes, using the locked surface SID and seed",
      "surfaceFormat == 0x78343230u || surfaceFormat == 0x78663230u" in pair_objc and
      "IOSurfaceGetPlaneCount(surface) == 2" in pair_objc and
      "uploadTrace.sid = (uint32_t)IOSurfaceGetID(surface)" in pair_objc and
      "uploadTrace.seed = seed;" in pair_objc and
      "uploadTrace.plane = NVMTL_SURFACE_UPLOAD_PAIR;" in pair_objc)
check("the old pair call remains for NV12 and declined pairs fall back to both single-plane paths",
      "nvmtl_vk_image_write_host_pair(y->_q" in pair_objc and
      "nvmtl_vk_image_write_host_pair_traced(y->_q" in pair_objc and
      "nvmtl_upload_biplanar_pair(cb, r)) return;" in pair_fallback and
      "[t nvmtlSurfaceIn];" in pair_fallback)
surface_in_start = objc.index("- (void)nvmtlSurfaceIn {")
surface_in_end = objc.index("- (BOOL)nvmtlSurfaceOut", surface_in_start)
surface_in = objc[surface_in_start:surface_in_end]
check("P010 pair fallback records each real single-plane wait with y/uv identity",
      "uploadTrace.plane = r->_plane == 0 ? NVMTL_SURFACE_UPLOAD_Y : NVMTL_SURFACE_UPLOAD_UV;" in surface_in and
      "nvmtl_vk_image_write_host_traced" in surface_in and
      "nvmtl_vk_image_write_traced" in surface_in)

start = source.index("static int nvmtl_vk_submit_finish_traced(nvmtl_inflight *f, nvmtl_p010_fence_context *trace)\n{")
end = source.index("int nvmtl_vk_submit_finish(nvmtl_inflight *f)", start)
wait = source[start:end]
before = wait.find("trace_before = trace ? clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) : 0")
call = wait.find("wr = pvkWaitForFences")
after = wait.find("nvmtl_fence_wait_measure_add(&trace->wait, trace_before, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW))")
check("wait_ns brackets each Vulkan fence wait and excludes the rest of submit_finish",
      before >= 0 and call > before and after > call and "nvmtl_p010_fence_emit" in wait)
check("timeout_giveup is reserved for the actual give-up budget, not a concurrent loss",
      "timeout_giveup = 1;" in wait and
      "timeout_giveup ? NVMTL_P010_FENCE_TIMEOUT_GIVEUP : NVMTL_P010_FENCE_WAIT_ERROR" in wait)
check("async staging reports deferred first and retains trace through the actual finish wait",
      "NVMTL_P010_FENCE_DEFERRED" in source and
      "nvmtl_vk_submit_finish_traced(&au->infl, au->p010_trace.active ? &au->p010_trace : NULL)" in source)
store = source.index("nvmtl_asyncup_store(img, (uint64_t)(uintptr_t)au);")
published_return = source.index("return 0;", store)
async_submit = source.index("const int submit_rc = nvmtl_vk_submit_begin_at(c, &au->infl, \"tex upload async\")")
deferred_emit = source.index("nvmtl_p010_fence_emit(&deferred, NVMTL_P010_FENCE_DEFERRED", async_submit)
check("async trace is copied and emitted before publishing its handle, with no post-publish dereference",
      async_submit < deferred_emit < store < published_return and
      "nvmtl_p010_fence_context deferred = au->p010_trace;" in source[async_submit:store] and
      "au->" not in source[store:published_return])
submit = source.index("    if (g_state == 1) {\n        f->queue_submit_attempted = 1;", source.index("int nvmtl_vk_submit_begin_at("))
attempt = source.index("f->queue_submit_attempted = 1;", submit)
vk_submit = source.index("result = pvkQueueSubmit", attempt)
else_state = source.index("} else result = VK_ERROR_DEVICE_LOST;", submit)
check("queue_submit_attempted is set only on the branch that invokes vkQueueSubmit",
      submit < attempt < vk_submit < else_state)
check("stable result, route and plane labels are part of the tested header",
      all(name in header for name in ("success", "deferred", "not_submitted", "submit_error",
                                      "wait_error", "timeout_giveup", "staging_async", "pool_async",
                                      "snapshot_async", 'return "pair";')))
check("the C-tested gate helper owns its polling interval and shared state",
      "NVMTL_TRACE_GATE_KERNEL" in gate_header and
      "nvmtl_trace_gate_poll" in gate_header and "UINT64_C(200000000)" in gate_header)

compiler = shutil.which("clang") or shutil.which("cc")
check("a C compiler is available for the pure helper regression", bool(compiler))
if compiler:
    with tempfile.TemporaryDirectory(prefix="p010-fence-trace-") as tmp:
        binary = pathlib.Path(tmp) / "test"
        build = subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                               str(root / "tools/test_p010_fence_trace.c"), "-o", str(binary)],
                              text=True, capture_output=True)
        check("the timer, event-label, and kernel-gate C regression builds", build.returncode == 0)
        if build.returncode:
            print(build.stderr.rstrip())
        else:
            run = subprocess.run([str(binary)], text=True, capture_output=True)
            print(run.stdout.rstrip())
            check("the timer, event-label, and kernel-gate C regression passes", run.returncode == 0)
            if run.returncode:
                print(run.stderr.rstrip())
            sample = subprocess.run([str(binary), "--emit-event"], text=True, capture_output=True)
            check("C formats a complete NMFRAME sample event", sample.returncode == 0 and
                  sample.stdout.startswith("NMFRAME event=p010_fence "))
            if sample.returncode == 0:
                parsed = subprocess.run([sys.executable, "-B", str(root / "tools/p010_fence_trace.py")],
                                        input=sample.stdout, text=True, capture_output=True)
                try:
                    summary = json.loads(parsed.stdout)
                    group = summary["groups"][0]
                    contract_ok = (parsed.returncode == 0 and summary["successful_waits"] == 1 and
                                   group["route"] == "host" and group["plane"] == "y" and
                                   group["fence_calls"] == 3 and group["success_total_ns"] == 115)
                except (IndexError, KeyError, ValueError, TypeError):
                    contract_ok = False
                check("the offline Python summarizer accepts the exact C formatter output",
                      contract_ok)
                if not contract_ok:
                    print(parsed.stdout.rstrip())
                    print(parsed.stderr.rstrip())
            pair_sample = subprocess.run([str(binary), "--emit-pair-event"], text=True, capture_output=True)
            pair_parsed = subprocess.run([sys.executable, "-B", str(root / "tools/p010_fence_trace.py")],
                                         input=pair_sample.stdout, text=True, capture_output=True)
            try:
                pair_summary = json.loads(pair_parsed.stdout)
                pair_group = pair_summary["groups"][0]
                pair_contract_ok = (pair_sample.returncode == 0 and pair_parsed.returncode == 0 and
                                    pair_group["plane"] == "pair" and pair_group["route"] == "host" and
                                    pair_group["fence_calls"] == 3)
            except (IndexError, KeyError, ValueError, TypeError):
                pair_contract_ok = False
            check("the offline summarizer accepts one C-formatted paired-fence event", pair_contract_ok)
            if not pair_contract_ok:
                print(pair_parsed.stdout.rstrip())
                print(pair_parsed.stderr.rstrip())

print("all checks passed" if not failed else f"{failed} check(s) failed")
raise SystemExit(1 if failed else 0)
