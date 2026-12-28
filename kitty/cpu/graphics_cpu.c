/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "cpu_renderer.h"
#include "color_lut.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <xxhash.h>

#define INITIAL_TEX_CAP 64

static struct {
    CpuTexture **slots; // 1-indexed via id (slot 0 unused so id=0 means invalid)
    size_t capacity;
    uint64_t next_gen;
} tex_store;

static gpu_texture_t
alloc_texture_id(void) {
    if (!tex_store.slots) {
        tex_store.capacity = INITIAL_TEX_CAP;
        tex_store.slots = calloc(tex_store.capacity, sizeof(CpuTexture *));
        if (!tex_store.slots) fatal("Out of memory allocating CPU texture table");
    }
    for (size_t i = 1; i < tex_store.capacity; i++) {
        if (!tex_store.slots[i]) return (gpu_texture_t)i;
    }
    size_t old_cap = tex_store.capacity;
    size_t new_cap = old_cap * 2;
    CpuTexture **n = realloc(tex_store.slots, new_cap * sizeof(CpuTexture *));
    if (!n) fatal("Out of memory growing CPU texture table");
    memset(n + old_cap, 0, (new_cap - old_cap) * sizeof(CpuTexture *));
    tex_store.slots = n;
    tex_store.capacity = new_cap;
    return (gpu_texture_t)old_cap;
}

static void
clear_scaled_cache(CpuTexture *t) {
    free(t->scaled_cache.pixels);
    memset(&t->scaled_cache, 0, sizeof(t->scaled_cache));
}

static void
free_texture_contents(CpuTexture *t) {
    free(t->pixels);
    free(t->premul);
    free(t->indexed_data);
    clear_scaled_cache(t);
    t->pixels = NULL;
    t->premul = NULL;
    t->indexed_data = NULL;
    t->fmt = CPU_TEX_NONE;
    t->width = 0;
    t->height = 0;
}

CpuTexture *
cpu_texture_find(gpu_texture_t tex_id) {
    if (!tex_id || tex_id >= tex_store.capacity || !tex_store.slots) return NULL;
    return tex_store.slots[tex_id];
}

void
cpu_free_texture(gpu_texture_t *tex_id) {
    if (!tex_id || !*tex_id) return;
    gpu_texture_t id = *tex_id;
    *tex_id = GPU_NULL_HANDLE;
    if (id < tex_store.capacity && tex_store.slots && tex_store.slots[id]) {
        free_texture_contents(tex_store.slots[id]);
        free(tex_store.slots[id]);
        tex_store.slots[id] = NULL;
    }
}

static CpuTexture *
ensure_texture(gpu_texture_t *tex_id) {
    if (!*tex_id) *tex_id = alloc_texture_id();
    gpu_texture_t id = *tex_id;
    if (id >= tex_store.capacity) {
        size_t new_cap = tex_store.capacity ? tex_store.capacity : INITIAL_TEX_CAP;
        while (new_cap <= id) new_cap *= 2;
        CpuTexture **n = realloc(tex_store.slots, new_cap * sizeof(CpuTexture *));
        if (!n) fatal("Out of memory growing CPU texture table");
        memset(n + tex_store.capacity, 0, (new_cap - tex_store.capacity) * sizeof(CpuTexture *));
        tex_store.slots = n;
        tex_store.capacity = new_cap;
    }
    if (!tex_store.slots[id]) {
        tex_store.slots[id] = calloc(1, sizeof(CpuTexture));
        if (!tex_store.slots[id]) fatal("Out of memory allocating CpuTexture");
        tex_store.slots[id]->id = id;
    }
    return tex_store.slots[id];
}

void
cpu_send_image_to_gpu(
    gpu_texture_t *tex_id,
    const void *data,
    int32_t width,
    int32_t height,
    bool is_opaque,
    bool is_4byte_aligned,
    bool linear,
    RepeatStrategy repeat) {
    if (!tex_id || !data || width <= 0 || height <= 0) return;
    CpuTexture *t = ensure_texture(tex_id);
    free_texture_contents(t);

    t->width = width;
    t->height = height;
    t->linear_filter = linear;
    t->repeat = repeat;
    t->generation = ++tex_store.next_gen;

    const size_t npixels = (size_t)width * (size_t)height;
    t->pixels = malloc(npixels * sizeof(uint32_t));
    if (!t->pixels) fatal("Out of memory allocating CPU texture pixels");

    const uint8_t *src_bytes = (const uint8_t *)data;
    if (is_opaque) {
        // 3 bytes per pixel RGB (GL_RGB)
        const size_t raw_stride = (size_t)width * 3u;
        const size_t src_stride = is_4byte_aligned ? ((raw_stride + 3u) & ~3u) : raw_stride;
        for (int32_t y = 0; y < height; y++) {
            const uint8_t *srow = src_bytes + (size_t)y * src_stride;
            uint32_t *drow = t->pixels + (size_t)y * (size_t)width;
            for (int32_t x = 0; x < width; x++) {
                drow[x] = cpu_pack_argb(255, srow[x * 3], srow[x * 3 + 1], srow[x * 3 + 2]);
            }
        }
        t->fmt = CPU_TEX_RGB_OPAQUE;
        t->is_opaque = true;
    } else {
        // 4 bytes per pixel straight RGBA (GL_RGBA)
        const size_t src_stride = (size_t)width * 4u;
        bool all_opaque = true;
        t->premul = malloc(npixels * sizeof(uint32_t));
        if (!t->premul) fatal("Out of memory allocating CPU texture premul");
        for (int32_t y = 0; y < height; y++) {
            const uint8_t *srow = src_bytes + (size_t)y * src_stride;
            uint32_t *drow = t->pixels + (size_t)y * (size_t)width;
            uint32_t *prow = t->premul + (size_t)y * (size_t)width;
            for (int32_t x = 0; x < width; x++) {
                uint8_t r = srow[x * 4 + 0];
                uint8_t g = srow[x * 4 + 1];
                uint8_t b = srow[x * 4 + 2];
                uint8_t a = srow[x * 4 + 3];
                drow[x] = cpu_pack_argb(a, r, g, b);
                if (a != 255) all_opaque = false;
                prow[x] = cpu_premul_srgb_argb(a, r, g, b);
            }
        }
        t->is_opaque = all_opaque;
        t->fmt = all_opaque ? CPU_TEX_RGB_OPAQUE : CPU_TEX_RGBA;
        if (all_opaque) {
            free(t->premul);
            t->premul = NULL;
        }
    }
}

void
cpu_send_indexed_image_to_gpu(
    gpu_texture_t *tex_id,
    const void *data,
    int32_t width,
    int32_t height,
    unsigned bytes_per_pixel,
    bool is_4byte_aligned) {
    if (!tex_id || !data || width <= 0 || height <= 0 || (bytes_per_pixel != 1u && bytes_per_pixel != 2u)) return;
    CpuTexture *t = ensure_texture(tex_id);
    free_texture_contents(t);

    t->width = width;
    t->height = height;
    t->is_opaque = (bytes_per_pixel == 1u);
    t->linear_filter = true;
    t->repeat = REPEAT_CLAMP;
    t->fmt = (bytes_per_pixel == 2u) ? CPU_TEX_INDEXED_2 : CPU_TEX_INDEXED_1;
    t->generation = ++tex_store.next_gen;

    const size_t raw_stride = (size_t)width * bytes_per_pixel;
    const size_t src_stride = is_4byte_aligned ? ((raw_stride + 3u) & ~3u) : raw_stride;
    t->indexed_data = malloc(raw_stride * (size_t)height);
    if (!t->indexed_data) fatal("Out of memory allocating CPU indexed texture");

    const uint8_t *src = (const uint8_t *)data;
    for (int32_t y = 0; y < height; y++) {
        memcpy(t->indexed_data + (size_t)y * raw_stride, src + (size_t)y * src_stride, raw_stride);
    }
}

static inline uint32_t
resolve_indexed_palette_color(uint8_t idx, const uint32_t *color_table) {
    if (!color_table) return 0u;
    const uint32_t first_special = 256u - NUM_INDEXED_IMAGE_SPECIAL_COLORS;
    const uint32_t special_offset = 256u + MARK_MASK + MARK_MASK + 2u;
    const uint32_t slot = (idx < first_special) ? (uint32_t)idx : ((uint32_t)idx + (special_offset - first_special));
    return color_table[slot] & 0x00ffffffu;
}

static inline uint32_t
sample_tex_px(const CpuTexture *t, int x, int y, const uint32_t *color_table) {
    if (x < 0) x = 0;
    else if (x >= t->width) x = t->width - 1;
    if (y < 0) y = 0;
    else if (y >= t->height) y = t->height - 1;

    const size_t idx = (size_t)y * (size_t)t->width + (size_t)x;
    if (t->fmt == CPU_TEX_RGB_OPAQUE || t->fmt == CPU_TEX_RGBA) {
        return t->pixels[idx];
    }
    if (t->fmt == CPU_TEX_INDEXED_1) {
        uint32_t rgb = resolve_indexed_palette_color(t->indexed_data[idx], color_table);
        return 0xff000000u | rgb;
    }
    if (t->fmt == CPU_TEX_INDEXED_2) {
        uint8_t p = t->indexed_data[idx * 2u];
        uint8_t a = t->indexed_data[idx * 2u + 1u];
        uint32_t rgb = resolve_indexed_palette_color(p, color_table);
        return ((uint32_t)a << 24) | rgb;
    }
    return 0u;
}

// Bilinearly sample straight ARGB texture (premultiplied interpolation matching GPU sRGB linear filtering)
static inline uint32_t
sample_bilinear_straight(
    const CpuTexture *t,
    float fx,
    float fy,
    const uint32_t *color_table,
    bool linear_mode) {
    int x0 = (int)floorf(fx);
    int y0 = (int)floorf(fy);
    float wx = fx - (float)x0;
    float wy = fy - (float)y0;
    int x1 = x0 + 1;
    int y1 = y0 + 1;

    uint32_t c00 = sample_tex_px(t, x0, y0, color_table);
    uint32_t c10 = sample_tex_px(t, x1, y0, color_table);
    uint32_t c01 = sample_tex_px(t, x0, y1, color_table);
    uint32_t c11 = sample_tex_px(t, x1, y1, color_table);

    if (c00 == c10 && c00 == c01 && c00 == c11) return c00;

    uint32_t w00 = (uint32_t)((1.0f - wx) * (1.0f - wy) * 256.0f + 0.5f);
    uint32_t w10 = (uint32_t)(wx * (1.0f - wy) * 256.0f + 0.5f);
    uint32_t w01 = (uint32_t)((1.0f - wx) * wy * 256.0f + 0.5f);
    uint32_t w11 = 256u - w00 - w10 - w01;

    uint32_t a00 = c00 >> 24, a10 = c10 >> 24, a01 = c01 >> 24, a11 = c11 >> 24;
    uint32_t a = (a00 * w00 + a10 * w10 + a01 * w01 + a11 * w11 + 128u) >> 8;
    if (a == 0u) return 0u;

    uint32_t aw00 = a00 * w00, aw10 = a10 * w10, aw01 = a01 * w01, aw11 = a11 * w11;
    uint32_t asum = aw00 + aw10 + aw01 + aw11;
    if (asum == 0u) return 0u;

    if (linear_mode) {
        uint64_t r = (uint64_t)cpu_srgb8_to_lin12[(c00 >> 16) & 0xffu] * aw00 +
                     (uint64_t)cpu_srgb8_to_lin12[(c10 >> 16) & 0xffu] * aw10 +
                     (uint64_t)cpu_srgb8_to_lin12[(c01 >> 16) & 0xffu] * aw01 +
                     (uint64_t)cpu_srgb8_to_lin12[(c11 >> 16) & 0xffu] * aw11;
        uint64_t g = (uint64_t)cpu_srgb8_to_lin12[(c00 >> 8) & 0xffu] * aw00 +
                     (uint64_t)cpu_srgb8_to_lin12[(c10 >> 8) & 0xffu] * aw10 +
                     (uint64_t)cpu_srgb8_to_lin12[(c01 >> 8) & 0xffu] * aw01 +
                     (uint64_t)cpu_srgb8_to_lin12[(c11 >> 8) & 0xffu] * aw11;
        uint64_t b = (uint64_t)cpu_srgb8_to_lin12[c00 & 0xffu] * aw00 +
                     (uint64_t)cpu_srgb8_to_lin12[c10 & 0xffu] * aw10 +
                     (uint64_t)cpu_srgb8_to_lin12[c01 & 0xffu] * aw01 +
                     (uint64_t)cpu_srgb8_to_lin12[c11 & 0xffu] * aw11;
        uint32_t rl = (uint32_t)((r + (asum >> 1)) / asum);
        uint32_t gl = (uint32_t)((g + (asum >> 1)) / asum);
        uint32_t bl = (uint32_t)((b + (asum >> 1)) / asum);
        if (rl > 4095u) rl = 4095u;
        if (gl > 4095u) gl = 4095u;
        if (bl > 4095u) bl = 4095u;
        return cpu_pack_argb((uint8_t)a, cpu_lin12_to_srgb8[rl], cpu_lin12_to_srgb8[gl], cpu_lin12_to_srgb8[bl]);
    }

    uint32_t r = (((c00 >> 16) & 0xffu) * aw00 + ((c10 >> 16) & 0xffu) * aw10 +
                  ((c01 >> 16) & 0xffu) * aw01 + ((c11 >> 16) & 0xffu) * aw11 + (asum >> 1)) / asum;
    uint32_t g = (((c00 >> 8) & 0xffu) * aw00 + ((c10 >> 8) & 0xffu) * aw10 +
                  ((c01 >> 8) & 0xffu) * aw01 + ((c11 >> 8) & 0xffu) * aw11 + (asum >> 1)) / asum;
    uint32_t b = ((c00 & 0xffu) * aw00 + (c10 & 0xffu) * aw10 +
                  (c01 & 0xffu) * aw01 + (c11 & 0xffu) * aw11 + (asum >> 1)) / asum;
    return cpu_pack_argb((uint8_t)a, (uint8_t)r, (uint8_t)g, (uint8_t)b);
}

static inline void
composite_straight_px(uint32_t *dst, uint32_t straight_argb, uint32_t extra_alpha_u8, bool linear_mode) {
    uint32_t a = straight_argb >> 24;
    if (a == 0u) return;
    if (extra_alpha_u8 < 255u) {
        a = cpu_div255_u16(a * extra_alpha_u8);
        if (a == 0u) return;
    }
    if (a == 255u) {
        *dst = 0xff000000u | (straight_argb & 0x00ffffffu);
        return;
    }
    uint8_t r = (uint8_t)((straight_argb >> 16) & 0xffu);
    uint8_t g = (uint8_t)((straight_argb >> 8) & 0xffu);
    uint8_t b = (uint8_t)(straight_argb & 0xffu);
    if (linear_mode) {
        *dst = cpu_blend_straight_over_linear(r, g, b, (uint8_t)a, *dst);
    } else {
        *dst = cpu_blend_straight_over_srgb(r, g, b, (uint8_t)a, *dst);
    }
}

static void
draw_single_image(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    CpuTexture *t,
    const ImageRenderData *rd,
    const uint32_t *color_table,
    float extra_alpha,
    const CpuRect *clip_rect,
    bool linear_mode,
    bool bilinear) {
    if (!t || t->width <= 0 || t->height <= 0 || vp_w <= 0 || vp_h <= 0 || extra_alpha <= 0.002f) return;

    // Convert NDC dest_rect (x in [-1..1], y in [-1..1] increasing downwards) to pixel coordinates in full framebuffer
    const float fx1 = (float)vp_left + (rd->dest_rect.left + 1.0f) * 0.5f * (float)vp_w;
    const float fx2 = (float)vp_left + (rd->dest_rect.right + 1.0f) * 0.5f * (float)vp_w;
    const float fy1 = (float)vp_top + (rd->dest_rect.top + 1.0f) * 0.5f * (float)vp_h;
    const float fy2 = (float)vp_top + (rd->dest_rect.bottom + 1.0f) * 0.5f * (float)vp_h;

    const int dst_x1 = (int)floorf(fx1 + 0.5f);
    const int dst_x2 = (int)floorf(fx2 + 0.5f);
    const int dst_y1 = (int)floorf(fy1 + 0.5f);
    const int dst_y2 = (int)floorf(fy2 + 0.5f);
    const int dst_w = dst_x2 - dst_x1;
    const int dst_h = dst_y2 - dst_y1;
    if (dst_w <= 0 || dst_h <= 0) return;

    // Compute active clipped draw region (viewport ∩ framebuffer ∩ damage clip_rect)
    CpuRect bounds = {vp_left, vp_top, vp_left + vp_w, vp_top + vp_h};
    CpuRect fb_bounds = {0, 0, (int)fb_w, (int)fb_h};
    bounds = cpu_rect_intersect(bounds, fb_bounds);
    if (clip_rect) bounds = cpu_rect_intersect(bounds, *clip_rect);
    CpuRect draw = cpu_rect_intersect((CpuRect){dst_x1, dst_y1, dst_x2, dst_y2}, bounds);
    if (cpu_rect_is_empty(draw)) return;

    const uint32_t ea_u8 = extra_alpha >= 0.998f ? 255u : (uint32_t)(extra_alpha * 255.0f + 0.5f);

    const float su0 = rd->src_rect.left * (float)t->width;
    const float su1 = rd->src_rect.right * (float)t->width;
    const float sv0 = rd->src_rect.top * (float)t->height;
    const float sv1 = rd->src_rect.bottom * (float)t->height;
    const float src_w = su1 - su0;
    const float src_h = sv1 - sv0;

    // Fast path 1: 1:1 unscaled blit (no resampling needed!)
    const bool is_unscaled_1to1 =
        (fabsf(src_w - (float)dst_w) < 0.01f && fabsf(src_h - (float)dst_h) < 0.01f &&
         fabsf(su0 - roundf(su0)) < 0.01f && fabsf(sv0 - roundf(sv0)) < 0.01f);

    if (is_unscaled_1to1) {
        const int src_ox = (int)roundf(su0);
        const int src_oy = (int)roundf(sv0);
        const int run_w = draw.x2 - draw.x1;

        if (t->fmt == CPU_TEX_RGB_OPAQUE && ea_u8 == 255u) {
            // Ultra-fast opaque 1:1 memcpy!
            for (int dy = draw.y1; dy < draw.y2; dy++) {
                int sy = src_oy + (dy - dst_y1);
                if (sy < 0) sy = 0;
                else if (sy >= t->height) sy = t->height - 1;
                int sx = src_ox + (draw.x1 - dst_x1);
                uint32_t *drow = fb + (size_t)dy * fb_stride + draw.x1;
                if (sx >= 0 && sx + run_w <= t->width) {
                    memcpy(drow, t->pixels + (size_t)sy * (size_t)t->width + sx, (size_t)run_w * sizeof(uint32_t));
                } else {
                    for (int i = 0; i < run_w; i++) {
                        drow[i] = sample_tex_px(t, sx + i, sy, color_table);
                    }
                }
            }
            return;
        }

        if (t->fmt == CPU_TEX_RGBA && !linear_mode && ea_u8 == 255u && t->premul) {
            for (int dy = draw.y1; dy < draw.y2; dy++) {
                int sy = src_oy + (dy - dst_y1);
                if (sy < 0) sy = 0;
                else if (sy >= t->height) sy = t->height - 1;
                int sx = src_ox + (draw.x1 - dst_x1);
                uint32_t *drow = fb + (size_t)dy * fb_stride + draw.x1;
                const uint32_t *prow = t->premul + (size_t)sy * (size_t)t->width;
                for (int i = 0; i < run_w; i++) {
                    int csx = sx + i;
                    if (csx < 0) csx = 0;
                    else if (csx >= t->width) csx = t->width - 1;
                    drow[i] = cpu_blend_over_premul_srgb(prow[csx], drow[i]);
                }
            }
            return;
        }

        for (int dy = draw.y1; dy < draw.y2; dy++) {
            int sy = src_oy + (dy - dst_y1);
            int sx = src_ox + (draw.x1 - dst_x1);
            uint32_t *drow = fb + (size_t)dy * fb_stride + draw.x1;
            for (int i = 0; i < run_w; i++) {
                uint32_t px = sample_tex_px(t, sx + i, sy, color_table);
                composite_straight_px(&drow[i], px, ea_u8, linear_mode);
            }
        }
        return;
    }

    // Scaled path: check 1-slot scaled cache for static images (capped at 16 MiB)
    const bool use_bilinear = bilinear && t->linear_filter && (rd->sampling_mode != SAMPLING_NEAREST);
    const bool clamp_sample = (rd->sampling_mode != SAMPLING_LINEAR);
    const ImageRect srect = clamp_sample ? rd->sample_rect : (ImageRect){.left = 0.f, .top = 0.f, .right = 1.f, .bottom = 1.f};
    const float clamp_fx0 = srect.left * (float)t->width - 0.5f;
    const float clamp_fx1 = srect.right * (float)t->width - 0.5f;
    const float clamp_fy0 = srect.top * (float)t->height - 0.5f;
    const float clamp_fy1 = srect.bottom * (float)t->height - 0.5f;
    const int clamp_ix0 = clamp_sample ? (int)floorf(srect.left * (float)t->width) : 0;
    const int clamp_ix1 = clamp_sample ? (int)floorf(srect.right * (float)t->width) : (t->width - 1);
    const int clamp_iy0 = clamp_sample ? (int)floorf(srect.top * (float)t->height) : 0;
    const int clamp_iy1 = clamp_sample ? (int)floorf(srect.bottom * (float)t->height) : (t->height - 1);

    uint64_t pal_hash = 0;
    if ((t->fmt == CPU_TEX_INDEXED_1 || t->fmt == CPU_TEX_INDEXED_2) && color_table) {
        pal_hash = XXH3_64bits(color_table, (256u + MARK_MASK + MARK_MASK + 2u + NUM_INDEXED_IMAGE_SPECIAL_COLORS) * sizeof(uint32_t));
    }

    const bool can_cache = ((uint64_t)dst_w * (uint64_t)dst_h <= (4096ull * 1024ull));
    if (can_cache) {
        bool hit = t->scaled_cache.pixels != NULL &&
                   t->scaled_cache.dst_w == dst_w &&
                   t->scaled_cache.dst_h == dst_h &&
                   fabsf(t->scaled_cache.src_l - rd->src_rect.left) < 1e-6f &&
                   fabsf(t->scaled_cache.src_t - rd->src_rect.top) < 1e-6f &&
                   fabsf(t->scaled_cache.src_r - rd->src_rect.right) < 1e-6f &&
                   fabsf(t->scaled_cache.src_b - rd->src_rect.bottom) < 1e-6f &&
                   t->scaled_cache.sampling_mode == rd->sampling_mode &&
                   (!clamp_sample || (
                       fabsf(t->scaled_cache.smp_l - srect.left) < 1e-6f &&
                       fabsf(t->scaled_cache.smp_t - srect.top) < 1e-6f &&
                       fabsf(t->scaled_cache.smp_r - srect.right) < 1e-6f &&
                       fabsf(t->scaled_cache.smp_b - srect.bottom) < 1e-6f)) &&
                   t->scaled_cache.linear_mode == linear_mode &&
                   t->scaled_cache.bilinear == use_bilinear &&
                   t->scaled_cache.palette_hash == pal_hash;
        if (!hit) {
            clear_scaled_cache(t);
            uint32_t *cached = malloc((size_t)dst_w * (size_t)dst_h * sizeof(uint32_t));
            if (cached) {
                const float inv_w = src_w / (float)dst_w;
                const float inv_h = src_h / (float)dst_h;
                if (use_bilinear) {
                    for (int y = 0; y < dst_h; y++) {
                        float fy = sv0 + ((float)y + 0.5f) * inv_h - 0.5f;
                        if (clamp_sample) fy = MIN(clamp_fy1, MAX(clamp_fy0, fy));
                        uint32_t *crow = cached + (size_t)y * (size_t)dst_w;
                        for (int x = 0; x < dst_w; x++) {
                            float fx = su0 + ((float)x + 0.5f) * inv_w - 0.5f;
                            if (clamp_sample) fx = MIN(clamp_fx1, MAX(clamp_fx0, fx));
                            crow[x] = sample_bilinear_straight(t, fx, fy, color_table, linear_mode);
                        }
                    }
                } else {
                    // 16.16 fixed-point DDA nearest-neighbor
                    const int64_t step_x = (int64_t)(inv_w * 65536.0f);
                    const int64_t start_x = (int64_t)((su0 + 0.5f * inv_w) * 65536.0f);
                    for (int y = 0; y < dst_h; y++) {
                        int sy = (int)floorf(sv0 + ((float)y + 0.5f) * inv_h);
                        if (clamp_sample) sy = MIN(clamp_iy1, MAX(clamp_iy0, sy));
                        int64_t fx_fp = start_x;
                        uint32_t *crow = cached + (size_t)y * (size_t)dst_w;
                        for (int x = 0; x < dst_w; x++, fx_fp += step_x) {
                            int sx = (int)(fx_fp >> 16);
                            if (clamp_sample) sx = MIN(clamp_ix1, MAX(clamp_ix0, sx));
                            crow[x] = sample_tex_px(t, sx, sy, color_table);
                        }
                    }
                }
                t->scaled_cache.pixels = cached;
                t->scaled_cache.dst_w = dst_w;
                t->scaled_cache.dst_h = dst_h;
                t->scaled_cache.src_l = rd->src_rect.left;
                t->scaled_cache.src_t = rd->src_rect.top;
                t->scaled_cache.src_r = rd->src_rect.right;
                t->scaled_cache.src_b = rd->src_rect.bottom;
                t->scaled_cache.smp_l = srect.left;
                t->scaled_cache.smp_t = srect.top;
                t->scaled_cache.smp_r = srect.right;
                t->scaled_cache.smp_b = srect.bottom;
                t->scaled_cache.sampling_mode = rd->sampling_mode;
                t->scaled_cache.linear_mode = linear_mode;
                t->scaled_cache.bilinear = use_bilinear;
                t->scaled_cache.palette_hash = pal_hash;
                hit = true;
            }
        }
        if (hit) {
            const int run_w = draw.x2 - draw.x1;
            const int ox = draw.x1 - dst_x1;
            if (t->is_opaque && ea_u8 == 255u) {
                for (int dy = draw.y1; dy < draw.y2; dy++) {
                    memcpy(
                        fb + (size_t)dy * fb_stride + draw.x1,
                        t->scaled_cache.pixels + (size_t)(dy - dst_y1) * (size_t)dst_w + ox,
                        (size_t)run_w * sizeof(uint32_t));
                }
            } else {
                for (int dy = draw.y1; dy < draw.y2; dy++) {
                    uint32_t *drow = fb + (size_t)dy * fb_stride + draw.x1;
                    const uint32_t *srow = t->scaled_cache.pixels + (size_t)(dy - dst_y1) * (size_t)dst_w + ox;
                    for (int i = 0; i < run_w; i++) {
                        composite_straight_px(&drow[i], srow[i], ea_u8, linear_mode);
                    }
                }
            }
            return;
        }
    }

    // Uncached direct clipped resampling (for very large zoomed images)
    const float inv_w = src_w / (float)dst_w;
    const float inv_h = src_h / (float)dst_h;
    for (int dy = draw.y1; dy < draw.y2; dy++) {
        uint32_t *drow = fb + (size_t)dy * fb_stride;
        float fy = sv0 + ((float)(dy - dst_y1) + 0.5f) * inv_h - 0.5f;
        int sy_nn = (int)floorf(fy + 0.5f);
        if (clamp_sample) {
            fy = MIN(clamp_fy1, MAX(clamp_fy0, fy));
            sy_nn = MIN(clamp_iy1, MAX(clamp_iy0, sy_nn));
        }
        for (int dx = draw.x1; dx < draw.x2; dx++) {
            uint32_t px;
            if (use_bilinear) {
                float fx = su0 + ((float)(dx - dst_x1) + 0.5f) * inv_w - 0.5f;
                if (clamp_sample) fx = MIN(clamp_fx1, MAX(clamp_fx0, fx));
                px = sample_bilinear_straight(t, fx, fy, color_table, linear_mode);
            } else {
                int sx_nn = (int)floorf(su0 + ((float)(dx - dst_x1) + 0.5f) * inv_w);
                if (clamp_sample) sx_nn = MIN(clamp_ix1, MAX(clamp_ix0, sx_nn));
                px = sample_tex_px(t, sx_nn, sy_nn, color_table);
            }
            composite_straight_px(&drow[dx], px, ea_u8, linear_mode);
        }
    }
}

void
cpu_draw_graphics_range(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    const ImageRenderData *images, unsigned start, unsigned count,
    const uint32_t *color_table, float extra_alpha,
    const CpuRect *clip_rect, bool linear_mode, bool bilinear) {
    if (!images || count == 0) return;
    unsigned i = 0;
    while (i < count) {
        const ImageRenderData *group = images + start + i;
        CpuTexture *t = cpu_texture_find(group->texture_id);
        if (group->group_count == 0) {
            i++;
            continue;
        }
        for (unsigned k = 0; k < group->group_count && i < count; k++, i++) {
            const ImageRenderData *rd = images + start + i;
            if (t) {
                draw_single_image(fb, fb_w, fb_h, fb_stride, vp_left, vp_top, vp_w, vp_h, t, rd, color_table, extra_alpha, clip_rect, linear_mode, bilinear);
            }
        }
    }
}
