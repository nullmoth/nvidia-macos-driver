#!/usr/bin/env python3
"""Verify 620-kdisp-notify-no-sharemap-race.patch eliminates lockless shareMap walks in kdispNotifyEvent_IMPL."""
import argparse
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
PATCH_REL = pathlib.Path("kexts/NVRM/patches/620-kdisp-notify-no-sharemap-race.patch")
TARGET_FILES = (
    "src/nvidia/inc/kernel/gpu/disp/kern_disp.h",
    "src/nvidia/src/kernel/gpu/disp/kern_disp.c",
    "src/nvidia/src/kernel/gpu/disp/disp_objs.c",
    "src/nvidia/src/kernel/rmapi/event_api.c",
)

NOTIFY_PROLOGUE = """void
kdispNotifyEvent_IMPL
(
    OBJGPU        *pGpu,
    KernelDisplay *pKernelDisplay,
    NvU32          notifyIndex,
    void          *pNotifyParams,
    NvU32          notifyParamsSize,
    NvV32          info32,
    NvV16          info16
)
{
    PEVENTNOTIFICATION pEventNotifications;
"""


def extract_block(source, anchor):
    start = source.index(anchor)
    opening = source.index("{", start)
    end, depth = opening + 1, 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def extract_from_patch(patch_text):
    in_kern_disp = False
    hunks = []
    cur = []
    for line in patch_text.splitlines():
        if line.startswith("+++ "):
            if in_kern_disp and cur:
                hunks.append("\n".join(cur))
                cur = []
            in_kern_disp = line.endswith("src/nvidia/src/kernel/gpu/disp/kern_disp.c")
            continue
        if not in_kern_disp:
            continue
        if line.startswith("@@ "):
            if cur:
                hunks.append("\n".join(cur))
                cur = []
        elif line.startswith("+") and not line.startswith("+++"):
            cur.append(line[1:])
        elif line.startswith(" "):
            cur.append(line[1:])
    if in_kern_disp and cur:
        hunks.append("\n".join(cur))
    assert len(hunks) >= 2, f"expected 2 kern_disp.c hunks, found {len(hunks)}"
    return hunks[0] + "\n\n" + NOTIFY_PROLOGUE + hunks[1] + "\n        }\n    }\n}\n"


HARNESS = r'''
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t NvU32;
typedef int32_t NvS32;
typedef uint32_t NvV32;
typedef uint16_t NvV16;
typedef uint8_t NvBool;
typedef uint32_t NV_STATUS;

#define NV_TRUE 1
#define NV_FALSE 0
#define NV_OK 0
#define NV_ERR_INVALID_ARGUMENT 1
#define NV_ERR_INSUFFICIENT_RESOURCES 2
#define NV_MAX_DEVICES 32
#define NV0073_CTRL_EVENT_SET_NOTIFICATION_ACTION_DISABLE 0
#define NV0073_CTRL_EVENT_SET_NOTIFICATION_ACTION_SINGLE 1
#define NV0073_CTRL_EVENT_SET_NOTIFICATION_ACTION_REPEAT 2
#define OS_EVENT_NOTIFICATION_INDEX_MATCH_SUBDEV 0x10000000u

typedef struct EVENTNOTIFICATION {
    struct EVENTNOTIFICATION *Next;
    NvU32 magic;
    NvU32 index;
    _Atomic uint64_t *hits;
} EVENTNOTIFICATION, *PEVENTNOTIFICATION;

typedef struct INotifier {
    PEVENTNOTIFICATION pEvents;
} INotifier;

typedef struct DisplayApi {
    NvBool bBcResource;
    NvU32 *pNotifyActions[8];
    NvU32 numNotifiers;
} DisplayApi;

typedef struct NvDispApi {
    NvU32 magic;
    DisplayApi dispApi;
    INotifier notifier;
} NvDispApi;

typedef struct KernelDisplay {
    _Atomic NvS32 lowLatencyLock;
} KernelDisplay;

typedef struct OBJGPU {
    NvU32 gpuInstance;
    NvU32 subdeviceInstance;
    KernelDisplay *pKernelDisplay;
} OBJGPU;

typedef struct OBJGPUGRP {
    NvU32 gpuMask;
} OBJGPUGRP;

static OBJGPU *g_gpus[NV_MAX_DEVICES];

#define GPU_GET_KERNEL_DISPLAY(pGpu) ((pGpu)->pKernelDisplay)
#define staticCast(p, T) staticCast_##T(p)
static inline DisplayApi *staticCast_DisplayApi(NvDispApi *p) { return &p->dispApi; }
static inline INotifier *staticCast_INotifier(NvDispApi *p) { return &p->notifier; }

static NvU32 gpugrpGetGpuMask(OBJGPUGRP *pGpuGrp) { return pGpuGrp ? pGpuGrp->gpuMask : 0; }

static OBJGPU *gpumgrGetNextGpu(NvU32 gpuMask, NvU32 *pIdx) {
    while (*pIdx < NV_MAX_DEVICES) {
        NvU32 idx = (*pIdx)++;
        if (gpuMask & (1u << idx)) return g_gpus[idx];
    }
    return NULL;
}

static NvU32 gpumgrGetSubDeviceInstanceFromGpu(OBJGPU *pGpu) { return pGpu->subdeviceInstance; }

static void gpuSetThreadBcState(OBJGPU *pGpu, NvBool bBc) { (void)pGpu; (void)bBc; }

static PEVENTNOTIFICATION inotifyGetNotificationList(INotifier *pNotifier) {
    return pNotifier ? pNotifier->pEvents : NULL;
}

static void kdispAcquireLowLatencyLock(_Atomic NvS32 *lk) {
    NvS32 exp = 0;
    while (!atomic_compare_exchange_weak_explicit(lk, &exp, 1, memory_order_acquire, memory_order_relaxed)) {
        exp = 0;
    }
}

static NvBool kdispAcquireLowLatencyLockConditional(_Atomic NvS32 *lk) {
    NvS32 exp = 0;
    return atomic_compare_exchange_strong_explicit(lk, &exp, 1, memory_order_acquire, memory_order_relaxed) ? NV_TRUE : NV_FALSE;
}

static void kdispReleaseLowLatencyLock(_Atomic NvS32 *lk) {
    atomic_store_explicit(lk, 0, memory_order_release);
}

static void osEventNotification(OBJGPU *pGpu, PEVENTNOTIFICATION pEv, NvU32 idx, void *params, NvU32 sz) {
    (void)pGpu; (void)params; (void)sz;
    NvU32 want = idx & ~OS_EVENT_NOTIFICATION_INDEX_MATCH_SUBDEV;
    for (; pEv != NULL; pEv = pEv->Next) {
        assert(pEv->magic == 0x45564E54u);
        if (pEv->index == want) atomic_fetch_add_explicit(pEv->hits, 1, memory_order_relaxed);
    }
}

@@PRODUCTION@@

static KernelDisplay g_kd0;
static OBJGPU g_gpu0 = { 0, 0, &g_kd0 };
static OBJGPUGRP g_grp0 = { 1u };
static _Atomic int g_stop = 0;
static _Atomic uint64_t g_isr_calls = 0;
static _Atomic uint64_t g_event_hits = 0;

static void *isr_worker(void *arg) {
    (void)arg;
    NvU32 dummy = 0;
    while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        if (kdispAcquireLowLatencyLockConditional(&g_kd0.lowLatencyLock)) {
            kdispNotifyEvent_IMPL(&g_gpu0, &g_kd0, 0, &dummy, sizeof(dummy), 0, 0);
            kdispReleaseLowLatencyLock(&g_kd0.lowLatencyLock);
            atomic_fetch_add_explicit(&g_isr_calls, 1, memory_order_relaxed);
        }
    }
    return NULL;
}

static void *lifecycle_worker(void *arg) {
    (void)arg;
    for (int iter = 0; iter < 3000; iter++) {
        NvDispApi *api = calloc(1, sizeof(*api));
        api->magic = 0x44495350u;
        api->dispApi.numNotifiers = 4;
        api->dispApi.pNotifyActions[0] = calloc(4, sizeof(NvU32));
        if (kdispRegisterNvDispApi(&g_gpu0, &g_kd0, api) != NV_OK) {
            free(api->dispApi.pNotifyActions[0]);
            free(api);
            continue;
        }
        EVENTNOTIFICATION *ev = calloc(1, sizeof(*ev));
        ev->magic = 0x45564E54u;
        ev->index = 0;
        ev->hits = &g_event_hits;

        kdispLockLowLatencyForGpuGrp(&g_grp0);
        ev->Next = api->notifier.pEvents;
        api->notifier.pEvents = ev;
        api->dispApi.pNotifyActions[0][0] = (iter & 1) ? NV0073_CTRL_EVENT_SET_NOTIFICATION_ACTION_REPEAT : NV0073_CTRL_EVENT_SET_NOTIFICATION_ACTION_SINGLE;
        kdispUnlockLowLatencyForGpuGrp(&g_grp0);

        kdispLockLowLatencyForGpuGrp(&g_grp0);
        api->dispApi.pNotifyActions[0][0] = NV0073_CTRL_EVENT_SET_NOTIFICATION_ACTION_DISABLE;
        api->notifier.pEvents = ev->Next;
        kdispUnlockLowLatencyForGpuGrp(&g_grp0);

        ev->magic = 0;
        free(ev);
        kdispUnregisterNvDispApiForGpuGrp(&g_grp0, api);
        api->magic = 0;
        free(api->dispApi.pNotifyActions[0]);
        free(api);
    }
    return NULL;
}

int main(void) {
    g_gpus[0] = &g_gpu0;
    pthread_t isr[2], life[4];
    for (int i = 0; i < 2; i++) pthread_create(&isr[i], NULL, isr_worker, NULL);
    for (int i = 0; i < 4; i++) pthread_create(&life[i], NULL, lifecycle_worker, NULL);
    for (int i = 0; i < 4; i++) pthread_join(life[i], NULL);
    atomic_store_explicit(&g_stop, 1, memory_order_relaxed);
    for (int i = 0; i < 2; i++) pthread_join(isr[i], NULL);
    for (int i = 0; i < KDISP_MAX_NVDISP_PER_GPU; i++) assert(g_kdispNvDispApis[0][i] == NULL);
    printf("PASS: kdispNotifyEvent_IMPL race test (isr=%llu hits=%llu)\n",
           (unsigned long long)atomic_load(&g_isr_calls),
           (unsigned long long)atomic_load(&g_event_hits));
    return 0;
}
'''


def build_production_snippet(kern_disp_src):
    header = "#define KDISP_MAX_NVDISP_PER_GPU 16\nstatic NvDispApi *g_kdispNvDispApis[NV_MAX_DEVICES][KDISP_MAX_NVDISP_PER_GPU];\n"
    anchors = (
        "NV_STATUS\nkdispRegisterNvDispApi\n",
        "void\nkdispUnregisterNvDispApi\n",
        "void\nkdispUnregisterNvDispApiForGpuGrp\n",
        "void\nkdispLockLowLatencyForGpuGrp\n",
        "void\nkdispUnlockLowLatencyForGpuGrp\n",
        "void\nkdispNotifyEvent_IMPL\n",
    )
    parts = [header] + [extract_block(kern_disp_src, a) for a in anchors]
    return "\n\n".join(parts)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ogkm", type=pathlib.Path)
    args = parser.parse_args()

    patch_path = ROOT / PATCH_REL
    patch_text = patch_path.read_text()

    with tempfile.TemporaryDirectory() as td:
        work = pathlib.Path(td)
        if args.ogkm:
            for rel in TARGET_FILES:
                dst = work / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                src = args.ogkm / rel
                if src.is_file():
                    content = src.read_text()
                else:
                    content = subprocess.check_output(
                        ["git", "-C", str(args.ogkm), "show", f"HEAD:{rel}"], text=True
                    )
                dst.write_text(content)
            unpatched_notify = extract_block((work / TARGET_FILES[1]).read_text(), "void\nkdispNotifyEvent_IMPL\n")
            assert "serverutilShareIter" in unpatched_notify, "negative control: expected unpatched kdispNotifyEvent_IMPL to walk shareMap"
            subprocess.run(["patch", "-p1", "--fuzz=0", "--batch", "--input", str(patch_path)], cwd=work, check=True)
            kern_disp_src = (work / TARGET_FILES[1]).read_text()
            disp_objs_src = (work / TARGET_FILES[2]).read_text()
            event_api_src = (work / TARGET_FILES[3]).read_text()
            assert "kdispRegisterNvDispApi(" in disp_objs_src
            assert "kdispUnregisterNvDispApiForGpuGrp(" in disp_objs_src
            assert "kdispAcquireLowLatencyLock(" in disp_objs_src
            assert "kdispLockLowLatencyForGpuGrp(" in event_api_src
            assert "kdispUnlockLowLatencyForGpuGrp(" in event_api_src
            print("PASS: patch applies with --fuzz=0 and unpatched negative control iterates shareMap")
        else:
            kern_disp_src = extract_from_patch(patch_text)

        notify_fn = extract_block(kern_disp_src, "void\nkdispNotifyEvent_IMPL\n")
        assert "serverutilShareIter" not in notify_fn
        assert "serverShareIterNext" not in notify_fn
        assert "g_kdispNvDispApis" in notify_fn

        code = HARNESS.replace("@@PRODUCTION@@", build_production_snippet(kern_disp_src))
        cfile = work / "kdisp_race.c"
        cfile.write_text(code)

        for label, san in (("asan+ubsan", "address,undefined"), ("tsan", "thread")):
            exe = work / f"kdisp_race_{label}"
            subprocess.run(
                ["xcrun", "clang", "-O2", "-Wall", "-Werror", f"-fsanitize={san}", str(cfile), "-o", str(exe), "-lpthread"],
                check=True,
            )
            r = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
            print(f"[{label}] {r.stdout.strip()}")


if __name__ == "__main__":
    main()
