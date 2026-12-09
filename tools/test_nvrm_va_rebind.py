#!/usr/bin/env python3
import pathlib, re, subprocess, sys, tempfile

R = pathlib.Path(__file__).resolve().parents[1]
NEW_PATCH = R / "nvk/nvk-sparse-rebind.patch"
BASE_PATCH = R / "nvk/nvk-macos.patch"
CHAIN = (R / "build/build_nvk.sh").read_text()
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += not ok


VA_PATH = "src/nouveau/vulkan/nvkmd/nvrm/nvkmd_nvrm_va.c"
HDR_PATH = "src/nouveau/vulkan/nvkmd/nvrm/nvkmd_nvrm.h"


def created_file(patch_text, path):
    lines = patch_text.split("\n")
    start = next(i for i, l in enumerate(lines) if l.startswith("+++ ") and l.split("\t")[0].endswith(path))
    count = int(re.match(r"@@ -0,0 \+1,(\d+) @@", lines[start + 1]).group(1))
    return "\n".join(l[1:] for l in lines[start + 2:start + 2 + count]) + "\n"


def file_section(patch_text, path):
    parts = re.split(r"(?m)^(?=--- a/)", patch_text)
    keep = [p for p in parts if p.startswith("--- a/") and p.split("\n")[0].split("\t")[0].endswith(path)]
    return "".join(keep)


def apply(tree, section):
    r = subprocess.run(["patch", "-p1", "-s"], input=section, cwd=tree, capture_output=True, text=True)
    return r.returncode == 0, r.stdout + r.stderr


def build_trees(workdir):
    old = workdir / "old"
    new = workdir / "new"
    msgs = []
    for tree in (old, new):
        (tree / "src/nouveau/vulkan/nvkmd/nvrm").mkdir(parents=True)
        (tree / VA_PATH).write_text(created_file(BASE_PATCH.read_text(), VA_PATH))
        (tree / HDR_PATH).write_text(created_file(BASE_PATCH.read_text(), HDR_PATH))
        ok, m = apply(tree, file_section((R / "nvk/nvk-bind-reuse-va.patch").read_text(), VA_PATH))
        msgs.append(m)
    ok, m = apply(new, NEW_PATCH.read_text())
    return old, new, ok, m


def slice_of(tree, first, last):
    text = (tree / VA_PATH).read_text()
    return text[text.index(first):text.index(last)]


PRELUDE = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <pthread.h>
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define FREE(p) free(p)
typedef uint32_t NvHandle; typedef uint32_t NvU32; typedef uint64_t NvU64; typedef uint32_t NV_STATUS;
#define NV_OK 0
typedef int VkResult;
#define VK_SUCCESS 0
#define VK_ERROR_UNKNOWN (-13)
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
struct vk_object_base { int unused; };
#define vk_error(obj, code) (code)
#define vk_errorf(obj, code, ...) (code)
#define DRF_DEF(a, b, c, d) 0
struct NvRmApi { int unused; };
struct nvkmd_dev; struct nvkmd_mem;
struct nvkmd_va { uint64_t addr; struct nvkmd_dev *dev; };
typedef pthread_mutex_t simple_mtx_t;
#define mtx_plain 0
#define simple_mtx_init(m, t) pthread_mutex_init(m, NULL)
#define simple_mtx_lock(m) pthread_mutex_lock(m)
#define simple_mtx_unlock(m) pthread_mutex_unlock(m)
#define simple_mtx_destroy(m) pthread_mutex_destroy(m)
struct nvkmd_nvrm_pdev { NvHandle hDevice; };
struct nvkmd_nvrm_dev { struct { struct nvkmd_nvrm_pdev *pdev; } base; };
struct nvkmd_nvrm_mem { NvHandle hMemoryPhys; bool isSystemMem; };
struct nvkmd_nvrm_va_map { uint64_t va_offset_B; uint64_t range_B; uint64_t mem_offset_B; NvHandle hMemoryPhys; NvU32 gpuMapFlags; };
struct nvkmd_nvrm_va {
   struct nvkmd_va base; NvHandle hMemoryPhys; NvHandle hMemoryVirt;
   simple_mtx_t maps_lock; struct nvkmd_nvrm_va_map *maps; uint32_t map_count; uint32_t map_cap;
};
static struct nvkmd_nvrm_pdev g_pdev = { 1 };
static struct nvkmd_nvrm_dev g_dev = { { &g_pdev } };
static struct nvkmd_nvrm_dev *nvkmd_nvrm_dev(struct nvkmd_dev *d) { (void)d; return &g_dev; }
static struct nvkmd_nvrm_pdev *nvkmd_nvrm_pdev(struct nvkmd_nvrm_pdev *p) { return p; }
static struct nvkmd_nvrm_va *nvkmd_nvrm_va(struct nvkmd_va *v) { return (struct nvkmd_nvrm_va *)v; }
static struct nvkmd_nvrm_mem *nvkmd_nvrm_mem(struct nvkmd_mem *m) { return (struct nvkmd_nvrm_mem *)m; }
static void nvkmd_nvrm_dev_api_ctl(struct nvkmd_nvrm_pdev *p, struct NvRmApi *rm) { (void)p; (void)rm; }

#define PAGE 0x10000ULL
#define NPAGES 128
#define NMEM 6
#define BASE_ADDR 0x200000000ULL
static struct { int live; NvHandle hMem; uint64_t off; uint64_t rel; uint64_t len; } rm_maps[4096];
static int mem_dead[NMEM + 1];
static unsigned long rm_refused;

NV_STATUS nvRmApiMapMemoryDma(struct NvRmApi *rm, NvHandle hDevice, NvHandle hVirt, NvHandle hMem, NvU64 off, NvU64 len, NvU32 flags, NvU64 *dmaOffset)
{
   (void)rm; (void)hDevice; (void)hVirt; (void)flags;
   uint64_t rel = *dmaOffset;
   if (mem_dead[hMem]) { rm_refused++; return 0x1f; }
   for (int i = 0; i < 4096; i++)
      if (rm_maps[i].live && rel < rm_maps[i].rel + rm_maps[i].len && rm_maps[i].rel < rel + len) { rm_refused++; return 0x1f; }
   for (int i = 0; i < 4096; i++)
      if (!rm_maps[i].live) {
         rm_maps[i].live = 1; rm_maps[i].hMem = hMem; rm_maps[i].off = off; rm_maps[i].rel = rel; rm_maps[i].len = len;
         *dmaOffset = BASE_ADDR + rel;
         return NV_OK;
      }
   return 0x1f;
}
NV_STATUS nvRmApiUnmapMemoryDma(struct NvRmApi *rm, NvHandle hDevice, NvHandle hVirt, NvHandle hMem, NvU32 flags, NvU64 abs)
{
   (void)rm; (void)hDevice; (void)hVirt; (void)flags;
   for (int i = 0; i < 4096; i++)
      if (rm_maps[i].live && BASE_ADDR + rm_maps[i].rel == abs) {
         if (rm_maps[i].hMem != hMem) { rm_refused++; return 0x1f; }
         rm_maps[i].live = 0;
         return NV_OK;
      }
   rm_refused++;
   return 0x1f;
}
'''

DRIVER = r'''
static unsigned long long rng_state = 88172645463325252ULL;
static unsigned rnd(unsigned n) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17; return (unsigned)(rng_state % n); }
static struct { int mem; uint64_t off; } want[NPAGES];

static int lookup(unsigned page, int *mem, uint64_t *off)
{
   uint64_t rel = (uint64_t)page * PAGE;
   for (int i = 0; i < 4096; i++)
      if (rm_maps[i].live && rel >= rm_maps[i].rel && rel < rm_maps[i].rel + rm_maps[i].len) {
         *mem = (int)rm_maps[i].hMem; *off = rm_maps[i].off + (rel - rm_maps[i].rel);
         return 1;
      }
   return 0;
}

int main(int argc, char **argv)
{
   int rounds = argc > 1 ? atoi(argv[1]) : 20000;
   int allow_frees = argc > 2 && argv[2][0] == 'f';
   struct nvkmd_nvrm_va va; memset(&va, 0, sizeof va);
   va.base.addr = BASE_ADDR; va.hMemoryVirt = 7;
   simple_mtx_init(&va.maps_lock, mtx_plain);
   struct nvkmd_nvrm_mem mems[NMEM + 1];
   for (int i = 1; i <= NMEM; i++) { mems[i].hMemoryPhys = i; mems[i].isSystemMem = false; }
   unsigned long failed_calls = 0, wrong_pages = 0, leftover_pages = 0;
   for (int r = 0; r < rounds; r++) {
      unsigned kind = rnd(10);
      if (kind == 9 && !allow_frees) kind = 8;
      if (kind == 9) {
         int m = 1 + (int)rnd(NMEM);
         mem_dead[m] = 1;
         for (int i = 0; i < 4096; i++) if (rm_maps[i].live && rm_maps[i].hMem == (NvHandle)m) rm_maps[i].live = 0;
         for (int p = 0; p < NPAGES; p++) if (want[p].mem == m) want[p].mem = 0;
         mem_dead[m] = 0;
         continue;
      }
      unsigned p0 = rnd(NPAGES), n = 1 + rnd(16);
      if (p0 + n > NPAGES) n = NPAGES - p0;
      VkResult res;
      if (kind < 6) {
         int m = 1 + (int)rnd(NMEM);
         uint64_t mo = (uint64_t)rnd(64) * PAGE;
         res = nvkmd_nvrm_va_bind_mem(&va.base, NULL, (uint64_t)p0 * PAGE, (struct nvkmd_mem *)&mems[m], mo, (uint64_t)n * PAGE);
         if (res == VK_SUCCESS) for (unsigned i = 0; i < n; i++) { want[p0 + i].mem = m; want[p0 + i].off = mo + (uint64_t)i * PAGE; }
      } else {
         res = nvkmd_nvrm_va_unbind(&va.base, NULL, (uint64_t)p0 * PAGE, (uint64_t)n * PAGE);
         if (res == VK_SUCCESS) for (unsigned i = 0; i < n; i++) want[p0 + i].mem = 0;
      }
      if (res != VK_SUCCESS) { failed_calls++; if (failed_calls > 3) break; }
      for (int p = 0; p < NPAGES; p++) {
         int got; uint64_t off;
         int mapped = lookup(p, &got, &off);
         if (want[p].mem && (!mapped || got != want[p].mem || off != want[p].off)) wrong_pages++;
         if (!want[p].mem && mapped) leftover_pages++;
      }
      if (wrong_pages > 3) break;
   }
   free(va.maps);
   printf("failed_calls=%lu wrong_pages=%lu leftover_pages=%lu rm_refused=%lu\n", failed_calls, wrong_pages, leftover_pages, rm_refused);
   return (failed_calls || wrong_pages) ? 1 : 0;
}
'''


def run_case(label, slice_text, workdir, frees=True):
    src = workdir / f"{label}_case.c"
    src.write_text(PRELUDE + slice_text + DRIVER)
    exe = workdir / f"{label}_case"
    cc = subprocess.run(["cc", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall", "-Wno-unused-function",
                         "-o", str(exe), str(src)], capture_output=True, text=True)
    if cc.returncode:
        return None, cc.stderr[-1500:]
    pr = subprocess.run([str(exe), "30000", "frees" if frees else "nofree"], capture_output=True, text=True)
    return pr, pr.stdout + pr.stderr


text = NEW_PATCH.read_text()
arm("patch is in the Mesa build chain", "nvk-sparse-rebind" in CHAIN)
arm("patch comes after nvk-bind-reuse-va", "nvk-bind-reuse-va nvk-sparse-rebind" in CHAIN or CHAIN.find("nvk-sparse-rebind") > CHAIN.find("nvk-bind-reuse-va"))

with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d)
    old_tree, new_tree, applied, why = build_trees(d)
    arm("patch applies after nvk-macos and nvk-bind-reuse-va", applied, why.strip())
    end = "const struct nvkmd_va_ops nvkmd_nvrm_va_ops"
    pr, out = run_case("fixed", slice_of(new_tree, "static uint32_t\nnvkmd_nvrm_va_first_map_ending_after", end), d)
    arm("fixed bind/unbind: no failed call, no wrong page under random sparse traffic", pr is not None and pr.returncode == 0, out.strip())
    arm("fixed bind/unbind: nothing stays mapped after an unbind", pr is not None and "leftover_pages=0" in out, out.strip())
    prn, outn = run_case("fixed_nofree", slice_of(new_tree, "static uint32_t\nnvkmd_nvrm_va_first_map_ending_after", end), d, frees=False)
    arm("fixed bind/unbind: RM refuses nothing while no memory is freed", prn is not None and prn.returncode == 0 and "rm_refused=0" in outn, outn.strip())
    pr0, out0 = run_case("old", slice_of(old_tree, "static VkResult\nnvkmd_nvrm_va_bind_mem(", end), d)
    arm("negative control: the code before the fix fails the same traffic", pr0 is not None and pr0.returncode != 0, out0.strip())
    arm("negative control: the code before the fix gets refused by RM", pr0 is not None and "rm_refused=0" not in out0, out0.strip())

sys.exit(1 if fails else 0)
