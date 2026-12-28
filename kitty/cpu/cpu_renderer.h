/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#pragma once

#include "../state.h"
#include "damage.h"

// Sprite store (replaces GL_TEXTURE_2D_ARRAY + sprite_decorations_map) {{{
typedef struct CpuSpriteEntry {
    uint8_t *alpha;             // cell_w * cell_h (always present if non-empty)
    uint32_t *color_straight;   // cell_w * cell_h 0xAARRGGBB (only for colored sprites, else NULL)
    uint8_t *underline_exclude; // cell_w bytes (1 if descender overlaps underline)
    sprite_index decoration_idx;
    uint16_t min_x, max_x, min_y, max_y; // tight ink bbox (max exclusive; empty if min_x >= max_x)
    bool is_colored;
    bool is_binary_mask;
    bool is_solid_rect;
    bool has_underline_exclude;
    bool populated;
} CpuSpriteEntry;

typedef struct CpuSpriteStore {
    CpuSpriteEntry *entries;
    size_t capacity;
    unsigned cell_width, cell_height;
    uint64_t generation;
} CpuSpriteStore;

const CpuSpriteEntry *cpu_sprite_get(FONTS_DATA_HANDLE fg, sprite_index idx);
sprite_index cpu_sprite_decoration_idx(FONTS_DATA_HANDLE fg, sprite_index idx);
uint64_t cpu_sprite_generation(FONTS_DATA_HANDLE fg);
// }}}

// Texture store (replaces OpenGL 2D textures for Kitty Graphics / bgimage / window_logo) {{{
typedef enum {
    CPU_TEX_NONE = 0,
    CPU_TEX_RGBA = 1,          // 4 bpp straight RGBA -> stored as premul BGRA + straight RGBA for linear
    CPU_TEX_RGB_OPAQUE = 2,    // 3 bpp RGB -> stored as opaque 0xFFRRGGBB (is_opaque = true)
    CPU_TEX_INDEXED_1 = 3,     // 1 bpp palette index
    CPU_TEX_INDEXED_2 = 4,     // 2 bpp palette index + straight alpha
} CpuTextureFormat;

typedef struct CpuTexture {
    gpu_texture_t id;
    CpuTextureFormat fmt;
    int32_t width, height;
    bool is_opaque;
    bool linear_filter;
    RepeatStrategy repeat;
    uint64_t generation;
    // Storage depending on format:
    uint32_t *pixels;      // for RGBA (straight 0xAARRGGBB) or RGB_OPAQUE (0xFFRRGGBB)
    uint32_t *premul;      // for RGBA: premultiplied sRGB 0xAARRGGBB (for fast sRGB path)
    uint8_t *indexed_data; // for INDEXED_1 (w*h) or INDEXED_2 (w*h*2)
    // Simple 1-slot scaled cache (avoids re-filtering static scaled images on partial redraws)
    struct {
        uint32_t *pixels;
        int32_t dst_w, dst_h;
        float src_l, src_t, src_r, src_b;
        float smp_l, smp_t, smp_r, smp_b;
        uint8_t sampling_mode;
        bool linear_mode;
        bool bilinear;
        uint64_t palette_hash;
    } scaled_cache;
} CpuTexture;

CpuTexture *cpu_texture_find(gpu_texture_t tex_id);
// }}}

// X11 MIT-SHM / XPutImage / XPresent Surface {{{
typedef struct CpuSurface CpuSurface;

CpuSurface *cpu_surface_get_or_create(OSWindow *w);
void cpu_surface_ensure_size(OSWindow *w, unsigned width, unsigned height);
void cpu_surface_destroy(OSWindow *w);
uint32_t *cpu_surface_pixels(CpuSurface *s, unsigned *width, unsigned *height, unsigned *stride_px, int *depth);
bool cpu_surface_dimensions(const CpuSurface *s, unsigned *width, unsigned *height, unsigned *stride_px, int *depth);
CpuDamage *cpu_surface_damage(CpuSurface *s);
uint32_t *cpu_surface_base_target(CpuSurface *s, unsigned *width, unsigned *height, unsigned *stride_px, int *depth, CpuDamage **damage_out);
const uint32_t *cpu_surface_backdrop_pixels(const CpuSurface *s, unsigned *width, unsigned *height, unsigned *stride_px);
const CpuDamage *cpu_surface_base_damage(const CpuSurface *s);
void cpu_surface_begin_frame_floats(
    CpuSurface *s, bool has_floats, uint64_t float_sig,
    const CpuRect *float_rects, unsigned float_count, bool floats_overlap,
    bool needs_blank, unsigned fb_w, unsigned fb_h, unsigned fb_stride);
void cpu_surface_mark_base_valid(CpuSurface *s);
void cpu_surface_begin_float_phase(CpuSurface *s);
void cpu_surface_end_frame_floats(CpuSurface *s);
bool cpu_surface_in_float_mode(const CpuSurface *s);
bool cpu_surface_float_needs_full_redraw(const CpuSurface *s);
void cpu_surface_present(OSWindow *w);
bool cpu_surface_reblit_exposed(OSWindow *w);
void cpu_surface_set_full_overlay(CpuSurface *s, bool v);
bool cpu_surface_had_full_overlay(const CpuSurface *s);
bool cpu_surface_consume_needs_blank(CpuSurface *s);
uint64_t cpu_surface_prev_layout_sig(const CpuSurface *s);
void cpu_surface_set_prev_layout_sig(CpuSurface *s, uint64_t sig);
uint64_t cpu_surface_prev_border_sig(const CpuSurface *s);
void cpu_surface_set_prev_border_sig(CpuSurface *s, uint64_t sig);
void cpu_surface_save_underlay(CpuSurface *s, const uint32_t *fb, CpuRect rect);
bool cpu_surface_force_border_redraw(const CpuSurface *s);
void cpu_surface_set_force_border_redraw(CpuSurface *s, bool v);
bool cpu_surface_borders_drawn(const CpuSurface *s);
void cpu_surface_set_borders_drawn(CpuSurface *s, bool v);
const char *cpu_surface_transport_name(void);
void cpu_surface_shutdown_globals(void);
// }}}

// Worker pool {{{
typedef void (*CpuRowWorkFn)(unsigned row_start, unsigned row_end, unsigned worker_id, void *ctx);

void cpu_workers_init(int configured_threads);
void cpu_workers_shutdown(void);
unsigned cpu_workers_count(void);
void cpu_workers_run_rows(unsigned num_rows, CpuRowWorkFn fn, void *ctx);
// }}}

// SIMD Blitters {{{
void cpu_blit_init(void);
const char *cpu_blit_isa_name(void);
void cpu_fill_span_u32(uint32_t *dst, unsigned count, uint32_t color);
void cpu_blend_span_const_srgb(uint32_t *dst, unsigned count, uint32_t premul_src);
void cpu_blend_span_const_linear(uint32_t *dst, unsigned count, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa);
void cpu_blit_mono_ramp(
    uint32_t *dst, unsigned dst_stride_px,
    const uint8_t *mask, unsigned mask_stride,
    unsigned min_x, unsigned max_x, unsigned min_y, unsigned max_y,
    const uint32_t ramp[256]);
void cpu_blit_mono_over_srgb(
    uint32_t *dst, unsigned dst_stride_px,
    const uint8_t *mask, unsigned mask_stride,
    unsigned min_x, unsigned max_x, unsigned min_y, unsigned max_y,
    uint8_t fr, uint8_t fg, uint8_t fb, float effective_alpha);
void cpu_blit_mono_over_linear(
    uint32_t *dst, unsigned dst_stride_px,
    const uint8_t *mask, unsigned mask_stride,
    unsigned min_x, unsigned max_x, unsigned min_y, unsigned max_y,
    uint8_t fr, uint8_t fg, uint8_t fb, float effective_alpha);
// }}}

// Graphics & Overlays {{{
void cpu_draw_graphics_range(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    const ImageRenderData *images, unsigned start, unsigned count,
    const uint32_t *color_table, float extra_alpha,
    const CpuRect *clip_rect, bool linear_mode, bool bilinear);

void cpu_draw_bg_image(OSWindow *os_window, uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride, CpuDamage *damage);
void cpu_draw_window_logo(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    WindowLogoRenderData *wl, const CpuRect *clip_rect, bool linear_mode, bool bilinear);
void cpu_draw_rounded_rect_px(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int rx, int ry, int rw, int rh,
    float thickness, float radius,
    uint32_t border_rgb, float border_alpha,
    uint32_t bg_rgb, float bg_alpha,
    uint32_t outer_rgb, float outer_alpha,
    bool linear_mode, CpuDamage *damage);
void cpu_draw_rounded_rect_with_hole_px(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int rx, int ry, int rw, int rh,
    float thickness, float radius,
    uint32_t border_rgb, float border_alpha,
    uint32_t bg_rgb, float bg_alpha,
    uint32_t outer_rgb, float outer_alpha,
    const CpuRect *hole,
    bool linear_mode, CpuDamage *damage);
void cpu_draw_float_frame_px(
    uint32_t *fb, const uint32_t *backdrop_fb,
    unsigned fb_w, unsigned fb_h, unsigned fb_stride, unsigned backdrop_stride,
    const BorderRect *r, uint32_t border_rgb, uint32_t bg_rgb, float bg_alpha,
    const CpuRect *clip_rect, bool linear_mode, CpuDamage *damage);
void cpu_draw_cursor_trail(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    CursorTrail *trail, Window *active_window, bool linear_mode, CpuDamage *damage);
void cpu_draw_resizing_text(
    OSWindow *w, uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    bool linear_mode, CpuDamage *damage);
void cpu_draw_window_overlays(
    OSWindow *os_window, Window *window, Screen *screen,
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    unsigned cell_width, unsigned cell_height,
    color_type background_color, float bg_alpha,
    monotonic_t now, bool linear_mode, CpuDamage *damage);
// }}}

// Public CPU Backend Entry Points (called by kitty/renderer.c & kitty/glfw.c) {{{
bool cpu_initialize(void);
void cpu_cleanup_on_terminate(void);
void cpu_bind_shader_globals(void);
void cpu_upload_gamma_lut(void);
ssize_t cpu_create_cell_vao(void);
ssize_t cpu_create_border_vao(void);
void cpu_free_vao(ssize_t vao_idx);
void cpu_free_texture(gpu_texture_t *tex_id);
void cpu_free_framebuffer(gpu_render_target_t *fb_id);
SPRITE_MAP_HANDLE cpu_alloc_sprite_map(void);
void cpu_free_sprite_data(FONTS_DATA_HANDLE fg);
void cpu_send_sprite_to_gpu(FONTS_DATA_HANDLE fg, sprite_index idx, pixel *buf, sprite_index decoration_idx);
void cpu_send_image_to_gpu(gpu_texture_t *tex_id, const void *data, int32_t width, int32_t height, bool is_opaque, bool is_4byte_aligned, bool linear, RepeatStrategy repeat);
void cpu_send_indexed_image_to_gpu(gpu_texture_t *tex_id, const void *data, int32_t width, int32_t height, unsigned bytes_per_pixel, bool is_4byte_aligned);
void cpu_set_viewport(unsigned w, unsigned h);
void cpu_blank_canvas(float background_opacity, color_type color_in_srgb, bool for_final_output);
void cpu_blank_os_window(OSWindow *osw);
bool cpu_send_cell_data_to_gpu(ssize_t vao_idx, Screen *screen, OSWindow *os_window);
bool cpu_screen_needs_rendering_in_layers(OSWindow *os_window, Window *w, Screen *screen);
void cpu_setup_os_window_for_rendering(OSWindow *os_window, Tab *tab, Window *active_window, bool start, monotonic_t now);
void cpu_draw_cursor_trail_if_needed(Tab *tab, Window *active_window);
void cpu_draw_borders(BorderRects *br, unsigned start, unsigned count, color_type active_window_bg, unsigned int num_visible_windows, bool all_windows_have_same_bg, OSWindow *w, const Window *floating_window);
void cpu_draw_rounded_borders(BorderRects *br, unsigned start, unsigned count, color_type active_window_bg, unsigned int num_visible_windows, bool all_windows_have_same_bg, OSWindow *w, const Window *floating_window);
void cpu_draw_cells(const WindowRenderData *srd, OSWindow *os_window, bool is_active_window, bool is_tab_bar, bool is_single_window, Window *window, const Window *title_bar_of, monotonic_t now);
void cpu_take_screenshot_of_rectangular_region(OSWindow *os_window, Region region, unsigned char *dst_buf, unsigned *thumb_w, unsigned *thumb_h, bool no_scaling);
bool cpu_current_framebuffer_is_ok(void);
void cpu_init_shader_animation_state(OSWindow *osw);
monotonic_t cpu_update_custom_shader_animations(ShaderAnimEventMask event_mask, monotonic_t now, OSWindow *os_window);
bool cpu_custom_shader_needs_render(const ShaderAnimState *before, const ShaderAnimState *after, ShaderAnimEventMask event_mask, monotonic_t now);
bool cpu_builtin_progress_bar_enabled(void);
bool cpu_progress_bar_is_animating(const Screen *screen, monotonic_t now);
void cpu_map_pointer_position(const OSWindow *os_window, double *x, double *y);
const char *cpu_driver_version_string(void);
OSWindow *cpu_renderer_set_current_os_window(OSWindow *w);
void cpu_renderer_invalidate_os_window(OSWindow *w);
// }}}
