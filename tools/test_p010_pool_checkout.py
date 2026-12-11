#!/usr/bin/env python3
"""Build/run a two-process P010 IOSurface-pool checkout race proof on macOS.

The C probe calls the exact marker-clear and marker-match helpers extracted
from the decoder and Metal binding sources. Source-order checks pin the
production retry/seal and reader revalidation around those helpers. By default
build artifacts live in a temporary directory; pass --output-dir to retain them.
"""
from __future__ import annotations

import hashlib
import pathlib
import re
import subprocess
import sys
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[1]
DECODER = ROOT / "vendor/nvenc/vt/nvencvt_dec.c"
MARKER_HEADER = ROOT / "vendor/nvenc/vt/nvencvt_p010_marker.h"
READER = ROOT / "plugin/NVMTLObjects.m"
PROBE = ROOT / "tools/test_p010_pool_checkout.m"


def sha256(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def extract_function(source: str, signature: str) -> str:
    start = source.find(signature)
    if start < 0:
        raise SystemExit(f"production helper not found: {signature}")
    brace = source.find("{", start)
    if brace < 0:
        raise SystemExit(f"production helper has no body: {signature}")
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start:index + 1]
    raise SystemExit(f"unterminated production helper: {signature}")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"FAIL source contract: {message}")


def check_production_order() -> tuple[str, str, str]:
    decoder = DECODER.read_text()
    reader = READER.read_text()
    marker_helper = extract_function(decoder, "static uint64_t nvencvt_p010_pool_marker(")
    clear_helper = extract_function(decoder, "static bool clear_p010_pool_marker(")
    reader_helper = extract_function(reader, "static BOOL nvmtl_p010_pool_marker_matches(")
    checkout = extract_function(decoder, "static OSStatus output_buffer(")
    binding = extract_function(reader, "static nvmtl_p010_upload_result nvmtl_p010_upload_locked(")
    out_copy = extract_function(decoder, "static void out_copy(")
    lease_impl_start = reader.find("@implementation NVMTLP010FrameLease")
    require(lease_impl_start >= 0, "reader lease implementation exists")
    lease_impl = reader[lease_impl_start:]
    lease_init = extract_function(lease_impl, "- (instancetype)initWithSurface:")
    lease_release = extract_function(lease_impl, "- (void)releaseSurfaceUseCount")

    loop = checkout.find("for (unsigned attempt = 0; attempt < 4; attempt++)")
    create = checkout.find("CVPixelBufferPoolCreatePixelBuffer(NULL, pool, pb)", loop)
    clear = checkout.find("if (clear_p010_pool_marker(*pb))", create)
    release = checkout.find("CVPixelBufferRelease(*pb)", clear)
    null_pb = checkout.find("*pb = NULL", release)
    retry = checkout.find("continue", null_pb)
    pooled = checkout.find("*pooled = true", retry)
    return_status = checkout.find("return status", pooled)
    fallback = checkout.find("CVPixelBufferCreate(NULL, w, h, s->pf, a, pb)", return_status)
    require(min(loop, create, clear, release, null_pb, retry, pooled, return_status, fallback) >= 0,
            "checkout loop contains all expected operations")
    require(loop < create < clear < release < null_pb < retry < pooled < return_status < fallback,
            "marked PB is cleared, returned and retried before it can be handed to the decoder")
    require("if (clear_p010_pool_marker(*pb))" in checkout,
            "marker invalidation is unconditional at pool checkout and format-gated by its helper")
    require("IOSurfaceGetPlaneCount(surface) != 2" in clear_helper and
            "kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange" in clear_helper and
            "kCVPixelFormatType_420YpCbCr10BiPlanarFullRange" in clear_helper,
            "marker invalidation helper accepts only two-plane P010 IOSurfaces")
    require(checkout.count("for (unsigned attempt = 0; attempt < 4; attempt++)") == 1,
            "marked checkout retry limit is four")
    require("CVPixelBufferCreate(NULL, w, h, s->pf, a, pb)" in checkout and "return r;" in checkout,
            "exhausted marked retries fall through to a fresh unpooled output buffer")
    require("CVPixelBufferLockBaseAddress" not in checkout and "hevcdec_read_nv12" not in checkout,
            "checkout helper does not write decoded bytes before invalidation completes")

    matches = [m.start() for m in re.finditer("nvmtl_p010_pool_marker_matches\\(t->_surf, seed\\)", binding)]
    frame_lease = binding.find("NVMTLP010FrameLease *frame =")
    direct = binding.find("nvmtl_vk_image_copy_p010_source_planes_async")
    seed_recheck = binding.find("IOSurfaceGetSeed(t->_surf) != seed")
    require(len(matches) == 2 and frame_lease >= 0 and seed_recheck >= 0 and direct >= 0,
            "reader has two marker checks around its retained surface lease")
    require("IOSurfaceIncrementUseCount(surface)" in lease_init and "_counted = YES" in lease_init,
            "production reader lease increments the IOSurface use count")
    require("if (_counted)" in lease_release and "IOSurfaceDecrementUseCount(_surface)" in lease_release,
            "production reader lease decrements the use count exactly once")
    require(matches[0] < frame_lease < seed_recheck < matches[1] < direct,
            "direct upload is reachable only after marker and seed revalidation under use-count lease")
    require("[frame releaseSurfaceUseCount]" in binding[matches[1]:],
            "failed second marker check releases the lease before snapshot fallback")

    decoder_marker = "IOSurfaceSetValue(p010_surface, CFSTR(NVENCVT_P010_POOL_MARKER_KEY), value)"
    write = out_copy.find("hevcdec_read_nv12(s->hevc")
    mark = out_copy.find(decoder_marker)
    require(write >= 0 and mark > write and out_copy.find("CVPixelBufferUnlockBaseAddress(pb, 0)") < mark,
            "producer writes/unlocks frame bytes before publishing the matching marker")
    return marker_helper, clear_helper, reader_helper


def run(output_dir: pathlib.Path) -> int:
    output_dir.mkdir(parents=True, exist_ok=True)
    marker_helper, clear_helper, reader_helper = check_production_order()
    helper_header = output_dir / "p010_pool_checkout_helpers.h"
    helper_header.write_text(
        "#pragma once\n"
        "#include <stdbool.h>\n"
        "#include <CoreVideo/CoreVideo.h>\n"
        "#include <IOSurface/IOSurface.h>\n"
        "#define NVENCVT_P010_POOL_MARKER_KEY \"org.nvmtl.p010.pool-frame.v1\"\n\n"
        + marker_helper + "\n\n" + clear_helper + "\n\n" + reader_helper + "\n"
    )
    binary = output_dir / "test_p010_pool_checkout"
    log = output_dir / "test_p010_pool_checkout.log"
    command = [
        "xcrun", "clang", "-std=gnu11", "-O2", "-fobjc-arc",
        "-Wall", "-Wextra", "-Werror",
        "-I", str(output_dir), "-I", str(MARKER_HEADER.parent),
        str(PROBE), "-framework", "Foundation", "-framework", "CoreVideo",
        "-framework", "IOSurface", "-o", str(binary),
    ]
    build = subprocess.run(command, text=True, capture_output=True)
    if build.returncode:
        sys.stderr.write(build.stdout + build.stderr)
        return build.returncode
    run = subprocess.run([str(binary)], text=True, capture_output=True, timeout=35)
    report = [
        f"decoder_sha256={sha256(DECODER)}",
        f"reader_sha256={sha256(READER)}",
        f"probe_sha256={sha256(PROBE)}",
        f"extracted_helpers_sha256={sha256(helper_header)}",
        "source_order_contract=PASS",
        f"build_command={' '.join(command)}",
        f"build_stdout={build.stdout.strip() or '(empty)'}",
        f"build_stderr={build.stderr.strip() or '(empty)'}",
        f"runtime_exit={run.returncode}",
        run.stdout.rstrip(),
        run.stderr.rstrip(),
    ]
    log.write_text("\n".join(report).rstrip() + "\n")
    print("\n".join(report))
    return run.returncode


def main() -> int:
    if sys.platform != "darwin":
        raise SystemExit("this probe requires macOS CoreVideo and IOSurface")
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=pathlib.Path,
                        help="retain the generated helper, binary, and run log here")
    args = parser.parse_args()
    if args.output_dir:
        return run(args.output_dir.expanduser().resolve())
    with tempfile.TemporaryDirectory(prefix="p010-pool-checkout-") as temporary:
        return run(pathlib.Path(temporary))


if __name__ == "__main__":
    raise SystemExit(main())
