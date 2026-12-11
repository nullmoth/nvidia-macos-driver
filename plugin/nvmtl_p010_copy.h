#ifndef NVMTL_P010_COPY_H
#define NVMTL_P010_COPY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__x86_64__)
#include <immintrin.h>

/* A large frame will next be read by the GPU. Streaming stores avoid filling
 * the compositor's CPU cache with the staging copy. Both pitches may include
 * padding; the aligned destination requirement applies to each packed row. */
__attribute__((target("avx2")))
static inline void nvmtl_p010_stream_rows(uint8_t *dst, const uint8_t *src,
                                          size_t pitch, size_t tight, size_t rows)
{
    for (size_t row = 0; row < rows; ++row) {
        uint8_t *d = dst + row * tight;
        const uint8_t *s = src + row * pitch;
        size_t x = 0;
        for (; tight - x >= 32; x += 32) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(s + x));
            _mm256_stream_si256((__m256i *)(d + x), v);
        }
        if (x < tight) memcpy(d + x, s + x, tight - x);
    }
    /* Host-coherent memory still requires WC stores to finish before submit. */
    _mm_sfence();
}
#endif

/* The caller has validated the source span and the packed staging size. */
static inline void nvmtl_p010_copy_plane(void *dst, const void *src,
                                         size_t pitch, size_t tight, size_t rows)
{
    const size_t bytes = tight * rows;
    if (pitch == tight) {
        pitch = tight = bytes;
        rows = 1;
    }
#if defined(__x86_64__)
    if (bytes >= 256 * 1024 && !((uintptr_t)dst & 31) &&
        (rows == 1 || !(tight & 31)) && __builtin_cpu_supports("avx2")) {
        nvmtl_p010_stream_rows(dst, src, pitch, tight, rows);
        return;
    }
#endif
    for (size_t row = 0; row < rows; ++row)
        memcpy((uint8_t *)dst + row * tight, (const uint8_t *)src + row * pitch, tight);
}

#endif
