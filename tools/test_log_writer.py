#!/usr/bin/env python3
"""CLD-C4: the plugin's one log writer (nvmtl_logf, nvmtl_log_begin/end).

The writer is cut out of plugin/NVMTLDevice.m and compiled with a test log path. Two threads write 1000 two-line records each;
every line must arrive whole and each record's two lines must stay together. A deliberately torn writer must fail the same check."""
import pathlib, re, subprocess, sys, tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = (ROOT / "plugin/NVMTLDevice.m").read_text()
body = SRC[SRC.index("// NVMTL_LOGF_BEGIN"):SRC.index("// NVMTL_LOGF_END")]
HARNESS = r'''
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
static const char *LOGP;
const char *nvmtl_log_path(void) { return LOGP; }
%s
static void *worker(void *arg) {
    int id = (int)(long)arg;
    for (int i = 0; i < 1000; i++) {
#ifdef TORN
        FILE *f = fopen(LOGP, "a"); if (!f) continue;
        fprintf(f, "rec %%d %%d first", id, i); fflush(f); usleep(1); fprintf(f, "\nrec %%d %%d second\n", id, i); fclose(f);
#else
        FILE *f = nvmtl_log_begin(); if (!f) continue;
        fprintf(f, "rec %%d %%d first\n", id, i); fprintf(f, "rec %%d %%d second\n", id, i);
        nvmtl_log_end(f);
        nvmtl_logf("single %%d %%d\n", id, i);
#endif
    }
    return NULL;
}
int main(int argc, char **argv) {
    LOGP = argv[1];
    pthread_t t[2];
    for (long k = 0; k < 2; k++) pthread_create(&t[k], NULL, worker, (void *)k);
    for (int k = 0; k < 2; k++) pthread_join(t[k], NULL);
    LOGP = "/nonexistent-dir/x.log";
    nvmtl_logf("must stay silent %%d\n", 1);               /* an unopenable log is skipped, not fatal */
    FILE *f = nvmtl_log_begin(); if (f) return 3; nvmtl_log_end(f);   /* and begin must not leave the lock held */
    nvmtl_logf("again %%d\n", 2);
    puts("done"); return 0;
}
''' % body
FAILS = []
def arm(n, ok, d=""):
    print(("ok   " if ok else "FAIL ") + n + (f"  [{d}]" if d and not ok else "")); 
    if not ok: FAILS.append(n)
def run(flags, expect_whole):
    with tempfile.TemporaryDirectory() as t:
        t = pathlib.Path(t); (t / "h.c").write_text(HARNESS); log = t / "log"
        c = subprocess.run(["clang", *flags, "-O1", "-o", str(t / "h"), str(t / "h.c"), "-lpthread"], capture_output=True, text=True)
        if c.returncode: return None, c.stderr
        r = subprocess.run([str(t / "h"), str(log)], capture_output=True, text=True, timeout=120)
        if r.returncode or "done" not in r.stdout: return None, r.stdout + r.stderr
        lines = log.read_text().splitlines()
        return lines, ""
lines, err = run([], True)
arm("the writer builds and runs", lines is not None, err)
if lines is not None:
    firsts = [i for i, l in enumerate(lines) if l.endswith(" first")]
    arm("6000 whole lines arrive (2 threads x 1000 x (2 + 1))", len(lines) == 6000 and all(re.fullmatch(r"(rec \d+ \d+ (first|second)|single \d+ \d+)", l) for l in lines),
        f"{len(lines)} lines")
    arm("each two-line record stays together", all(lines[i + 1] == lines[i][:-5] + "second" for i in firsts))
torn, err = run(["-DTORN"], False)
ok = torn is not None and not (len(torn) == 4000 and all(re.fullmatch(r"rec \d+ \d+ (first|second)", l) for l in torn))
arm("control: a torn writer is caught by the same check", ok, err)
print("FAILED" if FAILS else "all ok"); sys.exit(1 if FAILS else 0)
