/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct CpuRect {
    int x1, y1, x2, y2;
} CpuRect;

#define CPU_MAX_DAMAGE_RECTS 128

typedef struct CpuDamage {
    CpuRect rects[CPU_MAX_DAMAGE_RECTS];
    unsigned count;
    bool full;
} CpuDamage;

static inline bool
cpu_rect_is_empty(CpuRect r) {
    return r.x1 >= r.x2 || r.y1 >= r.y2;
}

static inline CpuRect
cpu_rect_intersect(CpuRect a, CpuRect b) {
    CpuRect r;
    r.x1 = a.x1 > b.x1 ? a.x1 : b.x1;
    r.y1 = a.y1 > b.y1 ? a.y1 : b.y1;
    r.x2 = a.x2 < b.x2 ? a.x2 : b.x2;
    r.y2 = a.y2 < b.y2 ? a.y2 : b.y2;
    return r;
}

static inline CpuRect
cpu_rect_union(CpuRect a, CpuRect b) {
    if (cpu_rect_is_empty(a)) return b;
    if (cpu_rect_is_empty(b)) return a;
    CpuRect r;
    r.x1 = a.x1 < b.x1 ? a.x1 : b.x1;
    r.y1 = a.y1 < b.y1 ? a.y1 : b.y1;
    r.x2 = a.x2 > b.x2 ? a.x2 : b.x2;
    r.y2 = a.y2 > b.y2 ? a.y2 : b.y2;
    return r;
}

static inline bool
cpu_rect_intersects(CpuRect a, CpuRect b) {
    return a.x1 < b.x2 && b.x1 < a.x2 && a.y1 < b.y2 && b.y1 < a.y2;
}

static inline void
cpu_damage_reset(CpuDamage *d) {
    d->count = 0;
    d->full = false;
}

static inline void
cpu_damage_mark_full(CpuDamage *d, int width, int height) {
    if (width <= 0 || height <= 0) {
        d->count = 0;
        d->full = false;
        return;
    }
    d->rects[0] = (CpuRect){0, 0, width, height};
    d->count = 1;
    d->full = true;
}

static inline void
cpu_damage_add(CpuDamage *d, int x1, int y1, int x2, int y2) {
    if (x1 >= x2 || y1 >= y2) return;
    if (d->full) return;
    CpuRect r = {x1, y1, x2, y2};

    // Fast coalescing against existing rects:
    // 1. Contained inside an existing rect -> skip
    // 2. Identical horizontal span & touching/overlapping vertically -> merge
    // 3. Identical vertical span & touching/overlapping horizontally -> merge
    for (unsigned i = 0; i < d->count; i++) {
        CpuRect *e = &d->rects[i];
        if (r.x1 >= e->x1 && r.y1 >= e->y1 && r.x2 <= e->x2 && r.y2 <= e->y2) return;
        if (e->x1 >= r.x1 && e->y1 >= r.y1 && e->x2 <= r.x2 && e->y2 <= r.y2) {
            *e = r;
            return;
        }
        if (e->y1 == r.y1 && e->y2 == r.y2 && r.x1 <= e->x2 && r.x2 >= e->x1) {
            if (r.x1 < e->x1) e->x1 = r.x1;
            if (r.x2 > e->x2) e->x2 = r.x2;
            return;
        }
        if (e->x1 == r.x1 && e->x2 == r.x2 && r.y1 <= e->y2 && r.y2 >= e->y1) {
            if (r.y1 < e->y1) e->y1 = r.y1;
            if (r.y2 > e->y2) e->y2 = r.y2;
            return;
        }
    }

    if (d->count < CPU_MAX_DAMAGE_RECTS) {
        d->rects[d->count++] = r;
        return;
    }

    // Overflow: collapse to bounding box of all rects + r
    CpuRect bbox = r;
    for (unsigned i = 0; i < d->count; i++) bbox = cpu_rect_union(bbox, d->rects[i]);
    d->rects[0] = bbox;
    d->count = 1;
}

static inline void
cpu_damage_merge(CpuDamage *dst, const CpuDamage *src, int width, int height) {
    if (src->full) {
        cpu_damage_mark_full(dst, width, height);
        return;
    }
    for (unsigned i = 0; i < src->count; i++) {
        cpu_damage_add(dst, src->rects[i].x1, src->rects[i].y1, src->rects[i].x2, src->rects[i].y2);
    }
}

static inline CpuRect
cpu_damage_bounds(const CpuDamage *d) {
    CpuRect bbox = {0, 0, 0, 0};
    for (unsigned i = 0; i < d->count; i++) bbox = cpu_rect_union(bbox, d->rects[i]);
    return bbox;
}

static inline bool
cpu_damage_intersects(const CpuDamage *d, CpuRect r) {
    if (!d || d->count == 0 || cpu_rect_is_empty(r)) return false;
    if (d->full) return true;
    for (unsigned i = 0; i < d->count; i++) {
        if (cpu_rect_intersects(d->rects[i], r)) return true;
    }
    return false;
}
