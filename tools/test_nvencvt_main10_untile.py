#!/usr/bin/env python3
"""Guard the adaptive 4K HEVC Main10 copy-out path.

The normal untile path remains the fallback. The two-worker retry is limited
to aligned 4K 10-bit 4:2:0 on AVX2 hosts and requires producer backpressure;
output prefetch alone must not increase CPU use.
"""

import pathlib
import sys


root = pathlib.Path(__file__).resolve().parents[1]
block = (root / "vendor/nvenc/src/blocklinear.c").read_text()
hevc = (root / "vendor/nvenc/src/hevcdec.c").read_text()
vt = (root / "vendor/nvenc/vt/nvencvt_dec.c").read_text()

fails = 0


def check(name, ok):
    global fails
    print(("ok   " if ok else "FAIL ") + name)
    fails += 0 if ok else 1


check(
    "the combined plane helper is exported internally",
    "nvenc_in_untile_420" in (root / "vendor/nvenc/src/blocklinear.h").read_text(),
)
check(
    "the parallel path dispatches exactly two workers",
    "dispatch_apply(2, dispatch_get_global_queue" in block,
)
check(
    "the combined helper copies luma and chroma",
    "untile_band(y, y_stride, y_src" in block
    and "untile_band(uv, uv_stride, uv_src" in block,
)
check(
    "only aligned 4K 10-bit 4:2:0 on AVX2 enters the helper",
    "d->bit_depth == 10 && d->chroma_format == 1 && w == 3840 && h == 2160" in hevc
    and '__builtin_cpu_supports("avx2")' in hevc
    and "& 15" in hevc,
)
check(
    "other HEVC output keeps the existing plane path",
    "nvenc_in_untile_plane(y, ystride" in hevc
    and "nvenc_in_untile_plane(uv, uvstride" in hevc,
)
check(
    "parallel retry requires both a slow serial copy and producer backpressure",
    "const bool slowSerial = !parallel && j.usUntile > MAIN10_UNTILE_BUDGET_US;" in vt
    and "const bool retry = slowSerial && s->producerBlockedMs" in vt,
)
check(
    "ordinary prefetch no longer enables parallel copying",
    "s->qt - s->qh > 1" not in vt,
)

print(f"{fails} failed" if fails else "all passed")
sys.exit(1 if fails else 0)
