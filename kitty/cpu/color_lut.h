/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// Exact IEC 61966-2-1 sRGB <-> 12-bit linear lookup tables (4.5 KiB total, L1-resident)
extern uint16_t cpu_srgb8_to_lin12[256];
extern uint8_t cpu_lin12_to_srgb8[4096];
extern float cpu_srgb8_to_linf[256];
extern float cpu_shadow_gamma22[257];

void cpu_color_lut_init(void);

// Pixel packing: little-endian 0xAARRGGBB (matches X11 TrueColor BGRA/BGRX)
static inline uint32_t
cpu_pack_argb(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline uint32_t
cpu_pack_rgb_opaque(uint32_t rgb24) {
    return 0xff000000u | (rgb24 & 0x00ffffffu);
}

// Fast exact division by 255 for x in [0 .. 65535]
static inline uint32_t
cpu_div255_u16(uint32_t x) {
    return (x + 128u + ((x + 128u) >> 8)) >> 8;
}

// Fast exact division by 255 for x in [0 .. 4095 * 255 = 1,044,225] (and all uint32_t)
static inline uint32_t
cpu_div255_u20(uint32_t x) {
    // Exact (x + 127) / 255 via 64-bit reciprocal: 0 mismatches for all x in [0 .. 1,044,225]
    return (uint32_t)(((uint64_t)(x + 127u) * 0x80808081ull) >> 39);
}

static inline uint32_t
cpu_premul_srgb_argb(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    if (a == 255) return cpu_pack_argb(255, r, g, b);
    if (a == 0) return 0u;
    return cpu_pack_argb(
        a,
        (uint8_t)cpu_div255_u16((uint32_t)r * a),
        (uint8_t)cpu_div255_u16((uint32_t)g * a),
        (uint8_t)cpu_div255_u16((uint32_t)b * a));
}

// Premultiplied sRGB pixel from 24-bit sRGB + float alpha [0..1]
static inline uint32_t
cpu_premul_rgb24_alpha(uint32_t rgb24, float alpha) {
    if (alpha >= 0.998f) return 0xff000000u | (rgb24 & 0x00ffffffu);
    if (alpha <= 0.002f) return 0u;
    uint32_t a = (uint32_t)(alpha * 255.f + 0.5f);
    if (a > 255u) a = 255u;
    uint8_t r = (uint8_t)((rgb24 >> 16) & 0xffu);
    uint8_t g = (uint8_t)((rgb24 >> 8) & 0xffu);
    uint8_t b = (uint8_t)(rgb24 & 0xffu);
    return cpu_premul_srgb_argb((uint8_t)a, r, g, b);
}

// Convert linear [0..1] float to 8-bit sRGB using 12-bit LUT
static inline uint8_t
cpu_linf_to_srgb8(float v) {
    if (v <= 0.f) return 0;
    if (v >= 1.f) return 255;
    int idx = (int)(v * 4095.f + 0.5f);
    if (idx < 0) idx = 0;
    if (idx > 4095) idx = 4095;
    return cpu_lin12_to_srgb8[idx];
}

static inline uint32_t
cpu_linf3_to_rgb24(const float rgb[3]) {
    return ((uint32_t)cpu_linf_to_srgb8(rgb[0]) << 16) |
           ((uint32_t)cpu_linf_to_srgb8(rgb[1]) << 8) |
           (uint32_t)cpu_linf_to_srgb8(rgb[2]);
}

// SWAR 4-channel premultiplied SrcOver in 8-bit sRGB space: src + dst * (1 - sa)
static inline uint32_t
cpu_blend_over_premul_srgb(uint32_t src, uint32_t dst) {
    uint32_t sa = src >> 24;
    if (sa == 255u) return src;
    if (sa == 0u) return dst;
    uint32_t inv = 255u - sa;
    uint32_t rb = (dst & 0x00ff00ffu) * inv + 0x00800080u;
    rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
    uint32_t ag = ((dst >> 8) & 0x00ff00ffu) * inv + 0x00800080u;
    ag = ((ag + ((ag >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
    uint32_t out_rb = (src & 0x00ff00ffu) + rb;
    uint32_t out_ag = ((src >> 8) & 0x00ff00ffu) + ag;
    // Clamp per-channel to 255 to guard against rounding overflow
    if (out_rb & 0x01000000u) out_rb = (out_rb & 0x0000ffffu) | 0x00ff0000u;
    if (out_rb & 0x00000100u) out_rb = (out_rb & 0xffff0000u) | 0x000000ffu;
    if (out_ag & 0x01000000u) out_ag = (out_ag & 0x0000ffffu) | 0x00ff0000u;
    if (out_ag & 0x00000100u) out_ag = (out_ag & 0xffff0000u) | 0x000000ffu;
    return out_rb | (out_ag << 8);
}

// Blend straight sRGB (sr, sg, sb, sa) over premultiplied sRGB dst in linear light!
static inline uint32_t
cpu_blend_straight_over_linear(uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa, uint32_t dst) {
    if (sa == 0) return dst;
    if (sa == 255) return cpu_pack_argb(255, sr, sg, sb);
    uint32_t da = dst >> 24;
    if (da == 0) return cpu_premul_srgb_argb(sa, sr, sg, sb);

    uint32_t inv = 255u - sa;
    if (da == 255u) {
        uint32_t dr = (dst >> 16) & 0xffu;
        uint32_t dg = (dst >> 8) & 0xffu;
        uint32_t db = dst & 0xffu;
        uint32_t r_lin = cpu_div255_u20((uint32_t)cpu_srgb8_to_lin12[sr] * sa + (uint32_t)cpu_srgb8_to_lin12[dr] * inv);
        uint32_t g_lin = cpu_div255_u20((uint32_t)cpu_srgb8_to_lin12[sg] * sa + (uint32_t)cpu_srgb8_to_lin12[dg] * inv);
        uint32_t b_lin = cpu_div255_u20((uint32_t)cpu_srgb8_to_lin12[sb] * sa + (uint32_t)cpu_srgb8_to_lin12[db] * inv);
        return cpu_pack_argb(255, cpu_lin12_to_srgb8[r_lin], cpu_lin12_to_srgb8[g_lin], cpu_lin12_to_srgb8[b_lin]);
    }

    // Translucent destination (unpremul sRGB -> linear -> blend -> sRGB -> premul)
    uint32_t dr_p = (dst >> 16) & 0xffu;
    uint32_t dg_p = (dst >> 8) & 0xffu;
    uint32_t db_p = dst & 0xffu;
    uint32_t dr = dr_p >= da ? 255u : (dr_p * 255u + (da >> 1)) / da;
    uint32_t dg = dg_p >= da ? 255u : (dg_p * 255u + (da >> 1)) / da;
    uint32_t db = db_p >= da ? 255u : (db_p * 255u + (da >> 1)) / da;

    uint32_t out_a = sa + cpu_div255_u16(da * inv);
    if (out_a > 255u) out_a = 255u;
    if (out_a == 0u) return 0u;
    uint32_t d_wt = cpu_div255_u16(da * inv);
    uint32_t r_lin = ((uint32_t)cpu_srgb8_to_lin12[sr] * sa + (uint32_t)cpu_srgb8_to_lin12[dr] * d_wt + (out_a >> 1)) / out_a;
    uint32_t g_lin = ((uint32_t)cpu_srgb8_to_lin12[sg] * sa + (uint32_t)cpu_srgb8_to_lin12[dg] * d_wt + (out_a >> 1)) / out_a;
    uint32_t b_lin = ((uint32_t)cpu_srgb8_to_lin12[sb] * sa + (uint32_t)cpu_srgb8_to_lin12[db] * d_wt + (out_a >> 1)) / out_a;
    if (r_lin > 4095u) r_lin = 4095u;
    if (g_lin > 4095u) g_lin = 4095u;
    if (b_lin > 4095u) b_lin = 4095u;
    return cpu_premul_srgb_argb((uint8_t)out_a, cpu_lin12_to_srgb8[r_lin], cpu_lin12_to_srgb8[g_lin], cpu_lin12_to_srgb8[b_lin]);
}

// Blend straight 12-bit linear RGB (sr_lin, sg_lin, sb_lin in [0..4095], sa in [0..255]) over premul sRGB dst in linear light
static inline uint32_t
cpu_blend_lin12_over_linear(uint32_t sr_lin, uint32_t sg_lin, uint32_t sb_lin, uint8_t sa, uint32_t dst) {
    if (sa == 0) return dst;
    if (sa == 255) return cpu_pack_argb(255, cpu_lin12_to_srgb8[sr_lin], cpu_lin12_to_srgb8[sg_lin], cpu_lin12_to_srgb8[sb_lin]);
    uint32_t da = dst >> 24;
    if (da == 0) return cpu_premul_srgb_argb(sa, cpu_lin12_to_srgb8[sr_lin], cpu_lin12_to_srgb8[sg_lin], cpu_lin12_to_srgb8[sb_lin]);

    uint32_t inv = 255u - sa;
    if (da == 255u) {
        uint32_t dr = (dst >> 16) & 0xffu;
        uint32_t dg = (dst >> 8) & 0xffu;
        uint32_t db = dst & 0xffu;
        uint32_t r_lin = cpu_div255_u20(sr_lin * sa + (uint32_t)cpu_srgb8_to_lin12[dr] * inv);
        uint32_t g_lin = cpu_div255_u20(sg_lin * sa + (uint32_t)cpu_srgb8_to_lin12[dg] * inv);
        uint32_t b_lin = cpu_div255_u20(sb_lin * sa + (uint32_t)cpu_srgb8_to_lin12[db] * inv);
        return cpu_pack_argb(255, cpu_lin12_to_srgb8[r_lin], cpu_lin12_to_srgb8[g_lin], cpu_lin12_to_srgb8[b_lin]);
    }

    uint32_t dr_p = (dst >> 16) & 0xffu;
    uint32_t dg_p = (dst >> 8) & 0xffu;
    uint32_t db_p = dst & 0xffu;
    uint32_t dr = dr_p >= da ? 255u : (dr_p * 255u + (da >> 1)) / da;
    uint32_t dg = dg_p >= da ? 255u : (dg_p * 255u + (da >> 1)) / da;
    uint32_t db = db_p >= da ? 255u : (db_p * 255u + (da >> 1)) / da;

    uint32_t d_wt = cpu_div255_u16(da * inv);
    uint32_t out_a = sa + d_wt;
    if (out_a > 255u) out_a = 255u;
    if (out_a == 0u) return 0u;
    uint32_t r_lin = (sr_lin * sa + (uint32_t)cpu_srgb8_to_lin12[dr] * d_wt + (out_a >> 1)) / out_a;
    uint32_t g_lin = (sg_lin * sa + (uint32_t)cpu_srgb8_to_lin12[dg] * d_wt + (out_a >> 1)) / out_a;
    uint32_t b_lin = (sb_lin * sa + (uint32_t)cpu_srgb8_to_lin12[db] * d_wt + (out_a >> 1)) / out_a;
    if (r_lin > 4095u) r_lin = 4095u;
    if (g_lin > 4095u) g_lin = 4095u;
    if (b_lin > 4095u) b_lin = 4095u;
    return cpu_premul_srgb_argb((uint8_t)out_a, cpu_lin12_to_srgb8[r_lin], cpu_lin12_to_srgb8[g_lin], cpu_lin12_to_srgb8[b_lin]);
}

// Blend straight sRGB (sr, sg, sb, sa) over premultiplied sRGB dst in sRGB space
static inline uint32_t
cpu_blend_straight_over_srgb(uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa, uint32_t dst) {
    if (sa == 0) return dst;
    if (sa == 255) return cpu_pack_argb(255, sr, sg, sb);
    return cpu_blend_over_premul_srgb(cpu_premul_srgb_argb(sa, sr, sg, sb), dst);
}

// Build a 256-entry pre-blended ARGB ramp for monochrome text over a constant opaque BG.
// Supports exact linear light, custom gamma/contrast, legacy sRGB simulation, and fast sRGB mode.
void cpu_build_text_ramp(
    uint32_t ramp[256],
    uint32_t fg_rgb24,
    uint32_t bg_rgb24,
    float effective_text_alpha,
    bool linear_mode,
    bool old_gamma,
    float text_gamma_adjustment,
    float text_contrast);

// Kitty text_fg_override_threshold helpers (ported from cell.slang + hsluv.slang)
void cpu_override_fg_color(float fg_lin[3], const float bg_lin[3], int algo, float threshold);
float cpu_contrast_ratio_lin(const float a[3], const float b[3]);
