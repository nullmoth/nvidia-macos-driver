#!/usr/bin/env python3
"""Host-side sentinel test for the production NVEncVT P010 untile path.

This compiles the real blocklinear.c and extracts the real hevcdec_read_nv12()
definition from the selected source tree. All source/destination buffers here
are test-owned; this deliberately does not inspect bytes from an opaque VT pool.

Example for the GeekAudio package overlay:
  python3 tools/video/test_nvencvt_p010_padding.py --overlay-root /path/to/codec-source
"""

from __future__ import annotations

import argparse
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path


CASES = ((1, 1), (17, 9), (65, 33), (1280, 720), (1919, 1079), (3840, 2160))


def extract_read_function(path: Path) -> str:
    source = path.read_text(encoding="utf-8")
    match = re.search(r"\b(?:void|unsigned)\s+hevcdec_read_nv12\s*\(", source)
    if not match:
        raise RuntimeError(f"hevcdec_read_nv12() not found in {path}")
    opening = source.find("{", match.end())
    if opening < 0:
        raise RuntimeError(f"function body not found in {path}")
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[match.start() : index + 1]
    raise RuntimeError(f"unterminated hevcdec_read_nv12() in {path}")


def make_harness(function: str, overlay: bool) -> str:
    case_initializer = ", ".join(f"{{{width}, {height}}}" for width, height in CASES)
    special_path_print = 'printf(" special_path_us=%u", elapsed_us);' if overlay else ""
    special_path_assert = (
        'if (width == 3840 && height == 2160 && __builtin_cpu_supports("avx2") && elapsed_us == 0) { '
        'fprintf(stderr, "overlay 4K fast path did not report execution\\n"); goto done; }'
        if overlay else ""
    )
    overlay_parallel_case = (
        "if (width == 3840 && height == 2160 && avx2 && failures == 0 && !run_case(width, height, 1)) failures++;"
        if overlay else "(void)avx2;"
    )
    call = (
        "unsigned elapsed_us = hevcdec_read_nv12(&dec, 0, y_out.base, y_out.stride, "
        "uv_out.base, uv_out.stride, width, height, 0, 0, parallel);"
        if overlay
        else "hevcdec_read_nv12(&dec, 0, y_out.base, y_out.stride, uv_out.base, uv_out.stride, width, height, 0, 0);"
    )
    elapsed_decl = "unsigned elapsed_us = 0;" if not overlay else ""
    function_comment = "GeekAudio overlay" if overlay else "vendor"
    return f'''#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "blocklinear.h"

typedef struct {{ uint8_t *cpu; }} TestMem;
typedef struct {{
    int bps, bit_depth, chroma_format;
    size_t pitch;
    TestMem luma[1], chroma[1];
}} HevcDec;

static double now_ms(void) {{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}}

{function}

enum {{ GUARD = 64 }};
static const uint8_t OUTER = 0xA7, ROW_PAD = 0xD3;

typedef struct {{ uint8_t *allocation, *base; size_t stride, rows, width, bytes; }} Guarded;

static int guarded_init(Guarded *g, size_t width, size_t rows, size_t pad)
{{
    g->stride = width + pad;
    g->rows = rows;
    g->width = width;
    g->bytes = GUARD + g->stride * rows + GUARD;
    g->allocation = malloc(g->bytes);
    if (!g->allocation) return 0;
    memset(g->allocation, OUTER, g->bytes);
    g->base = g->allocation + GUARD;
    for (size_t y = 0; y < rows; y++)
        memset(g->base + y * g->stride + width, ROW_PAD, pad);
    return 1;
}}

static int guarded_ok(const Guarded *g)
{{
    for (size_t i = 0; i < GUARD; i++)
        if (g->allocation[i] != OUTER) return 0;
    for (size_t y = 0; y < g->rows; y++)
        for (size_t x = g->width; x < g->stride; x++)
            if (g->base[y * g->stride + x] != ROW_PAD) return 0;
    for (size_t i = GUARD + g->stride * g->rows; i < g->bytes; i++)
        if (g->allocation[i] != OUTER) return 0;
    return 1;
}}

static int aligned_alloc_bytes(void **out, size_t alignment, size_t bytes)
{{
    if (posix_memalign(out, alignment, bytes ? bytes : alignment) != 0) return 0;
    return 1;
}}

static void fill_p010(uint8_t *p, size_t pitch, size_t width, size_t rows, unsigned seed)
{{
    for (size_t y = 0; y < rows; y++) {{
        memset(p + y * pitch, 0xEE, pitch);
        for (size_t x = 0; x < width / 2; x++) {{
            uint16_t sample = (uint16_t)(((x * 17 + y * 31 + seed * 113) & 1023) << 6);
            memcpy(p + y * pitch + x * 2, &sample, sizeof(sample));
        }}
    }}
}}

static int active_rows_match(const uint8_t *expected, size_t expected_stride,
                             const Guarded *actual)
{{
    for (size_t y = 0; y < actual->rows; y++)
        if (memcmp(expected + y * expected_stride, actual->base + y * actual->stride,
                   actual->width) != 0) return 0;
    return 1;
}}

static int run_case(unsigned width, unsigned height, int parallel)
{{
    const size_t pitch = ((size_t)(width + 63) / 64) * 128;
    const size_t y_width = (size_t)width * 2;
    const size_t uv_width = (size_t)((width + 1) / 2) * 4;
    const size_t uv_rows = (height + 1) / 2;
    const size_t y_size = nvenc_in_plane_size(pitch, height);
    const size_t uv_size = nvenc_in_plane_size(pitch, uv_rows);
    uint8_t *y_linear = calloc(1, pitch * height);
    uint8_t *uv_linear = calloc(1, pitch * uv_rows);
    uint8_t *y_tiled = NULL, *uv_tiled = NULL;
    Guarded y_out = {{0}}, uv_out = {{0}};
    const size_t y_pad = 64, uv_pad = 128;
    int ok = 0;

    if (!y_linear || !uv_linear ||
        !aligned_alloc_bytes((void **)&y_tiled, 64, y_size) ||
        !aligned_alloc_bytes((void **)&uv_tiled, 64, uv_size) ||
        !guarded_init(&y_out, y_width, height, y_pad) ||
        !guarded_init(&uv_out, uv_width, uv_rows, uv_pad)) {{
        fprintf(stderr, "allocation failed for %ux%u\\n", width, height);
        goto done;
    }}

    fill_p010(y_linear, pitch, y_width, height, 1);
    fill_p010(uv_linear, pitch, uv_width, uv_rows, 7);
    memset(y_tiled, 0xBC, y_size);
    memset(uv_tiled, 0xBC, uv_size);
    nvenc_in_tile_plane(y_tiled, y_linear, pitch, y_width, height, pitch);
    nvenc_in_tile_plane(uv_tiled, uv_linear, pitch, uv_width, uv_rows, pitch);

    HevcDec dec = {{
        .bps = 2, .bit_depth = 10, .chroma_format = 1, .pitch = pitch,
        .luma = {{{{ y_tiled }}}}, .chroma = {{{{ uv_tiled }}}}
    }};
    {elapsed_decl}
    {call}
    {special_path_assert}

    if (!active_rows_match(y_linear, pitch, &y_out) ||
        !active_rows_match(uv_linear, pitch, &uv_out)) {{
        fprintf(stderr, "active P010 bytes differ for %ux%u\\n", width, height);
        goto done;
    }}
    if (!guarded_ok(&y_out) || !guarded_ok(&uv_out)) {{
        fprintf(stderr, "Y/UV guard or row padding changed for %ux%u\\n", width, height);
        goto done;
    }}

    /* Safe negative control: corrupt the first suffix-canary byte inside the allocation. */
    uint8_t saved = y_out.base[y_out.stride * y_out.rows];
    y_out.base[y_out.stride * y_out.rows] ^= 0x01;
    int y_canary_detects = !guarded_ok(&y_out);
    y_out.base[y_out.stride * y_out.rows] = saved;
    saved = uv_out.base[uv_out.stride * uv_out.rows];
    uv_out.base[uv_out.stride * uv_out.rows] ^= 0x01;
    int uv_canary_detects = !guarded_ok(&uv_out);
    uv_out.base[uv_out.stride * uv_out.rows] = saved;
    if (!y_canary_detects || !uv_canary_detects) {{
        fprintf(stderr, "negative control failed to detect Y/UV suffix-canary corruption\\n");
        goto done;
    }}

    printf("PASS %s %ux%u Y(pitch=%zu,pad=%zu) UV(pitch=%zu,pad=%zu) parallel=%d",
           "{function_comment}", width, height, y_out.stride, y_pad,
           uv_out.stride, uv_pad, parallel);
    {special_path_print}
    printf(" negative_control=Y+UV-detected\\n");
    ok = 1;

done:
    free(y_linear); free(uv_linear); free(y_tiled); free(uv_tiled);
    free(y_out.allocation); free(uv_out.allocation);
    return ok;
}}

int main(void)
{{
    int failures = 0;
    const int avx2 = __builtin_cpu_supports("avx2");
    static const unsigned dimensions[][2] = {{{case_initializer}}};
    for (size_t i = 0; i < sizeof(dimensions) / sizeof(dimensions[0]); i++) {{
        const unsigned width = dimensions[i][0];
        const unsigned height = dimensions[i][1];
        if (!run_case(width, height, 0)) failures++;
        {overlay_parallel_case}
    }}
    if (failures) return 1;
    printf("RESULT {function_comment}: all %zu dimensions passed; AVX2=%d\\n",
           sizeof(dimensions) / sizeof(dimensions[0]), avx2);
    return 0;
}}
'''


def run_source(label: str, source_dir: Path) -> None:
    blocklinear = source_dir / "blocklinear.c"
    read_file = source_dir / "hevcdec.c"
    if not blocklinear.is_file() or not read_file.is_file():
        raise RuntimeError(f"{label} requires blocklinear.c and hevcdec.c under {source_dir}")
    function = extract_read_function(read_file)
    overlay = bool(re.search(r"\bbool\s+parallel\s*\)\s*$", function.split("{", 1)[0]))
    with tempfile.TemporaryDirectory(prefix="nvencvt-p010-padding-") as temp:
        temp_dir = Path(temp)
        harness = temp_dir / "sentinel_harness.c"
        binary = temp_dir / "sentinel_harness"
        harness.write_text(make_harness(function, overlay), encoding="utf-8")
        command = [
            "clang", "-std=c11", "-O2", "-fblocks", "-D_DARWIN_C_SOURCE",
            "-I", str(source_dir), str(harness), str(blocklinear),
            "-framework", "Accelerate", "-o", str(binary),
        ]
        print(f"BUILD {label}: {shlex.join(command)}", flush=True)
        subprocess.run(command, check=True)
        subprocess.run([str(binary)], check=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--overlay-root", type=Path,
        help="GeekAudio codec-source root with src/blocklinear.c and src/hevcdec.c",
    )
    args = parser.parse_args()
    if sys.platform != "darwin":
        parser.error("the production blocklinear.c uses Apple dispatch and Accelerate; run on macOS")
    repo = Path(__file__).resolve().parents[2]
    vendor = repo / "vendor/nvenc/src"
    run_source("vendor", vendor)
    if args.overlay_root:
        overlay = args.overlay_root.resolve() / "src"
        run_source("GeekAudio overlay", overlay)
    else:
        print("SKIP GeekAudio overlay: pass --overlay-root to test package overlay sources")
    print("LIMIT: all sentinel memory is test-owned; no opaque VideoToolbox pool bytes were inspected")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
