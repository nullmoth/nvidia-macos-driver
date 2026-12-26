"""The 610-to-387 translation of NVRMLegacy (kexts/NVRMLegacy/nvrml_r387.h) and its accelerator service (nvrml_accel.h).

Both headers are free of IOKit, so they are compiled and run here against a model of the 387 resource manager. The model
holds the rules read from NVIDIA's binary and from GreenMetal's working client: no object named 0, no memory class through
NvRmAlloc, exact control sizes, a channel only with a context DMA, no overlapping GPU mappings, children freed with their
parent. It is a model: it shows that the translation keeps those rules, not that a card accepts it.

Each mutant breaks one rule on purpose and must fail, so the checks are shown to detect what they guard."""
import os, shutil, subprocess, tempfile, unittest
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
SRC = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <set>
#include <vector>
typedef unsigned int NvU32; typedef unsigned long long NvU64;
extern "C" {
NvU32 NvRmAllocRoot(NvU32 *); NvU32 NvRmAlloc(NvU32, NvU32, NvU32, NvU32, void *);
NvU32 NvRmAllocMemory64(NvU32, NvU32, NvU32, NvU32, NvU32, void **, NvU64 *);
NvU32 NvRmFree(NvU32, NvU32, NvU32); NvU32 NvRmControl(NvU32, NvU32, NvU32, void *, NvU32);
NvU32 NvRmMapMemory(NvU32, NvU32, NvU32, NvU64, NvU64, void **, NvU32); NvU32 NvRmUnmapMemory(NvU32, NvU32, NvU32, void *, NvU32);
NvU32 NvRmMapMemoryDma(NvU32, NvU32, NvU32, NvU32, NvU64, NvU64, NvU32, NvU64 *);
NvU32 NvRmUnmapMemoryDma(NvU32, NvU32, NvU32, NvU32, NvU32, NvU64); NvU32 NvRmDupObject(NvU32, NvU32, NvU32, NvU32, NvU32, NvU32);
}
static long gHeap;                                       // bytes the headers hold
static void *nvrml_zalloc(size_t n) { gHeap += (long)n; return calloc(1, n); }
static void nvrml_zfree(void *p, size_t n) { gHeap -= (long)n; free(p); }
static bool gScattered;
static NvU64 nvrml_phys(void *k) { NvU64 a = (NvU64)k; return gScattered && (a & 0x1000) ? a + 0x100000000ull : a; }
static bool nvrml_copy_out(const unsigned long long *pg, NvU64 n, const void *src, NvU64 len) {
  for (NvU64 o = 0; o < len; o += 4096) { if (o / 4096 >= n) return false; memcpy((void *)pg[o / 4096], (const char *)src + o, len - o < 4096 ? len - o : 4096); }
  return true; }
#define NVRML_ALOG(...) ((void)0)
#include "nvrml_accel.h"

static int gBad;
#define CHECK(x) do { if (!(x)) { gBad++; if (gBad < 20) printf("FAIL %d: %s\n", __LINE__, #x); } } while (0)
#define RULE(x) do { if (!(x)) { gBad++; if (gBad < 20) printf("RULE %d: %s\n", __LINE__, #x); } } while (0)

// ---------------------------------------------------------------- the model
struct O { NvU32 parent, cls; NvU64 va, size; bool gr; };
typedef std::pair<NvU32, NvU32> K;
static std::map<K, O> R;
struct M { NvU32 c, dma, mem; NvU64 va, len; };
static std::vector<M> Maps;
static std::map<void *, void *> Cpu;                     // aligned -> raw
static NvU32 gRoot = 0xc1d00000, gCopyInstance = 2, gScheduled; static int gGrShift = 3; static NvU32 gFailCls;
static bool has(NvU32 c, NvU32 h) { return R.count(K(c, h)) != 0; }
static NvU32 fresh(NvU32 c, NvU32 p, NvU32 h) { return !h ? 0x33 : has(c, h) ? 0x19 : !has(c, p) ? 0x36 : 0; }
static NvU32 device(NvU32 c, NvU32 h) { while (has(c, h) && h != c) { O &o = R[K(c, h)]; if (o.cls == 0x80) return h; h = o.parent; } return 0; }
NvU32 NvRmAllocRoot(NvU32 *h) { *h = ++gRoot; R[K(*h, *h)] = O{ 0, 0, 0, 0, false }; return 0; }
NvU32 NvRmAlloc(NvU32 c, NvU32 p, NvU32 h, NvU32 cls, void *a) {
  NvU32 st = fresh(c, p, h); RULE(st != 0x33); if (st) return st;
  if (cls == gFailCls) return 0x51;
  const NvU32 *q = (const NvU32 *)a; O o = { p, cls, 0, 0, false };
  switch (cls) {
  case 0x80: RULE(q); for (int i = 2; i < 14; i++) RULE(q[i] == 0); RULE(!q[1] || has(q[1], q[1])); break;
  case 0x2080: RULE(R[K(c, p)].cls == 0x80); break;
  case 0xa06f: case 0xa16f: case 0xb06f: case 0xc06f:
    RULE(q); RULE(q[1] && has(c, q[1]) && R[K(c, q[1])].cls == 2); RULE(q[4]); break;
  case 0xa0b5: case 0xb0b5: case 0xc0b5: case 0xc1b5:
    RULE(R[K(c, p)].gr);                                 // the copy object after 3D, or the channel is a copy channel
    if (!a || q[0] != 0 || q[1] != gCopyInstance) return 0x3b; break;
  case 0xb097: case 0xb0c0: case 0x902d: case 0xa140: RULE(!a); R[K(c, p)].gr = true; break;
  default: RULE(!"class not known to this RM"); return 0x22; }
  R[K(c, h)] = o; return 0; }
NvU32 NvRmAllocMemory64(NvU32 c, NvU32 p, NvU32 h, NvU32 cls, NvU32 fl, void **, NvU64 *lim) {
  NvU32 st = fresh(c, p, h); if (st) return st;
  if (cls == gFailCls) return 0x51;
  RULE(cls == 0x3e || cls == 0x70); RULE(fl == 0x2010); RULE(R[K(c, p)].cls == 0x80);
  R[K(c, h)] = O{ p, cls, 0, *lim + 1, false }; return 0; }
NvU32 NvRmAllocContextDma2(NvU32 c, NvU32 h, NvU32 cls, NvU32, NvU32 mem, NvU64 off, NvU64 lim) {
  NvU32 st = fresh(c, c, h); if (st) return st;
  if (!has(c, mem) || cls != 2 || off + lim >= R[K(c, mem)].size) return 0x1f;
  if (gFailCls == 2) return 0x51;
  R[K(c, h)] = O{ c, 2, 0, R[K(c, mem)].cls == 0x70 ? lim + 1 : 0, false }; return 0; }
NvU32 NvRmBindContextDma(NvU32 c, NvU32 ch, NvU32 d) { return has(c, ch) && has(c, d) && gFailCls != 0xb1d ? 0 : 0x33; }
NvU32 NvRmVidHeapControl(void *v) {
  N387HeapAlloc *a = (N387HeapAlloc *)v; RULE(a->function == 2); RULE(a->flags & 0x4000); RULE(!(a->size & 4095));
  NvU32 st = fresh(a->hRoot, a->hParent, a->hMemory); if (st) return st;
  if (a->flags & 0x80000) {
    RULE(a->format);
    static NvU64 next = 0x9000000000ull;                 // where the RM puts what it may choose: above this side's range
    NvU64 va = (a->flags & 0x10) ? a->offset : next; if (!(a->flags & 0x10)) next += a->size + 0x20000;
    if (gFailCls == 0x50a0 && (a->flags & 0x10)) return 0x51;
    RULE(!(va & 0x1ffff));
    for (auto &e : R) if (e.first.first == a->hRoot && e.second.cls == 0x50a0 && device(a->hRoot, e.first.second) == a->hParent) RULE(va + a->size <= e.second.va || va >= e.second.va + e.second.size);
    a->offset = va; R[K(a->hRoot, a->hMemory)] = O{ a->hParent, 0x50a0, va, a->size, false }; return 0; }
  RULE(a->owner == 0xDEAF000B);                          // the tag this RM keeps through system sleep
  RULE((a->attr & (3u << 25)) == 0); RULE((a->attr >> 29) == 2); RULE(((a->attr >> 23) & 3) == 1);
  a->offset = 0x100000; a->limit = a->size - 1; R[K(a->hRoot, a->hMemory)] = O{ a->hParent, 0x40, 0, a->size, false }; return 0; }
NvU32 NvRmFree(NvU32 c, NvU32 p, NvU32 h) {
  if (!has(c, h)) return 0x33;
  if (h != c && R[K(c, h)].parent != p) { RULE(!"freed under the wrong parent"); return 0x36; }
  for (bool more = true; more;) { more = false; for (auto &e : R) if (e.first.first == c && e.first.second != h && e.second.parent == h) { NvRmFree(c, h, e.first.second); more = true; break; } }
  for (size_t i = 0; i < Maps.size();) if (Maps[i].c == c && (Maps[i].dma == h || Maps[i].mem == h)) Maps.erase(Maps.begin() + (long)i); else i++;
  R.erase(K(c, h)); return 0; }
NvU32 NvRmMapMemoryDma(NvU32 c, NvU32 d, NvU32 dma, NvU32 mem, NvU64 off, NvU64 len, NvU32 fl, NvU64 *va) {
  if (!has(c, dma) || !has(c, mem)) return 0x33;
  O &o = R[K(c, dma)], &m = R[K(c, mem)]; RULE(device(c, mem) == d);
  if (off + len > m.size) return 0x2e;
  RULE(fl & (1u << 15)); RULE(!(*va & 4095)); RULE(!(len & 4095));
  if (o.cls == 2) RULE(*va + len <= o.size); else { RULE(o.cls == 0x50a0); RULE(*va >= o.va && *va + len <= o.va + o.size); }
  for (auto &e : Maps) if (e.c == c && device(c, e.mem) == d) RULE(*va + len <= e.va || *va >= e.va + e.len);
  Maps.push_back(M{ c, dma, mem, *va, len }); return 0; }
NvU32 NvRmUnmapMemoryDma(NvU32 c, NvU32, NvU32 dma, NvU32 mem, NvU32, NvU64 va) {
  for (size_t i = 0; i < Maps.size(); i++) if (Maps[i].c == c && Maps[i].dma == dma && Maps[i].mem == mem && Maps[i].va == va) { Maps.erase(Maps.begin() + (long)i); return 0; }
  return 0x1f; }
static bool gDead;
NvU32 NvRmMapMemory(NvU32 c, NvU32, NvU32 h, NvU64 off, NvU64 len, void **k, NvU32) {
  if (!has(c, h)) return 0x33;
  if (off + len > R[K(c, h)].size) return 0x2e;
  void *p = nullptr; if (posix_memalign(&p, 8192, len)) return 0x51;
  memset(p, 0, len); Cpu[p] = p; *k = p; return 0; }
NvU32 NvRmUnmapMemory(NvU32 c, NvU32, NvU32 h, void *k, NvU32) { RULE(has(c, h)); RULE(Cpu.count(k)); Cpu.erase(k); free(k); return 0; }
NvU32 NvRmDupObject(NvU32 c, NvU32 p, NvU32 h, NvU32 sc, NvU32 s, NvU32) {
  NvU32 st = fresh(c, p, h); RULE(st != 0x33); if (st) return st;
  if (!has(sc, s)) return 0x33;
  O o = R[K(sc, s)]; o.parent = p; R[K(c, h)] = o; return 0; }
NvU32 NvRmControl(NvU32 c, NvU32 h, NvU32 cmd, void *p, NvU32 n) {
  if (!has(c, h)) return 0x33;
  NvU32 *q = (NvU32 *)p;
  switch (cmd) {
  case 0x201: if (n != 128) return 0x3a; q[0] = 0x100; q[1] = 0x300; return 0;
  case 0x202: if (n != 0x28) return 0x3a; if (q[0] != 0x300) return 0x1f; q[2] = 1; q[3] = 0; return 0;
  case 0x20800110: if (n != 0x84) return 0x3a; strcpy((char *)(q + 1), "GeForce 930MX"); return 0;
  case 0xA06F0103: if (n != 1) return 0x3a; gScheduled = *(unsigned char *)p; return 0;
  case 0x20801201: { if (n != 16 || R[K(c, h)].cls != 0x2080) return 0x3a;
    NvU32 *e = *(NvU32 **)(q + 2); const NvU32 i = e[0] + (NvU32)gGrShift;
    // GM108: 384 cores, one GPC of three TPCs, one SM each
    e[1] = i == 0x0C ? 0x500 : i == 0x1D ? 384 : i == 0x17 ? 4 : i == 0x20 ? 1 : 7; return 0; } }
  return 0x56; }

// ---------------------------------------------------------------- the checks
static NvU32 mem(Nvrml387 &rm, NvU32 c, NvU32 d, NvU32 cls, NvU64 size, NvU32 *h, N610Mem *out = nullptr, NvU32 kind = 0, NvU32 fl = 0, NvU64 al = 0, NvU64 at = 0) {
  N610Mem p = {}; p.size = size; p.format = kind; p.flags = fl; p.alignment = al; p.offset = at; p.attr = cls == 0x40 ? 1u << 25 | 7u << 29 : 0;
  *h = 0; NvU32 st = rm.alloc(c, d, h, cls, &p); if (out) *out = p; return st; }
static void setup(Nvrml387 &rm, NvU32 *c, NvU32 *d, NvU32 *s) {
  CHECK(rm.allocRoot(c) == 0); NvU32 dp[14] = { 1, *c, 5, 6, 7, 8 }; *d = *s = 0;
  CHECK(rm.alloc(*c, *c, d, 0x80, dp) == 0); NvU32 z = 0; CHECK(rm.alloc(*c, *d, s, 0x2080, &z) == 0); }

static void userland() {                                 // what the Vulkan driver does to bring up a queue
  Nvrml387 rm; NvU32 c, d, s; setup(rm, &c, &d, &s);
  NvU32 vas = 0, st, sys, vram, va, tva; N610Mem p;
  CHECK(rm.alloc(c, d, &vas, 0x90f1, nullptr) == 0 && vas);
  CHECK(mem(rm, c, d, 0x3e, 0x1001, &sys, &p) == 0 && p.size == 0x2000 && p.limit == 0x1fff);
  CHECK(mem(rm, c, d, 0x40, 0x5000, &vram, &p) == 0 && p.size == 0x5000);
  CHECK(mem(rm, c, d, 0x50a0, 0x40000, &va, &p) == 0 && p.offset >= 0x200000000ull && !(p.offset & 0x1ffff));
  const NvU64 a = p.offset; NvU64 g = 0;
  CHECK(rm.mapDma(c, d, va, vram, 0, 0x5000, 0, 0x10000, &g) == 0 && g == a + 0x10000);
  CHECK(rm.mapDma(c, d, va, sys, 0, 0x2000, 1u << 4, 0, &g) == 0 && g == a);
  CHECK(rm.mapDma(c, d, va, sys, 0, 0x2000, 0, 0x3f000, &g) == N387_ERR_LIMIT);          // past the end
  CHECK(rm.mapDma(c, d, va, sys, 0, 0x2000, 0, ~0ull - 0xfff, &g) == N387_ERR_LIMIT);    // wraps
  CHECK(rm.mapDma(c, d, vram, sys, 0, 0x1000, 0, 0, &g) == N387_ERR_HANDLE);             // not a reservation
  CHECK(rm.unmapDma(c, d, va, 0x10000) == N387_ERR_ARGUMENT);                            // relative: names no mapping
  CHECK(rm.unmapDma(c, d, va, a + 0x10000) == 0 && Maps.size() == 1);
  CHECK(mem(rm, c, d, 0x50a0, 0x30000, &tva, &p, 0xfe) == 0 && p.format == 0xfe && p.size == 0x40000);   // tiled
  CHECK(rm.mapDma(c, d, tva, vram, 0, 0x5000, 1u << 3, 0, &g) == 0 && g == p.offset);
  N610CtxDma cd = { 0, 0, sys, 0, 0, 0xfff }; NvU32 err = 0, ch = 0; CHECK(rm.alloc(c, d, &err, 2, &cd) == 0);
  N610Channel cp = { err, 0, a, 0x8000, 0, 0 }; NvU32 e[5] = {};
  cp.hContextShare = 5; CHECK(rm.alloc(c, d, &ch, 0xa16f, &cp) == N387_ERR_NOT_SUPPORTED && !ch); cp.hContextShare = 0;
  CHECK(rm.alloc(c, d, &ch, 0xa16f, &cp) == 0);
  CHECK(rm.alloc(c, ch, &e[0], 0xb097, nullptr) == 0); CHECK(rm.alloc(c, ch, &e[1], 0xb0c0, nullptr) == 0);
  CHECK(rm.alloc(c, ch, &e[2], 0x902d, nullptr) == 0); CHECK(rm.alloc(c, ch, &e[3], 0xa140, nullptr) == 0);
  CHECK(rm.alloc(c, ch, &e[4], 0xb0b5, nullptr) == 0);
  NvrmlChannel run[2] = {}; CHECK(rm.runningChannels(run, 2) == 0);
  CHECK(rm.schedule(c, ch, true) == 0 && gScheduled == 1);
  CHECK(rm.runningChannels(run, 2) == 1 && run[0].client == c && run[0].device == rm.find(c, ch)->device && run[0].device && run[0].h == ch && rm.runningChannels(nullptr, 0) == 1);
  NvU32 bad = 0; CHECK(rm.alloc(c, d, &bad, 0xa06c, nullptr) == N387_ERR_NOT_SUPPORTED && !bad);
  bad = sys; CHECK(rm.alloc(c, d, &bad, 0x3e, &p) == N387_ERR_DUPLICATE_NAME);
  CHECK(rm.isLeaf(c, sys) && !rm.isLeaf(c, d) && !rm.isLeaf(c, 0x1234));
  // controls
  unsigned char nm[132] = {}; CHECK(rm.nameString(c, s, nm, 68) == 0 && !strcmp((char *)nm + 4, "GeForce 930MX"));
  CHECK(rm.nameString(c, s, nm, 100) == N387_ERR_PARAM_STRUCT);
  NvU32 v = 0, gp, per, tp; CHECK(rm.grInfo(c, d, 0x0C, &v) == 0 && v == 0x500); CHECK(rm.grInfo(c, d, 0x40, &v) != 0);
  CHECK(rm.topology(c, s, &gp, &per, &tp) == 0 && gp == 1 && tp == 3 && Nvrml387::tpcsInGpc(0, gp, per, tp) == 3);
  gGrShift = 0; { Nvrml387 o; NvU32 c2, d2, s2; setup(o, &c2, &d2, &s2); CHECK(o.grInfo(c2, d2, 0x1D, &v) == 0 && v == 384); o.free(c2, c2, c2); o.destroy(); } gGrShift = 3;
  // a freed channel takes its engine objects along; a freed reservation its mappings
  CHECK(rm.free(c, 0, ch) == 0 && !rm.find(c, e[0]) && !rm.find(c, e[4])); CHECK(rm.free(c, 0, e[0]) == N387_ERR_HANDLE);
  CHECK(rm.free(c, 0, va) == 0 && Maps.size() == 1); CHECK(rm.free(c, 0, tva) == 0 && Maps.empty());
  CHECK(rm.free(c, 0, d) == 0 && rm.count() == 1 + 1);   // the client, and the error context DMA hanging off it
  CHECK(rm.free(c, 0, err) == 0);
  CHECK(R.size() == 1);
  CHECK(rm.free(c, c, c) == 0 && rm.count() == 0 && R.empty()); rm.destroy(); }

static void failures() {                                 // a refusal leaves nothing behind
  Nvrml387 rm; NvU32 c, d, s; setup(rm, &c, &d, &s); NvU32 h; const size_t base = R.size();
  gFailCls = 0x70; CHECK(mem(rm, c, d, 0x50a0, 0x1000, &h) == 0x51 && !h && R.size() == base);
  gFailCls = 2; CHECK(mem(rm, c, d, 0x50a0, 0x1000, &h) == 0x51 && !h && R.size() == base);
  gFailCls = 0; CHECK(mem(rm, c, d, 0x50a0, 0x1000, &h) == 0); const size_t up = R.size();
  NvU32 x; N610Mem p; gFailCls = 0x50a0; CHECK(mem(rm, c, d, 0x50a0, 0x20000, &x, &p, 0xfe) == 0 && p.offset >= 0x9000000000ull);
  gFailCls = 0; CHECK(rm.free(c, 0, x) == 0 && R.size() == up);
  N610Channel cp = { 0, 0, 0, 64, 0, 0 }; NvU32 ch = 0; gFailCls = 0xb1d; CHECK(rm.alloc(c, d, &ch, 0xb06f, &cp) != 0 && !ch && R.size() == up); gFailCls = 0;
  CHECK(mem(rm, c, d, 0x50a0, 0, &x) == N387_ERR_ARGUMENT); CHECK(mem(rm, c, d, 0x50a0, ~0ull, &x) == N387_ERR_ARGUMENT);
  CHECK(mem(rm, c, d, 0x3e, ~0ull, &x) == N387_ERR_ARGUMENT); CHECK(mem(rm, c, d, 0x40, 0, &x) == N387_ERR_ARGUMENT);
  CHECK(mem(rm, c, d, 0x50a0, 0x1000, &x, nullptr, 0, 0x100, 0x3000) == N387_ERR_ARGUMENT);
  CHECK(mem(rm, c, 0x777, 0x3e, 0x1000, &x) == N387_ERR_PARENT);
  CHECK(mem(rm, c, d, 0x50a0, 0x1000, &x, &p, 0, 0x10, 0, 0x300000000ull) == 0 && p.offset == 0x300000000ull);
  CHECK(mem(rm, c, d, 0x50a0, 0x1000, &h, &p, 0, 0x10, 0, 0x300000000ull) == N387_ERR_NO_MEMORY);       // taken
  CHECK(mem(rm, c, d, 0x50a0, 0x1000, &h, &p, 0, 0x10, 0, 0x10000000ull) == N387_ERR_NO_MEMORY);        // a shader window
  rm.free(c, c, c); rm.destroy(); CHECK(R.empty()); }

static void churn() {                                    // two devices, random work, compared with the model throughout
  Nvrml387 rm; NvU32 c, d[2], s; setup(rm, &c, &d[0], &s); NvU32 dp[14] = { 2 }; d[1] = 0; CHECK(rm.alloc(c, c, &d[1], 0x80, dp) == 0);
  struct V { NvU32 h; int dv; NvU64 va, size; }; std::vector<V> v; std::vector<std::pair<NvU32, int>> ms; srand(1);
  for (int i = 0; i < 8000; i++) {
    const int k = rand() % 10, dv = rand() & 1; NvU32 h; N610Mem p; const NvU64 sz = (NvU64)(rand() % 300 + 1) * 4096;
    if (k < 3) { if (mem(rm, c, d[dv], k ? 0x3e : 0x40, sz, &h) == 0) ms.push_back({ h, dv }); else CHECK(!"memory"); }
    else if (k < 6) { const NvU64 al = 0x20000ull << (rand() % 6);
      if (mem(rm, c, d[dv], 0x50a0, sz, &h, &p, rand() % 3 ? 0 : 0xfe, 0x100, al) == 0) { CHECK(!(p.offset & (al - 1)));
        for (auto &o : v) if (o.dv == dv) CHECK(p.offset + p.size <= o.va || p.offset >= o.va + o.size);
        v.push_back(V{ h, dv, p.offset, p.size }); } else CHECK(!"reservation"); }
    else if (k < 8 && !v.empty() && !ms.empty()) { V &o = v[(size_t)rand() % v.size()]; auto &m = ms[(size_t)rand() % ms.size()];
      if (m.second != o.dv) continue;
      const NvU64 off = (NvU64)rand() % (o.size / 4096) * 4096; bool busy = false; for (auto &e : Maps) busy |= device(c, e.mem) == d[o.dv] && e.va < o.va + off + 4096 && o.va + off < e.va + e.len;
      if (busy) CHECK(rm.unmapDma(c, d[o.dv], o.h, o.va + off) == 0); else { NvU64 g = 0; CHECK(rm.mapDma(c, d[o.dv], o.h, m.first, 0, 4096, 0, off, &g) == 0 && g == o.va + off); } }
    else if (k == 8 && v.size() > 60) { size_t j = (size_t)rand() % v.size(); CHECK(rm.free(c, 0, v[j].h) == 0); for (auto &e : Maps) CHECK(e.va + e.len <= v[j].va || e.va >= v[j].va + v[j].size || device(c, e.mem) != d[v[j].dv]); v[j] = v.back(); v.pop_back(); }
    else if (k == 9 && ms.size() > 400) { size_t j = (size_t)rand() % ms.size(); bool used = false; for (auto &e : Maps) used |= e.mem == ms[j].first; if (used) continue; CHECK(rm.free(c, 0, ms[j].first) == 0); ms[j] = ms.back(); ms.pop_back(); }
  }
  for (auto &o : v) CHECK(rm.find(c, o.h)); for (auto &m : ms) CHECK(rm.find(c, m.first));
  for (auto &o : v) CHECK(rm.free(c, 0, o.h) == 0);
  // everything given back: one reservation of the whole range fits again
  NvU32 h; CHECK(mem(rm, c, d[0], 0x50a0, 0x7e00000000ull, &h) == 0);
  CHECK(rm.free(c, 0, d[1]) == 0); for (auto &m : ms) CHECK((rm.find(c, m.first) != nullptr) == (m.second == 0));
  rm.free(c, c, c); rm.destroy(); CHECK(R.empty() && Maps.empty()); }

static void accelerator() {
  static NvrmlAccel ac; CHECK(ac.ready(3) && ac.gpuId() == 0x300);
  NVRMVramRequest r = {}; r.version = NVRM_VRAM_ABI_VERSION; r.size = 100000; CHECK(ac.allocVram(&r));
  CHECK(r.handle && r.kva && r.phys == (NvU64)r.kva && r.actualSize == 0x20000 && r.mappedTotal == 0x20000 && r.allocationCookie);
  CHECK(!ac.memoryKept() && ac.markMemory() && ac.memoryKept());                       // the sleep check sees a single wrong word
  { NvU32 *m = nullptr; for (auto &e : Cpu) if (((NvU32 *)e.first)[1]) m = (NvU32 *)e.first; CHECK(m); const NvU32 was = m ? m[77] : 0;
    if (m) { m[77] ^= 1; CHECK(!ac.memoryKept()); m[77] = was; CHECK(ac.memoryKept()); CHECK(ac.markMemory() && m[77] != was && ac.memoryKept()); } }
  gScattered = true; NVRMVramRequest q = {}; q.version = NVRM_VRAM_ABI_VERSION; q.size = 0x20000; const size_t n = R.size(); CHECK(!ac.allocVram(&q) && !q.handle && R.size() == n); gScattered = false;
  q.size = 1ull << 40; CHECK(!ac.allocVram(&q)); q.size = 0; CHECK(!ac.allocVram(&q)); q.size = 160ull << 20; CHECK(!ac.allocVram(&q)); q.version = 1; q.size = 4096; CHECK(!ac.allocVram(&q));
  NVRMRmHandles h = {}; h.version = NVRM_GPUVA_ABI_VERSION; CHECK(ac.handles(&h) && h.kapiDevice);
  NVRMGpuVaRequest g = {}; g.version = NVRM_GPUVA_ABI_VERSION; g.kapiDevice = h.kapiDevice; g.size = 100000; g.align = 0x40000; CHECK(ac.vaAlloc(&g) && g.gpuva && !(g.gpuva & 0x3ffff));
  g.kapiMemory = r.handle; CHECK(ac.vaMap(&g) && Maps.size() == 1);
  g.flags = NVRM_GPUVA_FLAG_UNMAP_ONLY; CHECK(ac.vaFree(&g) && Maps.empty()); g.flags = 0; CHECK(ac.vaMap(&g)); CHECK(ac.vaFree(&g) && Maps.empty()); CHECK(!ac.vaFree(&g));
  g.kapiDevice = &g; CHECK(!ac.vaAlloc(&g));
  // sharing: only the named client, only that memory, only once
  Nvrml387 app, other; NvU32 c, d, s, c2, d2, s2; setup(app, &c, &d, &s); setup(other, &c2, &d2, &s2);
  NVRMSurfShareRm sh = {}; sh.version = NVRM_SS_RM_VERSION; sh.op = NVRM_SS_RM_SHARE_KAPI; sh.kapiDevice = h.kapiDevice; sh.kapiMemory = r.handle; sh.target = c; sh.status = 9;
  NvU32 o = 0; ac.share(&sh); CHECK(sh.status == 0 && sh.hObject);
  CHECK(ac.dupGranted(other, c2, d2, &o, sh.hObject, 0) == N387_ERR_CLIENT && !o);
  CHECK(ac.dupGranted(app, c, d, &o, sh.hObject + 1, 0) == N387_ERR_CLIENT && !o);
  CHECK(ac.dupGranted(app, c, d, &o, sh.hObject, 0) == 0 && o && app.find(c, o)->size == 0x20000);
  o = 0; CHECK(ac.dupGranted(app, c, d, &o, sh.hObject, 0) == N387_ERR_CLIENT);
  ac.share(&sh); ac.forget(c); CHECK(ac.dupGranted(app, c, d, &o, sh.hObject, 0) == N387_ERR_CLIENT);
  sh.kapiMemory = &sh; ac.share(&sh); CHECK(sh.status == NVRM_SS_NO_VRAM && !sh.hObject); sh.kapiMemory = r.handle;
  // page-off
  void *pg = nullptr; CHECK(!posix_memalign(&pg, 4096, 0x8000)); memset(r.kva, 0x5c, 0x20000); unsigned long long pa[8]; for (int i = 0; i < 8; i++) pa[i] = (NvU64)pg + 4096ull * (unsigned)(7 - i);
  NVRMSurfPageoff f = {}; f.version = NVRM_SS_RM_VERSION; f.kapiDevice = h.kapiDevice; f.kapiMemory = r.handle; f.pages = pa; f.pageCount = 8; f.length = 0x7801; ((char *)r.kva)[0x1000] = 7;
  ac.pageOff(&f); CHECK(f.status == 0 && ((char *)pa[1])[0] == 7 && ((char *)pa[7])[0x800] == 0x5c); f.pageCount = 7; ac.pageOff(&f); CHECK(f.status == NVRM_SS_TOO_SMALL);
  f.pageCount = 8; f.length = 0x20001; ac.pageOff(&f); CHECK(f.status == NVRM_SS_TOO_SMALL); free(pg);
  // a freed surface: its grant dies with it, the app's copy lives on
  ac.share(&sh); NVRMVramRequest w = r; w.allocationCookie++; CHECK(!ac.freeVram(&w)); w = r; CHECK(ac.freeVram(&r)); CHECK(!ac.freeVram(&w));
  CHECK(ac.dupGranted(app, c, d, &o, sh.hObject, 0) == N387_ERR_CLIENT); CHECK(app.count() == 4);
  app.free(c, c, c); app.destroy(); other.free(c2, c2, c2); other.destroy();
  r = NVRMVramRequest{}; r.version = NVRM_VRAM_ABI_VERSION; r.size = 0x10000; CHECK(ac.allocVram(&r)); ac.stop(); CHECK(R.empty() && Cpu.empty()); }

int main() {
  userland(); failures(); churn(); accelerator(); CHECK(gHeap == 0);
  printf(gBad ? "%d BAD\n" : "ALL OK\n", gBad); return gBad ? 1 : 0; }
'''

# (file, original, broken). Every one must make the run fail.
MUTANTS = {
    "handle 0 passed on": ("nvrml_r387.h", "const NvU32 n = *h ? *h : newHandle(c);\n        const NvU32 st = allocAs", "const NvU32 n = *h;\n        const NvU32 st = allocAs"),
    "channel without a context DMA": ("nvrml_r387.h", "q[0] = p->hObjectError; q[1] = s->ctx;", "q[0] = p->hObjectError; q[1] = 0;"),
    "128 KB pages kept": ("nvrml_r387.h", "N387_ATTR_COHERENCY_WC | N387_ATTR_PAGE_SIZE_4KB;", "N387_ATTR_COHERENCY_WC;"),
    "no bound on a mapping": ("nvrml_r387.h", "if (!len || off > v->size || len > v->size - off) return N387_ERR_LIMIT;", ""),
    "mappings outlive a reservation": ("nvrml_r387.h", "if (o->kind == kObjVirt) unmapAll(o);", ""),
    "neighbouring ranges not joined": ("nvrml_r387.h", "const bool left = i && s.r[i - 1].end == base,", "const bool left = false,"),
    "card memory without the kept tag": ("nvrml_r387.h", "v.owner = kNvrmlOwnerKept;", "v.owner = 1;"),
    "running channel not noted": ("nvrml_r387.h", "o->running = on;", "(void)0;"),
    "schedule with the 610 size": ("nvrml_r387.h", "0xA06F0103, q, 1)", "0xA06F0103, q, 4)"),
    "records of freed children kept": ("nvrml_r387.h", "kind == kObjChannel) dropOrphans(c);", "false) dropOrphans(c);"),
    "grant reusable": ("nvrml_accel.h", "g = Grant{};\n            const NvrmlObj *o", "const NvrmlObj *o"),
    "grant for any client": ("nvrml_accel.h", "g.target != into || ", ""),
    "scattered VRAM accepted": ("nvrml_accel.h", "!= first + o) return 0;", "== 1) return 0;"),
}


def run(mutant=None):
    with tempfile.TemporaryDirectory() as t:
        leg, rm = os.path.join(t, "NVRMLegacy"), os.path.join(t, "NVRM")
        os.mkdir(leg); os.mkdir(rm)
        for h in ("nvrm_vram_abi.h", "nvrm_gpuva_abi.h", "nvrm_surfshare_abi.h"):
            shutil.copy(os.path.join(ROOT, "kexts/NVRM", h), rm)
        for h in ("nvrml_sleep.h", "nvrml_r387.h", "nvrml_accel.h"):
            with open(os.path.join(ROOT, "kexts/NVRMLegacy", h)) as f:
                s = f.read()
            if mutant and mutant[0] == h:
                assert s.count(mutant[1]) == 1, "mutant no longer applies: %r" % (mutant[1],)
                s = s.replace(mutant[1], mutant[2])
            with open(os.path.join(leg, h), "w") as f:
                f.write(s)
        src, exe = os.path.join(t, "t.cpp"), os.path.join(t, "t")
        with open(src, "w") as f:
            f.write(SRC)
        subprocess.run(["xcrun", "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wno-unused", "-fno-rtti",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-I", leg, "-o", exe, src], check=True)
        return subprocess.run([exe], capture_output=True, text=True, timeout=300)


class NvrmlR387(unittest.TestCase):
    def test_translation(self):
        r = run()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr[-3000:])
        self.assertIn("ALL OK", r.stdout)

    def test_mutants(self):
        with ThreadPoolExecutor(4) as pool:
            results = dict(zip(MUTANTS, pool.map(run, MUTANTS.values())))
        for name, r in results.items():
            with self.subTest(name):
                self.assertNotEqual(r.returncode, 0, "not detected")


if __name__ == "__main__":
    unittest.main()
