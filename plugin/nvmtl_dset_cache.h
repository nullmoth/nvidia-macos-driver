/*
 * NullMoth NVIDIA driver for macOS — nitro-perf v16 per-CB descriptor-set cache
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Header-only fixed-size (16-entry per stage) descriptor-set reuse cache scoped to a
 * single command buffer's bindtable (identical lifetime to bindtable->last[which]).
 *
 * When a Metal command buffer alternates across multiple textures/materials within a
 * frame (WindowServer compositing layers, UI atlases, multi-material 3D draws), the
 * 1-entry last[which] cache misses on every draw and calls vkAllocateDescriptorSets +
 * vkUpdateDescriptorSets. Because buffers reach Metal shaders via the dynamic-offset
 * address table UBO (NVMTL_ADDRESS_BINDING), two draws with the same active textures,
 * samplers, storage textures, texel-buffer mask, and address-table page can reuse the
 * exact same VkDescriptorSet with a fresh dynamic offset.
 *
 * Every hit verifies the exact key fields and all active slot descriptors byte-for-byte
 * (zero hash-collision false positives). Pipelines with >NVMTL_DCACHE_MAX_SLOTS active
 * non-address descriptors simply bypass the cache.
 */
#ifndef NVMTL_DSET_CACHE_H
#define NVMTL_DSET_CACHE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define NVMTL_DCACHE_WAYS      16u
#define NVMTL_DCACHE_MAX_SLOTS 16u

typedef struct {
    uint16_t binding;
    uint8_t  kind;
    uint8_t  pad;
    const void *h;
    size_t   off;
    size_t   size;
} nvmtl_dcache_slot;

typedef struct {
    uint64_t hash;
    uint64_t w[4];
    uint64_t tb[4];
    const void *ubuf;
    uint64_t urange;
    const void *tab;
    uint32_t hi;
    uint32_t gl;
    uint8_t  nent;
    uint8_t  valid;
    nvmtl_dcache_slot slots[NVMTL_DCACHE_MAX_SLOTS];
} nvmtl_dcache_key;

typedef struct {
    nvmtl_dcache_key key;
    void *set;
    unsigned set_idx;
} nvmtl_dcache_ent;

typedef struct {
    nvmtl_dcache_ent ent[NVMTL_DCACHE_WAYS];
    uint8_t count;
    uint8_t next_evict;
} nvmtl_dcache_stage;

static inline uint64_t nvmtl_dcache_mix64(uint64_t h, uint64_t v)
{
    h ^= v;
    h *= 0x100000001b3ull;
    return h;
}

static inline void nvmtl_dcache_key_begin(nvmtl_dcache_key *k, const uint64_t pm[4], const uint64_t tb[4],
                                          uint32_t hi, uint32_t gl, const void *ubuf, uint64_t urange, const void *tab)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 4; i++) {
        k->w[i] = pm[i];
        k->tb[i] = tb[i];
        h = nvmtl_dcache_mix64(h, pm[i]);
        h = nvmtl_dcache_mix64(h, tb[i]);
    }
    k->hi = hi;
    k->gl = gl;
    k->ubuf = ubuf;
    k->urange = urange;
    k->tab = tab;
    k->nent = 0;
    k->valid = 1;
    h = nvmtl_dcache_mix64(h, ((uint64_t)hi << 32) | (uint64_t)gl);
    h = nvmtl_dcache_mix64(h, (uint64_t)(uintptr_t)ubuf);
    h = nvmtl_dcache_mix64(h, urange);
    h = nvmtl_dcache_mix64(h, (uint64_t)(uintptr_t)tab);
    k->hash = h;
}

static inline int nvmtl_dcache_key_push(nvmtl_dcache_key *k, uint16_t binding, uint8_t kind, const void *handle, size_t off, size_t size)
{
    if (!k->valid || k->nent >= NVMTL_DCACHE_MAX_SLOTS) {
        k->valid = 0;
        return 0;
    }
    nvmtl_dcache_slot *s = &k->slots[k->nent++];
    s->binding = binding;
    s->kind = kind;
    s->pad = 0;
    s->h = handle;
    s->off = off;
    s->size = size;
    uint64_t h = k->hash;
    h = nvmtl_dcache_mix64(h, ((uint64_t)binding << 8) | (uint64_t)kind);
    h = nvmtl_dcache_mix64(h, (uint64_t)(uintptr_t)handle);
    h = nvmtl_dcache_mix64(h, (uint64_t)off);
    h = nvmtl_dcache_mix64(h, (uint64_t)size);
    k->hash = h;
    return 1;
}

static inline int nvmtl_dcache_key_eq(const nvmtl_dcache_key *a, const nvmtl_dcache_key *b)
{
    if (a->hash != b->hash || a->nent != b->nent || a->hi != b->hi || a->gl != b->gl ||
        a->ubuf != b->ubuf || a->urange != b->urange || a->tab != b->tab)
        return 0;
    if (a->w[0] != b->w[0] || a->w[1] != b->w[1] || a->w[2] != b->w[2] || a->w[3] != b->w[3])
        return 0;
    if (a->tb[0] != b->tb[0] || a->tb[1] != b->tb[1] || a->tb[2] != b->tb[2] || a->tb[3] != b->tb[3])
        return 0;
    for (uint8_t i = 0; i < a->nent; i++) {
        if (a->slots[i].binding != b->slots[i].binding ||
            a->slots[i].kind != b->slots[i].kind ||
            a->slots[i].h != b->slots[i].h ||
            a->slots[i].off != b->slots[i].off ||
            a->slots[i].size != b->slots[i].size)
            return 0;
    }
    return 1;
}

static inline const nvmtl_dcache_ent *nvmtl_dcache_lookup(const nvmtl_dcache_stage *st, const nvmtl_dcache_key *k)
{
    if (!st || !k || !k->valid) return NULL;
    for (uint8_t i = 0; i < st->count; i++) {
        if (nvmtl_dcache_key_eq(&st->ent[i].key, k))
            return &st->ent[i];
    }
    return NULL;
}

static inline void nvmtl_dcache_insert(nvmtl_dcache_stage *st, const nvmtl_dcache_key *k, void *set, unsigned set_idx)
{
    if (!st || !k || !k->valid || !set) return;
    for (uint8_t i = 0; i < st->count; i++) {
        if (nvmtl_dcache_key_eq(&st->ent[i].key, k)) {
            st->ent[i].set = set;
            st->ent[i].set_idx = set_idx;
            return;
        }
    }
    uint8_t dst;
    if (st->count < NVMTL_DCACHE_WAYS) {
        dst = st->count++;
    } else {
        dst = st->next_evict;
        st->next_evict = (uint8_t)((st->next_evict + 1u) % NVMTL_DCACHE_WAYS);
    }
    st->ent[dst].key = *k;
    st->ent[dst].set = set;
    st->ent[dst].set_idx = set_idx;
}

#endif /* NVMTL_DSET_CACHE_H */
