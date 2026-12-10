/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include <metal_stdlib>
using namespace metal;

static inline __attribute__((always_inline)) float4 nvc_epilogue4(float4 v, device const float *src, device const float *bias,
                                   device const float *res, constant uint *kp, uint ep,
                                   uint co, uint cin, uint ox, uint oy, uint n, uint sw, uint sh,
                                   uint sW, uint sH, uint sN)
{
    const float4 bv = bias ? *((device const float4 *)(bias + co)) : float4(0.0f);
    if (ep == 4u) {
        v = select(v * bv, v, v > 0.0f);
    } else {
        v += bv;
        if (ep == 1u || ep == 5u) v = max(v, 0.0f);
        else if (ep == 2u) v = clamp(v, 0.0f, 6.0f);
        else if (ep == 3u) v = 1.0f / (1.0f + exp(-v));
    }
    if ((ep == 5u || ep == 6u) && co + 3u < cin && ox < sw && oy < sh)
        v += *((device const float4 *)(src + co + ox * sW + oy * sH + n * sN));
    if (res) {
        const uint rC = kp[68], rb = ox * kp[69] + oy * kp[70] + n * kp[71];
        v += float4(res[(co + 0u) * rC + rb], res[(co + 1u) * rC + rb], res[(co + 2u) * rC + rb], res[(co + 3u) * rC + rb]);
    }
    return v;
}

static inline __attribute__((always_inline)) void nvc_store4(device float *dst, float4 v, uint co, uint ox, uint oy, uint n,
                              uint oC, uint oW, uint oH, uint oN, uint shuf, uint shC)
{
    if (shuf > 1u) {
        if ((shC & 3u) == 0u && ((oW | oH | oN) & 3u) == 0u) {
            const uint q = co / shC, c = co % shC;
            *((device float4 *)(dst + c + (ox * shuf + q % shuf) * oW + (oy * shuf + q / shuf) * oH + n * oN)) = v;
        } else {
            for (uint j = 0; j < 4u; j++) {
                const uint q = (co + j) / shC, c = (co + j) % shC;
                dst[c * oC + (ox * shuf + q % shuf) * oW + (oy * shuf + q / shuf) * oH + n * oN] = v[j];
            }
        }
    } else {
        *((device float4 *)(dst + co + ox * oW + oy * oH + n * oN)) = v;
    }
}

kernel void nvconv_cmp_tf32(device const float *a [[buffer(5)]], device const float *b [[buffer(6)]],
                            device atomic_uint *bad [[buffer(7)]], constant uint &n [[buffer(8)]],
                            constant float2 &tol [[buffer(9)]],
                            uint gid [[thread_position_in_grid]], uint lane [[thread_index_in_simdgroup]])
{
    uint m = 0u;
    if (gid < n) {
        const float x = a[gid], y = b[gid];
        m = (isfinite(x) && isfinite(y) && fabs(x - y) <= tol.x * fabs(x) + tol.y) ? 0u : 1u;
    }
    const uint s = simd_sum(m);
    if (lane == 0u && s && atomic_load_explicit(bad, memory_order_relaxed) < 4096u)
        atomic_fetch_add_explicit(bad, s, memory_order_relaxed);
}

static inline __attribute__((always_inline)) void nvconv_bv_body(device const float *src, device const float *wts, device float *dst,
                                  device const float *bias, device const float *res, uint epi,
                                  constant uint *kp, constant uint *cp, uint3 tgp, uint lid,
                                  threadgroup float (*As)[132], threadgroup float (*Bs)[68])
{
    constexpr uint BM = 128, BN = 64, BK = 16, TM = 8, TN = 4;
    const uint cin = cp[32], cout = cp[33], kw = cp[34], kh = cp[35], batch = cp[37];
    const uint sw = cp[38], sh = cp[39], dw = cp[40], dh = cp[41];
    const int offx = as_type<int>(cp[44]), offy = as_type<int>(cp[45]);
    const uint strx = cp[46], stry = cp[47], dilx = cp[48], dily = cp[49];
    const uint sW = kp[9], sH = kp[10], sN = kp[11];
    const uint wCi = kp[29], wKw = kp[30], wKh = kp[31];
    const uint ob0 = res ? 80u : bias ? 60u : 40u;
    const uint oC = kp[ob0 + 8], oW = kp[ob0 + 9], oH = kp[ob0 + 10], oN = kp[ob0 + 11];
    const uint M = batch * dh * dw, N = cout, K = kh * kw * cin;
    const uint shuf = max(epi >> 8, 1u), shC = cout / (shuf * shuf), ep = epi & 0xffu;
    const uint m0 = tgp.x * BM, n0 = tgp.y * BN;
    const uint a_k4 = (lid & 3u) * 4u, a_m0 = lid >> 2u;
    uint am_n[2]; int am_bx[2], am_by[2]; bool am_ok[2];
    for (uint i = 0; i < 2u; i++) {
        const uint am = m0 + a_m0 + 64u * i;
        am_ok[i] = am < M;
        const uint aox = am % dw, at2 = am / dw, aoy = at2 % dh;
        am_n[i] = at2 / dh; am_bx[i] = int(aox * strx) + offx; am_by[i] = int(aoy * stry) + offy;
    }
    const uint b_k = lid >> 4u, b_n4 = (lid & 15u) * 4u;
    const uint tx = lid & 15u, ty = lid >> 4u;
    float acc[TM][TN] = {{0}};
    for (uint k0 = 0; k0 < K; k0 += BK) {
        const uint tci0 = k0 % cin, tt = k0 / cin, tix = tt % kw, tiy = tt / kw;
        const uint ci = tci0 + a_k4;
        for (uint i = 0; i < 2u; i++) {
            float4 v = float4(0.0f);
            if (am_ok[i]) {
                const int x = am_bx[i] + int(tix * dilx), y = am_by[i] + int(tiy * dily);
                if (x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh)
                    v = *((device const float4 *)(src + ci + uint(x) * sW + uint(y) * sH + am_n[i] * sN));
            }
            const uint r = a_m0 + 64u * i;
            As[a_k4 + 0u][r] = v.x; As[a_k4 + 1u][r] = v.y; As[a_k4 + 2u][r] = v.z; As[a_k4 + 3u][r] = v.w;
        }
        const uint co = n0 + b_n4;
        float4 bv = float4(0.0f);
        if (k0 + b_k < K && co < N)
            bv = *((device const float4 *)(wts + co + (tci0 + b_k) * wCi + tix * wKw + tiy * wKh));
        Bs[b_k][b_n4 + 0u] = bv.x; Bs[b_k][b_n4 + 1u] = bv.y; Bs[b_k][b_n4 + 2u] = bv.z; Bs[b_k][b_n4 + 3u] = bv.w;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        const uint kkN = min(BK, K - k0);
        for (uint kk = 0; kk < kkN; kk++) {
            float a[TM], b[TN];
            for (uint i = 0; i < TM; i++) a[i] = As[kk][ty * TM + i];
            for (uint j = 0; j < TN; j++) b[j] = Bs[kk][tx * TN + j];
            for (uint i = 0; i < TM; i++) for (uint j = 0; j < TN; j++) acc[i][j] = fma(a[i], b[j], acc[i][j]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    const uint co = n0 + tx * 4u;
    if (co >= N) return;
    for (uint i = 0; i < TM; i++) {
        const uint m = m0 + ty * TM + i;
        if (m >= M) continue;
        const uint ox = m % dw, t2 = m / dw, oy = t2 % dh, n = t2 / dh;
        float4 v = float4(acc[i][0], acc[i][1], acc[i][2], acc[i][3]);
        v = nvc_epilogue4(v, src, bias, res, kp, ep, co, cin, ox, oy, n, sw, sh, sW, sH, sN);
        nvc_store4(dst, v, co, ox, oy, n, oC, oW, oH, oN, shuf, shC);
    }
}

static inline __attribute__((always_inline)) void nvconv_bv128_body(device const float *src, device const float *wts, device float *dst,
                                     device const float *bias, device const float *res, uint epi,
                                     constant uint *kp, constant uint *cp, uint3 tgp, uint lid,
                                     threadgroup float (*As)[132], threadgroup float (*Bs)[132])
{
    constexpr uint BM = 128, BN = 128, BK = 16;
    const uint cin = cp[32], cout = cp[33], kw = cp[34], kh = cp[35], batch = cp[37];
    const uint sw = cp[38], sh = cp[39], dw = cp[40], dh = cp[41];
    const int offx = as_type<int>(cp[44]), offy = as_type<int>(cp[45]);
    const uint strx = cp[46], stry = cp[47], dilx = cp[48], dily = cp[49];
    const uint sW = kp[9], sH = kp[10], sN = kp[11];
    const uint wCi = kp[29], wKw = kp[30], wKh = kp[31];
    const uint ob0 = res ? 80u : bias ? 60u : 40u;
    const uint oC = kp[ob0 + 8], oW = kp[ob0 + 9], oH = kp[ob0 + 10], oN = kp[ob0 + 11];
    const uint M = batch * dh * dw, N = cout, K = kh * kw * cin;
    const uint shuf = max(epi >> 8, 1u), shC = cout / (shuf * shuf), ep = epi & 0xffu;
    const uint m0 = tgp.x * BM, n0 = tgp.y * BN;
    const uint a_k4 = (lid & 3u) * 4u, a_m0 = lid >> 2u;
    uint am_n[2]; int am_bx[2], am_by[2]; bool am_ok[2];
    for (uint i = 0; i < 2u; i++) {
        const uint am = m0 + a_m0 + 64u * i;
        am_ok[i] = am < M;
        const uint aox = am % dw, at2 = am / dw, aoy = at2 % dh;
        am_n[i] = at2 / dh; am_bx[i] = int(aox * strx) + offx; am_by[i] = int(aoy * stry) + offy;
    }
    const uint b_k0 = lid >> 5u, b_n4 = (lid & 31u) * 4u;
    const uint tx = lid & 15u, ty = lid >> 4u;
    float4 acc0[8], acc1[8];
    for (uint i = 0; i < 8u; i++) { acc0[i] = float4(0.0f); acc1[i] = float4(0.0f); }
    for (uint k0 = 0; k0 < K; k0 += BK) {
        const uint tci0 = k0 % cin, tt = k0 / cin, tix = tt % kw, tiy = tt / kw;
        const uint ci = tci0 + a_k4;
        for (uint i = 0; i < 2u; i++) {
            float4 v = float4(0.0f);
            if (am_ok[i]) {
                const int x = am_bx[i] + int(tix * dilx), y = am_by[i] + int(tiy * dily);
                if (x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh)
                    v = *((device const float4 *)(src + ci + uint(x) * sW + uint(y) * sH + am_n[i] * sN));
            }
            const uint r = a_m0 + 64u * i;
            As[a_k4 + 0u][r] = v.x; As[a_k4 + 1u][r] = v.y; As[a_k4 + 2u][r] = v.z; As[a_k4 + 3u][r] = v.w;
        }
        const uint co = n0 + b_n4;
        for (uint j = 0; j < 2u; j++) {
            const uint kk = b_k0 + 8u * j;
            float4 bv = float4(0.0f);
            if (k0 + kk < K && co < N)
                bv = *((device const float4 *)(wts + co + (tci0 + kk) * wCi + tix * wKw + tiy * wKh));
            *((threadgroup float4 *)(&Bs[kk][b_n4])) = bv;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        const uint kkN = min(BK, K - k0);
        for (uint kk = 0; kk < kkN; kk++) {
            const float4 a0 = *((threadgroup float4 *)(&As[kk][ty * 8u]));
            const float4 a1 = *((threadgroup float4 *)(&As[kk][ty * 8u + 4u]));
            const float4 b0 = *((threadgroup float4 *)(&Bs[kk][tx * 4u]));
            const float4 b1 = *((threadgroup float4 *)(&Bs[kk][tx * 4u + 64u]));
            acc0[0] = fma(a0.x, b0, acc0[0]); acc1[0] = fma(a0.x, b1, acc1[0]);
            acc0[1] = fma(a0.y, b0, acc0[1]); acc1[1] = fma(a0.y, b1, acc1[1]);
            acc0[2] = fma(a0.z, b0, acc0[2]); acc1[2] = fma(a0.z, b1, acc1[2]);
            acc0[3] = fma(a0.w, b0, acc0[3]); acc1[3] = fma(a0.w, b1, acc1[3]);
            acc0[4] = fma(a1.x, b0, acc0[4]); acc1[4] = fma(a1.x, b1, acc1[4]);
            acc0[5] = fma(a1.y, b0, acc0[5]); acc1[5] = fma(a1.y, b1, acc1[5]);
            acc0[6] = fma(a1.z, b0, acc0[6]); acc1[6] = fma(a1.z, b1, acc1[6]);
            acc0[7] = fma(a1.w, b0, acc0[7]); acc1[7] = fma(a1.w, b1, acc1[7]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    const uint co0 = n0 + tx * 4u, co1 = co0 + 64u;
    for (uint i = 0; i < 8u; i++) {
        const uint m = m0 + ty * 8u + i;
        if (m >= M) continue;
        const uint ox = m % dw, t2 = m / dw, oy = t2 % dh, n = t2 / dh;
        if (co0 < N) {
            float4 v = nvc_epilogue4(acc0[i], src, bias, res, kp, ep, co0, cin, ox, oy, n, sw, sh, sW, sH, sN);
            nvc_store4(dst, v, co0, ox, oy, n, oC, oW, oH, oN, shuf, shC);
        }
        if (co1 < N) {
            float4 v = nvc_epilogue4(acc1[i], src, bias, res, kp, ep, co1, cin, ox, oy, n, sw, sh, sW, sH, sN);
            nvc_store4(dst, v, co1, ox, oy, n, oC, oW, oH, oN, shuf, shC);
        }
    }
}

static inline __attribute__((always_inline)) void nvconv_bv64_body(device const float *src, device const float *wts, device float *dst,
                                    device const float *bias, device const float *res, uint epi,
                                    constant uint *kp, constant uint *cp, uint3 tgp, uint lid,
                                    threadgroup float (*As)[68], threadgroup float (*Bs)[68])
{
    constexpr uint BM = 64, BN = 64, BK = 16;
    const uint cin = cp[32], cout = cp[33], kw = cp[34], kh = cp[35], batch = cp[37];
    const uint sw = cp[38], sh = cp[39], dw = cp[40], dh = cp[41];
    const int offx = as_type<int>(cp[44]), offy = as_type<int>(cp[45]);
    const uint strx = cp[46], stry = cp[47], dilx = cp[48], dily = cp[49];
    const uint sW = kp[9], sH = kp[10], sN = kp[11];
    const uint wCi = kp[29], wKw = kp[30], wKh = kp[31];
    const uint ob0 = res ? 80u : bias ? 60u : 40u;
    const uint oC = kp[ob0 + 8], oW = kp[ob0 + 9], oH = kp[ob0 + 10], oN = kp[ob0 + 11];
    const uint M = batch * dh * dw, N = cout, K = kh * kw * cin;
    const uint shuf = max(epi >> 8, 1u), shC = cout / (shuf * shuf), ep = epi & 0xffu;
    const uint m0 = tgp.x * BM, n0 = tgp.y * BN;
    const bool fast16 = (cin & 15u) == 0u;
    const uint a_k4 = (lid & 3u) * 4u, a_m0 = lid >> 2u;
    uint am_n[2]; int am_bx[2], am_by[2]; bool am_ok[2];
    for (uint i = 0; i < 2u; i++) {
        const uint am = m0 + a_m0 + 32u * i;
        am_ok[i] = am < M;
        const uint aox = am % dw, at2 = am / dw, aoy = at2 % dh;
        am_n[i] = at2 / dh; am_bx[i] = int(aox * strx) + offx; am_by[i] = int(aoy * stry) + offy;
    }
    const uint b_k0 = lid >> 4u, b_n4 = (lid & 15u) * 4u;
    const uint tx = lid & 7u, ty = lid >> 3u;
    float4 acc0[4], acc1[4];
    for (uint i = 0; i < 4u; i++) { acc0[i] = float4(0.0f); acc1[i] = float4(0.0f); }
    for (uint k0 = 0; k0 < K; k0 += BK) {
        const uint kA = k0 + a_k4;
        uint aci = 0, aix = 0, aiy = 0;
        const bool aok = kA < K;
        if (aok) {
            if (fast16) { aci = (k0 % cin) + a_k4; const uint tt = k0 / cin; aix = tt % kw; aiy = tt / kw; }
            else { aci = kA % cin; const uint tt = kA / cin; aix = tt % kw; aiy = tt / kw; }
        }
        for (uint i = 0; i < 2u; i++) {
            float4 v = float4(0.0f);
            if (aok && am_ok[i]) {
                const int x = am_bx[i] + int(aix * dilx), y = am_by[i] + int(aiy * dily);
                if (x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh)
                    v = *((device const float4 *)(src + aci + uint(x) * sW + uint(y) * sH + am_n[i] * sN));
            }
            const uint r = a_m0 + 32u * i;
            As[a_k4 + 0u][r] = v.x; As[a_k4 + 1u][r] = v.y; As[a_k4 + 2u][r] = v.z; As[a_k4 + 3u][r] = v.w;
        }
        const uint co = n0 + b_n4;
        for (uint j = 0; j < 2u; j++) {
            const uint kk = b_k0 + 8u * j, kB = k0 + kk;
            float4 bv = float4(0.0f);
            if (kB < K && co < N) {
                uint bci, bix, biy;
                if (fast16) { bci = (k0 % cin) + kk; const uint tt = k0 / cin; bix = tt % kw; biy = tt / kw; }
                else { bci = kB % cin; const uint tt = kB / cin; bix = tt % kw; biy = tt / kw; }
                bv = *((device const float4 *)(wts + co + bci * wCi + bix * wKw + biy * wKh));
            }
            *((threadgroup float4 *)(&Bs[kk][b_n4])) = bv;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        const uint kkN = min(BK, K - k0);
        for (uint kk = 0; kk < kkN; kk++) {
            const float4 a0 = *((threadgroup float4 *)(&As[kk][ty * 4u]));
            const float4 b0 = *((threadgroup float4 *)(&Bs[kk][tx * 4u]));
            const float4 b1 = *((threadgroup float4 *)(&Bs[kk][tx * 4u + 32u]));
            acc0[0] = fma(a0.x, b0, acc0[0]); acc1[0] = fma(a0.x, b1, acc1[0]);
            acc0[1] = fma(a0.y, b0, acc0[1]); acc1[1] = fma(a0.y, b1, acc1[1]);
            acc0[2] = fma(a0.z, b0, acc0[2]); acc1[2] = fma(a0.z, b1, acc1[2]);
            acc0[3] = fma(a0.w, b0, acc0[3]); acc1[3] = fma(a0.w, b1, acc1[3]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    const uint co0 = n0 + tx * 4u, co1 = co0 + 32u;
    for (uint i = 0; i < 4u; i++) {
        const uint m = m0 + ty * 4u + i;
        if (m >= M) continue;
        const uint ox = m % dw, t2 = m / dw, oy = t2 % dh, n = t2 / dh;
        if (co0 < N) {
            float4 v = nvc_epilogue4(acc0[i], src, bias, res, kp, ep, co0, cin, ox, oy, n, sw, sh, sW, sH, sN);
            nvc_store4(dst, v, co0, ox, oy, n, oC, oW, oH, oN, shuf, shC);
        }
        if (co1 < N) {
            float4 v = nvc_epilogue4(acc1[i], src, bias, res, kp, ep, co1, cin, ox, oy, n, sw, sh, sW, sH, sN);
            nvc_store4(dst, v, co1, ox, oy, n, oC, oW, oH, oN, shuf, shC);
        }
    }
}

static inline __attribute__((always_inline)) void nvconv_s64v_body(device const float *src, device const float *wts, device float *dst,
                                    device const float *bias, device const float *res, uint epi,
                                    constant uint *kp, constant uint *cp, uint3 tgp, uint lid, uint sg,
                                    threadgroup half *Ah, threadgroup half *Al,
                                    threadgroup half *Bh, threadgroup half *Bl, threadgroup float *Cs)
{
    constexpr uint BM = 64, BN = 32, BK = 16, AS = BK + 8, BS = BN + 8, CS = BN + 4;
    const uint cin = cp[32], cout = cp[33], kw = cp[34], kh = cp[35], batch = cp[37];
    const uint sw = cp[38], sh = cp[39], dw = cp[40], dh = cp[41];
    const int offx = as_type<int>(cp[44]), offy = as_type<int>(cp[45]);
    const uint strx = cp[46], stry = cp[47], dilx = cp[48], dily = cp[49];
    const uint sW = kp[9], sH = kp[10], sN = kp[11];
    const uint wCi = kp[29], wKw = kp[30], wKh = kp[31];
    const uint ob0 = res ? 80u : bias ? 60u : 40u;
    const uint oC = kp[ob0 + 8], oW = kp[ob0 + 9], oH = kp[ob0 + 10], oN = kp[ob0 + 11];
    const uint M = batch * dh * dw, N = cout, K = kh * kw * cin;
    const uint shuf = max(epi >> 8, 1u), shC = cout / (shuf * shuf), ep = epi & 0xffu;
    const uint m0 = tgp.x * BM, n0 = tgp.y * BN;
    const bool fast16 = (cin & 15u) == 0u;
    const uint a_k4 = (lid & 3u) * 4u, a_m = lid >> 2u;
    const uint am = m0 + a_m;
    const bool am_ok = am < M;
    const uint aox = am % dw, at2 = am / dw, aoy = at2 % dh, am_n = at2 / dh;
    const int am_bx = int(aox * strx) + offx, am_by = int(aoy * stry) + offy;
    const uint b_k = lid >> 3u, b_n4 = (lid & 7u) * 4u;
    simdgroup_float8x8 acc[4];
    for (uint t = 0; t < 4u; t++) acc[t] = simdgroup_float8x8(0.0f);
    for (uint k0 = 0; k0 < K; k0 += BK) {
        const uint kA = k0 + a_k4;
        float4 fv = float4(0.0f);
        if (kA < K && am_ok) {
            uint ci, ix, iy;
            if (fast16) { ci = (k0 % cin) + a_k4; const uint tt = k0 / cin; ix = tt % kw; iy = tt / kw; }
            else { ci = kA % cin; const uint tt = kA / cin; ix = tt % kw; iy = tt / kw; }
            const int x = am_bx + int(ix * dilx), y = am_by + int(iy * dily);
            if (x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh)
                fv = *((device const float4 *)(src + ci + uint(x) * sW + uint(y) * sH + am_n * sN));
        }
        const half4 hh = half4(fv);
        *((threadgroup half4 *)(Ah + a_m * AS + a_k4)) = hh;
        *((threadgroup half4 *)(Al + a_m * AS + a_k4)) = half4(fv - float4(hh));
        if (lid < 128u) {
            const uint kB = k0 + b_k, co = n0 + b_n4;
            float4 bfv = float4(0.0f);
            if (kB < K && co < N) {
                uint ci, ix, iy;
                if (fast16) { ci = (k0 % cin) + b_k; const uint tt = k0 / cin; ix = tt % kw; iy = tt / kw; }
                else { ci = kB % cin; const uint tt = kB / cin; ix = tt % kw; iy = tt / kw; }
                bfv = *((device const float4 *)(wts + co + ci * wCi + ix * wKw + iy * wKh));
            }
            const half4 bhh = half4(bfv);
            *((threadgroup half4 *)(Bh + b_k * BS + b_n4)) = bhh;
            *((threadgroup half4 *)(Bl + b_k * BS + b_n4)) = half4(bfv - float4(bhh));
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        simdgroup_half8x8 ah0, ah1, al0, al1;
        simdgroup_load(ah0, Ah + sg * 8u * AS, AS); simdgroup_load(ah1, Ah + sg * 8u * AS + 8u, AS);
        simdgroup_load(al0, Al + sg * 8u * AS, AS); simdgroup_load(al1, Al + sg * 8u * AS + 8u, AS);
        for (uint t = 0; t < 4u; t++) {
            simdgroup_half8x8 bh0, bh1, bl0, bl1;
            simdgroup_load(bh0, Bh + t * 8u, BS); simdgroup_load(bh1, Bh + 8u * BS + t * 8u, BS);
            simdgroup_load(bl0, Bl + t * 8u, BS); simdgroup_load(bl1, Bl + 8u * BS + t * 8u, BS);
            simdgroup_multiply_accumulate(acc[t], al0, bh0, acc[t]);
            simdgroup_multiply_accumulate(acc[t], al1, bh1, acc[t]);
            simdgroup_multiply_accumulate(acc[t], ah0, bl0, acc[t]);
            simdgroup_multiply_accumulate(acc[t], ah1, bl1, acc[t]);
            simdgroup_multiply_accumulate(acc[t], ah0, bh0, acc[t]);
            simdgroup_multiply_accumulate(acc[t], ah1, bh1, acc[t]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint t = 0; t < 4u; t++) simdgroup_store(acc[t], Cs + sg * 8u * CS + t * 8u, CS);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint tx = lid & 7u, ty = lid >> 3u;
    const uint co = n0 + tx * 4u;
    if (co >= N) return;
    for (uint i = 0; i < 2u; i++) {
        const uint m = m0 + ty * 2u + i;
        if (m >= M) continue;
        const uint ox = m % dw, t2 = m / dw, oy = t2 % dh, n = t2 / dh;
        float4 v = *((threadgroup float4 *)(Cs + (ty * 2u + i) * CS + tx * 4u));
        v = nvc_epilogue4(v, src, bias, res, kp, ep, co, cin, ox, oy, n, sw, sh, sW, sH, sN);
        nvc_store4(dst, v, co, ox, oy, n, oC, oW, oH, oN, shuf, shC);
    }
}

static inline __attribute__((always_inline)) void nvconv_s64v32_body(device const float *src, device const float *wts, device float *dst,
                                      device const float *bias, device const float *res, uint epi,
                                      constant uint *kp, constant uint *cp, uint3 tgp, uint lid, uint sg,
                                      threadgroup half *Ah, threadgroup half *Al,
                                      threadgroup half *Bh, threadgroup half *Bl, threadgroup float *Cs)
{
    constexpr uint BM = 64, BN = 32, BK = 32, AS = BK + 8, BS = BN + 8, CS = BN + 4;
    const uint cin = cp[32], cout = cp[33], kw = cp[34], kh = cp[35], batch = cp[37];
    const uint sw = cp[38], sh = cp[39], dw = cp[40], dh = cp[41];
    const int offx = as_type<int>(cp[44]), offy = as_type<int>(cp[45]);
    const uint strx = cp[46], stry = cp[47], dilx = cp[48], dily = cp[49];
    const uint sW = kp[9], sH = kp[10], sN = kp[11];
    const uint wCi = kp[29], wKw = kp[30], wKh = kp[31];
    const uint ob0 = res ? 80u : bias ? 60u : 40u;
    const uint oC = kp[ob0 + 8], oW = kp[ob0 + 9], oH = kp[ob0 + 10], oN = kp[ob0 + 11];
    const uint M = batch * dh * dw, N = cout, K = kh * kw * cin;
    const uint shuf = max(epi >> 8, 1u), shC = cout / (shuf * shuf), ep = epi & 0xffu;
    const uint m0 = tgp.x * BM, n0 = tgp.y * BN;
    const bool fast32 = (cin & 31u) == 0u;
    const uint a_k4 = (lid & 7u) * 4u, a_m0 = lid >> 3u;
    uint am_n[2]; int am_bx[2], am_by[2]; bool am_ok[2];
    for (uint i = 0; i < 2u; i++) {
        const uint am = m0 + a_m0 + 32u * i;
        am_ok[i] = am < M;
        const uint aox = am % dw, at2 = am / dw, aoy = at2 % dh;
        am_n[i] = at2 / dh; am_bx[i] = int(aox * strx) + offx; am_by[i] = int(aoy * stry) + offy;
    }
    const uint b_k = lid >> 3u, b_n4 = (lid & 7u) * 4u;
    simdgroup_float8x8 acc[4];
    for (uint t = 0; t < 4u; t++) acc[t] = simdgroup_float8x8(0.0f);
    for (uint k0 = 0; k0 < K; k0 += BK) {
        const uint kA = k0 + a_k4;
        uint aci = 0, aix = 0, aiy = 0;
        const bool aok = kA < K;
        if (aok) {
            if (fast32) { aci = (k0 % cin) + a_k4; const uint tt = k0 / cin; aix = tt % kw; aiy = tt / kw; }
            else { aci = kA % cin; const uint tt = kA / cin; aix = tt % kw; aiy = tt / kw; }
        }
        for (uint i = 0; i < 2u; i++) {
            float4 fv = float4(0.0f);
            if (aok && am_ok[i]) {
                const int x = am_bx[i] + int(aix * dilx), y = am_by[i] + int(aiy * dily);
                if (x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh)
                    fv = *((device const float4 *)(src + aci + uint(x) * sW + uint(y) * sH + am_n[i] * sN));
            }
            const half4 hh = half4(fv);
            *((threadgroup half4 *)(Ah + (a_m0 + 32u * i) * AS + a_k4)) = hh;
            *((threadgroup half4 *)(Al + (a_m0 + 32u * i) * AS + a_k4)) = half4(fv - float4(hh));
        }
        const uint kB = k0 + b_k, co = n0 + b_n4;
        float4 bfv = float4(0.0f);
        if (kB < K && co < N) {
            uint bci, bix, biy;
            if (fast32) { bci = (k0 % cin) + b_k; const uint tt = k0 / cin; bix = tt % kw; biy = tt / kw; }
            else { bci = kB % cin; const uint tt = kB / cin; bix = tt % kw; biy = tt / kw; }
            bfv = *((device const float4 *)(wts + co + bci * wCi + bix * wKw + biy * wKh));
        }
        const half4 bhh = half4(bfv);
        *((threadgroup half4 *)(Bh + b_k * BS + b_n4)) = bhh;
        *((threadgroup half4 *)(Bl + b_k * BS + b_n4)) = half4(bfv - float4(bhh));
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint ks = 0; ks < BK; ks += 16u) {
            simdgroup_half8x8 ah0, ah1, al0, al1;
            simdgroup_load(ah0, Ah + sg * 8u * AS + ks, AS); simdgroup_load(ah1, Ah + sg * 8u * AS + ks + 8u, AS);
            simdgroup_load(al0, Al + sg * 8u * AS + ks, AS); simdgroup_load(al1, Al + sg * 8u * AS + ks + 8u, AS);
            for (uint t = 0; t < 4u; t++) {
                simdgroup_half8x8 bh0, bh1, bl0, bl1;
                simdgroup_load(bh0, Bh + ks * BS + t * 8u, BS); simdgroup_load(bh1, Bh + (ks + 8u) * BS + t * 8u, BS);
                simdgroup_load(bl0, Bl + ks * BS + t * 8u, BS); simdgroup_load(bl1, Bl + (ks + 8u) * BS + t * 8u, BS);
                simdgroup_multiply_accumulate(acc[t], al0, bh0, acc[t]);
                simdgroup_multiply_accumulate(acc[t], al1, bh1, acc[t]);
                simdgroup_multiply_accumulate(acc[t], ah0, bl0, acc[t]);
                simdgroup_multiply_accumulate(acc[t], ah1, bl1, acc[t]);
                simdgroup_multiply_accumulate(acc[t], ah0, bh0, acc[t]);
                simdgroup_multiply_accumulate(acc[t], ah1, bh1, acc[t]);
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint t = 0; t < 4u; t++) simdgroup_store(acc[t], Cs + sg * 8u * CS + t * 8u, CS);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint tx = lid & 7u, ty = lid >> 3u;
    const uint co = n0 + tx * 4u;
    if (co >= N) return;
    for (uint i = 0; i < 2u; i++) {
        const uint m = m0 + ty * 2u + i;
        if (m >= M) continue;
        const uint ox = m % dw, t2 = m / dw, oy = t2 % dh, n = t2 / dh;
        float4 v = *((threadgroup float4 *)(Cs + (ty * 2u + i) * CS + tx * 4u));
        v = nvc_epilogue4(v, src, bias, res, kp, ep, co, cin, ox, oy, n, sw, sh, sW, sH, sN);
        nvc_store4(dst, v, co, ox, oy, n, oC, oW, oH, oN, shuf, shC);
    }
}

template <bool FAST32>
static inline __attribute__((always_inline)) void nvconv_f32v_body(device const float *src, device const float *wts, device float *dst,
                                    device const float *bias, device const float *res, uint epi,
                                    constant uint *kp, constant uint *cp, uint3 tgp, uint lid, uint sg,
                                    threadgroup half *Ah, threadgroup half *Bh, threadgroup float *Cs)
{
    constexpr uint BM = 64, BN = 32, BK = 32, AS = BK + 8, BS = BN + 8, CS = BN + 4;
    const uint cin = cp[32], cout = cp[33], kw = cp[34], kh = cp[35], batch = cp[37];
    const uint sw = cp[38], sh = cp[39], dw = cp[40], dh = cp[41];
    const int offx = as_type<int>(cp[44]), offy = as_type<int>(cp[45]);
    const uint strx = cp[46], stry = cp[47], dilx = cp[48], dily = cp[49];
    const uint sW = kp[9], sH = kp[10], sN = kp[11];
    const uint wCi = kp[29], wKw = kp[30], wKh = kp[31];
    const uint ob0 = res ? 80u : bias ? 60u : 40u;
    const uint oC = kp[ob0 + 8], oW = kp[ob0 + 9], oH = kp[ob0 + 10], oN = kp[ob0 + 11];
    const uint M = batch * dh * dw, N = cout, K = kh * kw * cin;
    const uint shuf = max(epi >> 8, 1u), shC = cout / (shuf * shuf), ep = epi & 0xffu;
    const uint m0 = tgp.x * BM, n0 = tgp.y * BN;
    const uint a_k4 = (lid & 7u) * 4u, a_m0 = lid >> 3u;
    uint am_n[2]; int am_bx[2], am_by[2]; bool am_ok[2];
    for (uint i = 0; i < 2u; i++) {
        const uint am = m0 + a_m0 + 32u * i;
        am_ok[i] = am < M;
        const uint aox = am % dw, at2 = am / dw, aoy = at2 % dh;
        am_n[i] = at2 / dh; am_bx[i] = int(aox * strx) + offx; am_by[i] = int(aoy * stry) + offy;
    }
    const uint b_k = lid >> 3u, b_n4 = (lid & 7u) * 4u;
    simdgroup_float8x8 acc[4];
    for (uint t = 0; t < 4u; t++) acc[t] = simdgroup_float8x8(0.0f);
    for (uint k0 = 0; k0 < K; k0 += BK) {
        if (FAST32) {
            const uint tci0 = k0 % cin, tt = k0 / cin, tix = tt % kw, tiy = tt / kw;
            const uint aci = tci0 + a_k4;
            for (uint i = 0; i < 2u; i++) {
                half4 hv = half4(0.0h);
                if (am_ok[i]) {
                    const int x = am_bx[i] + int(tix * dilx), y = am_by[i] + int(tiy * dily);
                    if (x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh)
                        hv = half4(*((device const float4 *)(src + aci + uint(x) * sW + uint(y) * sH + am_n[i] * sN)));
                }
                *((threadgroup half4 *)(Ah + (a_m0 + 32u * i) * AS + a_k4)) = hv;
            }
            const uint co = n0 + b_n4;
            half4 bhv = half4(0.0h);
            if (co < N) bhv = half4(*((device const float4 *)(wts + co + (tci0 + b_k) * wCi + tix * wKw + tiy * wKh)));
            *((threadgroup half4 *)(Bh + b_k * BS + b_n4)) = bhv;
        } else {
            const uint kA = k0 + a_k4;
            uint aci = 0, aix = 0, aiy = 0;
            const bool aok = kA < K;
            if (aok) { aci = kA % cin; const uint tt = kA / cin; aix = tt % kw; aiy = tt / kw; }
            for (uint i = 0; i < 2u; i++) {
                half4 hv = half4(0.0h);
                if (aok && am_ok[i]) {
                    const int x = am_bx[i] + int(aix * dilx), y = am_by[i] + int(aiy * dily);
                    if (x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh)
                        hv = half4(*((device const float4 *)(src + aci + uint(x) * sW + uint(y) * sH + am_n[i] * sN)));
                }
                *((threadgroup half4 *)(Ah + (a_m0 + 32u * i) * AS + a_k4)) = hv;
            }
            const uint kB = k0 + b_k, co = n0 + b_n4;
            half4 bhv = half4(0.0h);
            if (kB < K && co < N) {
                const uint bci = kB % cin, tt = kB / cin, bix = tt % kw, biy = tt / kw;
                bhv = half4(*((device const float4 *)(wts + co + bci * wCi + bix * wKw + biy * wKh)));
            }
            *((threadgroup half4 *)(Bh + b_k * BS + b_n4)) = bhv;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint ks = 0; ks < BK; ks += 16u) {
            simdgroup_half8x8 a0, a1;
            simdgroup_load(a0, Ah + sg * 8u * AS + ks, AS);
            simdgroup_load(a1, Ah + sg * 8u * AS + ks + 8u, AS);
            for (uint t = 0; t < 4u; t++) {
                simdgroup_half8x8 b0, b1;
                simdgroup_load(b0, Bh + ks * BS + t * 8u, BS);
                simdgroup_load(b1, Bh + (ks + 8u) * BS + t * 8u, BS);
                simdgroup_multiply_accumulate(acc[t], a0, b0, acc[t]);
                simdgroup_multiply_accumulate(acc[t], a1, b1, acc[t]);
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint t = 0; t < 4u; t++) simdgroup_store(acc[t], Cs + sg * 8u * CS + t * 8u, CS);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint tx = lid & 7u, ty = lid >> 3u;
    const uint co = n0 + tx * 4u;
    if (co >= N) return;
    for (uint i = 0; i < 2u; i++) {
        const uint m = m0 + ty * 2u + i;
        if (m >= M) continue;
        const uint ox = m % dw, t2 = m / dw, oy = t2 % dh, n = t2 / dh;
        float4 v = *((threadgroup float4 *)(Cs + (ty * 2u + i) * CS + tx * 4u));
        v = nvc_epilogue4(v, src, bias, res, kp, ep, co, cin, ox, oy, n, sw, sh, sW, sH, sN);
        nvc_store4(dst, v, co, ox, oy, n, oC, oW, oH, oN, shuf, shC);
    }
}

template <bool FAST32>
static inline __attribute__((always_inline)) void nvconv_f64v_body(device const float *src, device const float *wts, device float *dst,
                                    device const float *bias, device const float *res, uint epi,
                                    constant uint *kp, constant uint *cp, uint3 tgp, uint lid, uint sg,
                                    threadgroup half *Ah, threadgroup half *Bh, threadgroup float *Cs)
{
    constexpr uint BM = 64, BN = 64, BK = 32, AS = BK + 8, BS = BN + 8, CS = BN + 4;
    const uint cin = cp[32], cout = cp[33], kw = cp[34], kh = cp[35], batch = cp[37];
    const uint sw = cp[38], sh = cp[39], dw = cp[40], dh = cp[41];
    const int offx = as_type<int>(cp[44]), offy = as_type<int>(cp[45]);
    const uint strx = cp[46], stry = cp[47], dilx = cp[48], dily = cp[49];
    const uint sW = kp[9], sH = kp[10], sN = kp[11];
    const uint wCi = kp[29], wKw = kp[30], wKh = kp[31];
    const uint ob0 = res ? 80u : bias ? 60u : 40u;
    const uint oC = kp[ob0 + 8], oW = kp[ob0 + 9], oH = kp[ob0 + 10], oN = kp[ob0 + 11];
    const uint M = batch * dh * dw, N = cout, K = kh * kw * cin;
    const uint shuf = max(epi >> 8, 1u), shC = cout / (shuf * shuf), ep = epi & 0xffu;
    const uint m0 = tgp.x * BM, n0 = tgp.y * BN;
    const uint a_k4 = (lid & 7u) * 4u, a_m0 = lid >> 3u;
    uint am_n[2]; int am_bx[2], am_by[2]; bool am_ok[2];
    for (uint i = 0; i < 2u; i++) {
        const uint am = m0 + a_m0 + 32u * i;
        am_ok[i] = am < M;
        const uint aox = am % dw, at2 = am / dw, aoy = at2 % dh;
        am_n[i] = at2 / dh; am_bx[i] = int(aox * strx) + offx; am_by[i] = int(aoy * stry) + offy;
    }
    const uint b_k0 = lid >> 4u, b_n4 = (lid & 15u) * 4u;
    const uint sg_m = (sg >> 1u) * 16u, sg_n = (sg & 1u) * 32u;
    simdgroup_float8x8 acc[2][4];
    for (uint mi = 0; mi < 2u; mi++) for (uint ni = 0; ni < 4u; ni++) acc[mi][ni] = simdgroup_float8x8(0.0f);
    for (uint k0 = 0; k0 < K; k0 += BK) {
        if (FAST32) {
            const uint tci0 = k0 % cin, tt = k0 / cin, tix = tt % kw, tiy = tt / kw;
            const uint aci = tci0 + a_k4;
            for (uint i = 0; i < 2u; i++) {
                half4 hv = half4(0.0h);
                if (am_ok[i]) {
                    const int x = am_bx[i] + int(tix * dilx), y = am_by[i] + int(tiy * dily);
                    if (x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh)
                        hv = half4(*((device const float4 *)(src + aci + uint(x) * sW + uint(y) * sH + am_n[i] * sN)));
                }
                *((threadgroup half4 *)(Ah + (a_m0 + 32u * i) * AS + a_k4)) = hv;
            }
            const uint co = n0 + b_n4;
            const uint wbase = co + tix * wKw + tiy * wKh;
            for (uint j = 0; j < 2u; j++) {
                const uint kk = b_k0 + 16u * j;
                half4 hv = half4(0.0h);
                if (co < N) hv = half4(*((device const float4 *)(wts + wbase + (tci0 + kk) * wCi)));
                *((threadgroup half4 *)(Bh + kk * BS + b_n4)) = hv;
            }
        } else {
            const uint kA = k0 + a_k4;
            uint aci = 0, aix = 0, aiy = 0;
            const bool aok = kA < K;
            if (aok) { aci = kA % cin; const uint t = kA / cin; aix = t % kw; aiy = t / kw; }
            for (uint i = 0; i < 2u; i++) {
                half4 hv = half4(0.0h);
                if (aok && am_ok[i]) {
                    const int x = am_bx[i] + int(aix * dilx), y = am_by[i] + int(aiy * dily);
                    if (x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh)
                        hv = half4(*((device const float4 *)(src + aci + uint(x) * sW + uint(y) * sH + am_n[i] * sN)));
                }
                *((threadgroup half4 *)(Ah + (a_m0 + 32u * i) * AS + a_k4)) = hv;
            }
            const uint co = n0 + b_n4;
            for (uint j = 0; j < 2u; j++) {
                const uint kk = b_k0 + 16u * j, kB = k0 + kk;
                half4 hv = half4(0.0h);
                if (kB < K && co < N) {
                    const uint bci = kB % cin, t = kB / cin, bix = t % kw, biy = t / kw;
                    hv = half4(*((device const float4 *)(wts + co + bci * wCi + bix * wKw + biy * wKh)));
                }
                *((threadgroup half4 *)(Bh + kk * BS + b_n4)) = hv;
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint ks = 0; ks < BK; ks += 16u) {
            simdgroup_half8x8 a00, a01, a10, a11;
            simdgroup_load(a00, Ah + (sg_m + 0u) * AS + ks, AS);
            simdgroup_load(a01, Ah + (sg_m + 0u) * AS + ks + 8u, AS);
            simdgroup_load(a10, Ah + (sg_m + 8u) * AS + ks, AS);
            simdgroup_load(a11, Ah + (sg_m + 8u) * AS + ks + 8u, AS);
            for (uint ni = 0; ni < 4u; ni++) {
                simdgroup_half8x8 b0, b1;
                simdgroup_load(b0, Bh + ks * BS + sg_n + ni * 8u, BS);
                simdgroup_load(b1, Bh + (ks + 8u) * BS + sg_n + ni * 8u, BS);
                simdgroup_multiply_accumulate(acc[0][ni], a00, b0, acc[0][ni]);
                simdgroup_multiply_accumulate(acc[0][ni], a01, b1, acc[0][ni]);
                simdgroup_multiply_accumulate(acc[1][ni], a10, b0, acc[1][ni]);
                simdgroup_multiply_accumulate(acc[1][ni], a11, b1, acc[1][ni]);
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint mi = 0; mi < 2u; mi++)
        for (uint ni = 0; ni < 4u; ni++)
            simdgroup_store(acc[mi][ni], Cs + (sg_m + mi * 8u) * CS + sg_n + ni * 8u, CS);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint tx = lid & 15u, ty = lid >> 4u;
    const uint co = n0 + tx * 4u;
    if (co >= N) return;
    for (uint i = 0; i < 4u; i++) {
        const uint m = m0 + ty * 4u + i;
        if (m >= M) continue;
        const uint ox = m % dw, t2 = m / dw, oy = t2 % dh, n = t2 / dh;
        float4 v = *((threadgroup float4 *)(Cs + (ty * 4u + i) * CS + tx * 4u));
        v = nvc_epilogue4(v, src, bias, res, kp, ep, co, cin, ox, oy, n, sw, sh, sW, sH, sN);
        nvc_store4(dst, v, co, ox, oy, n, oC, oW, oH, oN, shuf, shC);
    }
}

static inline __attribute__((always_inline)) void nvconv_c4k1_body(device const float *src, device const float *wts, device float *dst,
                                    device const float *bias, device const float *res, uint epi,
                                    constant uint *kp, constant uint *cp, uint3 tgp, uint lid)
{
    const uint cin = cp[32], cout = cp[33], batch = cp[37];
    const uint sw = cp[38], sh = cp[39], dw = cp[40], dh = cp[41];
    const uint strx = cp[46], stry = cp[47];
    const int offx = as_type<int>(cp[44]), offy = as_type<int>(cp[45]);
    const uint sW = kp[9], sH = kp[10], sN = kp[11], wCi = kp[29];
    const uint ob0 = res ? 80u : bias ? 60u : 40u;
    const uint oC = kp[ob0 + 8], oW = kp[ob0 + 9], oH = kp[ob0 + 10], oN = kp[ob0 + 11];
    const uint M = batch * dh * dw, ep = epi & 0xffu;
    const uint ci4 = cin >> 2u;
    const uint lane8 = lid & 7u, pix = lid >> 3u;
    const uint m = tgp.x * 32u + pix;
    const bool mok = m < M;
    const uint ox = mok ? (m % dw) : 0u;
    const uint t2 = mok ? (m / dw) : 0u;
    const uint oy = t2 % dh, n = t2 / dh;
    const int x = int(ox * strx) + offx, y = int(oy * stry) + offy;
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    if (mok && x >= 0 && y >= 0 && uint(x) < sw && uint(y) < sh) {
        device const float4 *sp = (device const float4 *)(src + uint(x) * sW + uint(y) * sH + n * sN);
        for (uint k = lane8; k < ci4; k += 8u) {
            const float4 sv = sp[k];
            const uint c0 = k * 4u;
            a0 += dot(sv, float4(wts[0u + c0 * wCi], wts[0u + (c0 + 1u) * wCi], wts[0u + (c0 + 2u) * wCi], wts[0u + (c0 + 3u) * wCi]));
            if (cout > 1u) a1 += dot(sv, float4(wts[1u + c0 * wCi], wts[1u + (c0 + 1u) * wCi], wts[1u + (c0 + 2u) * wCi], wts[1u + (c0 + 3u) * wCi]));
            if (cout > 2u) a2 += dot(sv, float4(wts[2u + c0 * wCi], wts[2u + (c0 + 1u) * wCi], wts[2u + (c0 + 2u) * wCi], wts[2u + (c0 + 3u) * wCi]));
            if (cout > 3u) a3 += dot(sv, float4(wts[3u + c0 * wCi], wts[3u + (c0 + 1u) * wCi], wts[3u + (c0 + 2u) * wCi], wts[3u + (c0 + 3u) * wCi]));
        }
    }
    a0 += simd_shuffle_xor(a0, 4); a0 += simd_shuffle_xor(a0, 2); a0 += simd_shuffle_xor(a0, 1);
    a1 += simd_shuffle_xor(a1, 4); a1 += simd_shuffle_xor(a1, 2); a1 += simd_shuffle_xor(a1, 1);
    a2 += simd_shuffle_xor(a2, 4); a2 += simd_shuffle_xor(a2, 2); a2 += simd_shuffle_xor(a2, 1);
    a3 += simd_shuffle_xor(a3, 4); a3 += simd_shuffle_xor(a3, 2); a3 += simd_shuffle_xor(a3, 1);
    if (mok && lane8 == 0u) {
        float acc[4] = { a0, a1, a2, a3 };
        const uint ob = ox * oW + oy * oH + n * oN;
        for (uint co = 0; co < cout; co++) {
            float v = acc[co];
            const float b = bias ? bias[co] : 0.0f;
            if (ep == 4u) v = v > 0.0f ? v : v * b;
            else {
                v += b;
                if (ep == 1u || ep == 5u) v = max(v, 0.0f);
                else if (ep == 2u) v = clamp(v, 0.0f, 6.0f);
                else if (ep == 3u) v = 1.0f / (1.0f + exp(-v));
            }
            if ((ep == 5u || ep == 6u) && co < cin && ox < sw && oy < sh)
                v += src[co + ox * sW + oy * sH + n * sN];
            if (res) v += res[co * kp[68] + ox * kp[69] + oy * kp[70] + n * kp[71]];
            dst[co * oC + ob] = v;
        }
    }
}

kernel void nvconv3_bv(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                       constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                       uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ threadgroup float As[16][132]; threadgroup float Bs[16][68];
  nvconv_bv_body(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid, As, Bs); }
kernel void nvconv4_bv(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                       device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                       uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ threadgroup float As[16][132]; threadgroup float Bs[16][68];
  nvconv_bv_body(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid, As, Bs); }
kernel void nvconv5_bv(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                       device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                       constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ threadgroup float As[16][132]; threadgroup float Bs[16][68];
  nvconv_bv_body(src, wts, dst, bias, res, epi, kp, cp, tgp, lid, As, Bs); }

kernel void nvconv3_bv128(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                          constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                          uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ threadgroup float As[16][132]; threadgroup float Bs[16][132];
  nvconv_bv128_body(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid, As, Bs); }
kernel void nvconv4_bv128(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                          device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                          uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ threadgroup float As[16][132]; threadgroup float Bs[16][132];
  nvconv_bv128_body(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid, As, Bs); }
kernel void nvconv5_bv128(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                          device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                          constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ threadgroup float As[16][132]; threadgroup float Bs[16][132];
  nvconv_bv128_body(src, wts, dst, bias, res, epi, kp, cp, tgp, lid, As, Bs); }

kernel void nvconv3_bv64(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                         constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                         uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ threadgroup float As[16][68]; threadgroup float Bs[16][68];
  nvconv_bv64_body(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid, As, Bs); }
kernel void nvconv4_bv64(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                         device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                         uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ threadgroup float As[16][68]; threadgroup float Bs[16][68];
  nvconv_bv64_body(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid, As, Bs); }
kernel void nvconv5_bv64(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                         device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                         constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ threadgroup float As[16][68]; threadgroup float Bs[16][68];
  nvconv_bv64_body(src, wts, dst, bias, res, epi, kp, cp, tgp, lid, As, Bs); }

kernel void nvconvm3_s64v(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                          constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                          uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 24], Al[64 * 24], Bh[16 * 40], Bl[16 * 40]; threadgroup float Cs[64 * 36];
  nvconv_s64v_body(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Al, Bh, Bl, Cs); }
kernel void nvconvm4_s64v(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                          device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                          uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 24], Al[64 * 24], Bh[16 * 40], Bl[16 * 40]; threadgroup float Cs[64 * 36];
  nvconv_s64v_body(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Al, Bh, Bl, Cs); }
kernel void nvconvm5_s64v(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                          device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                          constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 24], Al[64 * 24], Bh[16 * 40], Bl[16 * 40]; threadgroup float Cs[64 * 36];
  nvconv_s64v_body(src, wts, dst, bias, res, epi, kp, cp, tgp, lid, sg, Ah, Al, Bh, Bl, Cs); }

kernel void nvconvm3_s64v32(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                            constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                            uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Al[64 * 40], Bh[32 * 40], Bl[32 * 40]; threadgroup float Cs[64 * 36];
  nvconv_s64v32_body(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Al, Bh, Bl, Cs); }
kernel void nvconvm4_s64v32(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                            device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                            uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Al[64 * 40], Bh[32 * 40], Bl[32 * 40]; threadgroup float Cs[64 * 36];
  nvconv_s64v32_body(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Al, Bh, Bl, Cs); }
kernel void nvconvm5_s64v32(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                            device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                            constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Al[64 * 40], Bh[32 * 40], Bl[32 * 40]; threadgroup float Cs[64 * 36];
  nvconv_s64v32_body(src, wts, dst, bias, res, epi, kp, cp, tgp, lid, sg, Ah, Al, Bh, Bl, Cs); }

kernel void nvconvm3_f32v(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                          constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                          uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 40]; threadgroup float Cs[64 * 36];
  nvconv_f32v_body<false>(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }
kernel void nvconvm4_f32v(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                          device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                          uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 40]; threadgroup float Cs[64 * 36];
  nvconv_f32v_body<false>(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }
kernel void nvconvm5_f32v(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                          device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                          constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 40]; threadgroup float Cs[64 * 36];
  nvconv_f32v_body<false>(src, wts, dst, bias, res, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }

kernel void nvconvm3_f32vf(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                           constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                           uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 40]; threadgroup float Cs[64 * 36];
  nvconv_f32v_body<true>(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }
kernel void nvconvm4_f32vf(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                           device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                           uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 40]; threadgroup float Cs[64 * 36];
  nvconv_f32v_body<true>(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }
kernel void nvconvm5_f32vf(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                           device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                           constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 40]; threadgroup float Cs[64 * 36];
  nvconv_f32v_body<true>(src, wts, dst, bias, res, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }

kernel void nvconvm3_f64v(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                          constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                          uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 72]; threadgroup float Cs[64 * 68];
  nvconv_f64v_body<false>(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }
kernel void nvconvm4_f64v(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                          device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                          uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 72]; threadgroup float Cs[64 * 68];
  nvconv_f64v_body<false>(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }
kernel void nvconvm5_f64v(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                          device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                          constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 72]; threadgroup float Cs[64 * 68];
  nvconv_f64v_body<false>(src, wts, dst, bias, res, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }

kernel void nvconvm3_f64vf(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                           constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                           uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 72]; threadgroup float Cs[64 * 68];
  nvconv_f64v_body<true>(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }
kernel void nvconvm4_f64vf(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                           device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                           uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 72]; threadgroup float Cs[64 * 68];
  nvconv_f64v_body<true>(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }
kernel void nvconvm5_f64vf(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                           device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                           constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]], uint sg [[simdgroup_index_in_threadgroup]])
{ threadgroup half Ah[64 * 40], Bh[32 * 72]; threadgroup float Cs[64 * 68];
  nvconv_f64v_body<true>(src, wts, dst, bias, res, epi, kp, cp, tgp, lid, sg, Ah, Bh, Cs); }

kernel void nvconv3_c4k1(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device float *dst [[buffer(2)]],
                         constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                         uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ nvconv_c4k1_body(src, wts, dst, nullptr, nullptr, epi, kp, cp, tgp, lid); }
kernel void nvconv4_c4k1(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                         device float *dst [[buffer(3)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]], constant uint &epi [[buffer(30)]],
                         uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ nvconv_c4k1_body(src, wts, dst, bias, nullptr, epi, kp, cp, tgp, lid); }
kernel void nvconv5_c4k1(device const float *src [[buffer(0)]], device const float *wts [[buffer(1)]], device const float *bias [[buffer(2)]],
                         device const float *res [[buffer(3)]], device float *dst [[buffer(4)]], constant uint *kp [[buffer(23)]], constant uint *cp [[buffer(29)]],
                         constant uint &epi [[buffer(30)]], uint3 tgp [[threadgroup_position_in_grid]], uint lid [[thread_index_in_threadgroup]])
{ nvconv_c4k1_body(src, wts, dst, bias, res, epi, kp, cp, tgp, lid); }
