/*
 * Host unit test for nitro-perf v16 per-CB 16-way descriptor-set cache
 * (plugin/nvmtl_dset_cache.h).
 *
 * cc -O2 -Wall -Wextra -Werror tools/test_dset_cache.c -o /tmp/test_dset_cache && /tmp/test_dset_cache
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../plugin/nvmtl_dset_cache.h"

static int gFails = 0;
#define CHECK(name, cond) do { \
    int ok_ = !!(cond); \
    printf("%s %s\n", ok_ ? "ok  " : "FAIL", name); \
    if (!ok_) gFails++; \
} while (0)

static nvmtl_dcache_key make_tex_key(uintptr_t texHandle, uintptr_t sampHandle, uintptr_t ubuf, uint32_t hi)
{
    uint64_t pm[4] = { 0, 1ull << 0, 1ull << 0, 0 };
    uint64_t tb[4] = { 0, 0, 0, 0 };
    nvmtl_dcache_key k;
    nvmtl_dcache_key_begin(&k, pm, tb, hi, 0, (const void *)ubuf, 1536, (const void *)0x9000);
    nvmtl_dcache_key_push(&k, 64, 2, (const void *)texHandle, 0, 0);
    nvmtl_dcache_key_push(&k, 128, 3, (const void *)sampHandle, 0, 0);
    return k;
}

int main(void)
{
    nvmtl_dcache_stage st;
    memset(&st, 0, sizeof st);

    /* 1. Cycling 8 textures hits 100% after warmup */
    int hits = 0, misses = 0;
    for (int round = 0; round < 10; round++) {
        for (int t = 0; t < 8; t++) {
            nvmtl_dcache_key k = make_tex_key(0x1000u + (uintptr_t)t * 0x10u, 0x2000u, 0x5000u, 2);
            const nvmtl_dcache_ent *e = nvmtl_dcache_lookup(&st, &k);
            void *wantSet = (void *)(uintptr_t)(0xA000u + (uintptr_t)t * 0x100u);
            if (e) {
                hits++;
                if (e->set != wantSet || e->set_idx != (unsigned)t) gFails++;
            } else {
                misses++;
                nvmtl_dcache_insert(&st, &k, wantSet, (unsigned)t);
            }
        }
    }
    CHECK("cycle 8 textures x10: 8 misses, 72 hits", misses == 8 && hits == 72 && st.count == 8);

    /* 2. Address UBO page rollover misses */
    {
        nvmtl_dcache_key k1 = make_tex_key(0x1000u, 0x2000u, 0x5000u, 2);
        nvmtl_dcache_key k2 = make_tex_key(0x1000u, 0x2000u, 0x6000u, 2);
        CHECK("same ubuf hits", nvmtl_dcache_lookup(&st, &k1) != NULL);
        CHECK("different ubuf (page rollover) misses", nvmtl_dcache_lookup(&st, &k2) == NULL);
    }

    /* 3. Offset, hi, gl, urange, and tb mask sensitivity */
    {
        uint64_t pm[4] = { 1ull, 0, 0, 0 };
        uint64_t tb0[4] = { 0, 0, 0, 0 };
        uint64_t tb1[4] = { 1ull, 0, 0, 0 };
        nvmtl_dcache_key a, b;
        nvmtl_dcache_key_begin(&a, pm, tb0, 1, 0, (const void *)0x7000, 1536, (const void *)0x9000);
        nvmtl_dcache_key_push(&a, 0, 1, (const void *)0x3000, 256, 1024);
        nvmtl_dcache_insert(&st, &a, (void *)0xDEAD, 99);

        nvmtl_dcache_key_begin(&b, pm, tb0, 1, 0, (const void *)0x7000, 1536, (const void *)0x9000);
        nvmtl_dcache_key_push(&b, 0, 1, (const void *)0x3000, 512, 1024); /* different offset */
        CHECK("different slot offset misses", nvmtl_dcache_lookup(&st, &b) == NULL);

        nvmtl_dcache_key_begin(&b, pm, tb0, 1, 0, (const void *)0x7000, 1536, (const void *)0x9000);
        nvmtl_dcache_key_push(&b, 0, 1, (const void *)0x3000, 256, 2048); /* different size */
        CHECK("different slot size misses", nvmtl_dcache_lookup(&st, &b) == NULL);

        nvmtl_dcache_key_begin(&b, pm, tb1, 1, 0, (const void *)0x7000, 1536, (const void *)0x9000);
        nvmtl_dcache_key_push(&b, 0, 1, (const void *)0x3000, 256, 1024);
        CHECK("different texel-buffer mask misses", nvmtl_dcache_lookup(&st, &b) == NULL);

        nvmtl_dcache_key_begin(&b, pm, tb0, 1, 1, (const void *)0x7000, 1536, (const void *)0x9000);
        nvmtl_dcache_key_push(&b, 0, 1, (const void *)0x3000, 256, 1024);
        CHECK("different gl flag misses", nvmtl_dcache_lookup(&st, &b) == NULL);

        nvmtl_dcache_key_begin(&b, pm, tb0, 1, 0, (const void *)0x7000, 2048, (const void *)0x9000);
        nvmtl_dcache_key_push(&b, 0, 1, (const void *)0x3000, 256, 1024);
        CHECK("different urange misses", nvmtl_dcache_lookup(&st, &b) == NULL);
    }

    /* 4. Forged hash collision must be rejected by exact byte-for-byte check */
    {
        nvmtl_dcache_key kHit = make_tex_key(0x1000u, 0x2000u, 0x5000u, 2);
        nvmtl_dcache_key kForge = make_tex_key(0x9999u, 0x2000u, 0x5000u, 2);
        kForge.hash = kHit.hash;
        CHECK("forged hash collision rejected", nvmtl_dcache_lookup(&st, &kForge) == NULL);
    }

    /* 5. >NVMTL_DCACHE_MAX_SLOTS cleanly invalidates and bypasses cache */
    {
        uint64_t pm[4] = { 0x1FFFFull, 0, 0, 0 };
        uint64_t tb[4] = { 0, 0, 0, 0 };
        nvmtl_dcache_key big;
        nvmtl_dcache_key_begin(&big, pm, tb, 1, 0, (const void *)0x5000, 1536, (const void *)0x9000);
        int pushed = 0;
        for (uint16_t i = 0; i < NVMTL_DCACHE_MAX_SLOTS + 1u; i++) {
            pushed += nvmtl_dcache_key_push(&big, i, 2, (const void *)(uintptr_t)(0x4000u + i), 0, 0);
        }
        uint8_t prevCount = st.count;
        nvmtl_dcache_insert(&st, &big, (void *)0xBEEF, 7);
        CHECK("overflow >16 slots marks key invalid and bypasses cache",
              pushed == (int)NVMTL_DCACHE_MAX_SLOTS && !big.valid &&
              nvmtl_dcache_lookup(&st, &big) == NULL && st.count == prevCount);
    }

    /* 6. FIFO eviction preserves the 16 most recently inserted distinct entries */
    {
        memset(&st, 0, sizeof st);
        for (unsigned i = 0; i < 24u; i++) {
            nvmtl_dcache_key k = make_tex_key(0x10000u + (uintptr_t)i * 0x10u, 0x2000u, 0x5000u, 1);
            nvmtl_dcache_insert(&st, &k, (void *)(uintptr_t)(0xB000u + i), i);
        }
        int evictedGone = 1, recentPresent = 1;
        for (unsigned i = 0; i < 8u; i++) {
            nvmtl_dcache_key k = make_tex_key(0x10000u + (uintptr_t)i * 0x10u, 0x2000u, 0x5000u, 1);
            if (nvmtl_dcache_lookup(&st, &k) != NULL) evictedGone = 0;
        }
        for (unsigned i = 8u; i < 24u; i++) {
            nvmtl_dcache_key k = make_tex_key(0x10000u + (uintptr_t)i * 0x10u, 0x2000u, 0x5000u, 1);
            const nvmtl_dcache_ent *e = nvmtl_dcache_lookup(&st, &k);
            if (!e || e->set_idx != i) recentPresent = 0;
        }
        CHECK("FIFO eviction keeps newest 16 entries and evicts oldest 8",
              st.count == NVMTL_DCACHE_WAYS && evictedGone && recentPresent);
    }

    if (gFails) {
        printf("FAILED (%d)\n", gFails);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
