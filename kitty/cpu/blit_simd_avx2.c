/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include <stdint.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>

void
cpu_fill_span_u32_avx2(uint32_t *dst, unsigned count, uint32_t color) {
    unsigned i = 0;
    __m256i v = _mm256_set1_epi32((int)color);
    for (; i + 8u <= count; i += 8u) {
        _mm256_storeu_si256((__m256i *)(dst + i), v);
    }
    if (i + 4u <= count) {
        _mm_storeu_si128((__m128i *)(dst + i), _mm256_castsi256_si128(v));
        i += 4u;
    }
    for (; i < count; i++) dst[i] = color;
}

void
cpu_blend_span_const_srgb_avx2(uint32_t *dst, unsigned count, uint32_t premul_src) {
    uint32_t sa = premul_src >> 24;
    if (sa == 0u) return;
    if (sa == 255u) {
        cpu_fill_span_u32_avx2(dst, count, premul_src);
        return;
    }
    const uint32_t inv = 255u - sa;
    const __m256i v_zero = _mm256_setzero_si256();
    const __m256i v_inv = _mm256_set1_epi16((short)inv);
    const __m256i v_round = _mm256_set1_epi16(128);
    const __m256i v_src = _mm256_set1_epi32((int)premul_src);
    const __m256i v_src16 = _mm256_unpacklo_epi8(v_src, v_zero);

    unsigned i = 0;
    for (; i + 8u <= count; i += 8u) {
        __m256i d = _mm256_loadu_si256((const __m256i *)(dst + i));
        __m256i lo = _mm256_unpacklo_epi8(d, v_zero);
        __m256i hi = _mm256_unpackhi_epi8(d, v_zero);

        lo = _mm256_mullo_epi16(lo, v_inv);
        lo = _mm256_add_epi16(lo, v_round);
        lo = _mm256_srli_epi16(_mm256_add_epi16(lo, _mm256_srli_epi16(lo, 8)), 8);
        lo = _mm256_adds_epu16(lo, v_src16);

        hi = _mm256_mullo_epi16(hi, v_inv);
        hi = _mm256_add_epi16(hi, v_round);
        hi = _mm256_srli_epi16(_mm256_add_epi16(hi, _mm256_srli_epi16(hi, 8)), 8);
        hi = _mm256_adds_epu16(hi, v_src16);

        __m256i out = _mm256_packus_epi16(lo, hi);
        _mm256_storeu_si256((__m256i *)(dst + i), out);
    }
    for (; i < count; i++) {
        uint32_t d = dst[i];
        uint32_t rb = (d & 0x00ff00ffu) * inv + 0x00800080u;
        rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
        uint32_t ag = ((d >> 8) & 0x00ff00ffu) * inv + 0x00800080u;
        ag = ((ag + ((ag >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
        uint32_t out_rb = (premul_src & 0x00ff00ffu) + rb;
        uint32_t out_ag = ((premul_src >> 8) & 0x00ff00ffu) + ag;
        if (out_rb & 0x01000000u) out_rb = (out_rb & 0x0000ffffu) | 0x00ff0000u;
        if (out_rb & 0x00000100u) out_rb = (out_rb & 0xffff0000u) | 0x000000ffu;
        if (out_ag & 0x01000000u) out_ag = (out_ag & 0x0000ffffu) | 0x00ff0000u;
        if (out_ag & 0x00000100u) out_ag = (out_ag & 0xffff0000u) | 0x000000ffu;
        dst[i] = out_rb | (out_ag << 8);
    }
}
#else
typedef int cpu_avx2_unused_translation_unit_;
#endif
