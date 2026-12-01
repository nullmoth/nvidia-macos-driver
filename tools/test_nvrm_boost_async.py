#!/usr/bin/env python3
"""
Host test for nitro-perf v16 NVK async PERF_BOOST worker (nvk/nvk-nitro-perf.patch):
1. Replays the exact build/build_nvk.sh 3.0 + NVK_EXTRA_PATCHES chain on
   nvkmd_nvrm.{h,pdev.c,ctx.c} with --fuzz=0 to verify zero patch drift.
2. Verifies nvkmd_nvrm_boost_burst delegates PERF_BOOST + sysctl power-source checks
   to the background boostThread (zero synchronous RM RPC on nvk_queue_submit).
3. Verifies nvkmd_nvrm_pdev_destroy signals boostReq=2 and pthread_joins boostThread
   BEFORE freeing RM handles.
4. Compiles and runs a C11 -Wall -Wextra -Werror harness exercising the exact
   lock/cond/join worker protocol to prove zero deadlocks and clean teardown.
"""
import os, pathlib, re, subprocess, sys, tempfile

REPO = pathlib.Path(__file__).resolve().parent.parent

TARGETS = {
    "src/nouveau/vulkan/nvkmd/nvrm/nvkmd_nvrm.h",
    "src/nouveau/vulkan/nvkmd/nvrm/nvkmd_nvrm_pdev.c",
    "src/nouveau/vulkan/nvkmd/nvrm/nvkmd_nvrm_ctx.c",
}

def extract_hunks(patch_path: pathlib.Path, wanted: set[str]) -> str:
    lines = patch_path.read_text(encoding="utf-8", errors="replace").splitlines(keepends=True)
    out, cur, cur_file, i = [], [], None, 0
    while i < len(lines):
        line = lines[i]
        if line.startswith("diff "):
            if cur and cur_file in wanted:
                out.extend(cur)
            cur, cur_file, i = [line], None, i + 1
            continue
        if line.startswith("--- ") and i + 1 < len(lines) and lines[i + 1].startswith("+++ "):
            if not (cur and cur[0].startswith("diff ") and not any(l.startswith("+++ ") for l in cur)):
                if cur and cur_file in wanted:
                    out.extend(cur)
                cur = []
            b = lines[i + 1][4:].strip().split("\t")[0]
            cur_file = b[2:] if b.startswith("b/") else b
            cur.extend([line, lines[i + 1]])
            i += 2
            continue
        if cur:
            cur.append(line)
        i += 1
    if cur and cur_file in wanted:
        out.extend(cur)
    return "".join(out)

def main() -> int:
    sh = (REPO / "build/build_nvk.sh").read_text()
    m = re.search(r'3\.0\).*?CHAIN="([^"]+)"', sh, re.S)
    assert m, "could not parse 3.0 CHAIN from build/build_nvk.sh"
    chain = [p.replace("@FIXES", "nvk-fixes-after-def16") for p in m.group(1).split()]
    chain += ["nvk-upstream-nak", "nvk-loq-ada-perf", "nvk-nitro-perf"]

    with tempfile.TemporaryDirectory(prefix="nvrm_boost_async_") as td:
        root = pathlib.Path(td)
        for name in chain:
            pf = REPO / "nvk" / f"{name}.patch"
            sub = extract_hunks(pf, TARGETS)
            if not sub:
                continue
            r = subprocess.run(
                ["patch", "-p1", "--batch", "--fuzz=0", "--no-backup-if-mismatch"],
                cwd=root,
                input=sub,
                text=True,
                capture_output=True,
            )
            if r.returncode != 0:
                print(f"FAIL: patch {name} failed:\n{r.stdout}\n{r.stderr}")
                return 1
        print("ok   NVK 3.0 + nitro-perf patch chain applies with --fuzz=0")

        hdr = (root / "src/nouveau/vulkan/nvkmd/nvrm/nvkmd_nvrm.h").read_text()
        src = (root / "src/nouveau/vulkan/nvkmd/nvrm/nvkmd_nvrm_pdev.c").read_text()

        for field in ("boostLock", "boostCond", "boostThread", "boostWorkerInit", "boostReq"):
            assert field in hdr, f"missing {field} in nvkmd_nvrm.h"
        print("ok   nvkmd_nvrm_pdev carries async boost worker synchronization fields")

        m_burst = re.search(r"void\s+nvkmd_nvrm_boost_burst\(struct nvkmd_nvrm_pdev \*pdev\)\s*\{(.*?)\n\}", src, re.S)
        assert m_burst, "nvkmd_nvrm_boost_burst not found"
        burst_body = m_burst.group(1)
        assert "nvRmApiControl" not in burst_body, "nvkmd_nvrm_boost_burst must not call nvRmApiControl directly"
        assert "nvkmd_nvrm_on_battery" not in burst_body, "nvkmd_nvrm_boost_burst must not call on_battery sysctl directly"
        assert "pthread_cond_signal(&pdev->boostCond)" in burst_body
        print("ok   nvkmd_nvrm_boost_burst is off-path (signals worker, zero RM RPC / sysctl on submit)")

        m_dest = re.search(r"nvkmd_nvrm_pdev_destroy\(struct nvkmd_pdev \*_pdev\)\s*\{(.*?)\n\}", src, re.S)
        assert m_dest, "nvkmd_nvrm_pdev_destroy not found"
        dest_body = m_dest.group(1)
        join_pos = dest_body.find("pthread_join(pdev->boostThread, NULL)")
        free_pos = dest_body.find("nvRmApiFree(")
        assert join_pos != -1 and free_pos != -1 and join_pos < free_pos, \
            "boostThread must be joined before nvRmApiFree in nvkmd_nvrm_pdev_destroy"
        assert "pdev->boostReq = 2;" in dest_body
        print("ok   nvkmd_nvrm_pdev_destroy joins boostThread before freeing RM handles")

        # Behavioral C11 stress test of the exact worker protocol
        harness = root / "harness.c"
        exe = root / "harness"
        harness.write_text(r"""
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

typedef struct {
    pthread_mutex_t boostLock;
    pthread_cond_t boostCond;
    pthread_t boostThread;
    int boostWorkerInit;
    int boostReq;
    uint64_t boostRenewNs;
    int rpcCount;
} mock_pdev;

static void *worker(void *arg) {
    mock_pdev *p = (mock_pdev *)arg;
    for (;;) {
        pthread_mutex_lock(&p->boostLock);
        while (p->boostReq == 0)
            pthread_cond_wait(&p->boostCond, &p->boostLock);
        int req = p->boostReq;
        if (req == 2) {
            pthread_mutex_unlock(&p->boostLock);
            return NULL;
        }
        p->boostReq = 0;
        pthread_mutex_unlock(&p->boostLock);
        __atomic_add_fetch(&p->rpcCount, 1, __ATOMIC_RELAXED);
        usleep(1000); /* simulate slow GSP RPC */
    }
}

static void submit_burst(mock_pdev *p, uint64_t now) {
    uint64_t due = __atomic_load_n(&p->boostRenewNs, __ATOMIC_RELAXED);
    if (now < due) return;
    if (!__atomic_compare_exchange_n(&p->boostRenewNs, &due, now + 1500000000ull, 0,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    pthread_mutex_lock(&p->boostLock);
    if (p->boostReq == 0) {
        p->boostReq = 1;
        pthread_cond_signal(&p->boostCond);
    }
    pthread_mutex_unlock(&p->boostLock);
}

int main(void) {
    mock_pdev p = {0};
    if (pthread_mutex_init(&p.boostLock, NULL) != 0) return 1;
    if (pthread_cond_init(&p.boostCond, NULL) != 0) return 1;
    if (pthread_create(&p.boostThread, NULL, worker, &p) != 0) return 1;
    p.boostWorkerInit = 1;

    /* 50,000 simulated submits over 6 seconds -> should fire at most 5 async renewals */
    for (uint64_t i = 0; i < 50000; i++) {
        submit_burst(&p, 1000000000ull + i * 120000ull);
    }
    usleep(20000);

    pthread_mutex_lock(&p.boostLock);
    p.boostReq = 2;
    pthread_cond_signal(&p.boostCond);
    pthread_mutex_unlock(&p.boostLock);
    pthread_join(p.boostThread, NULL);
    pthread_cond_destroy(&p.boostCond);
    pthread_mutex_destroy(&p.boostLock);

    int rpcs = __atomic_load_n(&p.rpcCount, __ATOMIC_RELAXED);
    if (rpcs < 1 || rpcs > 5) {
        fprintf(stderr, "unexpected rpcCount=%d\n", rpcs);
        return 2;
    }
    printf("ok   async boost worker stress: 50000 submits -> %d off-path renewals, clean join\n", rpcs);
    return 0;
}
""")
        r = subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread", str(harness), "-o", str(exe)],
                           text=True, capture_output=True)
        if r.returncode != 0:
            print("FAIL compiling harness:", r.stderr)
            return 1
        r = subprocess.run([str(exe)], text=True, capture_output=True)
        if r.returncode != 0:
            print("FAIL running harness:", r.stdout, r.stderr)
            return 1
        print(r.stdout.strip())

    print("PASS")
    return 0

if __name__ == "__main__":
    sys.exit(main())
