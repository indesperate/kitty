/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "x11_bridge.h"

#ifndef __APPLE__

#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#define LOAD_SYM(handle, target, name) (*(void **)(&(target)) = dlsym((handle), (name)))

static struct {
    bool initialized;
    bool ok;
    bool has_shm;
    void *x11_handle;
    void *xext_handle;

    Status (*XGetWindowAttributes)(Display *, Window, XWindowAttributes *);
    GC (*XCreateGC)(Display *, Drawable, unsigned long, XGCValues *);
    int (*XFreeGC)(Display *, GC);
    XImage *(*XCreateImage)(Display *, Visual *, unsigned int, int, int, char *, unsigned int, unsigned int, int, int);
    int (*XPutImage)(Display *, Drawable, GC, XImage *, int, int, int, int, unsigned int, unsigned int);
    int (*XFlush)(Display *);
    int (*XSync)(Display *, Bool);
    XErrorHandler (*XSetErrorHandler)(XErrorHandler);

    Bool (*XShmQueryExtension)(Display *);
    XImage *(*XShmCreateImage)(Display *, Visual *, unsigned int, int, char *, XShmSegmentInfo *, unsigned int, unsigned int);
    Status (*XShmAttach)(Display *, XShmSegmentInfo *);
    Status (*XShmDetach)(Display *, XShmSegmentInfo *);
    Status (*XShmPutImage)(Display *, Drawable, GC, XImage *, int, int, int, int, unsigned int, unsigned int, Bool);
} x11;

static bool shm_attach_failed = false;

static int
shm_error_handler(Display *dpy, XErrorEvent *ev) {
    (void)dpy;
    (void)ev;
    shm_attach_failed = true;
    return 0;
}

struct CpuX11Buffer {
    Display *dpy;
    Window win;
    Visual *visual;
    int depth;
    GC gc;
    unsigned width, height, stride_px;
    bool using_shm;
    bool shm_sync_pending;
    bool needs_swizzle;
    XImage *ximg;
    XShmSegmentInfo shminfo;
    uint32_t *pixels;
    uint32_t *swizzle_row;
};

static const char *last_transport = "X11";

bool
cpu_x11_init(void) {
    if (x11.initialized) return x11.ok;
    x11.initialized = true;

    x11.x11_handle = dlopen("libX11.so.6", RTLD_LAZY | RTLD_NOLOAD);
    if (!x11.x11_handle) x11.x11_handle = dlopen("libX11.so.6", RTLD_LAZY);
    if (!x11.x11_handle) x11.x11_handle = dlopen("libX11.so", RTLD_LAZY);
    if (!x11.x11_handle) return false;

    LOAD_SYM(x11.x11_handle, x11.XGetWindowAttributes, "XGetWindowAttributes");
    LOAD_SYM(x11.x11_handle, x11.XCreateGC, "XCreateGC");
    LOAD_SYM(x11.x11_handle, x11.XFreeGC, "XFreeGC");
    LOAD_SYM(x11.x11_handle, x11.XCreateImage, "XCreateImage");
    LOAD_SYM(x11.x11_handle, x11.XPutImage, "XPutImage");
    LOAD_SYM(x11.x11_handle, x11.XFlush, "XFlush");
    LOAD_SYM(x11.x11_handle, x11.XSync, "XSync");
    LOAD_SYM(x11.x11_handle, x11.XSetErrorHandler, "XSetErrorHandler");

    if (!x11.XGetWindowAttributes || !x11.XCreateGC || !x11.XFreeGC ||
        !x11.XCreateImage || !x11.XPutImage || !x11.XFlush || !x11.XSync || !x11.XSetErrorHandler) {
        return false;
    }

    x11.xext_handle = dlopen("libXext.so.6", RTLD_LAZY | RTLD_NOLOAD);
    if (!x11.xext_handle) x11.xext_handle = dlopen("libXext.so.6", RTLD_LAZY);
    if (!x11.xext_handle) x11.xext_handle = dlopen("libXext.so", RTLD_LAZY);
    if (x11.xext_handle) {
        LOAD_SYM(x11.xext_handle, x11.XShmQueryExtension, "XShmQueryExtension");
        LOAD_SYM(x11.xext_handle, x11.XShmCreateImage, "XShmCreateImage");
        LOAD_SYM(x11.xext_handle, x11.XShmAttach, "XShmAttach");
        LOAD_SYM(x11.xext_handle, x11.XShmDetach, "XShmDetach");
        LOAD_SYM(x11.xext_handle, x11.XShmPutImage, "XShmPutImage");
        x11.has_shm = x11.XShmQueryExtension && x11.XShmCreateImage && x11.XShmAttach && x11.XShmDetach && x11.XShmPutImage;
    }

    x11.ok = true;
    return true;
}

void
cpu_x11_shutdown(void) {
    // Keep handles open until process exit (GLFW also shares them).
}

static void
release_image(CpuX11Buffer *buf) {
    if (!buf) return;
    if (buf->ximg) {
        if (buf->using_shm) {
            if (buf->dpy) {
                buf->shm_sync_pending = false;
                x11.XShmDetach(buf->dpy, &buf->shminfo);
                x11.XSync(buf->dpy, False);
            }
            if (buf->shminfo.shmaddr && buf->shminfo.shmaddr != (char *)-1) {
                shmdt(buf->shminfo.shmaddr);
            }
            buf->ximg->data = NULL;
            XDestroyImage(buf->ximg);
            buf->pixels = NULL;
        } else {
            // XDestroyImage frees ximg->data if non-NULL
            buf->ximg->data = NULL;
            XDestroyImage(buf->ximg);
            free(buf->pixels);
            buf->pixels = NULL;
        }
        buf->ximg = NULL;
    } else {
        free(buf->pixels);
        buf->pixels = NULL;
    }
    free(buf->swizzle_row);
    buf->swizzle_row = NULL;
    buf->using_shm = false;
    buf->width = 0;
    buf->height = 0;
    buf->stride_px = 0;
}

static bool
allocate_image(CpuX11Buffer *buf, unsigned width, unsigned height) {
    if (width == 0) width = 1;
    if (height == 0) height = 1;
    release_image(buf);

    bool try_shm = x11.has_shm && x11.XShmQueryExtension(buf->dpy);
    const char *no_shm_env = getenv("KITTY_CPU_NO_SHM");
    if (no_shm_env && no_shm_env[0] == '1') try_shm = false;

    if (try_shm) {
        memset(&buf->shminfo, 0, sizeof(buf->shminfo));
        buf->shminfo.shmid = -1;
        XImage *img = x11.XShmCreateImage(
            buf->dpy, buf->visual, (unsigned int)buf->depth, ZPixmap, NULL, &buf->shminfo, width, height);
        if (img && img->bits_per_pixel == 32 && (img->bytes_per_line % 4) == 0) {
            size_t total_bytes = (size_t)img->bytes_per_line * (size_t)img->height;
            int shmid = shmget(IPC_PRIVATE, total_bytes, IPC_CREAT | 0600);
            if (shmid >= 0) {
                char *addr = (char *)shmat(shmid, NULL, 0);
                // Mark segment for automatic kernel cleanup as soon as both client and X server detach
                shmctl(shmid, IPC_RMID, NULL);
                if (addr != (char *)-1) {
                    buf->shminfo.shmid = shmid;
                    buf->shminfo.shmaddr = addr;
                    buf->shminfo.readOnly = False;
                    img->data = addr;

                    shm_attach_failed = false;
                    x11.XSync(buf->dpy, False);
                    XErrorHandler prev = x11.XSetErrorHandler(shm_error_handler);
                    Status st = x11.XShmAttach(buf->dpy, &buf->shminfo);
                    x11.XSync(buf->dpy, False);
                    x11.XSetErrorHandler(prev);

                    if (st && !shm_attach_failed) {
                        buf->ximg = img;
                        buf->pixels = (uint32_t *)addr;
                        buf->width = width;
                        buf->height = height;
                        buf->stride_px = (unsigned)(img->bytes_per_line / 4);
                        buf->using_shm = true;
                        buf->needs_swizzle = (buf->visual->red_mask != 0x00ff0000ul ||
                                              buf->visual->green_mask != 0x0000ff00ul ||
                                              buf->visual->blue_mask != 0x000000fful);
                        memset(addr, 0, total_bytes);
                        last_transport = "X11 MIT-SHM";
                        return true;
                    }
                    shmdt(addr);
                }
            }
            img->data = NULL;
            XDestroyImage(img);
        } else if (img) {
            img->data = NULL;
            XDestroyImage(img);
        }
    }

    // Fallback: standard client memory + XPutImage (works over remote/SSH X11 or without SHM)
    size_t row_bytes = (size_t)width * 4u;
    size_t total_bytes = row_bytes * (size_t)height;
    uint32_t *mem = calloc(1, total_bytes);
    if (!mem) return false;
    XImage *img = x11.XCreateImage(
        buf->dpy, buf->visual, (unsigned int)buf->depth, ZPixmap, 0, (char *)mem, width, height, 32, (int)row_bytes);
    if (!img) {
        free(mem);
        return false;
    }
    buf->ximg = img;
    buf->pixels = mem;
    buf->width = width;
    buf->height = height;
    buf->stride_px = width;
    buf->using_shm = false;
    buf->needs_swizzle = (buf->visual->red_mask != 0x00ff0000ul ||
                          buf->visual->green_mask != 0x0000ff00ul ||
                          buf->visual->blue_mask != 0x000000fful);
    last_transport = "X11 XPutImage";
    return true;
}

CpuX11Buffer *
cpu_x11_buffer_create(void *x11_display, unsigned long x11_window, unsigned width, unsigned height) {
    if (!x11_display || !x11_window) return NULL;
    if (!cpu_x11_init()) return NULL;
    Display *dpy = (Display *)x11_display;
    Window win = (Window)x11_window;

    XWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    if (!x11.XGetWindowAttributes(dpy, win, &attrs)) return NULL;

    CpuX11Buffer *buf = calloc(1, sizeof(CpuX11Buffer));
    if (!buf) return NULL;
    buf->dpy = dpy;
    buf->win = win;
    buf->visual = attrs.visual;
    buf->depth = attrs.depth;

    XGCValues gcv;
    memset(&gcv, 0, sizeof(gcv));
    gcv.graphics_exposures = False;
    buf->gc = x11.XCreateGC(dpy, win, GCGraphicsExposures, &gcv);
    if (!buf->gc) {
        free(buf);
        return NULL;
    }

    if (width == 0 && attrs.width > 0) width = (unsigned)attrs.width;
    if (height == 0 && attrs.height > 0) height = (unsigned)attrs.height;
    if (!allocate_image(buf, width, height)) {
        x11.XFreeGC(dpy, buf->gc);
        free(buf);
        return NULL;
    }
    return buf;
}

bool
cpu_x11_buffer_resize(CpuX11Buffer *buf, unsigned width, unsigned height) {
    if (!buf) return false;
    if (width == 0) width = 1;
    if (height == 0) height = 1;
    if (buf->width == width && buf->height == height && buf->pixels) return true;
    return allocate_image(buf, width, height);
}

void
cpu_x11_buffer_destroy(CpuX11Buffer *buf) {
    if (!buf) return;
    release_image(buf);
    if (buf->gc && buf->dpy) {
        x11.XFreeGC(buf->dpy, buf->gc);
        buf->gc = NULL;
    }
    free(buf);
}

uint32_t *
cpu_x11_buffer_pixels(CpuX11Buffer *buf, unsigned *width, unsigned *height, unsigned *stride_px, int *depth) {
    if (!buf) return NULL;
    if (width) *width = buf->width;
    if (height) *height = buf->height;
    if (stride_px) *stride_px = buf->stride_px;
    if (depth) *depth = buf->depth;
    return buf->pixels;
}

void
cpu_x11_buffer_present_rect(CpuX11Buffer *buf, int x, int y, int w, int h) {
    if (!buf || !buf->ximg || !buf->dpy || !buf->win) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)buf->width) w = (int)buf->width - x;
    if (y + h > (int)buf->height) h = (int)buf->height - y;
    if (w <= 0 || h <= 0) return;

    if (buf->using_shm) {
        x11.XShmPutImage(buf->dpy, buf->win, buf->gc, buf->ximg, x, y, x, y, (unsigned int)w, (unsigned int)h, False);
    } else {
        x11.XPutImage(buf->dpy, buf->win, buf->gc, buf->ximg, x, y, x, y, (unsigned int)w, (unsigned int)h);
    }
}

void
cpu_x11_buffer_flush(CpuX11Buffer *buf) {
    if (!buf || !buf->dpy) return;
    x11.XFlush(buf->dpy);
    if (buf->using_shm) {
        // Defer XSync until the start of the next frame's write so X11's SHM copy
        // overlaps with kitty's idle/PTY-read/parse/diff phases.
        buf->shm_sync_pending = true;
    }
}

void
cpu_x11_buffer_sync_before_write(CpuX11Buffer *buf) {
    if (!buf || !buf->shm_sync_pending || !buf->dpy) return;
    x11.XSync(buf->dpy, False);
    buf->shm_sync_pending = false;
}

bool
cpu_x11_buffer_uses_shm(const CpuX11Buffer *buf) {
    return buf && buf->using_shm;
}

const char *
cpu_x11_transport_name(void) {
    return last_transport;
}

#else

#include <stdlib.h>

struct CpuX11Buffer {
    uint32_t *pixels;
    unsigned width, height;
};

bool cpu_x11_init(void) { return false; }
void cpu_x11_shutdown(void) {}
CpuX11Buffer *cpu_x11_buffer_create(void *d, unsigned long w, unsigned width, unsigned height) {
    (void)d; (void)w;
    CpuX11Buffer *b = calloc(1, sizeof(CpuX11Buffer));
    if (!b) return NULL;
    b->width = width ? width : 1;
    b->height = height ? height : 1;
    b->pixels = calloc((size_t)b->width * b->height, sizeof(uint32_t));
    return b;
}
bool cpu_x11_buffer_resize(CpuX11Buffer *buf, unsigned width, unsigned height) {
    if (!buf) return false;
    free(buf->pixels);
    buf->width = width ? width : 1;
    buf->height = height ? height : 1;
    buf->pixels = calloc((size_t)buf->width * buf->height, sizeof(uint32_t));
    return buf->pixels != NULL;
}
void cpu_x11_buffer_destroy(CpuX11Buffer *buf) {
    if (!buf) return;
    free(buf->pixels);
    free(buf);
}
uint32_t *cpu_x11_buffer_pixels(CpuX11Buffer *buf, unsigned *width, unsigned *height, unsigned *stride_px, int *depth) {
    if (!buf) return NULL;
    if (width) *width = buf->width;
    if (height) *height = buf->height;
    if (stride_px) *stride_px = buf->width;
    if (depth) *depth = 32;
    return buf->pixels;
}
void cpu_x11_buffer_present_rect(CpuX11Buffer *buf, int x, int y, int w, int h) { (void)buf; (void)x; (void)y; (void)w; (void)h; }
void cpu_x11_buffer_flush(CpuX11Buffer *buf) { (void)buf; }
void cpu_x11_buffer_sync_before_write(CpuX11Buffer *buf) { (void)buf; }
bool cpu_x11_buffer_uses_shm(const CpuX11Buffer *buf) { (void)buf; return false; }
const char *cpu_x11_transport_name(void) { return "offscreen"; }

#endif
