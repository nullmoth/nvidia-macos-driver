/*
 * Pixel conversion for the display pipe's copy path. Plain C, no kernel headers, so tools/test_iop_l10r.c runs the
 * same code on the host.
 *
 * macOS 26 composites the login window and the lock screen into 'l10r': ARGB2101010 in one little-endian 32-bit word
 * (alpha 31-30, red 29-20, green 19-10, blue 9-0). The scanout is X8R8G8B8, so each channel keeps its top eight bits
 * and the unused byte is set to 0xff. Refusing those frames left the panel on its last BGRA frame: a black login
 * window with a live cursor until the user typed the password blind.
 */
#ifndef NV_IOP_PIXEL_H
#define NV_IOP_PIXEL_H

#define NV_IOP_FMT_BGRA 0x42475241u   /* 'BGRA' */
#define NV_IOP_FMT_L10R 0x6c313072u   /* 'l10r' */

static inline unsigned nv_iop_l10r_to_x8r8g8b8(unsigned v)
{
    return 0xff000000u | ((v >> 6) & 0x00ff0000u) | ((v >> 4) & 0x0000ff00u) | ((v >> 2) & 0x000000ffu);
}


/*
 * 30-bit scanout. With a 10-bit mode set, the framebuffer's scanout is X2B10G10R10 (NVKMS naming, most significant
 * first: alpha 31-30, blue 29-20, green 19-10, red 9-0) and says so in the scanout reply (NVRM_VRAM_SCANOUT_30BIT). NVKMS
 * has no ARGB2101010 layout, so 'l10r' sources swap red and blue; BGRA sources widen each 8-bit channel to 10 bits by bit
 * replication (255 -> 1023); half-float 'RGhA' sources are clamped to 0..1 and scaled. Plain C, unsigned math only.
 */
#define NV_IOP_FMT_RGHA 0x52476841u   /* 'RGhA': four IEEE half floats, red first */

static inline unsigned nv_iop_l10r_to_x2b10g10r10(unsigned v)
{
    return 0xC0000000u | ((v & 0x3ffu) << 20) | (v & 0x000ffc00u) | ((v >> 20) & 0x3ffu);
}
static inline unsigned nv_iop_c8_to_c10(unsigned c) { return (c << 2) | (c >> 6); }
static inline unsigned nv_iop_bgra_to_x2b10g10r10(unsigned v)
{
    return 0xC0000000u | (nv_iop_c8_to_c10(v & 0xffu) << 20) | (nv_iop_c8_to_c10((v >> 8) & 0xffu) << 10) |
           nv_iop_c8_to_c10((v >> 16) & 0xffu);
}
/* half float -> 0..1023, rounded; negative, denormal, NaN -> 0; 1.0 and above, infinity -> 1023 */
static inline unsigned nv_iop_half_to_unorm10(unsigned short h)
{
    const unsigned e = (h >> 10) & 31u, m = h & 1023u;
    if (h & 0x8000u) return 0;
    if (e == 31u) return m ? 0 : 1023u;
    if (e == 0) return 0;
    if (e >= 15u) return 1023u;
    {
        const unsigned long long num = (unsigned long long)(1024u + m) * 1023u;
        const unsigned sh = 25u - e;
        return (unsigned)((num + (1ull << (sh - 1))) >> sh);
    }
}
static inline unsigned nv_iop_unorm10_to_8(unsigned c) { return (c * 255u + 511u) / 1023u; }

/*
 * Vectorised rows for the copy path. The scanout is a VRAM BAR1 kernel mapping: the scalar loop writes one 4-byte
 * volatile store per pixel, and once WindowServer sends l10r frames (HDR/EDR desktop) those stores made dragging
 * windows and 4K HDR video stutter. SSE2 is baseline on x86_64; AVX2 is used only after CPUID and XGETBV confirm the
 * kernel has enabled the YMM state, otherwise the SSE2 rows run. The scalar helpers above stay as the tail (and the
 * reference for the host test). Clang vector extensions are used instead of <immintrin.h>, which the -nostdinc kext
 * build does not see.
 */
#if defined(__x86_64__) || defined(__i386__)
#define NV_IOP_SIMD_X86 1
typedef unsigned nv_iop_u4 __attribute__((vector_size(16)));
typedef unsigned nv_iop_u8 __attribute__((vector_size(32)));

static inline int nv_iop_avx2_available(void)
{
    unsigned int eax = 1, ebx = 0, ecx = 0, edx = 0, xlo = 0, xhi = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (!(ecx & (1u << 27)) || !(ecx & (1u << 28))) return 0;             /* OSXSAVE, AVX */
    __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
    (void)xhi;
    if ((xlo & 6u) != 6u) return 0;                                      /* SSE and YMM state enabled */
    eax = 7; ecx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    return (ebx & (1u << 5)) != 0;                                       /* AVX2 */
}

__attribute__((target("sse2")))
static inline nv_iop_u4 nv_iop_bc4(unsigned c) { nv_iop_u4 v = {c, c, c, c}; return v; }
__attribute__((target("avx2")))
static inline nv_iop_u8 nv_iop_bc8(unsigned c) { nv_iop_u8 v = {c, c, c, c, c, c, c, c}; return v; }
__attribute__((target("sse2")))
static inline nv_iop_u4 nv_iop_ld4(const unsigned *p) { nv_iop_u4 v; __builtin_memcpy(&v, p, sizeof v); return v; }
__attribute__((target("avx2")))
static inline nv_iop_u8 nv_iop_ld8(const unsigned *p) { nv_iop_u8 v; __builtin_memcpy(&v, p, sizeof v); return v; }
__attribute__((target("sse2")))
static inline void nv_iop_st4(unsigned *p, nv_iop_u4 v) { __builtin_memcpy(p, &v, sizeof v); }
__attribute__((target("avx2")))
static inline void nv_iop_st8(unsigned *p, nv_iop_u8 v) { __builtin_memcpy(p, &v, sizeof v); }

/* l10r's 10-bit channels keep the top eight bits in X8R8G8B8: ((v >> 6) & 0xff0000) | ((v >> 4) & 0xff00) | ((v >> 2) & 0xff) */
#define NV_IOP_SIMD_L10R_X8_BODY(VTYPE, BC, LD, ST, WIDTH, TAIL) do { \
    const VTYPE m0 = BC(0x00ff0000u), m1 = BC(0x0000ff00u), m2 = BC(0x000000ffu), top = BC(0xff000000u); \
    unsigned i = 0; \
    for (; i + (WIDTH) <= px; i += (WIDTH)) { \
        const VTYPE v = LD(s + i); \
        const VTYPE o = (((v >> 6) & m0) | ((v >> 4) & m1)) | ((v >> 2) & m2); \
        ST(d + i, o | top); \
    } \
    TAIL; \
} while (0)

__attribute__((target("sse2")))
static void nv_iop_rows_l10r_x8_sse2(unsigned *d, const unsigned *s, unsigned px)
{
    NV_IOP_SIMD_L10R_X8_BODY(nv_iop_u4, nv_iop_bc4, nv_iop_ld4, nv_iop_st4, 4,
                             for (; i < px; i++) d[i] = nv_iop_l10r_to_x8r8g8b8(s[i]));
}
__attribute__((target("avx2")))
static void nv_iop_rows_l10r_x8_avx2(unsigned *d, const unsigned *s, unsigned px)
{
    NV_IOP_SIMD_L10R_X8_BODY(nv_iop_u8, nv_iop_bc8, nv_iop_ld8, nv_iop_st8, 8,
                             for (; i < px; i++) d[i] = nv_iop_l10r_to_x8r8g8b8(s[i]));
}

/* l10r red/blue swap into X2B10G10R10: 0xC0000000 | ((v & 0x3ff) << 20) | (v & 0xffc00) | ((v >> 20) & 0x3ff) */
#define NV_IOP_SIMD_L10R_X2B10_BODY(VTYPE, BC, LD, ST, WIDTH, TAIL) do { \
    const VTYPE m10 = BC(0x3ffu), mg = BC(0x000ffc00u), top = BC(0xC0000000u); \
    unsigned i = 0; \
    for (; i + (WIDTH) <= px; i += (WIDTH)) { \
        const VTYPE v = LD(s + i); \
        const VTYPE o = (((v & m10) << 20) | (v & mg)) | ((v >> 20) & m10); \
        ST(d + i, o | top); \
    } \
    TAIL; \
} while (0)

__attribute__((target("sse2")))
static void nv_iop_rows_l10r_x2b10_sse2(unsigned *d, const unsigned *s, unsigned px)
{
    NV_IOP_SIMD_L10R_X2B10_BODY(nv_iop_u4, nv_iop_bc4, nv_iop_ld4, nv_iop_st4, 4,
                                for (; i < px; i++) d[i] = nv_iop_l10r_to_x2b10g10r10(s[i]));
}
__attribute__((target("avx2")))
static void nv_iop_rows_l10r_x2b10_avx2(unsigned *d, const unsigned *s, unsigned px)
{
    NV_IOP_SIMD_L10R_X2B10_BODY(nv_iop_u8, nv_iop_bc8, nv_iop_ld8, nv_iop_st8, 8,
                                for (; i < px; i++) d[i] = nv_iop_l10r_to_x2b10g10r10(s[i]));
}

/*
 * BGRA -> X2B10G10R10. In a little-endian word B is byte 0, G byte 1, R byte 2; each channel widens 8 -> 10 bits by
 * replication and B moves to 29-20, G stays 19-10, R moves to 9-0.
 */
#define NV_IOP_SIMD_BGRA_X2B10_BODY(VTYPE, BC, LD, ST, WIDTH, TAIL) do { \
    const VTYPE b8 = BC(0xffu), top = BC(0xC0000000u); \
    unsigned i = 0; \
    for (; i + (WIDTH) <= px; i += (WIDTH)) { \
        const VTYPE v = LD(s + i); \
        const VTYPE b0 = v & b8, g0 = (v >> 8) & b8, r0 = (v >> 16) & b8; \
        const VTYPE b = (b0 << 2) | (b0 >> 6), g = (g0 << 2) | (g0 >> 6), r = (r0 << 2) | (r0 >> 6); \
        ST(d + i, (((b << 20) | (g << 10)) | r) | top); \
    } \
    TAIL; \
} while (0)

__attribute__((target("sse2")))
static void nv_iop_rows_bgra_x2b10_sse2(unsigned *d, const unsigned *s, unsigned px)
{
    NV_IOP_SIMD_BGRA_X2B10_BODY(nv_iop_u4, nv_iop_bc4, nv_iop_ld4, nv_iop_st4, 4,
                                for (; i < px; i++) d[i] = nv_iop_bgra_to_x2b10g10r10(s[i]));
}
__attribute__((target("avx2")))
static void nv_iop_rows_bgra_x2b10_avx2(unsigned *d, const unsigned *s, unsigned px)
{
    NV_IOP_SIMD_BGRA_X2B10_BODY(nv_iop_u8, nv_iop_bc8, nv_iop_ld8, nv_iop_st8, 8,
                                for (; i < px; i++) d[i] = nv_iop_bgra_to_x2b10g10r10(s[i]));
}
#undef NV_IOP_SIMD_L10R_X8_BODY
#undef NV_IOP_SIMD_L10R_X2B10_BODY
#undef NV_IOP_SIMD_BGRA_X2B10_BODY
#endif

/*
 * One row of pixels from a source format into the scanout: `dst30` selects X2B10G10R10 (1) or X8R8G8B8 (0). `px` is the
 * pixel count. BGRA = 4 bytes per source pixel, l10r = 4, RGhA = 8. Returns 0, or -1 for a format it does not know.
 */
static inline int nv_iop_convert_row(volatile unsigned *dpv, const volatile unsigned *spv, unsigned px, unsigned srcFmt, int dst30)
{
    unsigned i;
#ifdef NV_IOP_SIMD_X86
    unsigned *d = (unsigned *)(void *)dpv;
    const unsigned *s = (const unsigned *)(const void *)spv;
    static int simd = -1;                       /* 2 = AVX2 rows, 1 = SSE2 rows; checked once per boot/module */
    if (simd < 0) simd = nv_iop_avx2_available() ? 2 : 1;
    if (srcFmt == NV_IOP_FMT_BGRA) {
        if (dst30) {
            if (simd == 2) nv_iop_rows_bgra_x2b10_avx2(d, s, px); else nv_iop_rows_bgra_x2b10_sse2(d, s, px);
        } else {
            for (i = 0; i < px; i++) d[i] = s[i];
        }
        return 0;
    }
    if (srcFmt == NV_IOP_FMT_L10R) {
        if (dst30) {
            if (simd == 2) nv_iop_rows_l10r_x2b10_avx2(d, s, px); else nv_iop_rows_l10r_x2b10_sse2(d, s, px);
        } else {
            if (simd == 2) nv_iop_rows_l10r_x8_avx2(d, s, px); else nv_iop_rows_l10r_x8_sse2(d, s, px);
        }
        return 0;
    }
#endif
    if (srcFmt == NV_IOP_FMT_BGRA) {
        if (dst30) for (i = 0; i < px; i++) dpv[i] = nv_iop_bgra_to_x2b10g10r10(spv[i]);
        else       for (i = 0; i < px; i++) dpv[i] = spv[i];
    } else if (srcFmt == NV_IOP_FMT_L10R) {
        if (dst30) for (i = 0; i < px; i++) dpv[i] = nv_iop_l10r_to_x2b10g10r10(spv[i]);
        else       for (i = 0; i < px; i++) dpv[i] = nv_iop_l10r_to_x8r8g8b8(spv[i]);
    } else if (srcFmt == NV_IOP_FMT_RGHA) {
        const volatile unsigned short *h = (const volatile unsigned short *)spv;
        for (i = 0; i < px; i++) {
            const unsigned r = nv_iop_half_to_unorm10(h[4 * i]), g = nv_iop_half_to_unorm10(h[4 * i + 1]), b = nv_iop_half_to_unorm10(h[4 * i + 2]);
            dpv[i] = dst30 ? (0xC0000000u | (b << 20) | (g << 10) | r)
                           : (0xff000000u | (nv_iop_unorm10_to_8(r) << 16) | (nv_iop_unorm10_to_8(g) << 8) | nv_iop_unorm10_to_8(b));
        }
    } else return -1;
    return 0;
}
#define NV_IOP_BYTES_PER_PIXEL(fmt) ((fmt) == NV_IOP_FMT_RGHA ? 8u : 4u)

#endif
