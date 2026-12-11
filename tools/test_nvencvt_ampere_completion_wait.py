#!/usr/bin/env python3
"""Guard the GA10x NVDEC completion wait.

Ampere may decode quickly enough that busy-waiting for the completion semaphore
wastes a whole CPU core. Keep the one-second timeout and the old polling path
for other NVDEC classes while yielding on GA10x.
"""

import pathlib
import sys


root = pathlib.Path(__file__).resolve().parents[1]
channel = (root / "vendor/nvenc/src/channel.h").read_text()
h264 = (root / "vendor/nvenc/src/dec.c").read_text()
hevc = (root / "vendor/nvenc/src/hevcdec.c").read_text()

fails = 0


def check(name, ok):
    global fails
    print(("ok   " if ok else "FAIL ") + name)
    fails += 0 if ok else 1


check(
    "GA10x spin-waits for 50 us before yielding",
    "const uint64_t spin_until = start + 50000ULL;" in channel
    and "__builtin_ia32_pause();" in channel,
)
check(
    "GA10x sleeps in 50 us intervals",
    "remaining < 50000ULL ? remaining : 50000ULL" in channel
    and "nanosleep(&delay, NULL);" in channel,
)
check(
    "the one-second completion deadline remains",
    "start + 1000000000ULL" in channel,
)

ampere = """if (rm_class(d->rm, RM_CLS_NVDEC) == 0xc7b0)\n        nvdec_wait_ampere(sv, val, t0);\n    else\n        while (sv[0] != val && now_ms() - t0 < 1000) { }"""
check("H.264 uses the helper only on GA10x", ampere in h264)
check("HEVC uses the helper only on GA10x", ampere in hevc)

print(f"{fails} failed" if fails else "all passed")
sys.exit(1 if fails else 0)
