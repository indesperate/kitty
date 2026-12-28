/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include <stdint.h>

#if defined(__x86_64__) || defined(__i386__)
#include <smmintrin.h>

void
cpu_fill_span_u32_sse42(uint32_t *dst, unsigned count, uint32_t color) {
    unsigned i = 0;
    __m128i v = _mm_set1_epi32((int)color);
    for (; i + 4u <= count; i += 4u) {
        _mm_storeu_si128((__m128i *)(dst + i), v);
    }
    for (; i < count; i++) dst[i] = color;
}

void
cpu_blend_span_const_srgb_sse42(uint32_t *dst, unsigned count, uint32_t premul_src) {
    uint32_t sa = premul_src >> 24;
    if (sa == 0u) return;
    if (sa == 255u) {
        cpu_fill_span_u32_sse42(dst, count, premul_src);
        return;
    }
    const uint32_t inv = 255u - sa;
    const __m128i v_zero = _mm_setzero_si128();
    const __m128i v_inv = _mm_set1_epi16((short)inv);
    const __m128i v_round = _mm_set1_epi16(128);
    const __m128i v_src = _mm_set1_epi32((int)premul_src);
    const __m128i v_src16 = _mm_unpacklo_epi8(v_src, v_zero);

    unsigned i = 0;
    for (; i + 4u <= count; i += 4u) {
        __m128i d = _mm_loadu_si128((const __m128i *)(dst + i));
        __m128i lo = _mm_unpacklo_epi8(d, v_zero);
        __m128i hi = _mm_unpackhi_epi8(d, v_zero);

        lo = _mm_mullo_epi16(lo, v_inv);
        lo = _mm_add_epi16(lo, v_round);
        lo = _mm_srli_epi16(_mm_add_epi16(lo, _mm_srli_epi16(lo, 8)), 8);
        lo = _mm_adds_epu16(lo, v_src16);

        hi = _mm_mullo_epi16(hi, v_inv);
        hi = _mm_add_epi16(hi, v_round);
        hi = _mm_srli_epi16(_mm_add_epi16(hi, _mm_srli_epi16(hi, 8)), 8);
        hi = _mm_adds_epu16(hi, v_src16);

        __m128i out = _mm_packus_epi16(lo, hi);
        _mm_storeu_si128((__m128i *)(dst + i), out);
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
typedef int cpu_sse42_unused_translation_unit_;
#endif
