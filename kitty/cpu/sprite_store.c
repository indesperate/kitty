/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "cpu_renderer.h"
#include "color_lut.h"
#include "../glyph-cache.h"
#include <stdlib.h>
#include <string.h>

SPRITE_MAP_HANDLE
cpu_alloc_sprite_map(void) {
    CpuSpriteStore *store = calloc(1, sizeof(CpuSpriteStore));
    if (!store) fatal("Out of memory allocating CpuSpriteStore");
    store->generation = 1;
    return (SPRITE_MAP_HANDLE)store;
}

static void
free_entry(CpuSpriteEntry *e) {
    free(e->alpha);
    free(e->color_straight);
    free(e->underline_exclude);
    memset(e, 0, sizeof(*e));
}

void
cpu_free_sprite_data(FONTS_DATA_HANDLE fg) {
    if (!fg || !fg->sprite_map) return;
    CpuSpriteStore *store = (CpuSpriteStore *)fg->sprite_map;
    for (size_t i = 0; i < store->capacity; i++) {
        free_entry(&store->entries[i]);
    }
    free(store->entries);
    free(store);
    fg->sprite_map = NULL;
}

static void
ensure_store_capacity(CpuSpriteStore *store, sprite_index idx) {
    if (idx < store->capacity) return;
    size_t new_cap = store->capacity ? store->capacity : 512;
    while (new_cap <= idx) new_cap *= 2;
    CpuSpriteEntry *new_entries = realloc(store->entries, new_cap * sizeof(CpuSpriteEntry));
    if (!new_entries) fatal("Out of memory growing CpuSpriteStore");
    memset(new_entries + store->capacity, 0, (new_cap - store->capacity) * sizeof(CpuSpriteEntry));
    store->entries = new_entries;
    store->capacity = new_cap;
}

void
cpu_send_sprite_to_gpu(FONTS_DATA_HANDLE fg, sprite_index idx, pixel *buf, sprite_index decoration_idx) {
    if (!fg) return;
    if (!fg->sprite_map) fg->sprite_map = cpu_alloc_sprite_map();
    CpuSpriteStore *store = (CpuSpriteStore *)fg->sprite_map;
    const unsigned cw = fg->fcm.cell_width;
    const unsigned ch = fg->fcm.cell_height;
    if (!cw || !ch) return;

    bool need_gen_bump = false;
    if (store->cell_width != cw || store->cell_height != ch) {
        for (size_t i = 0; i < store->capacity; i++) free_entry(&store->entries[i]);
        store->cell_width = cw;
        store->cell_height = ch;
        need_gen_bump = true;
    }

    const sprite_index slot = idx & SPRITE_INDEX_MASK;
    ensure_store_capacity(store, slot);
    CpuSpriteEntry *e = &store->entries[slot];
    if (e->populated) need_gen_bump = true;
    free_entry(e);
    e->populated = true;
    e->decoration_idx = decoration_idx;

    const size_t area = (size_t)cw * ch;
    // Scan sprite buffer:
    // pixel layout from fonts.c is R<<24 | G<<16 | B<<8 | A (GL_RGBA + GL_UNSIGNED_INT_8_8_8_8).
    // Compute tight ink bounding box and detect whether any inked pixel is non-white (color emoji/bitmap).
    unsigned min_x = cw, max_x = 0, min_y = ch, max_y = 0;
    unsigned opaque_count = 0;
    bool is_colored = false;
    bool is_binary = true;
    for (unsigned y = 0; y < ch; y++) {
        const pixel *row = buf + (size_t)y * cw;
        for (unsigned x = 0; x < cw; x++) {
            uint32_t px = row[x];
            uint32_t a = px & 0xffu;
            if (a) {
                if (x < min_x) min_x = x;
                if (x + 1u > max_x) max_x = x + 1u;
                if (y < min_y) min_y = y;
                if (y + 1u > max_y) max_y = y + 1u;
                if ((px >> 8) != 0xffffffu) is_colored = true;
                if (a == 255u) opaque_count++;
                else is_binary = false;
            }
        }
    }

    e->min_x = (uint16_t)min_x;
    e->max_x = (uint16_t)max_x;
    e->min_y = (uint16_t)min_y;
    e->max_y = (uint16_t)max_y;
    e->is_colored = is_colored;
    const bool has_ink = (min_x < max_x && min_y < max_y);
    e->is_binary_mask = has_ink && !is_colored && is_binary;
    e->is_solid_rect = e->is_binary_mask && (opaque_count == (max_x - min_x) * (max_y - min_y));

    if (min_x < max_x && min_y < max_y) {
        e->alpha = malloc(area);
        if (!e->alpha) fatal("Out of memory allocating sprite alpha");
        if (is_colored) {
            e->color_straight = malloc(area * sizeof(uint32_t));
            if (!e->color_straight) fatal("Out of memory allocating color sprite");
            for (size_t i = 0; i < area; i++) {
                uint32_t px = buf[i];
                uint8_t r = (uint8_t)((px >> 24) & 0xffu);
                uint8_t g = (uint8_t)((px >> 16) & 0xffu);
                uint8_t b = (uint8_t)((px >> 8) & 0xffu);
                uint8_t a = (uint8_t)(px & 0xffu);
                e->alpha[i] = a;
                e->color_straight[i] = cpu_pack_argb(a, r, g, b);
            }
        } else {
            for (size_t i = 0; i < area; i++) {
                e->alpha[i] = (uint8_t)(buf[i] & 0xffu);
            }
        }
    }

    // Row ch stores underline exclusion zones (0xffffffff where excluded, 0 otherwise)
    const pixel *excl_row = buf + area;
    bool has_excl = false;
    for (unsigned x = 0; x < cw; x++) {
        if (excl_row[x] & 0xffu) {
            has_excl = true;
            break;
        }
    }
    if (has_excl) {
        e->underline_exclude = malloc(cw);
        if (!e->underline_exclude) fatal("Out of memory allocating underline exclusion mask");
        for (unsigned x = 0; x < cw; x++) {
            e->underline_exclude[x] = (excl_row[x] & 0xffu) ? 1u : 0u;
        }
        e->has_underline_exclude = true;
    }

    if (need_gen_bump) store->generation++;
}

const CpuSpriteEntry *
cpu_sprite_get(FONTS_DATA_HANDLE fg, sprite_index idx) {
    if (!fg || !fg->sprite_map) return NULL;
    const CpuSpriteStore *store = (const CpuSpriteStore *)fg->sprite_map;
    const sprite_index slot = idx & SPRITE_INDEX_MASK;
    if (slot >= store->capacity) return NULL;
    return &store->entries[slot];
}

sprite_index
cpu_sprite_decoration_idx(FONTS_DATA_HANDLE fg, sprite_index idx) {
    const CpuSpriteEntry *e = cpu_sprite_get(fg, idx);
    return e ? e->decoration_idx : 0;
}

uint64_t
cpu_sprite_generation(FONTS_DATA_HANDLE fg) {
    if (!fg || !fg->sprite_map) return 0;
    return ((const CpuSpriteStore *)fg->sprite_map)->generation;
}
