/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "cpu_renderer.h"
#include "color_lut.h"
#include "../window_logo.h"
#include "../fonts.h"
#include "../glyph-cache.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <xxhash.h>

#define COLOR_TABLE_LEN (256u + MARK_MASK + MARK_MASK + 2u + NUM_INDEXED_IMAGE_SPECIAL_COLORS)
#define MAX_WORKERS_FOR_CACHE 17

static const unsigned CURSOR_SHAPE_SPRITE_MAP[5] = {
    0u, // NO_CURSOR_SHAPE
    0u, // CURSOR_BLOCK (rendered in background)
    2u, // CURSOR_BEAM
    3u, // CURSOR_UNDERLINE
    4u  // CURSOR_HOLLOW
};

typedef struct CpuCellUniforms {
    uint32_t default_fg;
    uint32_t bg_colors[8];
    float bg_opacities[8];
    uint32_t highlight_fg, highlight_bg;
    uint32_t main_cursor_fg, main_cursor_bg;
    uint32_t url_color;
    uint32_t extra_cursor_fg, extra_cursor_bg;
    uint32_t extra_cursor_fg_resolved, extra_cursor_bg_resolved;
    bool use_cell_bg_for_sel_fg, use_cell_fg_for_sel_fg, use_cell_for_sel_bg;
    bool main_cursor_is_special;
    unsigned url_style, inverted, cursor_shape;
    unsigned columns, lines, cell_width, cell_height;
    unsigned cursor_x1, cursor_x2, cursor_y1, cursor_y2;
    float cursor_opacity, inactive_text_alpha, fg_override_threshold, row_offset, dim_opacity, blink_opacity;
    int fg_override_algo;
    bool linear_mode, old_gamma, has_transparent_bg;
    float text_gamma_adjustment, text_contrast;
    uint64_t color_table_hash;
    uint32_t style_generation;
} CpuCellUniforms;

typedef struct CpuCellVao {
    bool in_use;
    bool is_border;
    CellGPUData *cells;
    uint8_t *selection;
    unsigned render_lines, columns;
    size_t cell_cap, sel_cap;
    uint32_t style_generation;

    // Shadow state for dirty diffing & scroll-blit optimization
    CellGPUData *prev_cells;
    uint8_t *prev_selection;
    uint64_t *prev_row_hashes;
    uint64_t *cur_row_hashes;
    unsigned prev_render_lines, prev_columns;
    CpuCellUniforms prev_u;
    uint32_t color_table[COLOR_TABLE_LEN];
    bool color_table_valid;
    int prev_vp_left, prev_vp_top, prev_vp_w, prev_vp_h;
    uint64_t prev_sprite_gen;
    uint64_t prev_graphics_hash;
    uint64_t prev_smooth_scroll_hash;
    uint64_t last_os_window_id;
    uint64_t last_rendered_frame;
    CpuRect prev_graphics_bbox;
    bool has_prev;
    bool prev_large_overlay;
    bool prev_on_main_screen;
    bool force_full_redraw;
} CpuCellVao;

static struct {
    CpuCellVao *items;
    size_t capacity;
} vao_table;

// Per-worker L1-resident text alpha ramp cache (16 slots x 1 KiB = 16 KiB per worker) {{{
#define RAMP_CACHE_SLOTS 16

typedef struct RampSlot {
    uint64_t key;
    uint32_t ramp[256];
    bool valid;
} RampSlot;

typedef struct WorkerRampCache {
    RampSlot slots[RAMP_CACHE_SLOTS];
    uint64_t last_miss_key;
    uint64_t config_sig;
} WorkerRampCache;

static WorkerRampCache worker_ramps[MAX_WORKERS_FOR_CACHE];

static inline uint64_t
ramp_config_sig(const CpuCellUniforms *u) {
    uint32_t gbits = 0, cbits = 0;
    memcpy(&gbits, &u->text_gamma_adjustment, 4);
    memcpy(&cbits, &u->text_contrast, 4);
    return (((uint64_t)gbits << 32) | (uint64_t)cbits) ^ ((uint64_t)u->linear_mode << 63) ^ ((uint64_t)u->old_gamma << 62);
}

static inline uint64_t
make_ramp_key(uint32_t fg_rgb, uint32_t bg_rgb, uint8_t eff_alpha_u8) {
    return ((uint64_t)eff_alpha_u8 << 48) | ((uint64_t)(fg_rgb & 0xffffffu) << 24) | (uint64_t)(bg_rgb & 0xffffffu);
}

static inline const uint32_t *
lookup_or_build_ramp(
    WorkerRampCache *cache,
    const CpuCellUniforms *u,
    uint32_t fg_rgb,
    uint32_t bg_rgb,
    float eff_alpha,
    bool force_populate) {
    uint64_t csig = ramp_config_sig(u);
    if (cache->config_sig != csig) {
        for (unsigned i = 0; i < RAMP_CACHE_SLOTS; i++) cache->slots[i].valid = false;
        cache->last_miss_key = 0;
        cache->config_sig = csig;
    }
    uint8_t ea = eff_alpha >= 0.998f ? 255u : (uint8_t)(eff_alpha * 255.0f + 0.5f);
    uint64_t key = make_ramp_key(fg_rgb, bg_rgb, ea);
    unsigned idx = (unsigned)(((fg_rgb ^ (bg_rgb * 2654435761u) ^ ((uint32_t)ea * 40503u)) >> 4) & (RAMP_CACHE_SLOTS - 1u));
    RampSlot *s = &cache->slots[idx];
    if (s->valid && s->key == key) return s->ramp;

    // 2-hit promotion: avoid building 256-entry ramp on 1-off truecolor gradients
    if (!force_populate && cache->last_miss_key != key) {
        cache->last_miss_key = key;
        return NULL;
    }
    cpu_build_text_ramp(s->ramp, fg_rgb, bg_rgb, (float)ea / 255.0f, u->linear_mode, u->old_gamma, u->text_gamma_adjustment, u->text_contrast);
    s->key = key;
    s->valid = true;
    return s->ramp;
}
// }}}

// VAO lifecycle {{{
static ssize_t
alloc_vao(bool is_border) {
    for (size_t i = 0; i < vao_table.capacity; i++) {
        if (!vao_table.items[i].in_use) {
            memset(&vao_table.items[i], 0, sizeof(CpuCellVao));
            vao_table.items[i].in_use = true;
            vao_table.items[i].is_border = is_border;
            vao_table.items[i].force_full_redraw = true;
            return (ssize_t)i;
        }
    }
    size_t old_cap = vao_table.capacity;
    size_t new_cap = old_cap ? old_cap * 2 : 32;
    CpuCellVao *n = realloc(vao_table.items, new_cap * sizeof(CpuCellVao));
    if (!n) fatal("Out of memory growing CPU VAO table");
    memset(n + old_cap, 0, (new_cap - old_cap) * sizeof(CpuCellVao));
    vao_table.items = n;
    vao_table.capacity = new_cap;
    vao_table.items[old_cap].in_use = true;
    vao_table.items[old_cap].is_border = is_border;
    vao_table.items[old_cap].force_full_redraw = true;
    return (ssize_t)old_cap;
}

ssize_t
cpu_create_cell_vao(void) {
    return alloc_vao(false);
}

ssize_t
cpu_create_border_vao(void) {
    return alloc_vao(true);
}

void
cpu_free_vao(ssize_t vao_idx) {
    if (vao_idx < 0 || (size_t)vao_idx >= vao_table.capacity) return;
    CpuCellVao *v = &vao_table.items[vao_idx];
    free(v->cells);
    free(v->selection);
    free(v->prev_cells);
    free(v->prev_selection);
    free(v->prev_row_hashes);
    free(v->cur_row_hashes);
    memset(v, 0, sizeof(*v));
}

void
cpu_cell_invalidate_all_vaos(void) {
    for (size_t i = 0; i < vao_table.capacity; i++) {
        if (vao_table.items[i].in_use) {
            vao_table.items[i].has_prev = false;
            vao_table.items[i].force_full_redraw = true;
        }
    }
}

static CpuCellVao *
get_vao(ssize_t vao_idx) {
    if (vao_idx < 0 || (size_t)vao_idx >= vao_table.capacity) return NULL;
    CpuCellVao *v = &vao_table.items[vao_idx];
    return v->in_use ? v : NULL;
}
// }}}

// Cell data upload (replaces GPU VBO upload in shaders.c:send_cell_data_to_gpu) {{{
bool
cpu_send_cell_data_to_gpu(ssize_t vao_idx, Screen *screen, OSWindow *os_window) {
    if (!os_window || !os_window->fonts_data || !screen) return false;
    CpuCellVao *v = get_vao(vao_idx);
    if (!v) return false;

    bool changed = false;
    const Cursor *cursor = screen->paused_rendering.expires_at ? &screen->paused_rendering.cursor : screen->cursor;
    bool cursor_pos_changed = cursor->x != screen->last_rendered.cursor.x || cursor->y != screen->last_rendered.cursor.y;
    bool disable_ligatures = screen->disable_ligatures == DISABLE_LIGATURES_CURSOR;
    bool screen_resized = screen->last_rendered.columns != screen->columns || screen->last_rendered.lines != screen->lines;
    const bool styles_remapped = v->style_generation != 0 && v->style_generation != screen->style_table->generation;
    if (styles_remapped) screen->paused_rendering.cell_data_updated = false;
    const bool smooth_scroll_changed = screen_prepare_smooth_scroll_render(screen);
    const size_t num_strip_cells = screen->smooth_scroll_render.num_strip_cells;

    const unsigned int render_lines = render_lines_for_screen(screen);
    const unsigned int columns = screen->columns;
    const size_t total_cells = (size_t)render_lines * (size_t)columns + num_strip_cells;
    const bool grid_dims_changed = (v->render_lines != render_lines || v->columns != columns);

    bool need_cells = false;
    bool need_sel = false;
    if (screen->paused_rendering.expires_at) {
        if (!screen->paused_rendering.cell_data_updated) {
            need_cells = true;
            need_sel = true;
        }
    } else {
        if (screen->reload_all_gpu_data || screen->scroll_changed || screen->is_dirty || screen_resized ||
            grid_dims_changed || styles_remapped || smooth_scroll_changed || (disable_ligatures && cursor_pos_changed)) {
            need_cells = true;
        }
        if (screen->reload_all_gpu_data || screen_resized || grid_dims_changed || screen_is_selection_dirty(screen) || smooth_scroll_changed) {
            need_sel = true;
        }
    }

    if (need_cells) {
        if (total_cells > v->cell_cap) {
            CellGPUData *nc = malloc(MAX(1u, total_cells) * sizeof(CellGPUData));
            if (!nc) fatal("Out of memory allocating CPU cell buffer");
            free(v->cells);
            v->cells = nc;
            v->cell_cap = total_cells;
        }
        if (total_cells > 0) {
            screen_update_cell_data(screen, v->cells, os_window->fonts_data, disable_ligatures && cursor_pos_changed);
        }
        v->render_lines = render_lines;
        v->columns = columns;
        v->style_generation = screen->style_table->generation;
        changed = true;
    }

    if (need_sel) {
        if (total_cells > v->sel_cap) {
            uint8_t *ns = malloc(MAX(1u, total_cells));
            if (!ns) fatal("Out of memory allocating CPU selection buffer");
            free(v->selection);
            v->selection = ns;
            v->sel_cap = total_cells;
        }
        if (total_cells > 0) {
            screen_apply_selection(screen, v->selection, total_cells, 1);
        }
        v->render_lines = render_lines;
        v->columns = columns;
        changed = true;
    }

    if (screen->paused_rendering.expires_at) {
        if (!screen->paused_rendering.cell_data_updated) {
            screen_update_graphics_layers(screen);
            screen->paused_rendering.cell_data_updated = true;
        }
    } else {
        if (screen_update_graphics_layers(screen)) changed = true;
    }

    if (screen->reload_all_gpu_data || styles_remapped) v->force_full_redraw = true;
    screen->last_rendered.scrolled_by = rendered_scrolled_by(screen);
    screen->last_rendered.columns = screen->columns;
    screen->last_rendered.lines = screen->lines;
    screen->last_rendered.cursor = screen->cursor_render_info;
    return changed;
}
// }}}

// Uniform & Color Resolution (matches cell.slang + background.slang exactly) {{{
static inline float
row_offset_for_screen_cpu(const Screen *screen) {
    if (!pixel_scroll_enabled(screen) || !screen->cell_size.height) return 0.f;
    return -1.f + (float)(rendered_pixel_scroll_offset_y(screen) / (double)screen->cell_size.height);
}

static inline color_type
dynamic_color_for_cpu(const ColorProfile *cp, color_type val) {
    DynamicColor dc = {.val = val}, zero = {0};
    return colorprofile_to_color(cp, dc, zero).rgb;
}

static uint8_t
dimmed_component_cpu(uint8_t fg, uint8_t bg, float opacity) {
    float fg_lin = cpu_srgb8_to_linf[fg];
    float bg_lin = cpu_srgb8_to_linf[bg];
    float blended = fg_lin * opacity + bg_lin * (1.0f - opacity);
    return cpu_linf_to_srgb8(blended);
}

static color_type
dimmed_cursor_color_cpu(color_type fg, color_type bg, float opacity) {
    return ((color_type)dimmed_component_cpu((uint8_t)((fg >> 16) & 0xff), (uint8_t)((bg >> 16) & 0xff), opacity) << 16) |
           ((color_type)dimmed_component_cpu((uint8_t)((fg >> 8) & 0xff), (uint8_t)((bg >> 8) & 0xff), opacity) << 8) |
           (color_type)dimmed_component_cpu((uint8_t)(fg & 0xff), (uint8_t)(bg & 0xff), opacity);
}

static void
pick_cursor_color_cpu(color_type cell_fg, color_type cell_bg, color_type *cursor_fg, color_type *cursor_bg, color_type default_fg, color_type default_bg) {
    float cfg[3] = {cpu_srgb8_to_linf[(cell_fg >> 16) & 0xff], cpu_srgb8_to_linf[(cell_fg >> 8) & 0xff], cpu_srgb8_to_linf[cell_fg & 0xff]};
    float cbg[3] = {cpu_srgb8_to_linf[(cell_bg >> 16) & 0xff], cpu_srgb8_to_linf[(cell_bg >> 8) & 0xff], cpu_srgb8_to_linf[cell_bg & 0xff]};
    float dfg[3] = {cpu_srgb8_to_linf[(default_fg >> 16) & 0xff], cpu_srgb8_to_linf[(default_fg >> 8) & 0xff], cpu_srgb8_to_linf[default_fg & 0xff]};
    float dbg[3] = {cpu_srgb8_to_linf[(default_bg >> 16) & 0xff], cpu_srgb8_to_linf[(default_bg >> 8) & 0xff], cpu_srgb8_to_linf[default_bg & 0xff]};
    float cr = cpu_contrast_ratio_lin(cfg, cbg);
    float br = cpu_contrast_ratio_lin(dfg, dbg);
    if (cr < 2.5f && cr < br) {
        *cursor_fg = default_bg;
        *cursor_bg = default_fg;
    } else {
        *cursor_fg = cell_bg;
        *cursor_bg = cell_fg;
    }
}

static void
populate_uniforms(
    CpuCellVao *v,
    Screen *screen,
    const CursorRenderInfo *cursor,
    OSWindow *os_window,
    float inactive_text_alpha,
    float bg_alpha,
    CpuCellUniforms *u) {
    memset(u, 0, sizeof(*u));
    ColorProfile *cp = screen->paused_rendering.expires_at ? &screen->paused_rendering.color_profile : screen->color_profile;
    if (cp->dirty || screen->reload_all_gpu_data || !v->color_table_valid) {
        copy_color_table_to_buffer(cp, v->color_table, 0, 1);
        v->color_table_valid = true;
    }
    u->color_table_hash = XXH3_64bits(v->color_table, sizeof(v->color_table));
    u->style_generation = screen->style_table ? screen->style_table->generation : 0u;

#define IS_SPECIAL_COLOR(name)                                          \
    (cp->overridden.name.type == COLOR_IS_SPECIAL ||                    \
     (cp->overridden.name.type == COLOR_NOT_SET && cp->configured.name.type == COLOR_IS_SPECIAL))
#define COLOR(name) colorprofile_to_color(cp, cp->overridden.name, cp->configured.name).rgb
    u->default_fg = COLOR(default_fg);
    u->highlight_fg = COLOR(highlight_fg);
    u->highlight_bg = COLOR(highlight_bg);
    u->bg_colors[0] = COLOR(default_bg);
    u->bg_opacities[0] = bg_alpha;
    u->has_transparent_bg = (bg_alpha < 0.999f);
    for (unsigned i = 1; i < 8; i++) {
        colorprofile_to_transparent_color(cp, i - 1, &u->bg_colors[i], &u->bg_opacities[i]);
        if (u->bg_colors[i] != UINT32_MAX && u->bg_opacities[i] < 0.999f) u->has_transparent_bg = true;
    }
    u->extra_cursor_fg = screen->extra_cursors.color.text.val;
    u->extra_cursor_bg = screen->extra_cursors.color.cursor.val;
    u->extra_cursor_fg_resolved = dynamic_color_for_cpu(cp, u->extra_cursor_fg);
    u->extra_cursor_bg_resolved = dynamic_color_for_cpu(cp, u->extra_cursor_bg);
    u->main_cursor_is_special = IS_SPECIAL_COLOR(cursor_color);
    u->url_color = OPT(url_color);
    u->url_style = OPT(url_style);
    u->inverted = screen_invert_colors(screen) ? 1u : 0u;
    u->fg_override_threshold = OPT(text_fg_override_threshold);
    u->fg_override_algo = OPT(text_fg_override_threshold) > 1.0f ? 2 : (OPT(text_fg_override_threshold) > 0.0f ? 1 : 0);
    u->row_offset = row_offset_for_screen_cpu(screen);
    u->columns = screen->columns;
    u->lines = screen->lines;
    u->cell_width = os_window->fonts_data->fcm.cell_width;
    u->cell_height = os_window->fonts_data->fcm.cell_height;
    u->inactive_text_alpha = inactive_text_alpha;
    u->dim_opacity = OPT(dim_opacity);
    u->cursor_opacity = MAX(0.0f, MIN(cursor->cursor_opacity, 1.0f));
    // The cursor clock also drives SGR 5. Don't invalidate ordinary text on each cursor blink.
    u->blink_opacity = screen->sgr_blink_was_used ? MAX(0.0f, MIN(cursor->text_blink_opacity, 1.0f)) : 1.0f;
    u->linear_mode = (OPT(cpu_render_color_space) == CPU_COLOR_SPACE_LINEAR);
    u->old_gamma = OPT(text_old_gamma);
    u->text_gamma_adjustment = OPT(text_gamma_adjustment);
    u->text_contrast = OPT(text_contrast);

    if (IS_SPECIAL_COLOR(highlight_fg)) {
        if (IS_SPECIAL_COLOR(highlight_bg)) {
            u->use_cell_bg_for_sel_fg = true;
            u->use_cell_fg_for_sel_fg = false;
        } else {
            u->use_cell_bg_for_sel_fg = false;
            u->use_cell_fg_for_sel_fg = true;
        }
    }
    u->use_cell_for_sel_bg = IS_SPECIAL_COLOR(highlight_bg);

    if (u->cursor_opacity != 0.0f && (cursor->is_visible || cursor->multicursor_count)) {
        CursorShape cs = (cursor->is_focused || OPT(cursor_shape_unfocused) == NO_CURSOR_SHAPE) ? cursor->shape : OPT(cursor_shape_unfocused);
        const index_type cursor_x = screen_cursor_drawn_x(screen, cursor->x, cursor->y, cs);
        u->cursor_x1 = cursor_x;
        u->cursor_x2 = cursor_x;
        u->cursor_y1 = cursor->y;
        u->cursor_y2 = cursor->y;
        if (pixel_scroll_enabled(screen)) {
            u->cursor_y1 += 1u;
            u->cursor_y2 += 1u;
        }
        u->cursor_shape = (unsigned)cs;
        color_type cell_fg = u->default_fg, cell_bg = u->bg_colors[0];
        index_type cell_color_x = cursor->x;
        bool reversed = false;
        Line *line_for_cursor = NULL, overlay_line;
        line_for_cursor = screen_line_for_cursor(screen, cursor->x, cursor->y, &overlay_line);
        if (line_for_cursor) {
            colors_for_cell(line_for_cursor, cp, &cell_color_x, &cell_fg, &cell_bg, &reversed);
            index_type num_rows, num_cols;
            if (screen_large_cursor_extent(screen, line_for_cursor, cursor->x, cursor->y, &num_rows, &num_cols)) {
                switch (cs) {
                    case CURSOR_BEAM: u->cursor_y2 += num_rows - 1; break;
                    case CURSOR_UNDERLINE:
                        u->cursor_y1 += num_rows - 1;
                        u->cursor_y2 = u->cursor_y1;
                        u->cursor_x2 += num_cols - 1;
                        break;
                    case CURSOR_BLOCK:
                        u->cursor_y2 += num_rows - 1;
                        u->cursor_x2 += num_cols - 1;
                        break;
                    default: break;
                }
            }
        }
        if (u->main_cursor_is_special) {
            if (line_for_cursor && line_cell_style(line_for_cursor, cell_color_x)->attrs.dim) {
                cell_fg = dimmed_cursor_color_cpu(cell_fg, cell_bg, OPT(dim_opacity));
                pick_cursor_color_cpu(cell_fg, cell_bg, &u->main_cursor_fg, &u->main_cursor_bg, u->default_fg, u->bg_colors[0]);
            } else if (cell_bg == cell_fg) {
                u->main_cursor_fg = u->bg_colors[0];
                u->main_cursor_bg = u->default_fg;
            } else {
                u->main_cursor_fg = cell_bg;
                u->main_cursor_bg = cell_fg;
            }
        } else {
            u->main_cursor_bg = COLOR(cursor_color);
            u->main_cursor_fg = IS_SPECIAL_COLOR(cursor_text_color) ? cell_bg : COLOR(cursor_text_color);
        }
        screen->last_rendered.cursor_bg = u->main_cursor_bg;
        if (!cursor->is_visible) {
            u->cursor_x1 = screen->columns + 1u;
            u->cursor_x2 = screen->columns;
            u->cursor_y1 = screen->lines + 1u;
            u->cursor_y2 = screen->lines;
        }
    } else {
        u->cursor_shape = 0;
        u->cursor_x1 = screen->columns + 1u;
        u->cursor_x2 = screen->columns;
        u->cursor_y1 = screen->lines + 1u;
        u->cursor_y2 = screen->lines;
    }
#undef COLOR
#undef IS_SPECIAL_COLOR
}

static inline uint32_t
resolve_cell_color(uint32_t c, uint32_t defval, const uint32_t *color_table) {
    uint32_t t = c & 0xffu;
    if (t == 1u) return color_table[(c >> 8) & 0xffu] & 0xffffffu;
    if (t == 2u) return (c >> 8) & 0xffffffu;
    return defval & 0xffffffu;
}

static inline uint32_t
lerp_rgb24_linear(uint32_t a, uint32_t b, float t) {
    if (t <= 0.001f) return a;
    if (t >= 0.999f) return b;
    float ar = cpu_srgb8_to_linf[(a >> 16) & 0xffu], ag = cpu_srgb8_to_linf[(a >> 8) & 0xffu], ab = cpu_srgb8_to_linf[a & 0xffu];
    float br = cpu_srgb8_to_linf[(b >> 16) & 0xffu], bg = cpu_srgb8_to_linf[(b >> 8) & 0xffu], bb = cpu_srgb8_to_linf[b & 0xffu];
    float out[3] = {ar + (br - ar) * t, ag + (bg - ag) * t, ab + (bb - ab) * t};
    return cpu_linf3_to_rgb24(out);
}

typedef struct ResolvedCell {
    uint32_t bg_rgb;
    float bg_alpha;
    bool has_default_bg;
    uint32_t fg_rgb;
    uint32_t dec_rgb;
    uint32_t cursor_bg_rgb;
    float effective_text_alpha;
    sprite_index glyph_idx;
    sprite_index strike_idx;
    sprite_index underline_idx;
    sprite_index cursor_sprite_idx;
    bool is_colored_sprite;
    bool is_fg_mix_sprite;
    bool skip_text;
} ResolvedCell;

static inline void
resolve_cell(
    const CellGPUData *cell,
    const CellStyleTable *styles,
    uint8_t sel,
    unsigned row,
    unsigned col,
    const CpuCellUniforms *u,
    const uint32_t *color_table,
    FONTS_DATA_HANDLE fg_handle,
    bool need_fg,
    ResolvedCell *rc) {
    const uint32_t style_idx = cell->style_and_mark >> CELL_GPU_STYLE_SHIFT;
    const unsigned mark = cell->style_and_mark & ((1u << CELL_GPU_STYLE_SHIFT) - 1u);
    const CellStyle *st = style_table_get(styles, style_idx);
    const unsigned is_reversed = st->attrs.reverse;
    const unsigned is_inverted = is_reversed + u->inverted;
    const bool swapped = (is_inverted == 1u);
    const uint32_t raw_fg = swapped ? st->bg : st->fg;
    const uint32_t raw_bg = swapped ? st->fg : st->bg;
    const uint32_t def_fg = swapped ? u->bg_colors[0] : u->default_fg;
    const uint32_t def_bg = swapped ? u->default_fg : u->bg_colors[0];

    uint32_t bg_rgb = resolve_cell_color(raw_bg, def_bg, color_table);
    uint32_t fg_rgb = resolve_cell_color(raw_fg, def_fg, color_table);

    if (mark) {
        bg_rgb = color_table[256u + mark - 1u] & 0xffffffu;
        fg_rgb = color_table[256u + MARK_MASK + mark] & 0xffffffu;
    }

    bool cell_has_default_bg = (bg_rgb == (u->bg_colors[0] & 0xffffffu));
    const uint32_t orig_bg = bg_rgb;

    // Cursor
    const bool has_main_cursor = (col >= u->cursor_x1 && col <= u->cursor_x2 && row >= u->cursor_y1 && row <= u->cursor_y2);
    unsigned mc_shape = (sel >> 2) & 3u;
    if ((sel >> 4) & 1u) mc_shape = u->cursor_shape;
    const unsigned final_cursor_shape = has_main_cursor ? u->cursor_shape : mc_shape;
    const bool has_cursor = (final_cursor_shape != 0u);
    const bool is_block_cursor = (final_cursor_shape == 1u);

    uint32_t cur_bg = u->main_cursor_bg;
    uint32_t cur_fg = u->main_cursor_fg;
    bool rev_video_cursor = u->main_cursor_is_special;
    if (has_cursor && !has_main_cursor) {
        uint32_t eb_type = (u->extra_cursor_bg >> 24) & 0xffu;
        uint32_t ef_type = (u->extra_cursor_fg >> 24) & 0xffu;
        if (eb_type == COLOR_IS_SPECIAL) {
            uint32_t disp_fg = st->attrs.dim ? dimmed_cursor_color_cpu(fg_rgb, orig_bg, u->dim_opacity) : fg_rgb;
            pick_cursor_color_cpu(disp_fg, orig_bg, &cur_fg, &cur_bg, u->default_fg, u->bg_colors[0]);
            rev_video_cursor = true;
        } else {
            if (eb_type == COLOR_IS_RGB || eb_type == COLOR_IS_INDEX) cur_bg = u->extra_cursor_bg_resolved;
            if (ef_type == COLOR_IS_RGB || ef_type == COLOR_IS_INDEX) cur_fg = u->extra_cursor_fg_resolved;
            else if (ef_type == COLOR_IS_SPECIAL) cur_fg = orig_bg;
            rev_video_cursor = u->main_cursor_is_special && (eb_type == COLOR_NOT_SET) && (ef_type == COLOR_NOT_SET);
        }
    }

    // Background opacity
    float bg_alpha = 1.0f;
    if (u->has_transparent_bg) {
        for (unsigned i = 0; i < 8u; i++) {
            if (u->bg_colors[i] != UINT32_MAX && (u->bg_colors[i] & 0xffffffu) == bg_rgb) {
                bg_alpha *= u->bg_opacities[i];
            }
        }
    }

    const bool is_sel = (sel & 1u) != 0;
    const bool is_special = is_block_cursor || is_sel || (is_reversed != 0);
    if (is_special) {
        cell_has_default_bg = false;
        bg_alpha = 1.0f;
    }
    if (is_block_cursor) {
        float eff_co = u->cursor_opacity > bg_alpha ? u->cursor_opacity : bg_alpha;
        bg_alpha = eff_co;
    }
    if (is_sel) {
        bg_rgb = u->use_cell_for_sel_bg ? fg_rgb : u->highlight_bg;
    }
    if (is_block_cursor) {
        bg_rgb = lerp_rgb24_linear(bg_rgb, cur_bg, u->cursor_opacity);
    }

    rc->bg_rgb = bg_rgb;
    rc->bg_alpha = bg_alpha;
    rc->has_default_bg = cell_has_default_bg;
    if (!need_fg) return;

    rc->glyph_idx = cell->sprite_idx & SPRITE_INDEX_MASK;
    rc->is_colored_sprite = (cell->sprite_idx & SPRITE_COLORED_FLAG) != 0;
    rc->is_fg_mix_sprite = (cell->sprite_idx & SPRITE_FG_MIX_FLAG) != 0;

    float dim_f = 1.0f;
    if (st->attrs.dim) {
        float undim = (is_block_cursor && rev_video_cursor) ? u->cursor_opacity : 0.0f;
        dim_f = u->dim_opacity + (1.0f - u->dim_opacity) * undim;
    }
    float blink_f = st->attrs.blink ? u->blink_opacity : 1.0f;
    rc->effective_text_alpha = u->inactive_text_alpha * dim_f * blink_f;

    const bool in_url = ((sel >> 1) & 1u) != 0;
    uint32_t dec_rgb = in_url ? u->url_color : resolve_cell_color(st->decoration_fg, fg_rgb, color_table);

    if (is_sel) {
        uint32_t sel_fg = u->use_cell_bg_for_sel_fg ? orig_bg : (u->use_cell_fg_for_sel_fg ? fg_rgb : u->highlight_fg);
        fg_rgb = sel_fg;
        dec_rgb = sel_fg;
    }
    if (is_block_cursor) {
        fg_rgb = lerp_rgb24_linear(fg_rgb, cur_fg, u->cursor_opacity);
        dec_rgb = lerp_rgb24_linear(dec_rgb, cur_fg, u->cursor_opacity);
    }

    if (u->fg_override_algo == 2 || (u->fg_override_algo == 1 && !rc->is_colored_sprite)) {
        float bg_l[3] = {cpu_srgb8_to_linf[(bg_rgb >> 16) & 0xffu], cpu_srgb8_to_linf[(bg_rgb >> 8) & 0xffu], cpu_srgb8_to_linf[bg_rgb & 0xffu]};
        float fg_l[3] = {cpu_srgb8_to_linf[(fg_rgb >> 16) & 0xffu], cpu_srgb8_to_linf[(fg_rgb >> 8) & 0xffu], cpu_srgb8_to_linf[fg_rgb & 0xffu]};
        cpu_override_fg_color(fg_l, bg_l, u->fg_override_algo, u->fg_override_threshold);
        fg_rgb = cpu_linf3_to_rgb24(fg_l);
        float dc_l[3] = {cpu_srgb8_to_linf[(dec_rgb >> 16) & 0xffu], cpu_srgb8_to_linf[(dec_rgb >> 8) & 0xffu], cpu_srgb8_to_linf[dec_rgb & 0xffu]};
        cpu_override_fg_color(dc_l, bg_l, u->fg_override_algo, u->fg_override_threshold);
        dec_rgb = cpu_linf3_to_rgb24(dc_l);
    }

    sprite_index dec_base = cpu_sprite_decoration_idx(fg_handle, rc->glyph_idx);
    unsigned ul_style = in_url ? u->url_style : (unsigned)st->attrs.decoration;
    rc->strike_idx = (dec_base && st->attrs.strike) ? dec_base : 0u;
    rc->underline_idx = (dec_base && ul_style > 0u) ? (dec_base + ul_style) : 0u;
    rc->cursor_sprite_idx = (has_cursor && final_cursor_shape < 5u) ? CURSOR_SHAPE_SPRITE_MAP[final_cursor_shape] : 0u;
    rc->cursor_bg_rgb = cur_bg;
    rc->fg_rgb = fg_rgb;
    rc->dec_rgb = dec_rgb;
    rc->skip_text = (rc->glyph_idx == 0u && rc->strike_idx == 0u && rc->underline_idx == 0u && rc->cursor_sprite_idx == 0u);
}
// }}}

// Pixel blitting for a single cell's foreground (glyph + underline + strike + cursor) {{{
static void
blit_mono_sprite_to_cell(
    uint32_t *fb, unsigned fb_stride,
    int cell_x, int cell_y, int clip_x1, int clip_y1, int clip_x2, int clip_y2,
    const CpuSpriteEntry *sp, unsigned cell_w,
    uint32_t fg_rgb, uint32_t bg_rgb, bool opaque_const_bg,
    float eff_alpha, const CpuCellUniforms *u, WorkerRampCache *rcache,
    const uint8_t *exclude_cols) {
    if (!sp || !sp->alpha || sp->min_x >= sp->max_x || sp->min_y >= sp->max_y || eff_alpha <= 0.002f) return;

    int x0 = cell_x + (int)sp->min_x;
    int y0 = cell_y + (int)sp->min_y;
    int x1 = cell_x + (int)sp->max_x;
    int y1 = cell_y + (int)sp->max_y;
    if (x0 < clip_x1) x0 = clip_x1;
    if (y0 < clip_y1) y0 = clip_y1;
    if (x1 > clip_x2) x1 = clip_x2;
    if (y1 > clip_y2) y1 = clip_y2;
    if (x0 >= x1 || y0 >= y1) return;

    const unsigned lx0 = (unsigned)(x0 - cell_x);
    const unsigned lx1 = (unsigned)(x1 - cell_x);
    const unsigned ly0 = (unsigned)(y0 - cell_y);
    const unsigned ly1 = (unsigned)(y1 - cell_y);
    const unsigned span_w = lx1 - lx0;
    const unsigned span_h = ly1 - ly0;
    uint32_t *dst_clip = fb + (size_t)y0 * fb_stride + x0;
    const uint8_t *mask_clip = sp->alpha + (size_t)ly0 * cell_w + lx0;

    // Ultra-fast path for solid rectangles & binary masks (block elements ▀▄█, box drawing, underlines, cursors):
    // skips ramp cache lookup and alpha blending completely with bit-exact output!
    if (!exclude_cols && eff_alpha >= 0.998f) {
        if (sp->is_solid_rect) {
            const uint32_t opaque_fg = cpu_pack_rgb_opaque(fg_rgb);
            for (unsigned y = 0; y < span_h; y++) {
                cpu_fill_span_u32(dst_clip + (size_t)y * fb_stride, span_w, opaque_fg);
            }
            return;
        }
        if (sp->is_binary_mask) {
            const uint32_t opaque_fg = cpu_pack_rgb_opaque(fg_rgb);
            for (unsigned y = 0; y < span_h; y++) {
                uint32_t *drow = dst_clip + (size_t)y * fb_stride;
                const uint8_t *mrow = mask_clip + (size_t)y * cell_w;
                unsigned x = 0;
                while (x + 8u <= span_w) {
                    uint64_t chunk;
                    memcpy(&chunk, mrow + x, 8);
                    if (chunk != 0) {
                        for (unsigned k = 0; k < 8u; k++) {
                            if (mrow[x + k]) drow[x + k] = opaque_fg;
                        }
                    }
                    x += 8u;
                }
                for (; x < span_w; x++) {
                    if (mrow[x]) drow[x] = opaque_fg;
                }
            }
            return;
        }
    }

    // Ultra-fast L1 ramp lookup when over a constant opaque background with no column exclusion
    if (opaque_const_bg && !exclude_cols && rcache) {
        const bool is_default_pair = (fg_rgb == (u->default_fg & 0xffffffu) && bg_rgb == (u->bg_colors[0] & 0xffffffu));
        const uint32_t *ramp = lookup_or_build_ramp(rcache, u, fg_rgb, bg_rgb, eff_alpha, is_default_pair);
        if (ramp) {
            cpu_blit_mono_ramp(dst_clip, fb_stride, mask_clip, cell_w, 0, span_w, 0, span_h, ramp);
            return;
        }
    }

    const uint8_t fr = (uint8_t)((fg_rgb >> 16) & 0xffu);
    const uint8_t fg = (uint8_t)((fg_rgb >> 8) & 0xffu);
    const uint8_t fb_c = (uint8_t)(fg_rgb & 0xffu);

    if (!exclude_cols) {
        if (u->linear_mode) {
            cpu_blit_mono_over_linear(dst_clip, fb_stride, mask_clip, cell_w, 0, span_w, 0, span_h, fr, fg, fb_c, eff_alpha);
        } else {
            cpu_blit_mono_over_srgb(dst_clip, fb_stride, mask_clip, cell_w, 0, span_w, 0, span_h, fr, fg, fb_c, eff_alpha);
        }
        return;
    }

    // Underline with descender exclusion mask
    const uint32_t ea_scale = (uint32_t)(eff_alpha * 256.0f + 0.5f);
    for (unsigned y = 0; y < span_h; y++) {
        uint32_t *drow = dst_clip + (size_t)y * fb_stride;
        const uint8_t *mrow = mask_clip + (size_t)y * cell_w;
        for (unsigned x = 0; x < span_w; x++) {
            if (exclude_cols[lx0 + x]) continue;
            uint32_t a = mrow[x];
            if (!a) continue;
            if (ea_scale < 256u) a = (a * ea_scale) >> 8;
            if (!a) continue;
            drow[x] = u->linear_mode
                ? cpu_blend_straight_over_linear(fr, fg, fb_c, (uint8_t)a, drow[x])
                : cpu_blend_straight_over_srgb(fr, fg, fb_c, (uint8_t)a, drow[x]);
        }
    }
}

static void
blit_color_sprite_to_cell(
    uint32_t *fb, unsigned fb_stride,
    int cell_x, int cell_y, int clip_x1, int clip_y1, int clip_x2, int clip_y2,
    const CpuSpriteEntry *sp, const CpuSpriteEntry *fg_mix_sp, uint32_t fg_rgb,
    unsigned cell_w, float eff_alpha, bool linear_mode) {
    if (!sp || !sp->color_straight || sp->min_x >= sp->max_x || sp->min_y >= sp->max_y || eff_alpha <= 0.002f) return;

    int x0 = cell_x + (int)sp->min_x;
    int y0 = cell_y + (int)sp->min_y;
    int x1 = cell_x + (int)sp->max_x;
    int y1 = cell_y + (int)sp->max_y;
    if (x0 < clip_x1) x0 = clip_x1;
    if (y0 < clip_y1) y0 = clip_y1;
    if (x1 > clip_x2) x1 = clip_x2;
    if (y1 > clip_y2) y1 = clip_y2;
    if (x0 >= x1 || y0 >= y1) return;

    const unsigned lx0 = (unsigned)(x0 - cell_x);
    const unsigned lx1 = (unsigned)(x1 - cell_x);
    const unsigned ly0 = (unsigned)(y0 - cell_y);
    const unsigned ly1 = (unsigned)(y1 - cell_y);
    const unsigned span_w = lx1 - lx0;
    const unsigned span_h = ly1 - ly0;
    const uint32_t ea_scale = (uint32_t)(eff_alpha * 256.0f + 0.5f);
    const bool full_ea = (ea_scale >= 256u);
    uint32_t *dst_clip = fb + (size_t)y0 * fb_stride + x0;
    const uint32_t *src_clip = sp->color_straight + (size_t)ly0 * cell_w + lx0;
    const uint8_t *mix_alpha = (fg_mix_sp && fg_mix_sp->alpha) ? (fg_mix_sp->alpha + (size_t)ly0 * cell_w + lx0) : NULL;
    const unsigned fr = (fg_rgb >> 16) & 0xffu, fg_c = (fg_rgb >> 8) & 0xffu, fb_c = fg_rgb & 0xffu;
    const uint32_t opaque_fg = cpu_pack_argb(255, (uint8_t)fr, (uint8_t)fg_c, (uint8_t)fb_c);

    if (linear_mode) {
        // Matches GPU Kitty (shaders.c GPU_FORMAT_SRGB8_ALPHA8 + cell.slang load_text_foreground_color):
        // K (from sprite) and cell_foreground are both in linear light, combined as min(1, K_lin + fg_lin * w)
        // before linear-light SrcOver compositing onto the destination.
        const uint32_t fl_r = cpu_srgb8_to_lin12[fr];
        const uint32_t fl_g = cpu_srgb8_to_lin12[fg_c];
        const uint32_t fl_b = cpu_srgb8_to_lin12[fb_c];
        uint32_t cached_dst = 0u; // alpha=0 sentinel -> never matches an opaque dst
        uint32_t bl_r = 0, bl_g = 0, bl_b = 0;

        for (unsigned y = 0; y < span_h; y++) {
            uint32_t *drow = dst_clip + (size_t)y * fb_stride;
            const uint32_t *srow = src_clip + (size_t)y * cell_w;
            const uint8_t *mrow = mix_alpha ? (mix_alpha + (size_t)y * cell_w) : NULL;
            for (unsigned x = 0; x < span_w; x++) {
                uint32_t px = srow[x];
                uint32_t a = px >> 24;
                if (!a) continue;
                if (!full_ea) {
                    a = (a * ea_scale + 128u) >> 8;
                    if (!a) continue;
                }
                uint32_t w = mrow ? mrow[x] : 0u;
                uint32_t r_lin, g_lin, b_lin;
                if (!w) {
                    if (a == 255u) {
                        drow[x] = 0xff000000u | (px & 0x00ffffffu);
                        continue;
                    }
                    r_lin = cpu_srgb8_to_lin12[(px >> 16) & 0xffu];
                    g_lin = cpu_srgb8_to_lin12[(px >> 8) & 0xffu];
                    b_lin = cpu_srgb8_to_lin12[px & 0xffu];
                } else if (w == 255u && (px & 0x00ffffffu) == 0u) {
                    if (a == 255u) {
                        drow[x] = opaque_fg;
                        continue;
                    }
                    r_lin = fl_r;
                    g_lin = fl_g;
                    b_lin = fl_b;
                } else {
                    r_lin = (uint32_t)cpu_srgb8_to_lin12[(px >> 16) & 0xffu] + cpu_div255_u20(fl_r * w);
                    g_lin = (uint32_t)cpu_srgb8_to_lin12[(px >> 8) & 0xffu] + cpu_div255_u20(fl_g * w);
                    b_lin = (uint32_t)cpu_srgb8_to_lin12[px & 0xffu] + cpu_div255_u20(fl_b * w);
                    if (r_lin > 4095u) r_lin = 4095u;
                    if (g_lin > 4095u) g_lin = 4095u;
                    if (b_lin > 4095u) b_lin = 4095u;
                    if (a == 255u) {
                        drow[x] = cpu_pack_argb(255, cpu_lin12_to_srgb8[r_lin], cpu_lin12_to_srgb8[g_lin], cpu_lin12_to_srgb8[b_lin]);
                        continue;
                    }
                }
                uint32_t d = drow[x];
                if ((d >> 24) == 255u) {
                    if (d != cached_dst) {
                        cached_dst = d;
                        bl_r = cpu_srgb8_to_lin12[(d >> 16) & 0xffu];
                        bl_g = cpu_srgb8_to_lin12[(d >> 8) & 0xffu];
                        bl_b = cpu_srgb8_to_lin12[d & 0xffu];
                    }
                    uint32_t inv = 255u - a;
                    uint32_t out_r = cpu_div255_u20(r_lin * a + bl_r * inv);
                    uint32_t out_g = cpu_div255_u20(g_lin * a + bl_g * inv);
                    uint32_t out_b = cpu_div255_u20(b_lin * a + bl_b * inv);
                    drow[x] = cpu_pack_argb(255, cpu_lin12_to_srgb8[out_r], cpu_lin12_to_srgb8[out_g], cpu_lin12_to_srgb8[out_b]);
                } else {
                    drow[x] = cpu_blend_lin12_over_linear(r_lin, g_lin, b_lin, (uint8_t)a, d);
                }
            }
        }
        return;
    }

    // sRGB blending mode (cpu_render_color_space srgb)
    for (unsigned y = 0; y < span_h; y++) {
        uint32_t *drow = dst_clip + (size_t)y * fb_stride;
        const uint32_t *srow = src_clip + (size_t)y * cell_w;
        const uint8_t *mrow = mix_alpha ? (mix_alpha + (size_t)y * cell_w) : NULL;
        for (unsigned x = 0; x < span_w; x++) {
            uint32_t px = srow[x];
            uint32_t a = px >> 24;
            if (!a) continue;
            if (!full_ea) {
                a = (a * ea_scale + 128u) >> 8;
                if (!a) continue;
            }
            uint32_t w = mrow ? mrow[x] : 0u;
            unsigned r, g, b;
            if (!w) {
                if (a == 255u) {
                    drow[x] = 0xff000000u | (px & 0x00ffffffu);
                    continue;
                }
                r = (px >> 16) & 0xffu;
                g = (px >> 8) & 0xffu;
                b = px & 0xffu;
            } else if (w == 255u && (px & 0x00ffffffu) == 0u) {
                if (a == 255u) {
                    drow[x] = opaque_fg;
                    continue;
                }
                r = fr;
                g = fg_c;
                b = fb_c;
            } else {
                r = ((px >> 16) & 0xffu) + cpu_div255_u16(fr * w);
                g = ((px >> 8) & 0xffu) + cpu_div255_u16(fg_c * w);
                b = (px & 0xffu) + cpu_div255_u16(fb_c * w);
                if (r > 255u) r = 255u;
                if (g > 255u) g = 255u;
                if (b > 255u) b = 255u;
                if (a == 255u) {
                    drow[x] = cpu_pack_argb(255, (uint8_t)r, (uint8_t)g, (uint8_t)b);
                    continue;
                }
            }
            uint32_t d = drow[x];
            if ((d >> 24) == 255u) {
                uint32_t inv = 255u - a;
                uint32_t rb = ((((uint32_t)r << 16) | (uint32_t)b) * a + (d & 0x00ff00ffu) * inv + 0x00800080u);
                rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
                uint32_t gv = cpu_div255_u16((uint32_t)g * a + ((d >> 8) & 0xffu) * inv);
                drow[x] = 0xff000000u | rb | (gv << 8);
            } else {
                drow[x] = cpu_blend_straight_over_srgb((uint8_t)r, (uint8_t)g, (uint8_t)b, (uint8_t)a, d);
            }
        }
    }
}

static void
draw_cell_foreground(
    uint32_t *fb, unsigned fb_stride,
    int cell_x, int cell_y, int clip_x1, int clip_y1, int clip_x2, int clip_y2,
    const ResolvedCell *rc, FONTS_DATA_HANDLE fg_handle,
    const CpuCellUniforms *u, WorkerRampCache *rcache, bool opaque_const_bg) {
    if (rc->skip_text) return;
    const unsigned cw = u->cell_width;
    const CpuSpriteEntry *glyph_sp = rc->glyph_idx ? cpu_sprite_get(fg_handle, rc->glyph_idx) : NULL;

    // 1. Underline (drawn under glyph, honoring descender exclusion mask!)
    const CpuSpriteEntry *ul_sp = rc->underline_idx ? cpu_sprite_get(fg_handle, rc->underline_idx) : NULL;
    if (ul_sp) {
        const uint8_t *excl = (glyph_sp && glyph_sp->has_underline_exclude) ? glyph_sp->underline_exclude : NULL;
        blit_mono_sprite_to_cell(
            fb, fb_stride, cell_x, cell_y, clip_x1, clip_y1, clip_x2, clip_y2,
            ul_sp, cw, rc->dec_rgb, rc->bg_rgb, opaque_const_bg, rc->effective_text_alpha, u, rcache, excl);
    }

    // 2. Main character glyph (color emoji / vg glyph or monochrome)
    if (glyph_sp) {
        const bool ul_overlaps = ul_sp && (glyph_sp->max_y > ul_sp->min_y && glyph_sp->min_y < ul_sp->max_y);
        const bool can_use_ramp = opaque_const_bg && !ul_overlaps;
        if (rc->is_colored_sprite) {
            if (glyph_sp->color_straight) {
                const CpuSpriteEntry *fg_mix_sp = rc->is_fg_mix_sprite ? cpu_sprite_get(fg_handle, rc->glyph_idx + 1u) : NULL;
                blit_color_sprite_to_cell(
                    fb, fb_stride, cell_x, cell_y, clip_x1, clip_y1, clip_x2, clip_y2,
                    glyph_sp, fg_mix_sp, rc->fg_rgb, cw, rc->effective_text_alpha, u->linear_mode);
            } else {
                // Every inked pixel is pure white (0xffffff), e.g. fixed #ffffffXX vg highlight or white emoji.
                // Even with SPRITE_FG_MIX_FLAG, min(1, 1 + fg * w) == 1, so blitting white via mono path is exact.
                blit_mono_sprite_to_cell(
                    fb, fb_stride, cell_x, cell_y, clip_x1, clip_y1, clip_x2, clip_y2,
                    glyph_sp, cw, 0xffffffu, rc->bg_rgb, can_use_ramp, rc->effective_text_alpha, u, rcache, NULL);
            }
        } else {
            blit_mono_sprite_to_cell(
                fb, fb_stride, cell_x, cell_y, clip_x1, clip_y1, clip_x2, clip_y2,
                glyph_sp, cw, rc->fg_rgb, rc->bg_rgb, can_use_ramp, rc->effective_text_alpha, u, rcache, NULL);
        }
    }

    // 3. Strikethrough
    if (rc->strike_idx) {
        const CpuSpriteEntry *st_sp = cpu_sprite_get(fg_handle, rc->strike_idx);
        blit_mono_sprite_to_cell(
            fb, fb_stride, cell_x, cell_y, clip_x1, clip_y1, clip_x2, clip_y2,
            st_sp, cw, rc->fg_rgb, rc->bg_rgb, false, rc->effective_text_alpha, u, rcache, NULL);
    }

    // 4. Foreground cursor (beam / underline / hollow)
    if (rc->cursor_sprite_idx && u->cursor_opacity > 0.002f) {
        const CpuSpriteEntry *cur_sp = cpu_sprite_get(fg_handle, rc->cursor_sprite_idx);
        blit_mono_sprite_to_cell(
            fb, fb_stride, cell_x, cell_y, clip_x1, clip_y1, clip_x2, clip_y2,
            cur_sp, cw, rc->cursor_bg_rgb, rc->bg_rgb, false, u->cursor_opacity, u, rcache, NULL);
    }
}
// }}}

// Multithreaded Row Rendering Job (Fast Opaque Single-Pass & Layered Multi-Pass) {{{
enum { CPU_PASS_BOTH = 0, CPU_PASS_DEFAULT_BG = 1, CPU_PASS_NON_DEFAULT_BG = 2, CPU_PASS_FG_ONLY = 3 };

typedef struct RowRenderJob {
    uint32_t *fb;
    const uint32_t *backdrop_fb;
    unsigned fb_stride;
    unsigned backdrop_stride;
    int vp_left, vp_top, clip_x1, clip_y1, clip_x2, clip_y2;
    int row_offset_px;
    const CpuCellVao *vao;
    const CellGPUData *cells;
    const uint8_t *selection;
    unsigned grid_cols;
    unsigned num_skip_rects;
    uint32_t skip_rects[MAX_SMOOTH_SCROLL_REGIONS][4];
    const CellStyleTable *styles;
    const CpuCellUniforms *u;
    FONTS_DATA_HANDLE fg_handle;
    const unsigned *dirty_rows;
    const CpuDamage *float_base_damage;
    unsigned pass_mode;
    bool full_row_redraw;
    bool blink_changed;
    bool draw_default_bg;
    bool blend_bg_over_existing;
    CpuDamage worker_damage[MAX_WORKERS_FOR_CACHE];
} RowRenderJob;

static void
fill_bg_span(
    uint32_t *fb, unsigned fb_stride,
    int x1, int y1, int x2, int y2,
    uint32_t bg_rgb, float bg_alpha,
    bool blend_over_existing, bool linear_mode) {
    if (x1 >= x2 || y1 >= y2) return;
    const unsigned w = (unsigned)(x2 - x1);
    if (!blend_over_existing) {
        // Direct write (opaque 0xFFRRGGBB or premultiplied ARGB for 32-bit transparent X11 window)
        uint32_t px = cpu_premul_rgb24_alpha(bg_rgb, bg_alpha);
        for (int y = y1; y < y2; y++) {
            cpu_fill_span_u32(fb + (size_t)y * fb_stride + x1, w, px);
        }
    } else if (bg_alpha >= 0.998f) {
        uint32_t px = cpu_pack_rgb_opaque(bg_rgb);
        for (int y = y1; y < y2; y++) {
            cpu_fill_span_u32(fb + (size_t)y * fb_stride + x1, w, px);
        }
    } else if (bg_alpha > 0.002f) {
        uint8_t r = (uint8_t)((bg_rgb >> 16) & 0xffu);
        uint8_t g = (uint8_t)((bg_rgb >> 8) & 0xffu);
        uint8_t b = (uint8_t)(bg_rgb & 0xffu);
        uint8_t a = (uint8_t)(bg_alpha * 255.0f + 0.5f);
        if (linear_mode) {
            for (int y = y1; y < y2; y++) {
                cpu_blend_span_const_linear(fb + (size_t)y * fb_stride + x1, w, r, g, b, a);
            }
        } else {
            uint32_t premul = cpu_premul_srgb_argb(a, r, g, b);
            for (int y = y1; y < y2; y++) {
                cpu_blend_span_const_srgb(fb + (size_t)y * fb_stride + x1, w, premul);
            }
        }
    }
}

static inline bool
cell_is_dirty_on_row(const CpuCellVao *v, const CpuCellUniforms *u, unsigned row, unsigned col, bool full_row) {
    if (full_row || !v->has_prev) return true;
    const size_t idx = (size_t)row * (size_t)v->columns + col;
    if (memcmp(&v->cells[idx], &v->prev_cells[idx], sizeof(CellGPUData)) != 0) return true;
    if (v->selection[idx] != v->prev_selection[idx]) return true;
    // Check old or new cursor occupancy
    if (col >= u->cursor_x1 && col <= u->cursor_x2 && row >= u->cursor_y1 && row <= u->cursor_y2) return true;
    if (col >= v->prev_u.cursor_x1 && col <= v->prev_u.cursor_x2 && row >= v->prev_u.cursor_y1 && row <= v->prev_u.cursor_y2) return true;
    return false;
}

static inline bool
cell_blinks(const CellStyleTable *styles, const CellGPUData *cell) {
    return style_table_get(styles, cell->style_and_mark >> CELL_GPU_STYLE_SHIFT)->attrs.blink;
}

static inline bool
cell_needs_draw(const RowRenderJob *job, unsigned row, unsigned col) {
    if (cell_is_dirty_on_row(job->vao, job->u, row, col, job->full_row_redraw)) return true;
    if (job->blink_changed && cell_blinks(job->styles, job->cells + (size_t)row * job->grid_cols + col)) return true;
    if (job->float_base_damage && job->float_base_damage->count > 0) {
        const int cx1 = job->vp_left + (int)(col * job->u->cell_width);
        const int cy1 = job->vp_top + (int)(row * job->u->cell_height) + job->row_offset_px;
        CpuRect cr = {cx1, cy1, cx1 + (int)job->u->cell_width, cy1 + (int)job->u->cell_height};
        if (cpu_damage_intersects(job->float_base_damage, cr)) return true;
    }
    return false;
}

static inline bool
cell_is_skipped(const RowRenderJob *job, unsigned row, unsigned col) {
    for (unsigned i = 0; i < job->num_skip_rects; i++) {
        const uint32_t *r = job->skip_rects[i];
        if (col >= r[0] && col < r[2] && row >= r[1] && row < r[3]) return true;
    }
    return false;
}

static void
render_rows_worker(unsigned idx_start, unsigned idx_end, unsigned worker_id, void *ctx) {
    RowRenderJob *job = (RowRenderJob *)ctx;
    const CpuCellVao *v = job->vao;
    const CellStyleTable *styles = job->styles;
    const CpuCellUniforms *u = job->u;
    const unsigned cols = job->grid_cols;
    const unsigned cw = u->cell_width;
    const unsigned ch = u->cell_height;
    WorkerRampCache *rcache = worker_id < MAX_WORKERS_FOR_CACHE ? &worker_ramps[worker_id] : NULL;
    CpuDamage *wdmg = worker_id < MAX_WORKERS_FOR_CACHE ? &job->worker_damage[worker_id] : NULL;

    for (unsigned di = idx_start; di < idx_end; di++) {
        const unsigned row = job->dirty_rows[di];
        const int cell_y = job->vp_top + (int)(row * ch) + job->row_offset_px;
        int ry1 = cell_y < job->clip_y1 ? job->clip_y1 : cell_y;
        int ry2 = (cell_y + (int)ch) > job->clip_y2 ? job->clip_y2 : (cell_y + (int)ch);
        if (ry1 >= ry2) continue;

        const CellGPUData *row_cells = job->cells + (size_t)row * cols;
        const uint8_t *row_sel = job->selection + (size_t)row * cols;

        if (job->pass_mode == CPU_PASS_BOTH) {
            // Fast path: coalesce contiguous dirty cells with identical background into ONE span fill,
            // resolving each dirty cell only ONCE into a small stack batch!
            ResolvedCell batch[256];
            ResolvedCell next_rc;
            bool have_next = false;
            unsigned col = 0;
            while (col < cols) {
                if (have_next) {
                    batch[0] = next_rc;
                    have_next = false;
                } else {
                    if (cell_is_skipped(job, row, col) || !cell_needs_draw(job, row, col)) {
                        col++;
                        continue;
                    }
                    resolve_cell(&row_cells[col], styles, row_sel[col], row, col, u, v->color_table, job->fg_handle, true, &batch[0]);
                }

                // Extend a contiguous dirty run sharing the same resolved background (capped at 256 per batch)
                const bool draw_bg_first = !(batch[0].has_default_bg && !job->draw_default_bg);
                unsigned run_len = 1u;

                while (col + run_len < cols && run_len < 256u &&
                       !cell_is_skipped(job, row, col + run_len) &&
                       cell_needs_draw(job, row, col + run_len)) {
                    ResolvedCell *next = &batch[run_len];
                    resolve_cell(&row_cells[col + run_len], styles, row_sel[col + run_len], row, col + run_len, u, v->color_table, job->fg_handle, true, next);
                    bool draw_bg_next = !(next->has_default_bg && !job->draw_default_bg);
                    if (draw_bg_next != draw_bg_first || next->bg_rgb != batch[0].bg_rgb || fabsf(next->bg_alpha - batch[0].bg_alpha) > 1e-4f) {
                        next_rc = *next;
                        have_next = true;
                        break;
                    }
                    run_len++;
                }

                const unsigned run_end = col + run_len;
                int rx1 = job->vp_left + (int)(col * cw);
                int rx2 = job->vp_left + (int)(run_end * cw);
                if (rx1 < job->clip_x1) rx1 = job->clip_x1;
                if (rx2 > job->clip_x2) rx2 = job->clip_x2;

                const bool opaque_const_bg = draw_bg_first && batch[0].bg_alpha >= 0.998f;
                if (rx1 < rx2 && job->backdrop_fb && !opaque_const_bg) {
                    const size_t span_bytes = (size_t)(rx2 - rx1) * sizeof(uint32_t);
                    for (int y = ry1; y < ry2; y++) {
                        memcpy(
                            job->fb + (size_t)y * job->fb_stride + rx1,
                            job->backdrop_fb + (size_t)y * job->backdrop_stride + rx1,
                            span_bytes);
                    }
                }
                if (draw_bg_first && rx1 < rx2) {
                    fill_bg_span(job->fb, job->fb_stride, rx1, ry1, rx2, ry2, batch[0].bg_rgb, batch[0].bg_alpha, job->blend_bg_over_existing, u->linear_mode);
                }

                for (unsigned i = 0; i < run_len; i++) {
                    if (!batch[i].skip_text) {
                        int cx = job->vp_left + (int)((col + i) * cw);
                        draw_cell_foreground(
                            job->fb, job->fb_stride, cx, cell_y, job->clip_x1, job->clip_y1, job->clip_x2, job->clip_y2,
                            &batch[i], job->fg_handle, u, rcache, opaque_const_bg);
                    }
                }

                if (wdmg && rx1 < rx2) cpu_damage_add(wdmg, rx1, ry1, rx2, ry2);
                col = run_end;
            }
        } else if (job->pass_mode == CPU_PASS_DEFAULT_BG || job->pass_mode == CPU_PASS_NON_DEFAULT_BG) {
            const bool want_default = (job->pass_mode == CPU_PASS_DEFAULT_BG);
            unsigned col = 0;
            while (col < cols) {
                if (cell_is_skipped(job, row, col) || !cell_needs_draw(job, row, col)) {
                    col++;
                    continue;
                }
                ResolvedCell first_rc;
                resolve_cell(&row_cells[col], styles, row_sel[col], row, col, u, v->color_table, job->fg_handle, false, &first_rc);
                if (first_rc.has_default_bg != want_default) {
                    col++;
                    continue;
                }
                unsigned run_end = col + 1u;
                while (run_end < cols &&
                       !cell_is_skipped(job, row, run_end) &&
                       cell_needs_draw(job, row, run_end)) {
                    ResolvedCell next_rc;
                    resolve_cell(&row_cells[run_end], styles, row_sel[run_end], row, run_end, u, v->color_table, job->fg_handle, false, &next_rc);
                    if (next_rc.has_default_bg != want_default || next_rc.bg_rgb != first_rc.bg_rgb || fabsf(next_rc.bg_alpha - first_rc.bg_alpha) > 1e-4f) break;
                    run_end++;
                }
                int rx1 = job->vp_left + (int)(col * cw);
                int rx2 = job->vp_left + (int)(run_end * cw);
                if (rx1 < job->clip_x1) rx1 = job->clip_x1;
                if (rx2 > job->clip_x2) rx2 = job->clip_x2;
                if (rx1 < rx2) {
                    fill_bg_span(job->fb, job->fb_stride, rx1, ry1, rx2, ry2, first_rc.bg_rgb, first_rc.bg_alpha, job->blend_bg_over_existing, u->linear_mode);
                    if (wdmg) cpu_damage_add(wdmg, rx1, ry1, rx2, ry2);
                }
                col = run_end;
            }
        } else {
            // CPU_PASS_FG_ONLY
            for (unsigned c = 0; c < cols; c++) {
                if (cell_is_skipped(job, row, c) || !cell_needs_draw(job, row, c)) continue;
                ResolvedCell rc;
                resolve_cell(&row_cells[c], styles, row_sel[c], row, c, u, v->color_table, job->fg_handle, true, &rc);
                if (!rc.skip_text) {
                    int cx = job->vp_left + (int)(c * cw);
                    draw_cell_foreground(
                        job->fb, job->fb_stride, cx, cell_y, job->clip_x1, job->clip_y1, job->clip_x2, job->clip_y2,
                        &rc, job->fg_handle, u, rcache, false);
                    int rx1 = cx < job->clip_x1 ? job->clip_x1 : cx;
                    int rx2 = (cx + (int)cw) > job->clip_x2 ? job->clip_x2 : (cx + (int)cw);
                    if (wdmg && rx1 < rx2) cpu_damage_add(wdmg, rx1, ry1, rx2, ry2);
                }
            }
        }
    }
}

static void
dispatch_row_pass(RowRenderJob *job, unsigned num_dirty, CpuDamage *target_damage, unsigned fb_w, unsigned fb_h) {
    if (num_dirty == 0) return;
    unsigned wc = cpu_workers_count();
    if (wc > MAX_WORKERS_FOR_CACHE) wc = MAX_WORKERS_FOR_CACHE;
    for (unsigned i = 0; i < wc; i++) cpu_damage_reset(&job->worker_damage[i]);
    cpu_workers_run_rows(num_dirty, render_rows_worker, job);
    if (target_damage) {
        for (unsigned i = 0; i < wc; i++) {
            cpu_damage_merge(target_damage, &job->worker_damage[i], (int)fb_w, (int)fb_h);
        }
    }
}

// Smooth scroll regions (OSC 2254) {{{
static inline CpuRect
smooth_scroll_region_rect_cpu(int vp_left, int vp_top, unsigned cw, unsigned ch, const SmoothScrollRenderRegion *r) {
    const int rx = vp_left + (int)(r->left * cw);
    const int ry = vp_top + (int)(r->top * ch) + MAX(0, r->y_offset);
    return (CpuRect){rx, ry, rx + (int)(r->width * cw), ry + (int)(r->height * ch)};
}

static uint64_t
hash_smooth_scroll_render(const SmoothScrollRender *ssr) {
    if (!ssr || !ssr->count) return 0;
    struct {
        unsigned count, num_strip_cells;
    } hdr = {ssr->count, ssr->num_strip_cells};
    uint64_t h = XXH3_64bits(&hdr, sizeof(hdr));
    for (unsigned i = 0; i < ssr->count; i++) {
        const SmoothScrollRenderRegion *r = ssr->regions + i;
        struct {
            uint32_t id;
            index_type left, top, width, height;
            int offset, y_offset;
            uint8_t horizontal, uses_history;
            unsigned base_cell;
        } rd = {
            r->id, r->left, r->top, r->width, r->height,
            r->offset, r->y_offset,
            r->horizontal ? 1u : 0u, r->uses_history ? 1u : 0u,
            r->base_cell,
        };
        h = XXH3_64bits_withSeed(&rd, sizeof(rd), h);
    }
    return h ? h : 1ull;
}

static void
dispatch_cells_with_smooth_scroll(
    RowRenderJob *job,
    unsigned num_dirty,
    const Screen *screen,
    const SmoothScrollRender *ssr,
    CpuDamage *target_damage,
    unsigned fb_w,
    unsigned fb_h) {
    dispatch_row_pass(job, num_dirty, target_damage, fb_w, fb_h);
    if (!ssr || !ssr->num_strip_cells) return;

    const CpuCellVao *v = job->vao;
    const CpuCellUniforms *base_u = job->u;
    const unsigned cw = base_u->cell_width;
    const unsigned ch = base_u->cell_height;
    const unsigned screen_row_off = pixel_scroll_enabled(screen) ? 1u : 0u;
    const CpuRect base_clip = {job->clip_x1, job->clip_y1, job->clip_x2, job->clip_y2};

    for (unsigned i = 0; i < ssr->count; i++) {
        const SmoothScrollRenderRegion *r = ssr->regions + i;
        if (!smooth_scroll_render_region_is_shifted(r)) continue;
        const unsigned sw = smooth_scroll_render_region_strip_width(r);
        const unsigned sh = smooth_scroll_render_region_strip_height(r);
        const size_t strip_cells = (size_t)sw * (size_t)sh;
        if (!sw || !sh || (size_t)r->base_cell + strip_cells > v->cell_cap || (size_t)r->base_cell + strip_cells > v->sel_cap) continue;

        const CpuRect reg_rect = smooth_scroll_region_rect_cpu(job->vp_left, job->vp_top, cw, ch, r);
        const CpuRect reg_clip = cpu_rect_intersect(reg_rect, base_clip);
        if (cpu_rect_is_empty(reg_clip)) continue;

        CpuCellUniforms reg_u = *base_u;
        reg_u.columns = sw;
        reg_u.lines = r->height;
        reg_u.row_offset = r->horizontal ? 0.f : ((float)r->offset / (float)MAX(1u, ch) - 1.f);

        const unsigned strip_x = r->horizontal ? 1u : 0u;
        const unsigned strip_y = r->horizontal ? 0u : 1u;
        const bool cursor_valid = (base_u->cursor_x1 <= base_u->cursor_x2 && base_u->cursor_y1 <= base_u->cursor_y2);
        const bool has_cursor = cursor_valid &&
                                base_u->cursor_x1 >= r->left && base_u->cursor_x2 < r->left + r->width &&
                                base_u->cursor_y1 >= r->top + screen_row_off && base_u->cursor_y2 < r->top + r->height + screen_row_off;
        if (has_cursor) {
            reg_u.cursor_x1 = base_u->cursor_x1 - r->left + strip_x;
            reg_u.cursor_x2 = base_u->cursor_x2 - r->left + strip_x;
            reg_u.cursor_y1 = (base_u->cursor_y1 - screen_row_off) - r->top + strip_y;
            reg_u.cursor_y2 = (base_u->cursor_y2 - screen_row_off) - r->top + strip_y;
        } else {
            reg_u.cursor_x1 = sw + 1u;
            reg_u.cursor_x2 = sw;
            reg_u.cursor_y1 = sh + 1u;
            reg_u.cursor_y2 = sh;
        }

        unsigned stack_rows[512];
        unsigned *strip_rows = sh <= 512u ? stack_rows : malloc(sh * sizeof(unsigned));
        if (!strip_rows) fatal("Out of memory allocating smooth scroll strip rows");
        for (unsigned sr = 0; sr < sh; sr++) strip_rows[sr] = sr;

        RowRenderJob strip_job = *job;
        strip_job.vp_left = r->horizontal ? (reg_rect.x1 - (int)cw + r->offset) : reg_rect.x1;
        strip_job.vp_top = reg_rect.y1;
        strip_job.clip_x1 = reg_clip.x1;
        strip_job.clip_y1 = reg_clip.y1;
        strip_job.clip_x2 = reg_clip.x2;
        strip_job.clip_y2 = reg_clip.y2;
        strip_job.row_offset_px = r->horizontal ? 0 : (r->offset - (int)ch);
        strip_job.cells = v->cells + r->base_cell;
        strip_job.selection = v->selection + r->base_cell;
        strip_job.grid_cols = sw;
        strip_job.num_skip_rects = 0;
        strip_job.u = &reg_u;
        strip_job.dirty_rows = strip_rows;
        strip_job.full_row_redraw = true;

        dispatch_row_pass(&strip_job, sh, target_damage, fb_w, fb_h);
        if (strip_rows != stack_rows) free(strip_rows);
    }
}

static void
draw_graphics_layer_cpu(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    unsigned cw, unsigned ch,
    const GraphicsRenderData *grd, const SmoothScrollRender *ssr,
    unsigned start, unsigned count,
    const uint32_t *color_table, float extra_alpha,
    const CpuRect *base_clip, bool linear_mode, bool bilinear,
    CpuDamage *damage) {
    if (!count || cpu_rect_is_empty(*base_clip)) return;
    if (!grd->num_of_smooth_scroll_refs || !ssr || !ssr->count) {
        cpu_draw_graphics_range(
            fb, fb_w, fb_h, fb_stride, vp_left, vp_top, vp_w, vp_h,
            grd->images, start, count, color_table, extra_alpha, base_clip, linear_mode, bilinear);
        if (damage) cpu_damage_add(damage, base_clip->x1, base_clip->y1, base_clip->x2, base_clip->y2);
        return;
    }
    const ImageRenderData *data = grd->images;
    const unsigned end = start + count;
    for (unsigned run_start = start; run_start < end;) {
        const uint8_t region = data[run_start].smooth_scroll_region;
        unsigned run_end = run_start + 1u;
        while (run_end < end && data[run_end].smooth_scroll_region == region) run_end++;
        CpuRect clip = *base_clip;
        if (region && region <= ssr->count) {
            const SmoothScrollRenderRegion *r = ssr->regions + region - 1u;
            CpuRect reg_rect = smooth_scroll_region_rect_cpu(vp_left, vp_top, cw, ch, r);
            if (r->uses_history) {
                // Images in scrollback above the region remain visible when scrolled back
                reg_rect.y1 = vp_top;
            }
            clip = cpu_rect_intersect(clip, reg_rect);
        }
        if (!cpu_rect_is_empty(clip)) {
            cpu_draw_graphics_range(
                fb, fb_w, fb_h, fb_stride, vp_left, vp_top, vp_w, vp_h,
                data, run_start, run_end - run_start, color_table, extra_alpha, &clip, linear_mode, bilinear);
            if (damage) cpu_damage_add(damage, clip.x1, clip.y1, clip.x2, clip.y2);
        }
        run_start = run_end;
    }
}
// }}}
// }}}

// Dynamic scroll-band detection + contiguous memmove pixel scrolling {{{
static bool
try_scroll_blit_optimization(
    CpuCellVao *v,
    const CpuCellUniforms *u,
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    int row_off_px,
    CpuDamage *damage) {
    const unsigned lines = u->lines;
    const unsigned cols = u->columns;
    const unsigned ch = u->cell_height;
    if (!v->has_prev || lines < 6u || !ch || v->render_lines != v->prev_render_lines) return false;
    if (vp_left < 0 || vp_top < 0 || vp_w <= 0 || vp_h <= 0 || vp_left + vp_w > (int)fb_w || vp_top + vp_h > (int)fb_h) return false;

    // Support both alt-screen (render_lines == lines, row_off_px == 0) and
    // main-screen pixel-scroll overscan (render_lines == lines + 1, row_off_px == -cell_height).
    unsigned render_off = 0;
    if (v->render_lines == lines && row_off_px == 0) {
        render_off = 0;
    } else if (v->render_lines == lines + 1u && row_off_px == -(int)ch) {
        render_off = 1u;
    } else {
        return false;
    }

    const uint64_t *cur_h = v->cur_row_hashes + render_off;
    const uint64_t *prev_h = v->prev_row_hashes + render_off;

    // Quick abort: if fewer than 4 visible rows actually changed, no scroll-blit needed!
    unsigned changed_rows = 0;
    for (unsigned r = 0; r < lines; r++) {
        if (cur_h[r] != prev_h[r]) changed_rows++;
    }
    const unsigned min_saved = MAX(4u, lines / 4u);
    if (changed_rows < min_saved) return false;

    // Candidate scroll deltas: try small interactive scrolls first (+1, -1, +2, -2, ...)
    const int max_delta = (int)(lines / 2u);
    int best_delta = 0;
    unsigned best_start = 0, best_len = 0, best_saved = 0;

    for (int mag = 1; mag <= max_delta; mag++) {
        for (int sign = 0; sign < 2; sign++) {
            int delta = sign == 0 ? mag : -mag; // cur[r] == prev[r + delta]
            unsigned cur_start = 0, cur_len = 0, cur_saved = 0;
            for (unsigned r = 0; r < lines; r++) {
                int pr = (int)r + delta;
                bool match = false;
                bool saves_work = false;
                if (pr >= 0 && pr < (int)lines) {
                    if (cur_h[r] == prev_h[pr]) {
                        match = true;
                        saves_work = (cur_h[r] != prev_h[r]);
                    } else if (
                        ((r + render_off) >= u->cursor_y1 && (r + render_off) <= u->cursor_y2) ||
                        (((unsigned)pr + render_off) >= v->prev_u.cursor_y1 && ((unsigned)pr + render_off) <= v->prev_u.cursor_y2)) {
                        // Allow cursor row inside the scroll band to keep the band contiguous
                        match = (cur_len > 0);
                    }
                }
                if (match) {
                    if (cur_len == 0) {
                        cur_start = r;
                        cur_saved = 0;
                    }
                    cur_len++;
                    if (saves_work) cur_saved++;
                    if (cur_saved > best_saved || (cur_saved == best_saved && cur_len > best_len)) {
                        best_saved = cur_saved;
                        best_len = cur_len;
                        best_start = cur_start;
                        best_delta = delta;
                    }
                } else {
                    cur_len = 0;
                    cur_saved = 0;
                }
            }
            if (best_saved + (unsigned)mag + 2u >= changed_rows && best_saved >= min_saved) goto found;
        }
    }

found:
    if (best_delta == 0 || best_saved < min_saved || best_len < MAX(4u, lines / 3u)) return false;

    // Trim unchanged leading/trailing rows from the band so we don't needlessly memmove stationary blank edges
    while (best_len > 0 && cur_h[best_start] == prev_h[best_start]) {
        best_start++;
        best_len--;
    }
    while (best_len > 0 && cur_h[best_start + best_len - 1u] == prev_h[best_start + best_len - 1u]) {
        best_len--;
    }
    if (best_len < min_saved) return false;

    // Perform pixel shift of [best_start .. best_start + best_len) from prev_row = r + best_delta -> dst_row = r
    const int dst_y = vp_top + (int)(best_start * ch);
    const int src_y = vp_top + (int)(((int)best_start + best_delta) * (int)ch);
    const int band_h = (int)(best_len * ch);
    if (dst_y < 0 || src_y < 0 || dst_y + band_h > vp_top + vp_h || src_y + band_h > vp_top + vp_h ||
        dst_y + band_h > (int)fb_h || src_y + band_h > (int)fb_h) return false;

    if (vp_left == 0 && (unsigned)vp_w == fb_stride) {
        // Full-width single-window fast path: ONE contiguous AVX2/ERMS memmove!
        memmove(
            fb + (size_t)dst_y * fb_stride,
            fb + (size_t)src_y * fb_stride,
            (size_t)band_h * (size_t)fb_stride * sizeof(uint32_t));
    } else if (best_delta > 0) {
        // Scrolling up: copy top-to-bottom
        for (int y = 0; y < band_h; y++) {
            memmove(
                fb + (size_t)(dst_y + y) * fb_stride + vp_left,
                fb + (size_t)(src_y + y) * fb_stride + vp_left,
                (size_t)vp_w * sizeof(uint32_t));
        }
    } else {
        // Scrolling down: copy bottom-to-top
        for (int y = band_h - 1; y >= 0; y--) {
            memmove(
                fb + (size_t)(dst_y + y) * fb_stride + vp_left,
                fb + (size_t)(src_y + y) * fb_stride + vp_left,
                (size_t)vp_w * sizeof(uint32_t));
        }
    }

    // Shift shadow arrays identically (in render_lines coordinates, offset by render_off)
    const unsigned arr_start = render_off + best_start;
    const unsigned arr_end = arr_start + best_len;
    const int src_arr_start = (int)arr_start + best_delta;
    const int src_arr_end = (int)arr_end + best_delta;
    memmove(
        v->prev_cells + (size_t)arr_start * cols,
        v->prev_cells + (size_t)src_arr_start * cols,
        (size_t)best_len * cols * sizeof(CellGPUData));
    memmove(
        v->prev_selection + (size_t)arr_start * cols,
        v->prev_selection + (size_t)src_arr_start * cols,
        (size_t)best_len * cols);
    memmove(
        v->prev_row_hashes + arr_start,
        v->prev_row_hashes + (size_t)src_arr_start,
        (size_t)best_len * sizeof(uint64_t));

    // Poison exact shadow cells for any moved old-cursor pixels, any unoverwritten old-cursor
    // pixels, and any new-cursor cells overwritten by the memmove so cursor erasure/drawing
    // is guaranteed bit-exact without redrawing unaffected cells.
#define POISON_CELL_SPAN(ry, cx1, cx2) do { \
    unsigned _ry = (ry); \
    if (_ry < v->render_lines) { \
        v->prev_row_hashes[_ry] = ~v->cur_row_hashes[_ry]; \
        unsigned _c1 = (cx1), _c2 = MIN((cx2), cols - 1u); \
        for (unsigned _cx = _c1; _cx <= _c2; _cx++) { \
            v->prev_selection[(size_t)_ry * cols + _cx] |= 0x80u; \
        } \
    } \
} while (0)

    if (v->prev_u.cursor_y1 <= v->prev_u.cursor_y2 && v->prev_u.cursor_x1 <= v->prev_u.cursor_x2) {
        for (unsigned cy = v->prev_u.cursor_y1; cy <= v->prev_u.cursor_y2 && cy < v->render_lines; cy++) {
            if ((int)cy >= src_arr_start && (int)cy < src_arr_end) {
                POISON_CELL_SPAN((unsigned)((int)cy - best_delta), v->prev_u.cursor_x1, v->prev_u.cursor_x2);
            }
            if (cy < arr_start || cy >= arr_end) {
                POISON_CELL_SPAN(cy, v->prev_u.cursor_x1, v->prev_u.cursor_x2);
            }
        }
    }
    if (u->cursor_y1 <= u->cursor_y2 && u->cursor_x1 <= u->cursor_x2) {
        for (unsigned cy = u->cursor_y1; cy <= u->cursor_y2 && cy < v->render_lines; cy++) {
            if (cy >= arr_start && cy < arr_end) {
                POISON_CELL_SPAN(cy, u->cursor_x1, u->cursor_x2);
            }
        }
    }
#undef POISON_CELL_SPAN

    if (damage) cpu_damage_add(damage, vp_left, dst_y, vp_left + vp_w, dst_y + band_h);
    return true;
}
// }}}

static inline void
restore_backdrop_rect(
    uint32_t *fb, unsigned fb_stride,
    const uint32_t *backdrop_fb, unsigned backdrop_stride,
    int x1, int y1, int x2, int y2) {
    if (!backdrop_fb || x1 >= x2 || y1 >= y2) return;
    const size_t row_bytes = (size_t)(x2 - x1) * sizeof(uint32_t);
    for (int y = y1; y < y2; y++) {
        memcpy(fb + (size_t)y * fb_stride + x1, backdrop_fb + (size_t)y * backdrop_stride + x1, row_bytes);
    }
}

// Compensatory window padding (PADDING_FILL_NEIGHBORING_CELL) {{{
static void
draw_window_padding_cpu(
    const CpuCellVao *v, const CellStyleTable *styles, const CpuCellUniforms *u,
    uint32_t *fb, const uint32_t *backdrop_fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride, unsigned backdrop_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    unsigned cl, unsigned ct, unsigned cr, unsigned cb,
    bool blend_over, CpuDamage *damage) {
    if (OPT(padding_fill_strategy) != PADDING_FILL_NEIGHBORING_CELL || !(cl | ct | cr | cb)) return;
    if (!v->cells || !u->columns || !u->lines) return;
    const unsigned render_off = (v->render_lines > u->lines) ? 1u : 0u;
    const unsigned top_row = render_off;
    const unsigned bot_row = render_off + u->lines - 1u;
    const unsigned cw = u->cell_width, ch = u->cell_height;

    if (ct) {
        int y1 = MAX(0, vp_top - (int)ct), y2 = MIN((int)fb_h, vp_top);
        for (unsigned c = 0; c < u->columns; c++) {
            ResolvedCell rc;
            size_t idx = (size_t)top_row * u->columns + c;
            resolve_cell(&v->cells[idx], styles, v->selection[idx], top_row, c, u, v->color_table, NULL, false, &rc);
            int x1 = MAX(0, vp_left + (int)(c * cw));
            int x2 = MIN((int)fb_w, vp_left + (int)((c + 1u) * cw));
            if (backdrop_fb && rc.bg_alpha < 0.998f) restore_backdrop_rect(fb, fb_stride, backdrop_fb, backdrop_stride, x1, y1, x2, y2);
            fill_bg_span(fb, fb_stride, x1, y1, x2, y2, rc.bg_rgb, rc.bg_alpha, blend_over, u->linear_mode);
        }
        if (damage) cpu_damage_add(damage, vp_left, y1, vp_left + vp_w, y2);
    }
    if (cb) {
        int y1 = MAX(0, vp_top + vp_h), y2 = MIN((int)fb_h, vp_top + vp_h + (int)cb);
        for (unsigned c = 0; c < u->columns; c++) {
            ResolvedCell rc;
            size_t idx = (size_t)bot_row * u->columns + c;
            resolve_cell(&v->cells[idx], styles, v->selection[idx], bot_row, c, u, v->color_table, NULL, false, &rc);
            int x1 = MAX(0, vp_left + (int)(c * cw));
            int x2 = MIN((int)fb_w, vp_left + (int)((c + 1u) * cw));
            if (backdrop_fb && rc.bg_alpha < 0.998f) restore_backdrop_rect(fb, fb_stride, backdrop_fb, backdrop_stride, x1, y1, x2, y2);
            fill_bg_span(fb, fb_stride, x1, y1, x2, y2, rc.bg_rgb, rc.bg_alpha, blend_over, u->linear_mode);
        }
        if (damage) cpu_damage_add(damage, vp_left, y1, vp_left + vp_w, y2);
    }
    if (cl) {
        int x1 = MAX(0, vp_left - (int)cl), x2 = MIN((int)fb_w, vp_left);
        for (unsigned r = 0; r < u->lines; r++) {
            ResolvedCell rc;
            size_t idx = (size_t)(top_row + r) * u->columns;
            resolve_cell(&v->cells[idx], styles, v->selection[idx], top_row + r, 0, u, v->color_table, NULL, false, &rc);
            int y1 = MAX(0, (r == 0 ? vp_top - (int)ct : vp_top + (int)(r * ch)));
            int y2 = MIN((int)fb_h, (r == u->lines - 1u ? vp_top + vp_h + (int)cb : vp_top + (int)((r + 1u) * ch)));
            if (backdrop_fb && rc.bg_alpha < 0.998f) restore_backdrop_rect(fb, fb_stride, backdrop_fb, backdrop_stride, x1, y1, x2, y2);
            fill_bg_span(fb, fb_stride, x1, y1, x2, y2, rc.bg_rgb, rc.bg_alpha, blend_over, u->linear_mode);
        }
        if (damage) cpu_damage_add(damage, x1, vp_top - (int)ct, x2, vp_top + vp_h + (int)cb);
    }
    if (cr) {
        int x1 = MAX(0, vp_left + vp_w), x2 = MIN((int)fb_w, vp_left + vp_w + (int)cr);
        for (unsigned r = 0; r < u->lines; r++) {
            ResolvedCell rc;
            size_t idx = (size_t)(top_row + r) * u->columns + (u->columns - 1u);
            resolve_cell(&v->cells[idx], styles, v->selection[idx], top_row + r, u->columns - 1u, u, v->color_table, NULL, false, &rc);
            int y1 = MAX(0, (r == 0 ? vp_top - (int)ct : vp_top + (int)(r * ch)));
            int y2 = MIN((int)fb_h, (r == u->lines - 1u ? vp_top + vp_h + (int)cb : vp_top + (int)((r + 1u) * ch)));
            if (backdrop_fb && rc.bg_alpha < 0.998f) restore_backdrop_rect(fb, fb_stride, backdrop_fb, backdrop_stride, x1, y1, x2, y2);
            fill_bg_span(fb, fb_stride, x1, y1, x2, y2, rc.bg_rgb, rc.bg_alpha, blend_over, u->linear_mode);
        }
        if (damage) cpu_damage_add(damage, x1, vp_top - (int)ct, x2, vp_top + vp_h + (int)cb);
    }
}
// }}}

static uint64_t
hash_graphics_state(const GraphicsRenderData *grd, WindowLogoRenderData *wl, int vp_left, int vp_top, int vp_w, int vp_h, CpuRect *bbox_out) {
    CpuRect bbox = {0, 0, 0, 0};
    struct {
        size_t count, below, neg, pos, ssr_refs;
    } hdr = {grd->count, grd->num_of_below_refs, grd->num_of_negative_refs, grd->num_of_positive_refs, grd->num_of_smooth_scroll_refs};
    uint64_t h = XXH3_64bits(&hdr, sizeof(hdr));
    for (size_t i = 0; i < grd->count; i++) {
        const ImageRenderData *rd = grd->images + i;
        h = XXH3_64bits_withSeed(rd, sizeof(*rd), h);
        CpuTexture *t = cpu_texture_find(rd->texture_id);
        uint64_t tgen = t ? t->generation : 0;
        h ^= (tgen * 0x9e3779b97f4a7c15ull);
        int x1 = vp_left + (int)floorf((rd->dest_rect.left + 1.0f) * 0.5f * (float)vp_w);
        int x2 = vp_left + (int)ceilf((rd->dest_rect.right + 1.0f) * 0.5f * (float)vp_w);
        int y1 = vp_top + (int)floorf((rd->dest_rect.top + 1.0f) * 0.5f * (float)vp_h);
        int y2 = vp_top + (int)ceilf((rd->dest_rect.bottom + 1.0f) * 0.5f * (float)vp_h);
        bbox = cpu_rect_union(bbox, (CpuRect){x1, y1, x2, y2});
    }
    if (wl && wl->instance) {
        gpu_texture_t lid = wl->instance->texture_id;
        h = XXH3_64bits_withSeed(&lid, sizeof(lid), h);
        bbox = (CpuRect){vp_left, vp_top, vp_left + vp_w, vp_top + vp_h};
    }
    *bbox_out = bbox;
    return h;
}

static bool
uniforms_require_full_redraw(const CpuCellUniforms *a, const CpuCellUniforms *b) {
    // Cursor position & opacity changes are handled per-cell without full redraw!
    if (a->default_fg != b->default_fg) return true;
    if (memcmp(a->bg_colors, b->bg_colors, sizeof(a->bg_colors)) != 0) return true;
    if (memcmp(a->bg_opacities, b->bg_opacities, sizeof(a->bg_opacities)) != 0) return true;
    if (a->highlight_fg != b->highlight_fg || a->highlight_bg != b->highlight_bg) return true;
    if (a->url_color != b->url_color || a->url_style != b->url_style || a->inverted != b->inverted) return true;
    if (a->columns != b->columns || a->lines != b->lines || a->cell_width != b->cell_width || a->cell_height != b->cell_height) return true;
    if (fabsf(a->inactive_text_alpha - b->inactive_text_alpha) > 1e-4f) return true;
    if (fabsf(a->row_offset - b->row_offset) > 1e-4f) return true;
    if (fabsf(a->dim_opacity - b->dim_opacity) > 1e-4f) return true;
    if (a->fg_override_algo != b->fg_override_algo || fabsf(a->fg_override_threshold - b->fg_override_threshold) > 1e-4f) return true;
    if (a->linear_mode != b->linear_mode || a->old_gamma != b->old_gamma) return true;
    if (a->color_table_hash != b->color_table_hash) return true;
    if (a->style_generation != b->style_generation) return true;
    return false;
}

void
cpu_draw_cells(
    const WindowRenderData *srd,
    OSWindow *os_window,
    bool is_active_window,
    bool is_tab_bar,
    bool is_single_window,
    Window *window,
    const Window *title_bar_of,
    monotonic_t now) {
    if (!srd || !srd->screen || !os_window || !os_window->fonts_data) return;
    CpuCellVao *v = get_vao(srd->vao_idx);
    if (!v || !v->cells || !v->selection || !v->render_lines || !v->columns) return;

    CpuSurface *surf = cpu_surface_get_or_create(os_window);
    if (!surf) return;

    Screen *screen = srd->screen;
    const float inactive_alpha = fabsf(OPT(inactive_text_alpha));
    const bool use_active_only = OPT(inactive_text_alpha) < 0.f;
    float current_inactive =
        use_active_only
            ? (is_tab_bar || is_active_window ? 1.0f : inactive_alpha)
            : (is_tab_bar || (!is_single_window && is_active_window) || (is_single_window && screen->cursor_render_info.is_focused) ? 1.0f : inactive_alpha);
    const Window *floating_window = (window && window->float_z) ? window : ((title_bar_of && title_bar_of->float_z) ? title_bar_of : NULL);
    const bool is_floating = (floating_window != NULL);
    float bg_alpha = window_background_alpha(os_window, floating_window);

    if (is_floating) cpu_surface_begin_float_phase(surf);

    unsigned fb_w = 0, fb_h = 0, fb_stride = 0;
    int depth = 24;
    if (!cpu_surface_dimensions(surf, &fb_w, &fb_h, &fb_stride, &depth) || !fb_w || !fb_h) return;

    const bool float_needs_full = is_floating && cpu_surface_float_needs_full_redraw(surf);
    const CpuDamage *float_base_dmg = (is_floating && !float_needs_full) ? cpu_surface_base_damage(surf) : NULL;
    unsigned backdrop_stride = 0;
    const uint32_t *backdrop_fb = is_floating ? cpu_surface_backdrop_pixels(surf, NULL, NULL, &backdrop_stride) : NULL;

    CpuCellUniforms u;
    populate_uniforms(v, screen, &screen->cursor_render_info, os_window, current_inactive, bg_alpha, &u);
    screen->reload_all_gpu_data = false;

    const int vis_left = (int)srd->geometry.left;
    const int vis_top = (int)srd->geometry.top;
    const int vis_w = (int)(srd->geometry.right - srd->geometry.left);
    const int vis_h = (int)(srd->geometry.bottom - srd->geometry.top);
    if (vis_w <= 0 || vis_h <= 0) return;
    const bool cropped = srd->crop.enabled;
    const int vp_left = cropped ? (vis_left - (int)srd->crop.x) : vis_left;
    const int vp_top = cropped ? (vis_top - (int)srd->crop.y) : vis_top;
    const int vp_w = cropped ? (int)(screen->columns * u.cell_width) : vis_w;
    const int vp_h = cropped ? (int)(screen->lines * u.cell_height) : vis_h;
    if (vp_w <= 0 || vp_h <= 0) return;

    WindowLogoRenderData *wl = NULL;
    if (window && window->window_logo.id) {
        WindowLogoRenderData *cand = &window->window_logo;
        cand->instance = find_window_logo(global_state.all_window_logos, cand->id);
        if (cand->instance && cand->instance->load_from_disk_ok) {
            if (!cand->instance->texture_id) set_on_gpu_state(cand->instance, true);
            wl = cand;
        }
    }
    GraphicsManager *grman = (screen->paused_rendering.expires_at && screen->paused_rendering.grman) ? screen->paused_rendering.grman : screen->grman;
    GraphicsRenderData grd = grman_render_data(grman);
    const SmoothScrollRender *ssr = &screen->smooth_scroll_render;
    const bool has_shifted_ssr = (ssr->num_strip_cells > 0);
    const uint64_t ssr_hash = hash_smooth_scroll_render(ssr);
    const bool has_bgimg = (background_image_for_os_window(os_window) != NULL);
    const bool large_overlay = window && (screen->start_visual_bell_at || screen->start_drag_overlay_at || screen->display_window_char);
    const bool has_overlays = window && (
        large_overlay || screen_has_scrollbar(screen, window->scrollbar.is_hovering) ||
        (OPT(progress_bar) != PROGRESS_BAR_HIDDEN && screen->progress_state != PROGRESS_STATE_UNSET) ||
        screen->current_hyperlink_under_mouse.id);
    const bool has_middle_layers = (wl != NULL || grd.num_of_below_refs > 0 || grd.num_of_negative_refs > 0);
    const bool has_any_graphics = has_middle_layers || (grd.num_of_positive_refs > 0);

    // Ensure row hash & shadow buffers match dimensions
    const unsigned rlines = v->render_lines;
    const unsigned cols = v->columns;
    const size_t total_cells = (size_t)rlines * cols;
    if (v->prev_render_lines != rlines || v->prev_columns != cols) {
        free(v->prev_cells);
        free(v->prev_selection);
        free(v->prev_row_hashes);
        free(v->cur_row_hashes);
        v->prev_cells = malloc(total_cells * sizeof(CellGPUData));
        v->prev_selection = malloc(total_cells);
        v->prev_row_hashes = calloc(rlines, sizeof(uint64_t));
        v->cur_row_hashes = calloc(rlines, sizeof(uint64_t));
        if (!v->prev_cells || !v->prev_selection || !v->prev_row_hashes || !v->cur_row_hashes) fatal("Out of memory allocating CPU shadow grid");
        v->prev_render_lines = rlines;
        v->prev_columns = cols;
        v->has_prev = false;
    }

    // Compute per-row XXH3 hashes (fast: ~100ns for 200x60 grid with 8-byte CellGPUData!)
    unsigned hash_changed_rows = 0;
    for (unsigned r = 0; r < rlines; r++) {
        uint64_t h1 = XXH3_64bits(v->cells + (size_t)r * cols, (size_t)cols * sizeof(CellGPUData));
        uint64_t h2 = XXH3_64bits(v->selection + (size_t)r * cols, cols);
        v->cur_row_hashes[r] = h1 ^ (h2 * 0x9e3779b97f4a7c15ull);
        if (v->has_prev && v->cur_row_hashes[r] != v->prev_row_hashes[r]) hash_changed_rows++;
    }

    CpuRect gfx_bbox = {0, 0, 0, 0};
    uint64_t gfx_hash = has_any_graphics ? hash_graphics_state(&grd, wl, vp_left, vp_top, vp_w, vp_h, &gfx_bbox) : 0;
    const bool gfx_changed = (gfx_hash != v->prev_graphics_hash);

    uint64_t sgen = cpu_sprite_generation(os_window->fonts_data);
    const bool on_main_screen = screen->paused_rendering.expires_at
        ? screen->paused_rendering.on_main_screen
        : (screen->linebuf == screen->main_linebuf);
    const bool missed_frames = !v->has_prev || v->last_os_window_id != os_window->id ||
                               (v->last_rendered_frame + 1ull != os_window->frame_counter);
    bool full_redraw = v->force_full_redraw || missed_frames || float_needs_full ||
                       (on_main_screen != v->prev_on_main_screen) ||
                       has_shifted_ssr || (ssr_hash != v->prev_smooth_scroll_hash) ||
                       v->prev_vp_left != vp_left || v->prev_vp_top != vp_top || v->prev_vp_w != vp_w || v->prev_vp_h != vp_h ||
                       v->prev_sprite_gen != sgen ||
                       has_bgimg || large_overlay || v->prev_large_overlay ||
                       uniforms_require_full_redraw(&v->prev_u, &u);
    v->force_full_redraw = false;

    const int row_off_px = (int)lroundf(u.row_offset * (float)u.cell_height);
    const int vis_clip_x1 = MAX(0, vis_left);
    const int vis_clip_y1 = MAX(0, vis_top);
    const int vis_clip_x2 = MIN((int)fb_w, vis_left + vis_w);
    const int vis_clip_y2 = MIN((int)fb_h, vis_top + vis_h);
    if (vis_clip_x1 >= vis_clip_x2 || vis_clip_y1 >= vis_clip_y2) return;
    if (wl && cropped) {
        gfx_bbox = cpu_rect_union(gfx_bbox, (CpuRect){vis_clip_x1, vis_clip_y1, vis_clip_x2, vis_clip_y2});
    }
    const int clip_x1 = MAX(vis_clip_x1, vp_left);
    const int clip_y1 = MAX(vis_clip_y1, vp_top);
    const int clip_x2 = MIN(vis_clip_x2, vp_left + vp_w);
    const int clip_y2 = MIN(vis_clip_y2, vp_top + vp_h);

    unsigned stack_dirty[512];
    unsigned *dirty_rows = rlines <= 512u ? stack_dirty : malloc(rlines * sizeof(unsigned));
    if (!dirty_rows) fatal("Out of memory");
    unsigned num_dirty = 0;

    uint32_t *fb = NULL;
    CpuDamage *damage = NULL;
#define ACQUIRE_TARGET() do { \
    if (!fb) { \
        if (is_floating) { \
            fb = cpu_surface_pixels(surf, &fb_w, &fb_h, &fb_stride, &depth); \
            damage = cpu_surface_damage(surf); \
        } else { \
            fb = cpu_surface_base_target(surf, &fb_w, &fb_h, &fb_stride, &depth, &damage); \
        } \
        if (!fb || !fb_w || !fb_h || !damage) { \
            if (dirty_rows != stack_dirty) free(dirty_rows); \
            return; \
        } \
    } \
} while (0)

    // A deleted image can still be present in the source pixels even when the new grid has no graphics.
    if (!cropped && !full_redraw && !has_any_graphics && !gfx_changed && !is_floating &&
        clip_x1 < clip_x2 && clip_y1 < clip_y2 && hash_changed_rows >= 4u) {
        ACQUIRE_TARGET();
        try_scroll_blit_optimization(v, &u, fb, fb_w, fb_h, fb_stride, vp_left, vp_top, vp_w, vp_h, row_off_px, damage);
    }

    // Collect dirty rows (unioning graphics-changed rows if Kitty Graphics moved/deleted/animated,
    // and base-damage-intersected rows on floating windows)
    CpuRect gfx_dirty_union = {0, 0, 0, 0};
    if (gfx_changed) {
        gfx_dirty_union = cpu_rect_union(v->prev_graphics_bbox, gfx_bbox);
    }

    const bool blink_changed = fabsf(u.blink_opacity - v->prev_u.blink_opacity) > 1e-4f;
    const bool cursor_style_changed =
        (u.cursor_shape != v->prev_u.cursor_shape ||
         u.main_cursor_bg != v->prev_u.main_cursor_bg ||
         u.main_cursor_fg != v->prev_u.main_cursor_fg ||
         fabsf(u.cursor_opacity - v->prev_u.cursor_opacity) > 1e-4f ||
         u.cursor_x1 != v->prev_u.cursor_x1 || u.cursor_x2 != v->prev_u.cursor_x2 ||
         u.cursor_y1 != v->prev_u.cursor_y1 || u.cursor_y2 != v->prev_u.cursor_y2);

    if (clip_x1 < clip_x2 && clip_y1 < clip_y2) {
        for (unsigned r = 0; r < rlines; r++) {
            int ry1 = vp_top + (int)(r * u.cell_height) + row_off_px;
            int ry2 = ry1 + (int)u.cell_height;
            if (ry2 <= clip_y1 || ry1 >= clip_y2) continue;

            bool r_dirty = full_redraw || (v->cur_row_hashes[r] != v->prev_row_hashes[r]);
            if (!r_dirty && cursor_style_changed) {
                if ((r >= u.cursor_y1 && r <= u.cursor_y2) || (r >= v->prev_u.cursor_y1 && r <= v->prev_u.cursor_y2)) {
                    r_dirty = true;
                }
            }
            // sgr_blink_was_used stays set even after all blinking text scrolls away.
            if (!r_dirty && blink_changed) {
                const CellGPUData *row = v->cells + (size_t)r * cols;
                for (unsigned c = 0; c < cols; c++) {
                    if (cell_blinks(screen->style_table, row + c)) {
                        r_dirty = true;
                        break;
                    }
                }
            }
            if (!r_dirty && gfx_changed && !cpu_rect_is_empty(gfx_dirty_union)) {
                if (ry1 < gfx_dirty_union.y2 && ry2 > gfx_dirty_union.y1) r_dirty = true;
            }
            if (!r_dirty && float_base_dmg && float_base_dmg->count > 0) {
                if (cpu_damage_intersects(float_base_dmg, (CpuRect){clip_x1, MAX(clip_y1, ry1), clip_x2, MIN(clip_y2, ry2)})) {
                    r_dirty = true;
                }
            }
            if (r_dirty) dirty_rows[num_dirty++] = r;
        }
    }

    const bool bilinear = (OPT(cpu_render_image_scaling) == CPU_IMAGE_SCALING_BILINEAR);

    // Each layer must be composited over fresh pixels. Don't bridge gaps
    // between disjoint dirty rows with a single translucent image blit.
    for (unsigned first = 0; first < num_dirty;) {
        unsigned end = num_dirty;
        if (has_any_graphics && !full_redraw) {
            end = first + 1;
            while (end < num_dirty && dirty_rows[end] == dirty_rows[end - 1] + 1u) end++;
        }
        const unsigned band_count = end - first;
        const unsigned *band_rows = dirty_rows + first;
        first = end;
        CpuRect dirty_clip = {clip_x1, clip_y1, clip_x2, clip_y2};
        if (!full_redraw) {
            dirty_clip.y1 = MAX(clip_y1, vp_top + (int)(band_rows[0] * u.cell_height) + row_off_px);
            dirty_clip.y2 = MIN(clip_y2, vp_top + (int)((band_rows[band_count - 1] + 1u) * u.cell_height) + row_off_px);
        }
        const CpuRect gfx_clip = cpu_rect_intersect(dirty_clip, gfx_bbox);
        ACQUIRE_TARGET();
        // Optional bgimage tint
        if (has_bgimg && !is_floating && OPT(background_tint) > 0.0f && !cpu_rect_is_empty(dirty_clip)) {
            uint32_t bg_rgb = u.bg_colors[0];
            uint8_t br = (uint8_t)((bg_rgb >> 16) & 0xffu), bg = (uint8_t)((bg_rgb >> 8) & 0xffu), bb = (uint8_t)(bg_rgb & 0xffu);
            uint8_t ta = (uint8_t)(MIN(1.0f, MAX(0.0f, OPT(background_tint))) * 255.0f + 0.5f);
            unsigned tw = (unsigned)(dirty_clip.x2 - dirty_clip.x1);
            if (u.linear_mode) {
                for (int y = dirty_clip.y1; y < dirty_clip.y2; y++) {
                    cpu_blend_span_const_linear(fb + (size_t)y * fb_stride + dirty_clip.x1, tw, br, bg, bb, ta);
                }
            } else {
                uint32_t premul = cpu_premul_srgb_argb(ta, br, bg, bb);
                for (int y = dirty_clip.y1; y < dirty_clip.y2; y++) {
                    cpu_blend_span_const_srgb(fb + (size_t)y * fb_stride + dirty_clip.x1, tw, premul);
                }
            }
            cpu_damage_add(damage, dirty_clip.x1, dirty_clip.y1, dirty_clip.x2, dirty_clip.y2);
        }

        RowRenderJob job = {
            .fb = fb,
            .backdrop_fb = backdrop_fb,
            .fb_stride = fb_stride,
            .backdrop_stride = backdrop_stride,
            .vp_left = vp_left,
            .vp_top = vp_top,
            .clip_x1 = clip_x1,
            .clip_y1 = clip_y1,
            .clip_x2 = clip_x2,
            .clip_y2 = clip_y2,
            .row_offset_px = row_off_px,
            .vao = v,
            .cells = v->cells,
            .selection = v->selection,
            .grid_cols = cols,
            .styles = screen->style_table,
            .u = &u,
            .fg_handle = os_window->fonts_data,
            .dirty_rows = band_rows,
            .float_base_damage = float_base_dmg,
            .full_row_redraw = full_redraw || gfx_changed || has_middle_layers || !cpu_rect_is_empty(gfx_clip),
            .blink_changed = blink_changed,
        };
        if (has_shifted_ssr) {
            const unsigned screen_row_off = pixel_scroll_enabled(screen) ? 1u : 0u;
            for (unsigned i = 0; i < ssr->count && job.num_skip_rects < MAX_SMOOTH_SCROLL_REGIONS; i++) {
                const SmoothScrollRenderRegion *r = ssr->regions + i;
                if (!smooth_scroll_render_region_is_shifted(r)) continue;
                uint32_t *sr = job.skip_rects[job.num_skip_rects++];
                sr[0] = r->left;
                sr[1] = r->top + screen_row_off;
                sr[2] = r->left + r->width;
                sr[3] = r->top + r->height + screen_row_off;
            }
        }

        if (has_middle_layers) {
            if (backdrop_fb && !cpu_rect_is_empty(dirty_clip)) {
                restore_backdrop_rect(fb, fb_stride, backdrop_fb, backdrop_stride, dirty_clip.x1, dirty_clip.y1, dirty_clip.x2, dirty_clip.y2);
                cpu_damage_add(damage, dirty_clip.x1, dirty_clip.y1, dirty_clip.x2, dirty_clip.y2);
            }
            // Exact Kitty 3-layer stack (matches draw_cells_with_layers in shaders.c):
            // 1. Default bg cells (if no bgimage, or if floating)
            if (!has_bgimg || is_floating) {
                job.pass_mode = CPU_PASS_DEFAULT_BG;
                job.blend_bg_over_existing = is_floating;
                dispatch_cells_with_smooth_scroll(&job, band_count, screen, ssr, damage, fb_w, fb_h);
            }
            // 2. Window logo (belongs to the visible window, not the cropped screen)
            if (wl && !cpu_rect_is_empty(dirty_clip)) {
                cpu_draw_window_logo(fb, fb_w, fb_h, fb_stride, vis_left, vis_top, vis_w, vis_h, wl, &dirty_clip, u.linear_mode, bilinear);
                cpu_damage_add(damage, dirty_clip.x1, dirty_clip.y1, dirty_clip.x2, dirty_clip.y2);
            }
            // 3. Kitty Graphics BELOW layer (z < INT32_MIN / 2)
            if (grd.num_of_below_refs > 0 && !cpu_rect_is_empty(gfx_clip)) {
                draw_graphics_layer_cpu(
                    fb, fb_w, fb_h, fb_stride, vp_left, vp_top, vp_w, vp_h,
                    u.cell_width, u.cell_height, &grd, ssr,
                    0, (unsigned)grd.num_of_below_refs, v->color_table, current_inactive, &gfx_clip, u.linear_mode, bilinear, damage);
            }
            // 4. Non-default bg cells (painted over below graphics)
            job.pass_mode = CPU_PASS_NON_DEFAULT_BG;
            job.blend_bg_over_existing = true;
            dispatch_cells_with_smooth_scroll(&job, band_count, screen, ssr, damage, fb_w, fb_h);
            // 5. Kitty Graphics NEGATIVE layer (INT32_MIN / 2 <= z < 0, includes U=1 placeholders!)
            if (grd.num_of_negative_refs > 0 && !cpu_rect_is_empty(gfx_clip)) {
                draw_graphics_layer_cpu(
                    fb, fb_w, fb_h, fb_stride, vp_left, vp_top, vp_w, vp_h,
                    u.cell_width, u.cell_height, &grd, ssr,
                    (unsigned)grd.num_of_below_refs, (unsigned)grd.num_of_negative_refs,
                    v->color_table, current_inactive, &gfx_clip, u.linear_mode, bilinear, damage);
            }
            // 6. Cell foregrounds (glyphs, underlines, strikethrough, cursors)
            job.pass_mode = CPU_PASS_FG_ONLY;
            dispatch_cells_with_smooth_scroll(&job, band_count, screen, ssr, damage, fb_w, fb_h);
        } else {
            // Fast single-pass cell rendering (99% of terminal frames!)
            job.pass_mode = CPU_PASS_BOTH;
            job.draw_default_bg = is_floating || !has_bgimg;
            job.blend_bg_over_existing = is_floating || has_bgimg;
            dispatch_cells_with_smooth_scroll(&job, band_count, screen, ssr, damage, fb_w, fb_h);
        }

        // 7. Kitty Graphics POSITIVE layer (z >= 0, over text)
        if (grd.num_of_positive_refs > 0 && !cpu_rect_is_empty(gfx_clip)) {
            draw_graphics_layer_cpu(
                fb, fb_w, fb_h, fb_stride, vp_left, vp_top, vp_w, vp_h,
                u.cell_width, u.cell_height, &grd, ssr,
                (unsigned)(grd.num_of_below_refs + grd.num_of_negative_refs), (unsigned)grd.num_of_positive_refs,
                v->color_table, current_inactive, &gfx_clip, u.linear_mode, bilinear, damage);
        }
    }

    // Blank unused area to the right/below when a cropped screen is smaller than its window
    if (window && cropped && !has_bgimg && (
        full_redraw || num_dirty > 0 ||
        (!is_floating && cpu_surface_borders_drawn(surf)) ||
        (is_floating && (float_needs_full || (float_base_dmg && float_base_dmg->count > 0))))) {
        const CpuRect areas[2] = {
            {MAX(vis_clip_x1, vp_left + vp_w), vis_clip_y1, vis_clip_x2, vis_clip_y2},
            {vis_clip_x1, MAX(vis_clip_y1, vp_top + vp_h), MIN(vis_clip_x2, vp_left + vp_w), vis_clip_y2},
        };
        for (unsigned i = 0; i < 2u; i++) {
            if (cpu_rect_is_empty(areas[i])) continue;
            ACQUIRE_TARGET();
            if (backdrop_fb && bg_alpha < 0.998f) {
                restore_backdrop_rect(fb, fb_stride, backdrop_fb, backdrop_stride, areas[i].x1, areas[i].y1, areas[i].x2, areas[i].y2);
            }
            fill_bg_span(fb, fb_stride, areas[i].x1, areas[i].y1, areas[i].x2, areas[i].y2, u.bg_colors[0], bg_alpha, is_floating, u.linear_mode);
            if (wl) {
                cpu_draw_window_logo(fb, fb_w, fb_h, fb_stride, vis_left, vis_top, vis_w, vis_h, wl, &areas[i], u.linear_mode, bilinear);
            }
            cpu_damage_add(damage, areas[i].x1, areas[i].y1, areas[i].x2, areas[i].y2);
        }
    }

    // 8. Compensatory window padding (drawn after borders/cells and before overlays so scrollbars/progress bars sit cleanly on top,
    //    and repainted even on idle sibling panes whenever base borders were redrawn this frame)
    const bool has_pad_cfg = !cropped && OPT(padding_fill_strategy) == PADDING_FILL_NEIGHBORING_CELL && (
        (window && (window->size_mismatch_padding.left | window->size_mismatch_padding.top |
                    window->size_mismatch_padding.right | window->size_mismatch_padding.bottom)) ||
        (title_bar_of && (title_bar_of->size_mismatch_padding.left | title_bar_of->size_mismatch_padding.right)));
    const bool need_padding = has_pad_cfg && (
        num_dirty > 0 ||
        (!is_floating && cpu_surface_borders_drawn(surf)) ||
        (is_floating && (float_needs_full || (float_base_dmg && float_base_dmg->count > 0))));
    if (need_padding) {
        ACQUIRE_TARGET();
        if (window) {
            draw_window_padding_cpu(
                v, screen->style_table, &u, fb, backdrop_fb, fb_w, fb_h, fb_stride, backdrop_stride, vp_left, vp_top, vp_w, vp_h,
                window->size_mismatch_padding.left, window->size_mismatch_padding.top,
                window->size_mismatch_padding.right, window->size_mismatch_padding.bottom,
                has_bgimg || is_floating, damage);
        } else if (title_bar_of) {
            draw_window_padding_cpu(
                v, screen->style_table, &u, fb, backdrop_fb, fb_w, fb_h, fb_stride, backdrop_stride, vp_left, vp_top, vp_w, vp_h,
                title_bar_of->size_mismatch_padding.left, 0, title_bar_of->size_mismatch_padding.right, 0,
                has_bgimg || is_floating, damage);
        }
    }

    // 9. Window UI overlays (visual bell, drag preview, progress bar, scrollbar, hyperlink target, window number)
    if (has_overlays) {
        ACQUIRE_TARGET();
        cpu_draw_window_overlays(
            os_window, window, screen, fb, fb_w, fb_h, fb_stride,
            vis_left, vis_top, vis_w, vis_h, u.cell_width, u.cell_height,
            u.bg_colors[0], bg_alpha, now, u.linear_mode, damage);
    }

#undef ACQUIRE_TARGET
    if (dirty_rows != stack_dirty) free(dirty_rows);

    // Update shadow state for next frame's incremental diffing
    memcpy(v->prev_cells, v->cells, total_cells * sizeof(CellGPUData));
    memcpy(v->prev_selection, v->selection, total_cells);
    memcpy(v->prev_row_hashes, v->cur_row_hashes, rlines * sizeof(uint64_t));
    v->prev_u = u;
    v->prev_vp_left = vp_left;
    v->prev_vp_top = vp_top;
    v->prev_vp_w = vp_w;
    v->prev_vp_h = vp_h;
    v->prev_sprite_gen = sgen;
    v->prev_graphics_hash = gfx_hash;
    v->prev_smooth_scroll_hash = ssr_hash;
    v->last_os_window_id = os_window->id;
    v->last_rendered_frame = os_window->frame_counter;
    v->prev_graphics_bbox = gfx_bbox;
    v->prev_large_overlay = large_overlay;
    v->prev_on_main_screen = on_main_screen;
    v->has_prev = true;
}
