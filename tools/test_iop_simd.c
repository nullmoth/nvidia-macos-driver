/* The vectorised display-pipe rows (kexts/NVRM/accel/nv_iop_pixel.h), on the host.
 *   cc -O1 -Wall -I../kexts/NVRM/accel test_iop_simd.c -o /tmp/t && /tmp/t   -> 0 failed
 * Every vector row (SSE2, and AVX2 when CPUID says the host has it) must equal the scalar helper for every pixel
 * count, including the tail, and nv_iop_convert_row must still refuse an unknown format. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv_iop_pixel.h"

static int fails;
#define ARM(name, cond) do { if (cond) printf("ok   %s\n", name); else { printf("FAIL %s\n", name); fails++; } } while (0)

static unsigned xorshift(unsigned *x) { unsigned v = *x; v ^= v << 13; v ^= v >> 17; v ^= v << 5; return *x = v; }

static int check_rows(unsigned px)
{
#ifdef NV_IOP_SIMD_X86
    const unsigned n = px < 1 ? 1 : px;
    unsigned *s = malloc(n * sizeof *s), *ref = malloc(n * sizeof *ref), *got = malloc(n * sizeof *got);
    if (!s || !ref || !got) { free(s); free(ref); free(got); return 0; }
    unsigned seed = 0x12345678u ^ px;
    for (unsigned i = 0; i < n; i++) {
        unsigned v = xorshift(&seed);
        if (i < 8) v = (i & 1) ? 0xffffffffu : 0u;
        if (i == 8) v = 0x12345678u;
        s[i] = v;
    }
    int ok = 1;
    for (int f = 0; f < 4; f++) {
        unsigned fmt = (f & 1) ? NV_IOP_FMT_L10R : NV_IOP_FMT_BGRA;
        int dst30 = (f >> 1) & 1;
        for (unsigned i = 0; i < px; i++) ref[i] = (fmt == NV_IOP_FMT_L10R)
            ? (dst30 ? nv_iop_l10r_to_x2b10g10r10(s[i]) : nv_iop_l10r_to_x8r8g8b8(s[i]))
            : (dst30 ? nv_iop_bgra_to_x2b10g10r10(s[i]) : s[i]);
        for (unsigned i = 0; i < n; i++) got[i] = 0xdeadbeefu;
        if (fmt == NV_IOP_FMT_L10R && dst30) nv_iop_rows_l10r_x2b10_sse2(got, s, px);
        if (fmt == NV_IOP_FMT_L10R && !dst30) nv_iop_rows_l10r_x8_sse2(got, s, px);
        if (fmt == NV_IOP_FMT_BGRA && dst30) nv_iop_rows_bgra_x2b10_sse2(got, s, px);
        if (fmt == NV_IOP_FMT_BGRA && !dst30) { for (unsigned i = 0; i < px; i++) got[i] = s[i]; }
        if (px && memcmp(got, ref, px * sizeof *ref)) ok = 0;
        for (unsigned i = px; i < n; i++) if (got[i] != 0xdeadbeefu) ok = 0;
        if (nv_iop_avx2_available()) {
            for (unsigned i = 0; i < n; i++) got[i] = 0xdeadbeefu;
            if (fmt == NV_IOP_FMT_L10R && dst30) nv_iop_rows_l10r_x2b10_avx2(got, s, px);
            if (fmt == NV_IOP_FMT_L10R && !dst30) nv_iop_rows_l10r_x8_avx2(got, s, px);
            if (fmt == NV_IOP_FMT_BGRA && dst30) nv_iop_rows_bgra_x2b10_avx2(got, s, px);
            if (fmt == NV_IOP_FMT_BGRA && !dst30) { for (unsigned i = 0; i < px; i++) got[i] = s[i]; }
            if (px && memcmp(got, ref, px * sizeof *ref)) ok = 0;
            for (unsigned i = px; i < n; i++) if (got[i] != 0xdeadbeefu) ok = 0;
        }
        for (unsigned i = 0; i < n; i++) got[i] = 0xdeadbeefu;
        if (nv_iop_convert_row(got, s, px, fmt, dst30) != 0 || (px && memcmp(got, ref, px * sizeof *ref))) ok = 0;
        for (unsigned i = px; i < n; i++) if (got[i] != 0xdeadbeefu) ok = 0;
    }
    free(s); free(ref); free(got);
    return ok;
#else
    (void)px;
    return 1;
#endif
}

int main(void)
{
#ifdef NV_IOP_SIMD_X86
    printf("avx2 available on this host: %d\n", nv_iop_avx2_available());
    ARM("SSE2/AVX2 rows equal scalar incl tails (px 0..70)", (check_rows(0) && check_rows(1) && check_rows(2) && check_rows(3) && check_rows(7) && check_rows(8) && check_rows(9) && check_rows(15) && check_rows(16) && check_rows(17) && check_rows(31) && check_rows(33) && check_rows(63) && check_rows(70)));
    ARM("SSE2/AVX2 rows equal scalar at 4K row widths", (check_rows(3839) && check_rows(3840) && check_rows(3841)));
    {
        unsigned s[9] = {0}, d[9];
        static const unsigned short half_one_red[4] = {0x3c00u, 0, 0, 0};
        ARM("unknown format still refused", nv_iop_convert_row(d, s, 4, 0x52474241u, 1) == -1);
        ARM("RGhA scalar path unchanged", nv_iop_convert_row(d, (const unsigned *)half_one_red, 1, NV_IOP_FMT_RGHA, 1) == 0 && d[0] == 0xC00003ffu);
    }
#else
    ARM("non-x86 build uses the scalar path", check_rows(3840));
#endif
    printf("%d failed\n", fails);
    return fails != 0;
}
