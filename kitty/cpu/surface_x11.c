/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "cpu_renderer.h"
#include "x11_bridge.h"
#include "../glfw-wrapper.h"
#include <stdlib.h>
#include <string.h>

#define CPU_MAX_TRACKED_FLOATS 32

// Only keep the pixels covered by transient bars, not a second framebuffer.
// A stack lets overlapping bars be peeled off in reverse paint order.
typedef struct Underlay {
    struct Underlay *previous;
    CpuRect rect;
    bool on_base;
    uint32_t pixels[];
} Underlay;

struct CpuSurface {
    CpuX11Buffer *x11_buf;
    CpuDamage damage;
    bool has_valid_frame;
    bool had_full_overlay;
    bool needs_blank;
    Underlay *underlays;
    bool force_border_redraw;
    bool borders_drawn_this_frame;
    uint64_t prev_layout_sig;
    uint64_t prev_border_sig;

    // Lazy base-layer snapshot for incremental floating window compositing
    uint32_t *base_pixels;
    unsigned base_w, base_h, base_stride;
    bool base_valid;
    bool in_float_mode;
    bool had_floats;
    bool base_synced_this_frame;
    bool float_layout_changed_this_frame;
    bool floats_overlap_this_frame;
    uint64_t prev_float_sig;
    CpuDamage base_damage;
    CpuRect prev_float_rects[CPU_MAX_TRACKED_FLOATS];
    unsigned prev_float_count;
    CpuRect cur_float_rects[CPU_MAX_TRACKED_FLOATS];
    unsigned cur_float_count;
};

static inline void
copy_rect_u32(
    uint32_t *dst, unsigned dst_stride,
    const uint32_t *src, unsigned src_stride,
    int x1, int y1, int x2, int y2) {
    if (x1 >= x2 || y1 >= y2) return;
    if (x1 == 0 && (unsigned)x2 == dst_stride && dst_stride == src_stride) {
        memcpy(
            dst + (size_t)y1 * dst_stride,
            src + (size_t)y1 * src_stride,
            (size_t)(y2 - y1) * (size_t)dst_stride * sizeof(uint32_t));
        return;
    }
    const size_t row_bytes = (size_t)(x2 - x1) * sizeof(uint32_t);
    for (int y = y1; y < y2; y++) {
        memcpy(dst + (size_t)y * dst_stride + x1, src + (size_t)y * src_stride + x1, row_bytes);
    }
}

void
cpu_surface_save_underlay(CpuSurface *s, const uint32_t *fb, CpuRect rect) {
    unsigned width, height, stride;
    if (!cpu_surface_dimensions(s, &width, &height, &stride, NULL)) return;
    rect = cpu_rect_intersect(rect, (CpuRect){0, 0, (int)width, (int)height});
    if (cpu_rect_is_empty(rect)) return;
    const size_t row_bytes = (size_t)(rect.x2 - rect.x1) * sizeof(uint32_t);
    Underlay *u = malloc(sizeof(*u) + row_bytes * (rect.y2 - rect.y1));
    if (!u) {
        s->had_full_overlay = true;
        return;
    }
    u->previous = s->underlays;
    u->rect = rect;
    u->on_base = fb == s->base_pixels;
    uint32_t *dst = u->pixels;
    for (int y = rect.y1; y < rect.y2; y++, dst += rect.x2 - rect.x1) {
        memcpy(dst, fb + (size_t)y * stride + rect.x1, row_bytes);
    }
    s->underlays = u;
}

static void
pop_underlays(CpuSurface *s, bool discard, bool has_floats) {
    uint32_t *fb = NULL;
    unsigned stride = 0;
    while (s->underlays) {
        Underlay *u = s->underlays;
        s->underlays = u->previous;
        if (!discard) {
            const CpuRect r = u->rect;
            if (!fb && (!u->on_base || !has_floats)) fb = cpu_surface_pixels(s, NULL, NULL, &stride, NULL);
            uint32_t *dst = u->on_base ? s->base_pixels : fb;
            const unsigned dst_stride = u->on_base ? s->base_stride : stride;
            const uint32_t *src = u->pixels;
            for (int y = r.y1; y < r.y2; y++, src += r.x2 - r.x1) {
                memcpy(dst + (size_t)y * dst_stride + r.x1, src, (size_t)(r.x2 - r.x1) * sizeof(uint32_t));
            }
            // On the last float's dismissal only its footprint is normally
            // copied back. The old bar may extend outside that footprint.
            if (u->on_base && !has_floats) copy_rect_u32(fb, stride, dst, dst_stride, r.x1, r.y1, r.x2, r.y2);
            CpuDamage *damage = u->on_base && has_floats ? &s->base_damage : &s->damage;
            cpu_damage_add(damage, r.x1, r.y1, r.x2, r.y2);
        }
        free(u);
    }
}

static void
reset_float_backdrop(CpuSurface *s) {
    pop_underlays(s, true, false);
    free(s->base_pixels);
    s->base_pixels = NULL;
    s->base_w = 0;
    s->base_h = 0;
    s->base_stride = 0;
    s->base_valid = false;
    s->in_float_mode = false;
    s->had_floats = false;
    s->base_synced_this_frame = false;
    s->float_layout_changed_this_frame = false;
    s->floats_overlap_this_frame = false;
    s->prev_float_sig = 0;
    s->prev_float_count = 0;
    s->cur_float_count = 0;
    cpu_damage_reset(&s->base_damage);
}

CpuSurface *
cpu_surface_get_or_create(OSWindow *w) {
    if (!w || !w->handle) return NULL;
    CpuSurface *s = (CpuSurface *)w->cpu_surface;
    if (s) return s;

    unsigned init_w = w->viewport_width > 0 ? (unsigned)w->viewport_width : 1u;
    unsigned init_h = w->viewport_height > 0 ? (unsigned)w->viewport_height : 1u;
    if (init_w <= 1u || init_h <= 1u) {
        int fw = 0, fh = 0;
        glfwGetFramebufferSize(w->handle, &fw, &fh);
        if (fw > 0) init_w = (unsigned)fw;
        if (fh > 0) init_h = (unsigned)fh;
    }

    void *dpy = glfwGetX11Display ? glfwGetX11Display() : NULL;
    unsigned long xwin = glfwGetX11Window ? glfwGetX11Window(w->handle) : 0ul;
    CpuX11Buffer *xb = cpu_x11_buffer_create(dpy, xwin, init_w, init_h);
    if (!xb) {
        log_error("cpu_surface: failed to create X11 CPU surface for OSWindow %llu", w->id);
        return NULL;
    }

    s = calloc(1, sizeof(CpuSurface));
    if (!s) {
        cpu_x11_buffer_destroy(xb);
        fatal("Out of memory allocating CpuSurface");
    }
    s->x11_buf = xb;
    s->needs_blank = true;
    s->force_border_redraw = true;
    cpu_damage_mark_full(&s->damage, (int)init_w, (int)init_h);
    w->cpu_surface = s;
    return s;
}

void
cpu_surface_ensure_size(OSWindow *w, unsigned width, unsigned height) {
    if (!w || !width || !height) return;
    CpuSurface *s = cpu_surface_get_or_create(w);
    if (!s || !s->x11_buf) return;
    unsigned cur_w = 0, cur_h = 0;
    cpu_x11_buffer_pixels(s->x11_buf, &cur_w, &cur_h, NULL, NULL);
    if (cur_w != width || cur_h != height) {
        if (cpu_x11_buffer_resize(s->x11_buf, width, height)) {
            reset_float_backdrop(s);
            cpu_damage_mark_full(&s->damage, (int)width, (int)height);
            s->has_valid_frame = false;
            s->needs_blank = true;
            s->force_border_redraw = true;
            s->prev_layout_sig = 0;
            s->prev_border_sig = 0;
            cpu_renderer_invalidate_os_window(w);
        }
    }
}

void
cpu_surface_destroy(OSWindow *w) {
    if (!w || !w->cpu_surface) return;
    CpuSurface *s = (CpuSurface *)w->cpu_surface;
    reset_float_backdrop(s);
    cpu_x11_buffer_destroy(s->x11_buf);
    free(s);
    w->cpu_surface = NULL;
}

uint32_t *
cpu_surface_pixels(CpuSurface *s, unsigned *width, unsigned *height, unsigned *stride_px, int *depth) {
    if (!s || !s->x11_buf) return NULL;
    cpu_x11_buffer_sync_before_write(s->x11_buf);
    return cpu_x11_buffer_pixels(s->x11_buf, width, height, stride_px, depth);
}

bool
cpu_surface_dimensions(const CpuSurface *s, unsigned *width, unsigned *height, unsigned *stride_px, int *depth) {
    if (!s || !s->x11_buf) return false;
    return cpu_x11_buffer_pixels(s->x11_buf, width, height, stride_px, depth) != NULL;
}

CpuDamage *
cpu_surface_damage(CpuSurface *s) {
    return s ? &s->damage : NULL;
}

uint32_t *
cpu_surface_base_target(CpuSurface *s, unsigned *width, unsigned *height, unsigned *stride_px, int *depth, CpuDamage **damage_out) {
    if (!s || !s->x11_buf) return NULL;
    if (s->in_float_mode && s->base_pixels) {
        if (width) *width = s->base_w;
        if (height) *height = s->base_h;
        if (stride_px) *stride_px = s->base_stride;
        if (depth) cpu_x11_buffer_pixels(s->x11_buf, NULL, NULL, NULL, depth);
        if (damage_out) *damage_out = &s->base_damage;
        return s->base_pixels;
    }
    if (damage_out) *damage_out = &s->damage;
    return cpu_surface_pixels(s, width, height, stride_px, depth);
}

const uint32_t *
cpu_surface_backdrop_pixels(const CpuSurface *s, unsigned *width, unsigned *height, unsigned *stride_px) {
    if (!s || !s->in_float_mode || !s->base_valid || !s->base_pixels || s->floats_overlap_this_frame) return NULL;
    if (width) *width = s->base_w;
    if (height) *height = s->base_h;
    if (stride_px) *stride_px = s->base_stride;
    return s->base_pixels;
}

const CpuDamage *
cpu_surface_base_damage(const CpuSurface *s) {
    if (!s || !s->in_float_mode) return NULL;
    return &s->base_damage;
}

void
cpu_surface_begin_frame_floats(
    CpuSurface *s, bool has_floats, uint64_t float_sig,
    const CpuRect *float_rects, unsigned float_count, bool floats_overlap,
    bool needs_blank, unsigned fb_w, unsigned fb_h, unsigned fb_stride) {
    if (!s || !s->x11_buf || !fb_w || !fb_h) return;

    cpu_damage_reset(&s->base_damage);
    pop_underlays(s, needs_blank, has_floats);
    if (!has_floats) {
        if (s->had_floats && !needs_blank && s->base_valid && s->base_pixels &&
            s->base_w == fb_w && s->base_h == fb_h && s->base_stride == fb_stride) {
            unsigned pw = 0, ph = 0, pstride = 0;
            uint32_t *fb = cpu_surface_pixels(s, &pw, &ph, &pstride, NULL);
            if (fb && pw == fb_w && ph == fb_h && pstride == fb_stride) {
                const CpuRect bounds = {0, 0, (int)fb_w, (int)fb_h};
                for (unsigned i = 0; i < s->prev_float_count; i++) {
                    CpuRect r = cpu_rect_intersect(s->prev_float_rects[i], bounds);
                    if (!cpu_rect_is_empty(r)) {
                        copy_rect_u32(fb, fb_stride, s->base_pixels, s->base_stride, r.x1, r.y1, r.x2, r.y2);
                        cpu_damage_add(&s->damage, r.x1, r.y1, r.x2, r.y2);
                    }
                }
            }
        }
        s->in_float_mode = false;
        s->had_floats = false;
        s->base_valid = false;
        s->base_synced_this_frame = true;
        s->float_layout_changed_this_frame = false;
        s->floats_overlap_this_frame = false;
        s->prev_float_sig = 0;
        s->prev_float_count = 0;
        s->cur_float_count = 0;
        return;
    }

    if (!s->base_pixels || s->base_w != fb_w || s->base_h != fb_h || s->base_stride != fb_stride) {
        free(s->base_pixels);
        s->base_pixels = malloc((size_t)fb_stride * fb_h * sizeof(uint32_t));
        if (!s->base_pixels) {
            // OOM fallback: force full overlay next frame instead of crashing
            s->base_w = s->base_h = s->base_stride = 0;
            s->base_valid = false;
            s->in_float_mode = false;
            s->had_full_overlay = true;
            return;
        }
        s->base_w = fb_w;
        s->base_h = fb_h;
        s->base_stride = fb_stride;
        s->base_valid = false;
    }

    if (!needs_blank && !s->base_valid && s->has_valid_frame) {
        // First frame a float appears while fb holds the exact clean base layer:
        // snapshot fb -> base_pixels without redrawing any base panes.
        unsigned pw = 0, ph = 0, pstride = 0;
        const uint32_t *fb_ro = cpu_x11_buffer_pixels(s->x11_buf, &pw, &ph, &pstride, NULL);
        if (fb_ro && pw == fb_w && ph == fb_h && pstride == fb_stride) {
            memcpy(s->base_pixels, fb_ro, (size_t)fb_stride * fb_h * sizeof(uint32_t));
            s->base_valid = true;
        }
    }

    s->in_float_mode = true;
    s->base_synced_this_frame = false;
    s->float_layout_changed_this_frame = needs_blank || !s->had_floats || !s->base_valid || (float_sig != s->prev_float_sig);
    s->floats_overlap_this_frame = floats_overlap || (float_count > CPU_MAX_TRACKED_FLOATS);
    s->cur_float_count = float_count < CPU_MAX_TRACKED_FLOATS ? float_count : CPU_MAX_TRACKED_FLOATS;
    for (unsigned i = 0; i < s->cur_float_count; i++) s->cur_float_rects[i] = float_rects[i];
    if (float_count > CPU_MAX_TRACKED_FLOATS) {
        CpuRect all = {0, 0, (int)fb_w, (int)fb_h};
        s->cur_float_rects[0] = all;
        s->cur_float_count = 1;
    }
    s->prev_float_sig = float_sig;
}

void
cpu_surface_mark_base_valid(CpuSurface *s) {
    if (s && s->in_float_mode && s->base_pixels) {
        s->base_valid = true;
        s->float_layout_changed_this_frame = true;
    }
}

void
cpu_surface_begin_float_phase(CpuSurface *s) {
    if (!s || !s->in_float_mode || s->base_synced_this_frame || !s->base_pixels) return;
    s->base_synced_this_frame = true;

    if (s->base_damage.count == 0 && !s->float_layout_changed_this_frame && !s->floats_overlap_this_frame) {
        return;
    }

    unsigned fb_w = 0, fb_h = 0, fb_stride = 0;
    uint32_t *fb = cpu_surface_pixels(s, &fb_w, &fb_h, &fb_stride, NULL);
    if (!fb || fb_w != s->base_w || fb_h != s->base_h || fb_stride != s->base_stride) return;

    if (s->base_damage.full) {
        memcpy(fb, s->base_pixels, (size_t)fb_stride * fb_h * sizeof(uint32_t));
        cpu_damage_mark_full(&s->damage, (int)fb_w, (int)fb_h);
        s->float_layout_changed_this_frame = true;
        return;
    }

    const CpuRect bounds = {0, 0, (int)fb_w, (int)fb_h};
    for (unsigned i = 0; i < s->base_damage.count; i++) {
        CpuRect r = cpu_rect_intersect(s->base_damage.rects[i], bounds);
        if (!cpu_rect_is_empty(r)) {
            copy_rect_u32(fb, fb_stride, s->base_pixels, s->base_stride, r.x1, r.y1, r.x2, r.y2);
            cpu_damage_add(&s->damage, r.x1, r.y1, r.x2, r.y2);
        }
    }

    if (s->float_layout_changed_this_frame || s->floats_overlap_this_frame) {
        for (unsigned i = 0; i < s->prev_float_count; i++) {
            CpuRect r = cpu_rect_intersect(s->prev_float_rects[i], bounds);
            if (!cpu_rect_is_empty(r)) {
                copy_rect_u32(fb, fb_stride, s->base_pixels, s->base_stride, r.x1, r.y1, r.x2, r.y2);
                cpu_damage_add(&s->damage, r.x1, r.y1, r.x2, r.y2);
            }
        }
        for (unsigned i = 0; i < s->cur_float_count; i++) {
            CpuRect r = cpu_rect_intersect(s->cur_float_rects[i], bounds);
            if (!cpu_rect_is_empty(r)) {
                copy_rect_u32(fb, fb_stride, s->base_pixels, s->base_stride, r.x1, r.y1, r.x2, r.y2);
                cpu_damage_add(&s->damage, r.x1, r.y1, r.x2, r.y2);
            }
        }
        if (s->floats_overlap_this_frame) {
            s->float_layout_changed_this_frame = true;
        }
    }
}

void
cpu_surface_end_frame_floats(CpuSurface *s) {
    if (!s) return;
    if (s->in_float_mode) {
        if (!s->base_synced_this_frame) cpu_surface_begin_float_phase(s);
        s->prev_float_count = s->cur_float_count;
        for (unsigned i = 0; i < s->cur_float_count; i++) s->prev_float_rects[i] = s->cur_float_rects[i];
        s->had_floats = true;
    }
}

bool
cpu_surface_in_float_mode(const CpuSurface *s) {
    return s && s->in_float_mode;
}

bool
cpu_surface_float_needs_full_redraw(const CpuSurface *s) {
    return !s || !s->in_float_mode || s->float_layout_changed_this_frame || s->floats_overlap_this_frame || !s->base_valid;
}

void
cpu_surface_present(OSWindow *w) {
    if (!w || !w->cpu_surface) return;
    CpuSurface *s = (CpuSurface *)w->cpu_surface;
    if (!s->x11_buf || s->damage.count == 0) return;

    unsigned bw = 0, bh = 0;
    cpu_x11_buffer_pixels(s->x11_buf, &bw, &bh, NULL, NULL);
    for (unsigned i = 0; i < s->damage.count; i++) {
        CpuRect r = s->damage.rects[i];
        if (r.x1 < 0) r.x1 = 0;
        if (r.y1 < 0) r.y1 = 0;
        if (r.x2 > (int)bw) r.x2 = (int)bw;
        if (r.y2 > (int)bh) r.y2 = (int)bh;
        if (r.x1 < r.x2 && r.y1 < r.y2) {
            cpu_x11_buffer_present_rect(s->x11_buf, r.x1, r.y1, r.x2 - r.x1, r.y2 - r.y1);
        }
    }
    cpu_x11_buffer_flush(s->x11_buf);
    cpu_damage_reset(&s->damage);
    s->has_valid_frame = true;
}

bool
cpu_surface_reblit_exposed(OSWindow *w) {
    if (!w || !w->cpu_surface) return false;
    CpuSurface *s = (CpuSurface *)w->cpu_surface;
    if (!s->x11_buf || !s->has_valid_frame) return false;
    unsigned bw = 0, bh = 0;
    cpu_x11_buffer_pixels(s->x11_buf, &bw, &bh, NULL, NULL);
    if (bw == 0 || bh == 0) return false;
    if ((w->viewport_width > 0 && bw != (unsigned)w->viewport_width) ||
        (w->viewport_height > 0 && bh != (unsigned)w->viewport_height)) {
        return false;
    }
    cpu_x11_buffer_present_rect(s->x11_buf, 0, 0, (int)bw, (int)bh);
    cpu_x11_buffer_flush(s->x11_buf);
    return true;
}

void
cpu_surface_set_full_overlay(CpuSurface *s, bool v) {
    if (s) s->had_full_overlay = v;
}

bool
cpu_surface_had_full_overlay(const CpuSurface *s) {
    return s ? s->had_full_overlay : false;
}

bool
cpu_surface_consume_needs_blank(CpuSurface *s) {
    if (!s || !s->needs_blank) return false;
    s->needs_blank = false;
    return true;
}

uint64_t
cpu_surface_prev_layout_sig(const CpuSurface *s) {
    return s ? s->prev_layout_sig : 0;
}

void
cpu_surface_set_prev_layout_sig(CpuSurface *s, uint64_t sig) {
    if (s) s->prev_layout_sig = sig;
}

uint64_t
cpu_surface_prev_border_sig(const CpuSurface *s) {
    return s ? s->prev_border_sig : 0;
}

void
cpu_surface_set_prev_border_sig(CpuSurface *s, uint64_t sig) {
    if (s) s->prev_border_sig = sig;
}

bool
cpu_surface_force_border_redraw(const CpuSurface *s) {
    return s ? s->force_border_redraw : true;
}

void
cpu_surface_set_force_border_redraw(CpuSurface *s, bool v) {
    if (s) s->force_border_redraw = v;
}

bool
cpu_surface_borders_drawn(const CpuSurface *s) {
    return s ? s->borders_drawn_this_frame : false;
}

void
cpu_surface_set_borders_drawn(CpuSurface *s, bool v) {
    if (s) s->borders_drawn_this_frame = v;
}

const char *
cpu_surface_transport_name(void) {
    return cpu_x11_transport_name();
}

void
cpu_surface_shutdown_globals(void) {
    cpu_x11_shutdown();
}
