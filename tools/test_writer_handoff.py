#!/usr/bin/env python3
"""Exercise the bounded producer-side handoff qualification used by NVMTLEventSync."""
from pathlib import Path
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
compiler = shutil.which("clang") or shutil.which("cc")
if not compiler:
    raise SystemExit("clang or cc is required for the writer handoff test")

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "nvmtl_writer_handoff.h"

static nvmtl_writer_handoff_group group(void) {
    nvmtl_writer_handoff_group g;
    assert(nvmtl_writer_handoff_init(&g, 19, 0, 701, 0x40, 0x50, 1));
    return g;
}
static void member(nvmtl_writer_handoff_group *g, uintptr_t cb, uint64_t seq, uint32_t part) {
    assert(nvmtl_writer_handoff_join(g, cb, 19, 0, 0x40, 0x50, 1) >= 0);
    assert(nvmtl_writer_handoff_final_part(g, cb, part, seq, 1, 1));
}

int main(void) {
    uint32_t selected = 99;
    {
        nvmtl_writer_handoff_group g = group();
        member(&g, 1, 1001, 2); member(&g, 2, 1002, 4);
        assert(nvmtl_writer_handoff_ready(&g, 1, 1));
        assert(nvmtl_writer_handoff_ready(&g, 2, 1));
        nvmtl_writer_handoff_close(&g);
        assert(nvmtl_writer_handoff_output(&g, 2, 4, 0, 0x40, 0x50, 1, 1));
        assert(nvmtl_writer_handoff_qualify(&g, &selected) && selected == 1);
        puts("PASS same queue/backing, latest final part owns published handoff");
    }
    {
        nvmtl_writer_handoff_group g = group();
        assert(nvmtl_writer_handoff_join(&g, 1, 19, 0, 0x40, 0x50, 1) >= 0);
        assert(nvmtl_writer_handoff_join(&g, 2, 19, 0, 0x41, 0x50, 1) >= 0);
        assert(g.invalid);
        puts("PASS cross-queue group fails closed");
    }
    {
        nvmtl_writer_handoff_group g = group();
        assert(nvmtl_writer_handoff_join(&g, 1, 19, 0, 0x40, 0x51, 1) >= 0);
        assert(g.invalid);
        puts("PASS changed backing fails closed");
    }
    {
        nvmtl_writer_handoff_group g = group();
        member(&g, 1, 1001, 2); member(&g, 2, 1002, 4);
        assert(nvmtl_writer_handoff_ready(&g, 1, 1));
        assert(nvmtl_writer_handoff_ready(&g, 2, 0));
        nvmtl_writer_handoff_close(&g);
        assert(nvmtl_writer_handoff_output(&g, 2, 4, 0, 0x40, 0x50, 1, 1));
        assert(!nvmtl_writer_handoff_qualify(&g, NULL));
        puts("PASS failed member aborts attribution");
    }
    {
        nvmtl_writer_handoff_group g = group();
        member(&g, 1, 1001, 2);
        assert(nvmtl_writer_handoff_ready(&g, 1, 1));
        nvmtl_writer_handoff_close(&g);
        assert(!nvmtl_writer_handoff_output(&g, 1, 2, 0, 0x40, 0x50, 0, 1));
        assert(!nvmtl_writer_handoff_qualify(&g, NULL));
        puts("PASS unsuccessful SurfaceOut cannot publish");
    }
    {
        nvmtl_writer_handoff_group g = group();
        member(&g, 1, 1001, 2); member(&g, 2, 1001, 4);
        assert(nvmtl_writer_handoff_ready(&g, 1, 1));
        assert(nvmtl_writer_handoff_ready(&g, 2, 1));
        nvmtl_writer_handoff_close(&g);
        assert(nvmtl_writer_handoff_output(&g, 2, 4, 0, 0x40, 0x50, 1, 1));
        assert(!nvmtl_writer_handoff_qualify(&g, NULL));
        puts("PASS tied submit sequence is ambiguous");
    }
    {
        nvmtl_writer_handoff_group g = group();
        member(&g, 1, 1003, 1); member(&g, 2, 1001, 2); member(&g, 3, 1001, 3);
        assert(nvmtl_writer_handoff_ready(&g, 1, 1));
        assert(nvmtl_writer_handoff_ready(&g, 2, 1));
        assert(nvmtl_writer_handoff_ready(&g, 3, 1));
        nvmtl_writer_handoff_close(&g);
        assert(nvmtl_writer_handoff_output(&g, 1, 1, 0, 0x40, 0x50, 1, 1));
        assert(!nvmtl_writer_handoff_qualify(&g, NULL));
        puts("PASS duplicate sequence below running maximum is ambiguous");
    }
    {
        nvmtl_writer_handoff_group g = group();
        assert(nvmtl_writer_handoff_join(&g, 1, 19, 0, 0x40, 0x50, 1) >= 0);
        assert(!nvmtl_writer_handoff_final_part(&g, 1, 2, 0, 0, 1));
        assert(!nvmtl_writer_handoff_qualify(&g, NULL));
        puts("PASS missing submitted final part fails closed");
    }
    {
        nvmtl_writer_handoff_group g = group();
        nvmtl_writer_handoff_close(&g);
        assert(nvmtl_writer_handoff_join(&g, 1, 19, 0, 0x40, 0x50, 1) >= 0);
        assert(g.invalid);
        puts("PASS successor is counted but cannot reopen a closed epoch");
    }
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="nvmtl-writer-handoff-") as tmp:
    c_path = Path(tmp) / "writer_handoff.c"
    binary = Path(tmp) / "writer_handoff"
    c_path.write_text(fixture)
    subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(root / "plugin"),
                    str(c_path), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
