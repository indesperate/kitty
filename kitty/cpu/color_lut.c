/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "color_lut.h"
#include <math.h>
#include <stdbool.h>

uint16_t cpu_srgb8_to_lin12[256];
uint8_t cpu_lin12_to_srgb8[4096];
float cpu_srgb8_to_linf[256];
float cpu_shadow_gamma22[257];

static bool lut_initialized = false;

static float
srgb_to_linear_f(float x) {
    if (x <= 0.04045f) return x / 12.92f;
    return powf((x + 0.055f) / 1.055f, 2.4f);
}

static float
linear_to_srgb_f(float x) {
    if (x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    if (x <= 0.0031308f) return x * 12.92f;
    return 1.055f * powf(x, 1.0f / 2.4f) - 0.055f;
}

void
cpu_color_lut_init(void) {
    if (lut_initialized) return;
    for (int i = 0; i < 256; i++) {
        float lin = srgb_to_linear_f((float)i / 255.0f);
        cpu_srgb8_to_linf[i] = lin;
        int v = (int)(lin * 4095.0f + 0.5f);
        if (v < 0) v = 0;
        if (v > 4095) v = 4095;
        cpu_srgb8_to_lin12[i] = (uint16_t)v;
    }
    for (int i = 0; i < 4096; i++) {
        float s = linear_to_srgb_f((float)i / 4095.0f);
        int v = (int)(s * 255.0f + 0.5f);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        cpu_lin12_to_srgb8[i] = (uint8_t)v;
    }
    for (int i = 0; i <= 256; i++) {
        float a = (float)i / 256.0f;
        cpu_shadow_gamma22[i] = 1.0f - powf(1.0f - a, 2.2f);
    }
    lut_initialized = true;
}

static inline float
luminance_lin(const float c[3]) {
    return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
}

float
cpu_contrast_ratio_lin(const float a[3], const float b[3]) {
    float la = luminance_lin(a), lb = luminance_lin(b);
    float hi = la > lb ? la : lb;
    float lo = la < lb ? la : lb;
    float r = (hi + 0.05f) / (lo + 0.05f);
    if (r < 1.0f) r = 1.0f;
    if (r > 21.0f) r = 21.0f;
    return r;
}

// HSLuv conversion (ported directly from kitty/shaders/hsluv.slang) {{{
static const float HSLUV_M[3][3] = {
    { 3.240969941904521f, -1.537383177570093f, -0.498610760293000f},
    {-0.969243636280870f,  1.875967501507720f,  0.041555057407175f},
    { 0.055630079696993f, -0.203976958888970f,  1.056971514242878f},
};
static const float HSLUV_MINV[3][3] = {
    {0.412390799265950f, 0.357584339383870f, 0.180480788401830f},
    {0.212639005871510f, 0.715168678767750f, 0.072192315360733f},
    {0.019330818715591f, 0.119194779794620f, 0.950532152249660f},
};
static const float HSLUV_REF_U = 0.19783000664283f;
static const float HSLUV_REF_V = 0.46831999493879f;
static const float HSLUV_KAPPA = 903.2962962f;
static const float HSLUV_EPSILON = 0.0088564516f;

static float
hsluv_max_chroma_for_lh(float l, float h) {
    float hrad = h * (3.14159265358979323846f / 180.0f);
    float sin_h = sinf(hrad), cos_h = cosf(hrad);
    float sub1 = powf(l + 16.0f, 3.0f) / 1560896.0f;
    float sub2 = sub1 > HSLUV_EPSILON ? sub1 : l / HSLUV_KAPPA;
    float min_len = 1e9f;
    for (int c = 0; c < 3; c++) {
        float m1 = HSLUV_M[c][0], m2 = HSLUV_M[c][1], m3 = HSLUV_M[c][2];
        for (int t = 0; t < 2; t++) {
            float top1 = (284517.0f * m1 - 94839.0f * m3) * sub2;
            float top2 = (838422.0f * m3 + 769860.0f * m2 + 731718.0f * m1) * l * sub2 - 769860.0f * (float)t * l;
            float bottom = (632260.0f * m3 - 126452.0f * m2) * sub2 + 126452.0f * (float)t;
            if (fabsf(bottom) < 1e-12f) continue;
            float slope = top1 / bottom;
            float intercept = top2 / bottom;
            float denom = sin_h - slope * cos_h;
            if (fabsf(denom) < 1e-12f) continue;
            float len = intercept / denom;
            if (len >= 0.0f && len < min_len) min_len = len;
        }
    }
    return min_len;
}

static void
lin_rgb_to_hsluv(const float rgb[3], float out[3]) {
    float x = HSLUV_MINV[0][0] * rgb[0] + HSLUV_MINV[0][1] * rgb[1] + HSLUV_MINV[0][2] * rgb[2];
    float y = HSLUV_MINV[1][0] * rgb[0] + HSLUV_MINV[1][1] * rgb[1] + HSLUV_MINV[1][2] * rgb[2];
    float z = HSLUV_MINV[2][0] * rgb[0] + HSLUV_MINV[2][1] * rgb[1] + HSLUV_MINV[2][2] * rgb[2];
    float l = (y <= HSLUV_EPSILON) ? (y * HSLUV_KAPPA) : (116.0f * cbrtf(y) - 16.0f);
    float denom = x + 15.0f * y + 3.0f * z;
    float u = 0.0f, v = 0.0f;
    if (l > 1e-6f && denom > 1e-12f) {
        u = 13.0f * l * ((4.0f * x / denom) - HSLUV_REF_U);
        v = 13.0f * l * ((9.0f * y / denom) - HSLUV_REF_V);
    }
    float c = sqrtf(u * u + v * v);
    float h = 0.0f;
    if (c >= 1e-6f) {
        h = atan2f(v, u) * (180.0f / 3.14159265358979323846f);
        if (h < 0.0f) h += 360.0f;
    }
    float s = 0.0f;
    if (l < 99.9999f && l > 1e-5f) {
        float max_c = hsluv_max_chroma_for_lh(l, h);
        if (max_c > 1e-6f) s = (c / max_c) * 100.0f;
    }
    out[0] = h;
    out[1] = s;
    out[2] = l;
}

static void
hsluv_to_lin_rgb(const float hsluv[3], float out[3]) {
    float h = hsluv[0], s = hsluv[1], l = hsluv[2];
    float c = 0.0f;
    if (l > 99.9999f) {
        l = 100.0f;
    } else if (l < 1e-5f) {
        l = 0.0f;
    } else {
        float max_c = hsluv_max_chroma_for_lh(l, h);
        c = max_c * (s / 100.0f);
    }
    float hrad = h * (3.14159265358979323846f / 180.0f);
    float u = cosf(hrad) * c;
    float v = sinf(hrad) * c;
    float y = (l <= 8.0f) ? (l / HSLUV_KAPPA) : powf((l + 16.0f) / 116.0f, 3.0f);
    float x = 0.0f, z = 0.0f;
    if (l > 1e-6f) {
        float var_u = u / (13.0f * l) + HSLUV_REF_U;
        float var_v = v / (13.0f * l) + HSLUV_REF_V;
        if (var_v > 1e-12f) {
            x = y * 9.0f * var_u / (4.0f * var_v);
            z = y * (12.0f - 3.0f * var_u - 20.0f * var_v) / (4.0f * var_v);
        }
    }
    for (int i = 0; i < 3; i++) {
        float val = HSLUV_M[i][0] * x + HSLUV_M[i][1] * y + HSLUV_M[i][2] * z;
        if (val < 0.0f) val = 0.0f;
        if (val > 1.0f) val = 1.0f;
        out[i] = val;
    }
}
// }}}

void
cpu_override_fg_color(float fg_lin[3], const float bg_lin[3], int algo, float threshold) {
    if (algo <= 0 || threshold <= 0.0f) return;
    float under_lum = luminance_lin(bg_lin);
    float over_lum = luminance_lin(fg_lin);
    if (algo == 1) {
        if (fabsf(under_lum - over_lum) < threshold) {
            float v = under_lum < 0.5f ? 1.0f : 0.0f;
            fg_lin[0] = fg_lin[1] = fg_lin[2] = v;
        }
        return;
    }
    // algo == 2: WCAG contrast ratio via HSLuv lightness shift
    float diff = fabsf(bg_lin[0] - fg_lin[0]) + fabsf(bg_lin[1] - fg_lin[1]) + fabsf(bg_lin[2] - fg_lin[2]);
    if (diff < 0.001f) return;
    float ratio = cpu_contrast_ratio_lin(bg_lin, fg_lin);
    if (ratio >= threshold) return;

    float hsl[3];
    lin_rgb_to_hsluv(fg_lin, hsl);
    float target_a = (under_lum + 0.05f) * threshold - 0.05f;
    float target_b = (under_lum + 0.05f) / threshold - 0.05f;
    if (target_a < 0.0f) target_a = 0.0f;
    if (target_a > 1.0f) target_a = 1.0f;
    if (target_b < 0.0f) target_b = 0.0f;
    if (target_b > 1.0f) target_b = 1.0f;
    float hsl_a[3] = {hsl[0], hsl[1], target_a * 100.0f};
    float hsl_b[3] = {hsl[0], hsl[1], target_b * 100.0f};
    float res_a[3], res_b[3];
    hsluv_to_lin_rgb(hsl_a, res_a);
    hsluv_to_lin_rgb(hsl_b, res_b);
    float ra = cpu_contrast_ratio_lin(bg_lin, res_a);
    float rb = cpu_contrast_ratio_lin(bg_lin, res_b);
    const float *best = (rb >= ra) ? res_b : res_a;
    fg_lin[0] = best[0];
    fg_lin[1] = best[1];
    fg_lin[2] = best[2];
}

void
cpu_build_text_ramp(
    uint32_t ramp[256],
    uint32_t fg_rgb24,
    uint32_t bg_rgb24,
    float effective_text_alpha,
    bool linear_mode,
    bool old_gamma,
    float text_gamma_adjustment,
    float text_contrast) {
    uint8_t fr = (uint8_t)((fg_rgb24 >> 16) & 0xffu);
    uint8_t fg = (uint8_t)((fg_rgb24 >> 8) & 0xffu);
    uint8_t fb = (uint8_t)(fg_rgb24 & 0xffu);
    uint8_t br = (uint8_t)((bg_rgb24 >> 16) & 0xffu);
    uint8_t bg = (uint8_t)((bg_rgb24 >> 8) & 0xffu);
    uint8_t bb = (uint8_t)(bg_rgb24 & 0xffu);

    uint32_t bg_px = cpu_pack_argb(255, br, bg, bb);
    ramp[0] = bg_px;

    if (!linear_mode) {
        // Fast pure sRGB blending mode
        if (effective_text_alpha >= 0.999f) {
            for (int a = 1; a < 256; a++) {
                uint32_t inv = (uint32_t)(255 - a);
                uint8_t r = (uint8_t)cpu_div255_u16((uint32_t)fr * (uint32_t)a + (uint32_t)br * inv);
                uint8_t g = (uint8_t)cpu_div255_u16((uint32_t)fg * (uint32_t)a + (uint32_t)bg * inv);
                uint8_t b = (uint8_t)cpu_div255_u16((uint32_t)fb * (uint32_t)a + (uint32_t)bb * inv);
                ramp[a] = cpu_pack_argb(255, r, g, b);
            }
        } else {
            for (int a = 1; a < 256; a++) {
                uint32_t ea = (uint32_t)((float)a * effective_text_alpha + 0.5f);
                if (ea > 255u) ea = 255u;
                uint32_t inv = 255u - ea;
                uint8_t r = (uint8_t)cpu_div255_u16((uint32_t)fr * ea + (uint32_t)br * inv);
                uint8_t g = (uint8_t)cpu_div255_u16((uint32_t)fg * ea + (uint32_t)bg * inv);
                uint8_t b = (uint8_t)cpu_div255_u16((uint32_t)fb * ea + (uint32_t)bb * inv);
                ramp[a] = cpu_pack_argb(255, r, g, b);
            }
        }
        return;
    }

    // Linear-light mode (default, matching GPU Kitty)
    const uint32_t fl_r = cpu_srgb8_to_lin12[fr], fl_g = cpu_srgb8_to_lin12[fg], fl_b = cpu_srgb8_to_lin12[fb];
    const uint32_t bl_r = cpu_srgb8_to_lin12[br], bl_g = cpu_srgb8_to_lin12[bg], bl_b = cpu_srgb8_to_lin12[bb];
    const bool identity_contrast = !old_gamma && fabsf(text_gamma_adjustment - 1.0f) < 1e-4f && fabsf(text_contrast) < 1e-4f;

    if (identity_contrast && effective_text_alpha >= 0.999f) {
        for (int a = 1; a < 255; a++) {
            uint32_t inv = (uint32_t)(255 - a);
            uint32_t r_lin = cpu_div255_u20(fl_r * (uint32_t)a + bl_r * inv);
            uint32_t g_lin = cpu_div255_u20(fl_g * (uint32_t)a + bl_g * inv);
            uint32_t b_lin = cpu_div255_u20(fl_b * (uint32_t)a + bl_b * inv);
            ramp[a] = cpu_pack_argb(255, cpu_lin12_to_srgb8[r_lin], cpu_lin12_to_srgb8[g_lin], cpu_lin12_to_srgb8[b_lin]);
        }
        ramp[255] = cpu_pack_argb(255, fr, fg, fb);
        return;
    }

    float fg_lf[3] = {cpu_srgb8_to_linf[fr], cpu_srgb8_to_linf[fg], cpu_srgb8_to_linf[fb]};
    float bg_lf[3] = {cpu_srgb8_to_linf[br], cpu_srgb8_to_linf[bg], cpu_srgb8_to_linf[bb]};
    float over_lum = luminance_lin(fg_lf);
    float under_lum = luminance_lin(bg_lf);
    float gamma_mix = (1.0f - over_lum + under_lum) * 0.5f;
    float contrast_mul = 1.0f + text_contrast * 0.01f;

    for (int a = 1; a < 256; a++) {
        float af = (float)a / 255.0f;
        if (old_gamma) {
            float denom = over_lum - under_lum;
            if (fabsf(denom) > 1e-5f) {
                float s_over = linear_to_srgb_f(over_lum);
                float s_under = linear_to_srgb_f(under_lum);
                float s_mix = s_over * af + s_under * (1.0f - af);
                af = (srgb_to_linear_f(s_mix) - under_lum) / denom;
            }
        } else if (!identity_contrast) {
            float g_a = powf(af, text_gamma_adjustment);
            af = (af + (g_a - af) * gamma_mix) * contrast_mul;
        }
        if (af < 0.0f) af = 0.0f;
        if (af > 1.0f) af = 1.0f;
        af *= effective_text_alpha;
        uint32_t ea = (uint32_t)(af * 255.0f + 0.5f);
        if (ea > 255u) ea = 255u;
        uint32_t inv = 255u - ea;
        uint32_t r_lin = cpu_div255_u20(fl_r * ea + bl_r * inv);
        uint32_t g_lin = cpu_div255_u20(fl_g * ea + bl_g * inv);
        uint32_t b_lin = cpu_div255_u20(fl_b * ea + bl_b * inv);
        ramp[a] = cpu_pack_argb(255, cpu_lin12_to_srgb8[r_lin], cpu_lin12_to_srgb8[g_lin], cpu_lin12_to_srgb8[b_lin]);
    }
}
