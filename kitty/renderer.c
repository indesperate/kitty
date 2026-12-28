/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "state.h"
#include "gpu.h"
#include "fonts.h"
#include "cleanup.h"
#include "cpu/cpu_renderer.h"

#ifdef KITTY_CPU_ONLY
GPUDriver gpu_driver = {0};

const char *load_gpu_driver(const char *path UNUSED, bool debug_rendering UNUSED, GPURendererKind renderer UNUSED) {
    return "GPU drivers are disabled in CPU-only build";
}
bool set_gpu_driver_candidates(const GPUDriverCandidate *candidates UNUSED, size_t count UNUSED, bool debug_rendering UNUSED) {
    return true;
}
const char *load_next_gpu_driver(const GPUNativeWindow *display UNUSED) {
    return "GPU drivers are disabled in CPU-only build";
}
bool has_untried_gpu_drivers(void) {
    return false;
}
const char *load_next_gpu_driver_async(const GPUNativeWindow *display UNUSED) {
    return "GPU drivers are disabled in CPU-only build";
}
const char *wait_for_gpu_driver(void) {
    return NULL;
}
const char *initialize_gpu_driver(void) {
    return "GPU drivers are disabled in CPU-only build";
}
void unload_gpu_driver(void) {}
#else
extern bool gl_backend_initialize_gpu(void);
extern void gl_backend_cleanup_shader_resources_on_terminate(void);
extern void gl_backend_bind_shader_globals_to_current_context(void);
extern void gl_backend_upload_gamma_lut(void);
extern ssize_t gl_backend_create_cell_vao(void);
extern ssize_t gl_backend_create_border_vao(void);
extern void gl_backend_free_vao(ssize_t vao_idx);
extern void gl_backend_free_texture(gpu_texture_t *tex_id);
extern void gl_backend_free_framebuffer(gpu_render_target_t *fb_id);
extern void gl_backend_free_layers_render_texture(void);
extern void gl_backend_free_render_targets_for_os_window(OSWindow *w);
extern void gl_backend_create_render_targets_for_os_window(OSWindow *w);
extern void gl_backend_free_pointer_map_texture(void);
extern SPRITE_MAP_HANDLE gl_backend_alloc_sprite_map(void);
extern void gl_backend_free_sprite_data(FONTS_DATA_HANDLE fg);
extern void gl_backend_send_sprite_to_gpu(FONTS_DATA_HANDLE fg, sprite_index idx, pixel *buf, sprite_index decoration_idx);
extern void gl_backend_send_image_to_gpu(gpu_texture_t *tex_id, const void *data, int32_t width, int32_t height, bool is_opaque, bool is_4byte_aligned, bool linear, RepeatStrategy repeat);
extern void gl_backend_send_indexed_image_to_gpu(gpu_texture_t *tex_id, const void *data, int32_t width, int32_t height, unsigned bytes_per_pixel, bool is_4byte_aligned);
extern void gl_backend_set_gpu_viewport(unsigned w, unsigned h);
extern void gl_backend_blank_canvas(float background_opacity, color_type color_in_srgb, bool for_final_output);
extern void gl_backend_blank_os_window(OSWindow *osw);
extern bool gl_backend_send_cell_data_to_gpu(ssize_t vao_idx, Screen *screen, OSWindow *os_window);
extern bool gl_backend_screen_needs_rendering_in_layers(OSWindow *os_window, Window *w, Screen *screen);
extern void gl_backend_setup_os_window_for_rendering(OSWindow *os_window, Tab *tab, Window *active_window, bool start, monotonic_t now);
extern void gl_backend_draw_cursor_trail_if_needed(Tab *tab, Window *active_window);
extern void gl_backend_draw_borders(BorderRects *br, unsigned start, unsigned count, color_type active_window_bg, unsigned int num_visible_windows, bool all_windows_have_same_bg, OSWindow *w, const Window *floating_window);
extern void gl_backend_draw_rounded_borders(BorderRects *br, unsigned start, unsigned count, color_type active_window_bg, unsigned int num_visible_windows, bool all_windows_have_same_bg, OSWindow *w, const Window *floating_window);
extern void gl_backend_draw_cells(const WindowRenderData *srd, OSWindow *os_window, bool is_active_window, bool is_tab_bar, bool is_single_window, Window *window, const Window *title_bar_of, monotonic_t now);
extern void gl_backend_take_screenshot_of_rectangular_region(OSWindow *os_window, Region region, unsigned char *dst_buf, unsigned *thumb_w, unsigned *thumb_h, bool no_scaling);
extern bool gl_backend_current_framebuffer_is_ok(void);
extern void gl_backend_init_shader_animation_state(OSWindow *osw);
extern monotonic_t gl_backend_update_custom_shader_animations(ShaderAnimEventMask event_mask, monotonic_t now, OSWindow *os_window);
extern bool gl_backend_custom_shader_needs_render(const ShaderAnimState *before, const ShaderAnimState *after, ShaderAnimEventMask event_mask, monotonic_t now);
extern bool gl_backend_builtin_progress_bar_enabled(void);
extern bool gl_backend_progress_bar_is_animating(const Screen *screen, monotonic_t now);
extern void gl_backend_map_pointer_position(const OSWindow *os_window, double *x, double *y);
extern bool gl_backend_init_shaders(PyObject *module);
#endif

#ifdef KITTY_CPU_ONLY
#define DISPATCH_VOID(cpu_call, gl_call) do { cpu_call; } while (0)
#define DISPATCH_RET(cpu_call, gl_call) return (cpu_call)
#else
#define DISPATCH_VOID(cpu_call, gl_call) do { if (global_state.use_cpu_renderer) { cpu_call; } else { gl_call; } } while (0)
#define DISPATCH_RET(cpu_call, gl_call) return global_state.use_cpu_renderer ? (cpu_call) : (gl_call)
#endif

bool initialize_gpu(void) {
    DISPATCH_RET(cpu_initialize(), gl_backend_initialize_gpu());
}

void cleanup_shader_resources_on_terminate(void) {
    DISPATCH_VOID(cpu_cleanup_on_terminate(), gl_backend_cleanup_shader_resources_on_terminate());
}

void bind_shader_globals_to_current_context(void) {
    DISPATCH_VOID(cpu_bind_shader_globals(), gl_backend_bind_shader_globals_to_current_context());
}

void upload_gamma_lut(void) {
    DISPATCH_VOID(cpu_upload_gamma_lut(), gl_backend_upload_gamma_lut());
}

ssize_t create_cell_vao(void) {
    DISPATCH_RET(cpu_create_cell_vao(), gl_backend_create_cell_vao());
}

ssize_t create_border_vao(void) {
    DISPATCH_RET(cpu_create_border_vao(), gl_backend_create_border_vao());
}

void free_vao(ssize_t vao_idx) {
    DISPATCH_VOID(cpu_free_vao(vao_idx), gl_backend_free_vao(vao_idx));
}

void free_texture(gpu_texture_t *tex_id) {
    DISPATCH_VOID(cpu_free_texture(tex_id), gl_backend_free_texture(tex_id));
}

void free_framebuffer(gpu_render_target_t *fb_id) {
    DISPATCH_VOID(cpu_free_framebuffer(fb_id), gl_backend_free_framebuffer(fb_id));
}

void free_layers_render_texture(void) {
    DISPATCH_VOID((void)0, gl_backend_free_layers_render_texture());
}

void free_render_targets_for_os_window(OSWindow *w) {
    DISPATCH_VOID((void)w, gl_backend_free_render_targets_for_os_window(w));
}

void create_render_targets_for_os_window(OSWindow *w) {
    DISPATCH_VOID((void)w, gl_backend_create_render_targets_for_os_window(w));
}

void free_pointer_map_texture(void) {
    DISPATCH_VOID((void)0, gl_backend_free_pointer_map_texture());
}

SPRITE_MAP_HANDLE alloc_sprite_map(void) {
    DISPATCH_RET(cpu_alloc_sprite_map(), gl_backend_alloc_sprite_map());
}

void free_sprite_data(FONTS_DATA_HANDLE fg) {
    DISPATCH_VOID(cpu_free_sprite_data(fg), gl_backend_free_sprite_data(fg));
}

void send_sprite_to_gpu(FONTS_DATA_HANDLE fg, sprite_index idx, pixel *buf, sprite_index decoration_idx) {
    DISPATCH_VOID(cpu_send_sprite_to_gpu(fg, idx, buf, decoration_idx), gl_backend_send_sprite_to_gpu(fg, idx, buf, decoration_idx));
}

void send_image_to_gpu(gpu_texture_t *tex_id, const void *data, int32_t width, int32_t height, bool is_opaque, bool is_4byte_aligned, bool linear, RepeatStrategy repeat) {
    DISPATCH_VOID(
        cpu_send_image_to_gpu(tex_id, data, width, height, is_opaque, is_4byte_aligned, linear, repeat),
        gl_backend_send_image_to_gpu(tex_id, data, width, height, is_opaque, is_4byte_aligned, linear, repeat));
}

void send_indexed_image_to_gpu(gpu_texture_t *tex_id, const void *data, int32_t width, int32_t height, unsigned bytes_per_pixel, bool is_4byte_aligned) {
    DISPATCH_VOID(
        cpu_send_indexed_image_to_gpu(tex_id, data, width, height, bytes_per_pixel, is_4byte_aligned),
        gl_backend_send_indexed_image_to_gpu(tex_id, data, width, height, bytes_per_pixel, is_4byte_aligned));
}

void set_gpu_viewport(unsigned w, unsigned h) {
    DISPATCH_VOID(cpu_set_viewport(w, h), gl_backend_set_gpu_viewport(w, h));
}

void blank_canvas(float background_opacity, color_type color_in_srgb, bool for_final_output) {
    DISPATCH_VOID(cpu_blank_canvas(background_opacity, color_in_srgb, for_final_output), gl_backend_blank_canvas(background_opacity, color_in_srgb, for_final_output));
}

void blank_os_window(OSWindow *osw) {
    DISPATCH_VOID(cpu_blank_os_window(osw), gl_backend_blank_os_window(osw));
}

bool send_cell_data_to_gpu(ssize_t vao_idx, Screen *screen, OSWindow *os_window) {
    DISPATCH_RET(cpu_send_cell_data_to_gpu(vao_idx, screen, os_window), gl_backend_send_cell_data_to_gpu(vao_idx, screen, os_window));
}

bool screen_needs_rendering_in_layers(OSWindow *os_window, Window *w, Screen *screen) {
    DISPATCH_RET(cpu_screen_needs_rendering_in_layers(os_window, w, screen), gl_backend_screen_needs_rendering_in_layers(os_window, w, screen));
}

void setup_os_window_for_rendering(OSWindow *os_window, Tab *tab, Window *active_window, bool start, monotonic_t now) {
    DISPATCH_VOID(
        cpu_setup_os_window_for_rendering(os_window, tab, active_window, start, now),
        gl_backend_setup_os_window_for_rendering(os_window, tab, active_window, start, now));
}

void draw_cursor_trail_if_needed(Tab *tab, Window *active_window) {
    DISPATCH_VOID(
        cpu_draw_cursor_trail_if_needed(tab, active_window),
        gl_backend_draw_cursor_trail_if_needed(tab, active_window));
}

void draw_borders(BorderRects *br, unsigned start, unsigned count, color_type active_window_bg, unsigned int num_visible_windows, bool all_windows_have_same_bg, OSWindow *w, const Window *floating_window) {
    DISPATCH_VOID(
        cpu_draw_borders(br, start, count, active_window_bg, num_visible_windows, all_windows_have_same_bg, w, floating_window),
        gl_backend_draw_borders(br, start, count, active_window_bg, num_visible_windows, all_windows_have_same_bg, w, floating_window));
}

void draw_rounded_borders(BorderRects *br, unsigned start, unsigned count, color_type active_window_bg, unsigned int num_visible_windows, bool all_windows_have_same_bg, OSWindow *w, const Window *floating_window) {
    DISPATCH_VOID(
        cpu_draw_rounded_borders(br, start, count, active_window_bg, num_visible_windows, all_windows_have_same_bg, w, floating_window),
        gl_backend_draw_rounded_borders(br, start, count, active_window_bg, num_visible_windows, all_windows_have_same_bg, w, floating_window));
}

void draw_cells(const WindowRenderData *srd, OSWindow *os_window, bool is_active_window, bool is_tab_bar, bool is_single_window, Window *window, const Window *title_bar_of, monotonic_t now) {
    DISPATCH_VOID(
        cpu_draw_cells(srd, os_window, is_active_window, is_tab_bar, is_single_window, window, title_bar_of, now),
        gl_backend_draw_cells(srd, os_window, is_active_window, is_tab_bar, is_single_window, window, title_bar_of, now));
}

void take_screenshot_of_rectangular_region(OSWindow *os_window, Region region, unsigned char *dst_buf, unsigned *thumb_w, unsigned *thumb_h, bool no_scaling) {
    DISPATCH_VOID(
        cpu_take_screenshot_of_rectangular_region(os_window, region, dst_buf, thumb_w, thumb_h, no_scaling),
        gl_backend_take_screenshot_of_rectangular_region(os_window, region, dst_buf, thumb_w, thumb_h, no_scaling));
}

bool current_framebuffer_is_ok(void) {
    DISPATCH_RET(cpu_current_framebuffer_is_ok(), gl_backend_current_framebuffer_is_ok());
}

void init_shader_animation_state(OSWindow *osw) {
    DISPATCH_VOID(cpu_init_shader_animation_state(osw), gl_backend_init_shader_animation_state(osw));
}

monotonic_t update_custom_shader_animations(ShaderAnimEventMask event_mask, monotonic_t now, OSWindow *os_window) {
    DISPATCH_RET(
        cpu_update_custom_shader_animations(event_mask, now, os_window),
        gl_backend_update_custom_shader_animations(event_mask, now, os_window));
}

bool custom_shader_needs_render(const ShaderAnimState *before, const ShaderAnimState *after, ShaderAnimEventMask event_mask, monotonic_t now) {
    DISPATCH_RET(
        cpu_custom_shader_needs_render(before, after, event_mask, now),
        gl_backend_custom_shader_needs_render(before, after, event_mask, now));
}

bool builtin_progress_bar_enabled(void) {
    DISPATCH_RET(cpu_builtin_progress_bar_enabled(), gl_backend_builtin_progress_bar_enabled());
}

bool progress_bar_is_animating(const Screen *screen, monotonic_t now) {
    DISPATCH_RET(cpu_progress_bar_is_animating(screen, now), gl_backend_progress_bar_is_animating(screen, now));
}

void map_pointer_position(const OSWindow *os_window, double *x, double *y) {
    DISPATCH_VOID(cpu_map_pointer_position(os_window, x, y), gl_backend_map_pointer_position(os_window, x, y));
}

// Python helpers {{{
static PyObject *
py_is_cpu_renderer(PyObject *self UNUSED, PyObject *args UNUSED) {
    if (global_state.use_cpu_renderer) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *
py_gpu_driver_version_string_dispatch(PyObject *self UNUSED, PyObject *args UNUSED) {
    if (global_state.use_cpu_renderer) return PyUnicode_FromString(cpu_driver_version_string());
    return PyUnicode_FromString(gpu_version_string());
}

static PyObject *
py_gpu_driver_name_dispatch(PyObject *self UNUSED, PyObject *args UNUSED) {
    if (global_state.use_cpu_renderer) return PyUnicode_FromString("CPU");
    return PyUnicode_FromString(gpu_driver_name());
}

static PyObject *
py_gpu_shader_target_dispatch(PyObject *self UNUSED, PyObject *args UNUSED) {
    if (global_state.use_cpu_renderer) return PyUnicode_FromString("");
    return PyUnicode_FromString(gpu_shader_target());
}

#ifdef KITTY_CPU_ONLY
static PyObject *
py_compile_program_stub(PyObject *self UNUSED, PyObject *args UNUSED) {
    Py_RETURN_NONE;
}

static PyObject *
py_sprite_map_set_limits_stub(PyObject *self UNUSED, PyObject *args) {
    unsigned w = 16384, h = 2048;
    if (!PyArg_ParseTuple(args, "II", &w, &h)) return NULL;
    sprite_tracker_set_limits(w, h);
    Py_RETURN_NONE;
}

static PyObject *
py_load_gpu_driver_stub(PyObject *self UNUSED, PyObject *args UNUSED) {
    PyErr_SetString(PyExc_RuntimeError, "GPU drivers are disabled in CPU-only build");
    return NULL;
}

static PyObject *
py_noop_varargs(PyObject *self UNUSED, PyObject *args UNUSED) {
    Py_RETURN_NONE;
}

static PyObject *
py_false_varargs(PyObject *self UNUSED, PyObject *args UNUSED) {
    Py_RETURN_FALSE;
}

static PyObject *
py_decorations_map_new_size_stub(PyObject *self UNUSED, PyObject *args) {
    unsigned long count = 0, cur = 0, max_sz = 0;
    if (!PyArg_ParseTuple(args, "kkk", &count, &cur, &max_sz)) return NULL;
    return Py_BuildValue("ii", (int)count, 1);
}

static PyObject *
py_sample_pointer_map_stub(PyObject *self UNUSED, PyObject *args) {
    Py_buffer data;
    double u = 0, v = 0;
    if (!PyArg_ParseTuple(args, "y*dd", &data, &u, &v)) return NULL;
    PyBuffer_Release(&data);
    return Py_BuildValue("dd", u, v);
}

static PyMethodDef cpu_only_methods[] = {
    {"compile_program", (PyCFunction)py_compile_program_stub, METH_VARARGS, ""},
    {"sprite_map_set_limits", (PyCFunction)py_sprite_map_set_limits_stub, METH_VARARGS, ""},
    {"gpu_driver_version_string", (PyCFunction)py_gpu_driver_version_string_dispatch, METH_NOARGS, ""},
    {"gpu_driver_name", (PyCFunction)py_gpu_driver_name_dispatch, METH_NOARGS, ""},
    {"gpu_shader_target", (PyCFunction)py_gpu_shader_target_dispatch, METH_NOARGS, ""},
    {"load_gpu_driver", (PyCFunction)py_load_gpu_driver_stub, METH_VARARGS, ""},
    {"is_cpu_renderer", (PyCFunction)py_is_cpu_renderer, METH_NOARGS, ""},
    {"custom_shader_needs_render", (PyCFunction)py_false_varargs, METH_VARARGS, ""},
    {"decorations_map_new_size", (PyCFunction)py_decorations_map_new_size_stub, METH_VARARGS, ""},
    {"simulate_custom_shader_render_ticks", (PyCFunction)py_noop_varargs, METH_VARARGS, ""},
    {"sample_pointer_map", (PyCFunction)py_sample_pointer_map_stub, METH_VARARGS, ""},
    {"fire_custom_shader_event", (PyCFunction)py_noop_varargs, METH_VARARGS, ""},
    {"simulate_custom_shader_animation", (PyCFunction)py_noop_varargs, METH_VARARGS, ""},
    {NULL, NULL, 0, NULL}
};
#else
static PyMethodDef dispatch_override_methods[] = {
    {"gpu_driver_version_string", (PyCFunction)py_gpu_driver_version_string_dispatch, METH_NOARGS, ""},
    {"gpu_driver_name", (PyCFunction)py_gpu_driver_name_dispatch, METH_NOARGS, ""},
    {"gpu_shader_target", (PyCFunction)py_gpu_shader_target_dispatch, METH_NOARGS, ""},
    {"is_cpu_renderer", (PyCFunction)py_is_cpu_renderer, METH_NOARGS, ""},
    {NULL, NULL, 0, NULL}
};
#endif

bool
init_shaders(PyObject *module) {
#ifdef KITTY_CPU_ONLY
    global_state.use_cpu_renderer = true;
    global_state.supports_framebuffer_srgb = true;
    enum {
        CELL_PROGRAM = 0, CELL_FG_PROGRAM, CELL_BG_PROGRAM, BORDERS_PROGRAM,
        GRAPHICS_PROGRAM, GRAPHICS_PREMULT_PROGRAM, GRAPHICS_ALPHA_MASK_PROGRAM,
        GRAPHICS_INDEXED_PROGRAM, GRAPHICS_INDEXED_UNSCALED_PROGRAM,
        BGIMAGE_PROGRAM, TINT_PROGRAM, TRAIL_PROGRAM, BLIT_PROGRAM,
        SCREENSHOT_PROGRAM, ROUNDED_RECT_PROGRAM, PADDING_PROGRAM,
        FRAME_PROGRAM, CUSTOM_END_PROGRAM
    };
#define C(name, val) if (PyModule_AddIntConstant(module, name, (long)(val)) != 0) return false
    C("CELL_PROGRAM", CELL_PROGRAM);
    C("CELL_FG_PROGRAM", CELL_FG_PROGRAM);
    C("CELL_BG_PROGRAM", CELL_BG_PROGRAM);
    C("BORDERS_PROGRAM", BORDERS_PROGRAM);
    C("GRAPHICS_PROGRAM", GRAPHICS_PROGRAM);
    C("GRAPHICS_PREMULT_PROGRAM", GRAPHICS_PREMULT_PROGRAM);
    C("GRAPHICS_ALPHA_MASK_PROGRAM", GRAPHICS_ALPHA_MASK_PROGRAM);
    C("GRAPHICS_INDEXED_PROGRAM", GRAPHICS_INDEXED_PROGRAM);
    C("GRAPHICS_INDEXED_UNSCALED_PROGRAM", GRAPHICS_INDEXED_UNSCALED_PROGRAM);
    C("BGIMAGE_PROGRAM", BGIMAGE_PROGRAM);
    C("TINT_PROGRAM", TINT_PROGRAM);
    C("TRAIL_PROGRAM", TRAIL_PROGRAM);
    C("BLIT_PROGRAM", BLIT_PROGRAM);
    C("SCREENSHOT_PROGRAM", SCREENSHOT_PROGRAM);
    C("ROUNDED_RECT_PROGRAM", ROUNDED_RECT_PROGRAM);
    C("PADDING_PROGRAM", PADDING_PROGRAM);
    C("FRAME_PROGRAM", FRAME_PROGRAM);
    C("CUSTOM_END_PROGRAM", CUSTOM_END_PROGRAM);
    C("MAX_CUSTOM_SHADER_GROUPS", MAX_CUSTOM_SHADER_GROUPS);
    C("MAX_SHADER_ANIM_USER_EVENTS", MAX_SHADER_ANIM_USER_EVENTS);
    C("MAX_SHADER_ANIM_USER_EVENT_NAME_LEN", MAX_SHADER_ANIM_USER_EVENT_NAME_LEN);
    C("POINTER_MAP_SIZE", POINTER_MAP_SIZE);
    C("CUSTOM_SHADER_WINDOW_TEXELS", CUSTOM_SHADER_WINDOW_TEXELS);
    C("CUSTOM_SHADER_WINDOWS_PER_ROW", CUSTOM_SHADER_WINDOWS_PER_ROW);
    C("ANIMATION_SAMPLE_WAIT", ANIMATION_SAMPLE_WAIT);
#undef C
    if (PyModule_AddFunctions(module, cpu_only_methods) != 0) return false;
    register_at_exit_cleanup_func(SHADERS_CLEANUP_FUNC, cleanup_shader_resources_on_terminate);
    return true;
#else
    if (!gl_backend_init_shaders(module)) return false;
    if (PyModule_AddFunctions(module, dispatch_override_methods) != 0) return false;
    return true;
#endif
}
// }}}
