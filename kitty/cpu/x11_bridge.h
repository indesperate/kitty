/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct CpuX11Buffer CpuX11Buffer;

bool cpu_x11_init(void);
void cpu_x11_shutdown(void);
CpuX11Buffer *cpu_x11_buffer_create(void *x11_display, unsigned long x11_window, unsigned width, unsigned height);
bool cpu_x11_buffer_resize(CpuX11Buffer *buf, unsigned width, unsigned height);
void cpu_x11_buffer_destroy(CpuX11Buffer *buf);
uint32_t *cpu_x11_buffer_pixels(CpuX11Buffer *buf, unsigned *width, unsigned *height, unsigned *stride_px, int *depth);
void cpu_x11_buffer_present_rect(CpuX11Buffer *buf, int x, int y, int w, int h);
void cpu_x11_buffer_flush(CpuX11Buffer *buf);
void cpu_x11_buffer_sync_before_write(CpuX11Buffer *buf);
bool cpu_x11_buffer_uses_shm(const CpuX11Buffer *buf);
const char *cpu_x11_transport_name(void);
