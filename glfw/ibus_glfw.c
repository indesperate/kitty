//========================================================================
// GLFW 3.4 XKB - www.glfw.org
//------------------------------------------------------------------------
// Copyright (c) 2018 Kovid Goyal <kovid@kovidgoyal.net>
//
// This software is provided 'as-is', without any express or implied
// warranty. In no event will the authors be held liable for any damages
// arising from the use of this software.
//
// Permission is granted to anyone to use this software for any purpose,
// including commercial applications, and to alter it and redistribute it
// freely, subject to the following restrictions:
//
// 1. The origin of this software must not be misrepresented; you must not
//    claim that you wrote the original software. If you use this software
//    in a product, an acknowledgment in the product documentation would
//    be appreciated but is not required.
//
// 2. Altered source versions must be plainly marked as such, and must not
//    be misrepresented as being the original software.
//
// 3. This notice may not be removed or altered from any source
//    distribution.
//
//========================================================================

/* To test under X11 start IBUS as:
 * ibus-daemon -drxR
 * Setup the input sources you want with:
 * ibus-setup
 * Switch to the input source you want to test with:
 * ibus engine name
 * You can list available engines with:
 * ibus list-engine
 * Then run kitty as:
 * GLFW_IM_MODULE=ibus kitty
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <limits.h>
#include <unistd.h>

#include "internal.h"
#include "ibus_glfw.h"

#define debug debug_input
static const char IBUS_SERVICE[] = "org.freedesktop.IBus";
static const char IBUS_PATH[] = "/org/freedesktop/IBus";
static const char IBUS_INTERFACE[] = "org.freedesktop.IBus";
static const char IBUS_INPUT_INTERFACE[] = "org.freedesktop.IBus.InputContext";
enum Capabilities {
    IBUS_CAP_PREEDIT_TEXT = 1 << 0,
    IBUS_CAP_AUXILIARY_TEXT = 1 << 1,
    IBUS_CAP_LOOKUP_TABLE = 1 << 2,
    IBUS_CAP_FOCUS = 1 << 3,
    IBUS_CAP_PROPERTY = 1 << 4,
    IBUS_CAP_SURROUNDING_TEXT = 1 << 5
};

typedef enum {
    IBUS_SHIFT_MASK = 1 << 0,
    IBUS_LOCK_MASK = 1 << 1,
    IBUS_CONTROL_MASK = 1 << 2,
    IBUS_MOD1_MASK = 1 << 3,
    IBUS_MOD2_MASK = 1 << 4,
    IBUS_MOD3_MASK = 1 << 5,
    IBUS_MOD4_MASK = 1 << 6,
    IBUS_MOD5_MASK = 1 << 7,
    IBUS_BUTTON1_MASK = 1 << 8,
    IBUS_BUTTON2_MASK = 1 << 9,
    IBUS_BUTTON3_MASK = 1 << 10,
    IBUS_BUTTON4_MASK = 1 << 11,
    IBUS_BUTTON5_MASK = 1 << 12,

    /* The next few modifiers are used by XKB, so we skip to the end.
     * Bits 15 - 23 are currently unused. Bit 29 is used internally.
     */

    /* ibus mask */
    IBUS_HANDLED_MASK = 1 << 24,
    IBUS_FORWARD_MASK = 1 << 25,
    IBUS_IGNORED_MASK = IBUS_FORWARD_MASK,

    IBUS_SUPER_MASK = 1 << 26,
    IBUS_HYPER_MASK = 1 << 27,
    IBUS_META_MASK = 1 << 28,

    IBUS_RELEASE_MASK = 1 << 30,

    IBUS_MODIFIER_MASK = 0x5f001fff
} IBusModifierType;


static uint32_t
ibus_key_state_from_glfw(unsigned int glfw_modifiers, int action) {
    uint32_t ans = action == GLFW_RELEASE ? IBUS_RELEASE_MASK : 0;
#define M(g, i) \
    if (glfw_modifiers & GLFW_MOD_##g) ans |= i
    M(SHIFT, IBUS_SHIFT_MASK);
    M(CAPS_LOCK, IBUS_LOCK_MASK);
    M(CONTROL, IBUS_CONTROL_MASK);
    M(ALT, IBUS_MOD1_MASK);
    M(NUM_LOCK, IBUS_MOD2_MASK);
    M(SUPER, IBUS_MOD4_MASK);
    /* To do: figure out how to get super/hyper/meta */
#undef M
    return ans;
}

static unsigned int
glfw_modifiers_from_ibus_state(uint32_t ibus_key_state) {
    unsigned int ans = 0;
#define M(g, i) \
    if (ibus_key_state & i) ans |= GLFW_MOD_##g
    M(SHIFT, IBUS_SHIFT_MASK);
    M(CAPS_LOCK, IBUS_LOCK_MASK);
    M(CONTROL, IBUS_CONTROL_MASK);
    M(ALT, IBUS_MOD1_MASK);
    M(NUM_LOCK, IBUS_MOD2_MASK);
    M(SUPER, IBUS_MOD4_MASK);
    /* To do: figure out how to get super/hyper/meta */
#undef M
    return ans;
}

static size_t
GLFW_MIN(size_t a, size_t b) {
    return a < b ? a : b;
}

static const char *
get_ibus_text_from_message(DBusMessage *msg) {
    /* The message structure is (from dbus-monitor)
       variant       struct {
         string "IBusText"
         array [
         ]
         string "ash "
         variant             struct {
               string "IBusAttrList"
               array [
               ]
               array [
               ]
            }
      }
    */
    const char *text = NULL;
    const char *struct_id = NULL;
    DBusMessageIter iter, sub1, sub2;
    dbus_message_iter_init(msg, &iter);

    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_VARIANT) return NULL;

    dbus_message_iter_recurse(&iter, &sub1);

    if (dbus_message_iter_get_arg_type(&sub1) != DBUS_TYPE_STRUCT) return NULL;

    dbus_message_iter_recurse(&sub1, &sub2);

    if (dbus_message_iter_get_arg_type(&sub2) != DBUS_TYPE_STRING) return NULL;

    dbus_message_iter_get_basic(&sub2, &struct_id);
    if (!struct_id || strncmp(struct_id, "IBusText", sizeof("IBusText")) != 0) return NULL;

    dbus_message_iter_next(&sub2);
    dbus_message_iter_next(&sub2);

    if (dbus_message_iter_get_arg_type(&sub2) != DBUS_TYPE_STRING) return NULL;

    dbus_message_iter_get_basic(&sub2, &text);

    return text;
}

static void
handle_ibus_forward_key_event(DBusMessage *msg) {
    uint32_t keysym, keycode, state;
    DBusMessageIter iter;
    dbus_message_iter_init(msg, &iter);

    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_UINT32) return;
    dbus_message_iter_get_basic(&iter, &keysym);
    dbus_message_iter_next(&iter);

    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_UINT32) return;
    dbus_message_iter_get_basic(&iter, &keycode);
    dbus_message_iter_next(&iter);

    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_UINT32) return;
    dbus_message_iter_get_basic(&iter, &state);

    int mods = glfw_modifiers_from_ibus_state(state);

    debug("IBUS: ForwardKeyEvent: keysym=%x, keycode=%x, state=%x, glfw_mods=%x\n", keysym, keycode, state, mods);
    glfw_xkb_forwarded_key_from_ime(keysym, mods);
}

static bool
get_ibus_preedit_cursor_from_message(DBusMessage *msg, uint32_t *cursor_pos) {
    // UpdatePreeditText has the signature (v text, u cursor_pos, b visible),
    // where cursor_pos is in unicode code points
    DBusMessageIter iter;
    if (!dbus_message_iter_init(msg, &iter) || !dbus_message_iter_next(&iter)) return false;
    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_UINT32) return false;
    dbus_message_iter_get_basic(&iter, cursor_pos);
    return true;
}

static void
send_text_with_cursor(const char *text, GLFWIMEState ime_state, bool has_ime_cursor, uint32_t ime_cursor) {
    _GLFWwindow *w = _glfwFocusedWindow();
    if (w && w->callbacks.keyboard) {
        GLFWkeyevent fake_ev = {.action = GLFW_PRESS, .text = text, .ime_state = ime_state, .has_ime_cursor = has_ime_cursor, .ime_cursor = ime_cursor};
        w->callbacks.keyboard((GLFWwindow *)w, &fake_ev);
    }
}

static void
send_text(const char *text, GLFWIMEState ime_state) {
    send_text_with_cursor(text, ime_state, false, 0);
}

// Connection handling {{{

static DBusHandlerResult
message_handler(DBusConnection *conn UNUSED, DBusMessage *msg, void *user_data) {
    // To monitor signals from IBUS, use
    //  dbus-monitor --address `ibus address` "type='signal',interface='org.freedesktop.IBus.InputContext'"
    _GLFWIBUSData *ibus = (_GLFWIBUSData *)user_data;
    (void)ibus;
    const char *text;
    switch (
        glfw_dbus_match_signal(msg, IBUS_INPUT_INTERFACE, "CommitText", "UpdatePreeditText", "HidePreeditText", "ShowPreeditText", "ForwardKeyEvent", NULL)) {
        case 0:
            text = get_ibus_text_from_message(msg);
            debug("IBUS: CommitText: '%s'\n", text ? text : "(nil)");
            send_text(text, GLFW_IME_COMMIT_TEXT);
            break;
        case 1: {
            uint32_t cursor_pos = 0;
            text = get_ibus_text_from_message(msg);
            const bool has_cursor = get_ibus_preedit_cursor_from_message(msg, &cursor_pos);
            debug("IBUS: UpdatePreeditText: '%s' cursor: %ld\n", text ? text : "(nil)", has_cursor ? (long)cursor_pos : -1L);
            send_text_with_cursor(text, GLFW_IME_PREEDIT_CHANGED, has_cursor, cursor_pos);
        } break;
        case 2:
            debug("IBUS: HidePreeditText\n");
            send_text("", GLFW_IME_PREEDIT_CHANGED);
            break;
        case 3: debug("IBUS: ShowPreeditText\n"); break;
        case 4: handle_ibus_forward_key_event(msg); break;
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static DBusHandlerResult
ibus_on_owner_change(DBusConnection *conn UNUSED, DBusMessage *msg, void *user_data) {
    if (dbus_message_is_signal(msg, "org.freedesktop.DBus", "NameOwnerChanged")) {
        const char *name;
        const char *old_owner;
        const char *new_owner;

        if (!dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &old_owner, DBUS_TYPE_STRING, &new_owner, DBUS_TYPE_INVALID)) {
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }

        if (strcmp(name, "org.freedesktop.IBus") != 0) { return DBUS_HANDLER_RESULT_NOT_YET_HANDLED; }

        _GLFWIBUSData *ibus = (_GLFWIBUSData *)user_data;
        ibus->name_owner_changed = true;

        return DBUS_HANDLER_RESULT_HANDLED;
    }

    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static const char *
get_ibus_address_file_name(void) {
    const char *addr;
    static char ans[PATH_MAX];
    static char display[64] = {0};
    addr = getenv("IBUS_ADDRESS");
    int offset = 0;
    if (addr && addr[0]) {
        size_t len = GLFW_MIN(strlen(addr), sizeof(ans) - 1);
        memcpy(ans, addr, len);
        ans[len] = '\0';
        return ans;
    }
    const char *disp_num = NULL;
    const char *host = "unix";
    // See https://github.com/ibus/ibus/commit/8ce25208c3f4adfd290a032c6aa739d2b7580eb1 for why we need this dance.
    const char *de = getenv("WAYLAND_DISPLAY");
    if (de && de[0]) {
        disp_num = de;
    } else {
        const char *de = getenv("DISPLAY");
        if (!de || !de[0]) de = ":0.0";
        strncpy(display, de, sizeof(display) - 1);
        char *dnum = strrchr(display, ':');
        if (!dnum) {
            _glfwInputError(GLFW_PLATFORM_ERROR, "Could not get IBUS address file name as DISPLAY env var has no colon");
            return NULL;
        }
        char *screen_num = strrchr(display, '.');
        *dnum = 0;
        dnum++;
        if (screen_num) *screen_num = 0;
        if (*display) host = display;
        disp_num = dnum;
    }

    memset(ans, 0, sizeof(ans));
    const char *conf_env = getenv("XDG_CONFIG_HOME");
    if (conf_env && conf_env[0]) {
        offset = snprintf(ans, sizeof(ans), "%s", conf_env);
    } else {
        conf_env = getenv("HOME");
        if (!conf_env || !conf_env[0]) {
            _glfwInputError(GLFW_PLATFORM_ERROR, "Could not get IBUS address file name as no HOME env var is set");
            return NULL;
        }
        offset = snprintf(ans, sizeof(ans), "%s/.config", conf_env);
    }
    DBusError err;
    char *key = dbus_try_get_local_machine_id(&err);
    if (!key) {
        _glfwInputError(
            GLFW_PLATFORM_ERROR,
            "Cannot connect to IBUS as could not get DBUS local machine id with error %s: %s",
            err.name ? err.name : "",
            err.message ? err.message : "");
        return NULL;
    }
    snprintf(ans + offset, sizeof(ans) - offset, "/ibus/bus/%s-%s-%s", key, host, disp_num);
    dbus_free(key);
    return ans;
}


static bool
read_ibus_address(_GLFWIBUSData *ibus) {
    static char buf[1024];
    struct stat s;
    FILE *addr_file = fopen(ibus->address_file_name, "r");
    if (!addr_file) {
        _glfwInputError(GLFW_PLATFORM_ERROR, "Failed to open IBUS address file: %s with error: %s", ibus->address_file_name, strerror(errno));
        return false;
    }
    int stat_result = fstat(fileno(addr_file), &s);
    bool found = false;
    while (fgets(buf, sizeof(buf), addr_file)) {
        if (strncmp(buf, "IBUS_ADDRESS=", sizeof("IBUS_ADDRESS=") - 1) == 0) {
            size_t sz = strlen(buf);
            if (buf[sz - 1] == '\n') buf[sz - 1] = 0;
            if (buf[sz - 2] == '\r') buf[sz - 2] = 0;
            found = true;
            break;
        }
    }
    fclose(addr_file);
    addr_file = NULL;
    if (stat_result != 0) {
        _glfwInputError(GLFW_PLATFORM_ERROR, "Failed to stat IBUS address file: %s with error: %s", ibus->address_file_name, strerror(errno));
        return false;
    }
    ibus->address_file_mtime = s.st_mtime;
    if (found) {
        free((void *)ibus->address);
        ibus->address = _glfw_strdup(buf + sizeof("IBUS_ADDRESS=") - 1);
        return true;
    }
    _glfwInputError(GLFW_PLATFORM_ERROR, "Could not find IBUS_ADDRESS in %s", ibus->address_file_name);
    return false;
}

void
input_context_created(DBusMessage *msg, const DBusError *err, void *data) {
    if (err) {
        _glfwInputError(GLFW_PLATFORM_ERROR, "IBUS: Failed to create input context with error: %s: %s", err->name, err->message);
        return;
    }
    const char *path = NULL;
    if (!glfw_dbus_get_args(msg, "Failed to get IBUS context path from reply", DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID)) return;
    _GLFWIBUSData *ibus = (_GLFWIBUSData *)data;
    free((void *)ibus->input_ctx_path);
    ibus->input_ctx_path = _glfw_strdup(path);
    if (!ibus->input_ctx_path) return;
    ibus->last_cursor_geometry.valid = false;
    dbus_bus_add_match(ibus->conn, "type='signal',interface='org.freedesktop.DBus', member='NameOwnerChanged'", NULL);
    dbus_connection_add_filter(ibus->conn, ibus_on_owner_change, ibus, free);
    dbus_bus_add_match(ibus->conn, "type='signal',interface='org.freedesktop.IBus.InputContext'", NULL);
    DBusObjectPathVTable ibus_vtable = {.message_function = message_handler};
    dbus_connection_try_register_object_path(ibus->conn, ibus->input_ctx_path, &ibus_vtable, ibus, NULL);
    enum Capabilities caps = IBUS_CAP_FOCUS | IBUS_CAP_PREEDIT_TEXT;
    if (!glfw_dbus_call_method_no_reply(
            ibus->conn, IBUS_SERVICE, ibus->input_ctx_path, IBUS_INPUT_INTERFACE, "SetCapabilities", DBUS_TYPE_UINT32, &caps, DBUS_TYPE_INVALID))
        return;
    ibus->ok = true;
    glfw_ibus_set_focused(ibus, _glfwFocusedWindow() != NULL);
    glfw_ibus_set_cursor_geometry(ibus, 0, 0, 0, 0);
    debug("Connected to IBUS daemon for IME input management\n");
}

static bool
setup_connection(_GLFWIBUSData *ibus) {
    const char *client_name = "GLFW_Application";
    const char *address_file_name = get_ibus_address_file_name();
    ibus->ok = false;
    if (!address_file_name) return false;
    free((void *)ibus->address_file_name);
    ibus->address_file_name = _glfw_strdup(address_file_name);
    if (!read_ibus_address(ibus)) return false;
    if (ibus->conn) {
        glfw_dbus_close_connection(ibus->conn);
        ibus->conn = NULL;
    }
    debug("Connecting to IBUS daemon @ %s for IME input management\n", ibus->address);
    ibus->conn = glfw_dbus_connect_to(ibus->address, "Failed to connect to the IBUS daemon, with error", "ibus", true);
    if (!ibus->conn) return false;
    free((void *)ibus->input_ctx_path);
    ibus->input_ctx_path = NULL;
    ibus->last_cursor_geometry.valid = false;
    if (!glfw_dbus_call_method_with_reply(
            ibus->conn,
            IBUS_SERVICE,
            IBUS_PATH,
            IBUS_INTERFACE,
            "CreateInputContext",
            DBUS_TIMEOUT_USE_DEFAULT,
            input_context_created,
            ibus,
            DBUS_TYPE_STRING,
            &client_name,
            DBUS_TYPE_INVALID)) {
        return false;
    }
    return true;
}


// Fcitx 4 native D-Bus IPC backend (org.fcitx.Fcitx-<display>) {{{
static const char FCITX_IM_PATH[] = "/inputmethod";
static const char FCITX_IM_INTERFACE[] = "org.fcitx.Fcitx.InputMethod";
static const char FCITX_IC_INTERFACE[] = "org.fcitx.Fcitx.InputContext";

enum FcitxCapacityFlags {
    FCITX_CAP_PREEDIT = 1u << 1,
    FCITX_CAP_FORMATTED_PREEDIT = 1u << 4,
};

enum FcitxKeyStateFlags {
    FCITX_SHIFT_MASK = 1u << 0,
    FCITX_CAPSLOCK_MASK = 1u << 1,
    FCITX_CTRL_MASK = 1u << 2,
    FCITX_ALT_MASK = 1u << 3,
    FCITX_NUMLOCK_MASK = 1u << 4,
    FCITX_SUPER_MASK = 1u << 6,
    FCITX_SUPER2_MASK = 1u << 26,
};

enum FcitxKeyEventType {
    FCITX_PRESS_KEY = 0,
    FCITX_RELEASE_KEY = 1,
};

static uint32_t
fcitx_key_state_from_glfw(unsigned int glfw_modifiers) {
    uint32_t ans = 0;
#define M(g, f) \
    if (glfw_modifiers & GLFW_MOD_##g) ans |= f
    M(SHIFT, FCITX_SHIFT_MASK);
    M(CAPS_LOCK, FCITX_CAPSLOCK_MASK);
    M(CONTROL, FCITX_CTRL_MASK);
    M(ALT, FCITX_ALT_MASK);
    M(NUM_LOCK, FCITX_NUMLOCK_MASK);
    M(SUPER, FCITX_SUPER_MASK);
#undef M
    return ans;
}

static unsigned int
glfw_modifiers_from_fcitx_state(uint32_t fcitx_state) {
    unsigned int ans = 0;
#define M(g, f) \
    if (fcitx_state & (f)) ans |= GLFW_MOD_##g
    M(SHIFT, FCITX_SHIFT_MASK);
    M(CAPS_LOCK, FCITX_CAPSLOCK_MASK);
    M(CONTROL, FCITX_CTRL_MASK);
    M(ALT, FCITX_ALT_MASK);
    M(NUM_LOCK, FCITX_NUMLOCK_MASK);
    M(SUPER, FCITX_SUPER_MASK | FCITX_SUPER2_MASK);
#undef M
    return ans;
}

static uint32_t
utf8_byte_offset_to_codepoints(const char *s, size_t len, int32_t byte_pos) {
    if (!s || byte_pos <= 0) return 0;
    size_t limit = (size_t)byte_pos;
    if (limit > len) limit = len;
    uint32_t cp = 0;
    for (size_t i = 0; i < limit; i++) {
        if (((unsigned char)s[i] & 0xc0u) != 0x80u) cp++;
    }
    return cp;
}

static int
get_fcitx_display_number(void) {
    const char *display = getenv("DISPLAY");
    if (!display || !display[0]) return 0;
    const char *p = strchr(display, ':');
    if (!p) return 0;
    return atoi(p + 1);
}

static const char *
get_fcitx_socket_path(int display_num) {
    static char ans[PATH_MAX];
    const char *conf_env = getenv("XDG_CONFIG_HOME");
    int offset = 0;
    if (conf_env && conf_env[0]) {
        offset = snprintf(ans, sizeof(ans), "%s", conf_env);
    } else {
        conf_env = getenv("HOME");
        if (!conf_env || !conf_env[0]) return NULL;
        offset = snprintf(ans, sizeof(ans), "%s/.config", conf_env);
    }
    if (offset < 0 || (size_t)offset >= sizeof(ans)) return NULL;
    DBusError err;
    dbus_error_init(&err);
    char *machine_id = dbus_try_get_local_machine_id(&err);
    if (!machine_id) {
        dbus_error_free(&err);
        return NULL;
    }
    snprintf(ans + offset, sizeof(ans) - (size_t)offset, "/fcitx/dbus/%s-%d", machine_id, display_num);
    dbus_free(machine_id);
    return ans;
}

static bool
fcitx_pid_exists(pid_t pid) {
    if (pid <= 0) return false;
    return kill(pid, 0) == 0 || errno == EPERM;
}

static bool
fcitx_read_socket_address(_GLFWIBUSData *ibus) {
    const char *env_addr = getenv("FCITX_DBUS_ADDRESS");
    if (env_addr && env_addr[0]) {
        free((void *)ibus->address);
        ibus->address = _glfw_strdup(env_addr);
        return ibus->address != NULL;
    }
    if (!ibus->address_file_name) return false;
    FILE *fp = fopen(ibus->address_file_name, "rb");
    if (!fp) return false;
    struct stat s;
    bool have_stat = (fstat(fileno(fp), &s) == 0);
    char buffer[1024];
    size_t sz = fread(buffer, 1, sizeof(buffer) - 1, fp);
    fclose(fp);
    if (have_stat) ibus->address_file_mtime = s.st_mtime;
    if (sz == 0) return false;
    buffer[sz] = '\0';
    size_t addrlen = strlen(buffer);
    if (addrlen == 0 || sz != addrlen + 1 + 2 * sizeof(pid_t)) return false;
    pid_t pids[2];
    memcpy(pids, buffer + addrlen + 1, sizeof(pids));
    if (!fcitx_pid_exists(pids[0]) || !fcitx_pid_exists(pids[1])) return false;
    free((void *)ibus->address);
    ibus->address = _glfw_strdup(buffer);
    return ibus->address != NULL;
}

static void
handle_fcitx_formatted_preedit(DBusMessage *msg) {
    DBusMessageIter iter, arr, elem;
    if (!dbus_message_iter_init(msg, &iter)) return;
    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) return;
    dbus_message_iter_recurse(&iter, &arr);

    char stack_buf[512];
    char *buf = stack_buf;
    size_t cap = sizeof(stack_buf);
    size_t len = 0;
    buf[0] = '\0';

    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) {
        dbus_message_iter_recurse(&arr, &elem);
        if (dbus_message_iter_get_arg_type(&elem) == DBUS_TYPE_STRING) {
            const char *seg = NULL;
            dbus_message_iter_get_basic(&elem, &seg);
            if (seg && seg[0]) {
                size_t slen = strlen(seg);
                if (len + slen + 1 > cap) {
                    size_t new_cap = cap * 2;
                    while (new_cap < len + slen + 1) new_cap *= 2;
                    char *nbuf = (buf == stack_buf) ? malloc(new_cap) : realloc(buf, new_cap);
                    if (!nbuf) break;
                    if (buf == stack_buf) memcpy(nbuf, stack_buf, len + 1);
                    buf = nbuf;
                    cap = new_cap;
                }
                memcpy(buf + len, seg, slen);
                len += slen;
                buf[len] = '\0';
            }
        }
        dbus_message_iter_next(&arr);
    }

    int32_t cursor_byte_pos = -1;
    bool has_cursor = false;
    if (dbus_message_iter_next(&iter) && dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_INT32) {
        dbus_message_iter_get_basic(&iter, &cursor_byte_pos);
        has_cursor = (cursor_byte_pos >= 0);
    }
    uint32_t cursor_cp = has_cursor ? utf8_byte_offset_to_codepoints(buf, len, cursor_byte_pos) : 0;
    debug("FCITX: UpdateFormattedPreedit: '%s' byte_cursor=%d cp_cursor=%u\n", buf, cursor_byte_pos, cursor_cp);
    send_text_with_cursor(buf, GLFW_IME_PREEDIT_CHANGED, has_cursor, cursor_cp);
    if (buf != stack_buf) free(buf);
}

static DBusHandlerResult
fcitx_message_handler(DBusConnection *conn UNUSED, DBusMessage *msg, void *user_data) {
    _GLFWIBUSData *ibus = (_GLFWIBUSData *)user_data;
    if (dbus_message_is_signal(msg, "org.freedesktop.DBus", "NameOwnerChanged")) {
        const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
        if (dbus_message_get_args(
                msg, NULL,
                DBUS_TYPE_STRING, &name,
                DBUS_TYPE_STRING, &old_owner,
                DBUS_TYPE_STRING, &new_owner,
                DBUS_TYPE_INVALID)) {
            if (name && strcmp(name, ibus->fcitx_service) == 0) {
                debug("FCITX: NameOwnerChanged %s: '%s' -> '%s'\n", name, old_owner ? old_owner : "", new_owner ? new_owner : "");
                ibus->name_owner_changed = true;
                if (!new_owner || !new_owner[0]) {
                    ibus->ok = false;
                    send_text("", GLFW_IME_PREEDIT_CHANGED);
                }
            }
        }
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    if (!ibus->input_ctx_path || !dbus_message_has_path(msg, ibus->input_ctx_path)) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    switch (glfw_dbus_match_signal(
        msg, FCITX_IC_INTERFACE, "CommitString", "UpdateFormattedPreedit", "UpdatePreedit", "CloseIM", "ForwardKey", NULL)) {
        case 0: {
            const char *text = NULL;
            if (dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &text, DBUS_TYPE_INVALID) && text) {
                debug("FCITX: CommitString: '%s'\n", text);
                send_text(text, GLFW_IME_COMMIT_TEXT);
            }
            return DBUS_HANDLER_RESULT_HANDLED;
        }
        case 1:
            handle_fcitx_formatted_preedit(msg);
            return DBUS_HANDLER_RESULT_HANDLED;
        case 2: {
            const char *text = NULL;
            int32_t cursor_byte_pos = -1;
            if (dbus_message_get_args(
                    msg, NULL, DBUS_TYPE_STRING, &text, DBUS_TYPE_INT32, &cursor_byte_pos, DBUS_TYPE_INVALID) && text) {
                bool has_cursor = (cursor_byte_pos >= 0);
                uint32_t cursor_cp = has_cursor ? utf8_byte_offset_to_codepoints(text, strlen(text), cursor_byte_pos) : 0;
                debug("FCITX: UpdatePreedit: '%s' byte_cursor=%d cp_cursor=%u\n", text, cursor_byte_pos, cursor_cp);
                send_text_with_cursor(text, GLFW_IME_PREEDIT_CHANGED, has_cursor, cursor_cp);
            }
            return DBUS_HANDLER_RESULT_HANDLED;
        }
        case 3:
            debug("FCITX: CloseIM\n");
            send_text("", GLFW_IME_PREEDIT_CHANGED);
            return DBUS_HANDLER_RESULT_HANDLED;
        case 4: {
            uint32_t keyval = 0, state = 0;
            int32_t type = 0;
            if (dbus_message_get_args(
                    msg, NULL,
                    DBUS_TYPE_UINT32, &keyval,
                    DBUS_TYPE_UINT32, &state,
                    DBUS_TYPE_INT32, &type,
                    DBUS_TYPE_INVALID)) {
                debug("FCITX: ForwardKey: keyval=0x%x state=0x%x type=%d\n", keyval, state, type);
                if (type == FCITX_PRESS_KEY) {
                    glfw_xkb_forwarded_key_from_ime(keyval, glfw_modifiers_from_fcitx_state(state));
                }
            }
            return DBUS_HANDLER_RESULT_HANDLED;
        }
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void
fcitx_close_conn(_GLFWIBUSData *ibus) {
    if (ibus->conn) {
        if (ibus->ok && ibus->input_ctx_path && dbus_connection_get_is_connected(ibus->conn)) {
            glfw_dbus_call_method_no_reply(ibus->conn, ibus->fcitx_service, ibus->input_ctx_path, FCITX_IC_INTERFACE, "DestroyIC", DBUS_TYPE_INVALID);
        }
        if (ibus->filter_added) {
            dbus_connection_remove_filter(ibus->conn, fcitx_message_handler, ibus);
            ibus->filter_added = false;
        }
        if (ibus->conn_is_private) {
            glfw_dbus_close_connection(ibus->conn);
        }
        ibus->conn = NULL;
        ibus->conn_is_private = false;
    }
    ibus->ok = false;
    free((void *)ibus->input_ctx_path);
    ibus->input_ctx_path = NULL;
    ibus->last_cursor_geometry.valid = false;
}

static void fcitx_ic_created(DBusMessage *msg, const DBusError *err, void *data);

static void
fcitx_ic_created_v3(DBusMessage *msg, const DBusError *err, void *data) {
    _GLFWIBUSData *ibus = (_GLFWIBUSData *)data;
    if (err && err->name && strcmp(err->name, DBUS_ERROR_UNKNOWN_METHOD) == 0 && ibus->conn && dbus_connection_get_is_connected(ibus->conn)) {
        const char *appname = "kitty";
        debug("FCITX: CreateICv3 unsupported, falling back to CreateICv2\n");
        glfw_dbus_call_method_with_reply(
            ibus->conn,
            ibus->fcitx_service,
            FCITX_IM_PATH,
            FCITX_IM_INTERFACE,
            "CreateICv2",
            DBUS_TIMEOUT_USE_DEFAULT,
            fcitx_ic_created,
            ibus,
            DBUS_TYPE_STRING,
            &appname,
            DBUS_TYPE_INVALID);
        return;
    }
    fcitx_ic_created(msg, err, data);
}

static void
fcitx_ic_created(DBusMessage *msg, const DBusError *err, void *data) {
    _GLFWIBUSData *ibus = (_GLFWIBUSData *)data;
    if (err) {
        debug("FCITX: CreateIC failed: %s: %s\n", err->name ? err->name : "", err->message ? err->message : "");
        return;
    }
    if (!msg || !ibus->conn || !dbus_connection_get_is_connected(ibus->conn)) return;

    DBusMessageIter iter;
    int32_t icid = -1;
    if (!dbus_message_iter_init(msg, &iter) || dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_INT32) {
        debug("FCITX: Unexpected CreateIC reply signature\n");
        return;
    }
    dbus_message_iter_get_basic(&iter, &icid);
    if (icid < 0) {
        debug("FCITX: CreateIC returned invalid id %d\n", icid);
        return;
    }

    char path_buf[64];
    snprintf(path_buf, sizeof(path_buf), "/inputcontext_%d", icid);
    free((void *)ibus->input_ctx_path);
    ibus->input_ctx_path = _glfw_strdup(path_buf);
    if (!ibus->input_ctx_path) return;
    ibus->last_cursor_geometry.valid = false;

    char match_rule[256];
    snprintf(match_rule, sizeof(match_rule), "type='signal',interface='%s',path='%s'", FCITX_IC_INTERFACE, ibus->input_ctx_path);
    dbus_bus_add_match(ibus->conn, match_rule, NULL);
    if (!ibus->filter_added) {
        if (dbus_connection_add_filter(ibus->conn, fcitx_message_handler, ibus, NULL)) {
            ibus->filter_added = true;
        }
    }

    uint32_t caps = FCITX_CAP_PREEDIT | FCITX_CAP_FORMATTED_PREEDIT;
    if (!glfw_dbus_call_method_no_reply(
            ibus->conn, ibus->fcitx_service, ibus->input_ctx_path, FCITX_IC_INTERFACE, "SetCapacity", DBUS_TYPE_UINT32, &caps, DBUS_TYPE_INVALID)) {
        return;
    }
    ibus->ok = true;
    glfw_ibus_set_focused(ibus, _glfwFocusedWindow() != NULL);
    if (ibus->pending_cursor_geometry.valid) {
        _GLFWIBUSCursorGeometry p = ibus->pending_cursor_geometry;
        glfw_ibus_set_cursor_geometry(ibus, p.x, p.y, p.w, p.h);
    } else {
        glfw_ibus_set_cursor_geometry(ibus, 0, 0, 0, 0);
    }
    debug("Connected to Fcitx daemon (%s, %s, %s) for IME input management\n",
          ibus->fcitx_service, ibus->input_ctx_path, ibus->conn_is_private ? "private-socket" : "session-bus");
}

static bool
fcitx_setup_connection(_GLFWIBUSData *ibus) {
    fcitx_close_conn(ibus);
    int disp = get_fcitx_display_number();
    snprintf(ibus->fcitx_service, sizeof(ibus->fcitx_service), "org.fcitx.Fcitx-%d", disp);

    if (!ibus->address_file_name) {
        const char *sock_path = get_fcitx_socket_path(disp);
        if (sock_path) ibus->address_file_name = _glfw_strdup(sock_path);
    }

    // 1. Prefer Fcitx4's dedicated private D-Bus socket when present and alive
    if (fcitx_read_socket_address(ibus)) {
        debug("FCITX: Connecting to private D-Bus socket @ %s\n", ibus->address);
        DBusConnection *priv = glfw_dbus_connect_to(ibus->address, "Failed to connect to Fcitx private D-Bus socket", "fcitx", true);
        if (priv) {
            ibus->conn = priv;
            ibus->conn_is_private = true;
        }
    }

    // 2. Fallback to the regular D-Bus session bus (used by fcitx4 without private daemon and fcitx5)
    if (!ibus->conn) {
        const char *sb_addr = getenv("DBUS_SESSION_BUS_ADDRESS");
        if (sb_addr && sb_addr[0]) {
            DBusConnection *sb = glfw_dbus_session_bus();
            if (sb && dbus_connection_get_is_connected(sb)) {
                ibus->conn = sb;
                ibus->conn_is_private = false;
            }
        }
    }

    if (!ibus->conn) return false;

    char owner_match[192];
    snprintf(owner_match, sizeof(owner_match), "type='signal',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='%s'", ibus->fcitx_service);
    dbus_bus_add_match(ibus->conn, owner_match, NULL);
    if (!ibus->filter_added) {
        if (dbus_connection_add_filter(ibus->conn, fcitx_message_handler, ibus, NULL)) {
            ibus->filter_added = true;
        }
    }

    const char *appname = "kitty";
    int32_t pid = (int32_t)getpid();
    if (!glfw_dbus_call_method_with_reply(
            ibus->conn,
            ibus->fcitx_service,
            FCITX_IM_PATH,
            FCITX_IM_INTERFACE,
            "CreateICv3",
            DBUS_TIMEOUT_USE_DEFAULT,
            fcitx_ic_created_v3,
            ibus,
            DBUS_TYPE_STRING,
            &appname,
            DBUS_TYPE_INT32,
            &pid,
            DBUS_TYPE_INVALID)) {
        return false;
    }
    return true;
}

static bool
fcitx_check_connection(_GLFWIBUSData *ibus) {
    if (!ibus->inited) return false;
    if (ibus->conn && dbus_connection_get_is_connected(ibus->conn) && !ibus->name_owner_changed && ibus->ok) return true;
    bool should_reconnect = ibus->name_owner_changed;
    ibus->name_owner_changed = false;
    if (!should_reconnect && ibus->address_file_name) {
        struct stat s;
        if (stat(ibus->address_file_name, &s) == 0 && s.st_mtime != ibus->address_file_mtime) {
            should_reconnect = true;
        }
    }
    if (!should_reconnect && ibus->conn && !dbus_connection_get_is_connected(ibus->conn)) {
        fcitx_close_conn(ibus);
        should_reconnect = true;
    }
    if (should_reconnect) {
        fcitx_setup_connection(ibus);
    }
    return ibus->ok;
}

static void
fcitx_key_event_processed(DBusMessage *msg, const DBusError *err, void *data) {
    int32_t handled = 0;
    _GLFWIBUSKeyEvent *ev = (_GLFWIBUSKeyEvent *)data;
    ev->glfw_ev.text = ev->__embedded_text;
    bool is_release = ev->glfw_ev.action == GLFW_RELEASE;
    bool failed = false;
    if (err) {
        debug("FCITX: Failed to process key with error: %s: %s\n", err->name ? err->name : "", err->message ? err->message : "");
        failed = true;
    } else if (msg) {
        glfw_dbus_get_args(msg, "Failed to get Fcitx handled key from reply", DBUS_TYPE_INT32, &handled, DBUS_TYPE_INVALID);
        debug("FCITX processed native_key: 0x%x release: %d handled: %d\n", ev->glfw_ev.native_key, is_release, handled);
    }
    glfw_xkb_key_from_ime(ev, handled != 0, failed);
    free(ev);
}

static bool
fcitx_process_key(const _GLFWIBUSKeyEvent *ev_, _GLFWIBUSData *ibus) {
    if (!fcitx_check_connection(ibus)) return false;
    _GLFWIBUSKeyEvent *ev = calloc(1, sizeof(_GLFWIBUSKeyEvent));
    if (!ev) return false;
    memcpy(ev, ev_, sizeof(_GLFWIBUSKeyEvent));
    if (ev->glfw_ev.text) strncpy(ev->__embedded_text, ev->glfw_ev.text, sizeof(ev->__embedded_text) - 1);
    ev->glfw_ev.text = NULL;
    uint32_t keyval = ev->ibus_keysym;
    // Fcitx4 IPC expects the X11 hardware keycode (evdev + 8)
    uint32_t keycode = ev->ibus_keycode + 8u;
    uint32_t state = fcitx_key_state_from_glfw(ev->glfw_ev.mods);
    int32_t type = (ev->glfw_ev.action == GLFW_RELEASE) ? FCITX_RELEASE_KEY : FCITX_PRESS_KEY;
    uint32_t timestamp = 0;
    if (!glfw_dbus_call_method_with_reply(
            ibus->conn,
            ibus->fcitx_service,
            ibus->input_ctx_path,
            FCITX_IC_INTERFACE,
            "ProcessKeyEvent",
            3000,
            fcitx_key_event_processed,
            ev,
            DBUS_TYPE_UINT32,
            &keyval,
            DBUS_TYPE_UINT32,
            &keycode,
            DBUS_TYPE_UINT32,
            &state,
            DBUS_TYPE_INT32,
            &type,
            DBUS_TYPE_UINT32,
            &timestamp,
            DBUS_TYPE_INVALID)) {
        free(ev);
        return false;
    }
    return true;
}

static bool
env_contains_ci(const char *name, const char *needle) {
    const char *val = getenv(name);
    return val && val[0] && strcasestr(val, needle) != NULL;
}

static bool
fcitx_live_socket_present(void) {
    const char *env_addr = getenv("FCITX_DBUS_ADDRESS");
    if (env_addr && env_addr[0]) return true;
    const char *sock_path = get_fcitx_socket_path(get_fcitx_display_number());
    if (!sock_path) return false;
    FILE *fp = fopen(sock_path, "rb");
    if (!fp) return false;
    char buffer[1024];
    size_t sz = fread(buffer, 1, sizeof(buffer) - 1, fp);
    fclose(fp);
    if (sz == 0) return false;
    buffer[sz] = '\0';
    size_t addrlen = strlen(buffer);
    if (addrlen == 0 || sz != addrlen + 1 + 2 * sizeof(pid_t)) return false;
    pid_t pids[2];
    memcpy(pids, buffer + addrlen + 1, sizeof(pids));
    return fcitx_pid_exists(pids[0]) && fcitx_pid_exists(pids[1]);
}

static _GLFWIMEBackend
detect_ime_backend(void) {
    const char *mod = getenv("GLFW_IM_MODULE");
    if (mod && mod[0]) {
        if (strcmp(mod, "ibus") == 0) return GLFW_IME_BACKEND_IBUS;
        if (strcmp(mod, "fcitx") == 0 || strcmp(mod, "fcitx4") == 0 || strcmp(mod, "fcitx5") == 0) return GLFW_IME_BACKEND_FCITX;
        return GLFW_IME_BACKEND_NONE;
    }
    if (env_contains_ci("GTK_IM_MODULE", "fcitx") ||
        env_contains_ci("QT_IM_MODULE", "fcitx") ||
        env_contains_ci("QT_IM_MODULES", "fcitx") ||
        env_contains_ci("XMODIFIERS", "fcitx") ||
        fcitx_live_socket_present()) {
        return GLFW_IME_BACKEND_FCITX;
    }
    return GLFW_IME_BACKEND_NONE;
}
// }}}


void
glfw_connect_to_ibus(_GLFWIBUSData *ibus) {
    if (ibus->inited) return;
    ibus->backend = detect_ime_backend();
    if (ibus->backend == GLFW_IME_BACKEND_NONE) return;
    ibus->inited = true;
    ibus->name_owner_changed = false;
    if (ibus->backend == GLFW_IME_BACKEND_FCITX) {
        fcitx_setup_connection(ibus);
    } else {
        setup_connection(ibus);
    }
}

void
glfw_ibus_terminate(_GLFWIBUSData *ibus) {
    if (ibus->backend == GLFW_IME_BACKEND_FCITX) {
        fcitx_close_conn(ibus);
    } else if (ibus->conn) {
        glfw_dbus_close_connection(ibus->conn);
        ibus->conn = NULL;
    }
#define F(x)                   \
    if (ibus->x) {             \
        free((void *)ibus->x); \
        ibus->x = NULL;        \
    }
    F(input_ctx_path);
    F(address);
    F(address_file_name);
#undef F

    ibus->ok = false;
    ibus->inited = false;
    ibus->backend = GLFW_IME_BACKEND_NONE;
}

static bool
check_connection(_GLFWIBUSData *ibus) {
    if (!ibus->inited) return false;
    if (ibus->backend == GLFW_IME_BACKEND_FCITX) return fcitx_check_connection(ibus);
    if (ibus->conn && dbus_connection_get_is_connected(ibus->conn) && !ibus->name_owner_changed) return ibus->ok;
    struct stat s;
    ibus->name_owner_changed = false;
    if (stat(ibus->address_file_name, &s) != 0 || s.st_mtime != ibus->address_file_mtime) {
        if (!read_ibus_address(ibus)) return false;
        return setup_connection(ibus);
    }
    return false;
}


void
glfw_ibus_dispatch(_GLFWIBUSData *ibus) {
    if (ibus->conn && (ibus->backend != GLFW_IME_BACKEND_FCITX || ibus->conn_is_private)) {
        glfw_dbus_dispatch(ibus->conn);
    }
}
// }}}

static void
simple_message(_GLFWIBUSData *ibus, const char *method) {
    if (check_connection(ibus)) {
        if (ibus->backend == GLFW_IME_BACKEND_FCITX) {
            glfw_dbus_call_method_no_reply(ibus->conn, ibus->fcitx_service, ibus->input_ctx_path, FCITX_IC_INTERFACE, method, DBUS_TYPE_INVALID);
        } else {
            glfw_dbus_call_method_no_reply(ibus->conn, IBUS_SERVICE, ibus->input_ctx_path, IBUS_INPUT_INTERFACE, method, DBUS_TYPE_INVALID);
        }
    }
}

void
glfw_ibus_set_focused(_GLFWIBUSData *ibus, bool focused) {
    simple_message(ibus, focused ? "FocusIn" : "FocusOut");
}

void
glfw_ibus_set_cursor_geometry(_GLFWIBUSData *ibus, int x, int y, int w, int h) {
    // Remember latest cursor geometry so async IC creation can apply it immediately
    ibus->pending_cursor_geometry = (_GLFWIBUSCursorGeometry){.x = x, .y = y, .w = w, .h = h, .valid = true};
    // Skip duplicate updates (e.g. pre-edit text changes while the anchor
    // cell is unchanged) so the IME candidate window is not needlessly repositioned.
    _GLFWIBUSCursorGeometry *g = &ibus->last_cursor_geometry;
    if (g->valid && g->x == x && g->y == y && g->w == w && g->h == h) return;
    if (!check_connection(ibus)) return;
    const char *service = (ibus->backend == GLFW_IME_BACKEND_FCITX) ? ibus->fcitx_service : IBUS_SERVICE;
    const char *iface = (ibus->backend == GLFW_IME_BACKEND_FCITX) ? FCITX_IC_INTERFACE : IBUS_INPUT_INTERFACE;
    const char *method = (ibus->backend == GLFW_IME_BACKEND_FCITX) ? "SetCursorRect" : "SetCursorLocation";
    if (glfw_dbus_call_method_no_reply(
            ibus->conn,
            service,
            ibus->input_ctx_path,
            iface,
            method,
            DBUS_TYPE_INT32,
            &x,
            DBUS_TYPE_INT32,
            &y,
            DBUS_TYPE_INT32,
            &w,
            DBUS_TYPE_INT32,
            &h,
            DBUS_TYPE_INVALID)) {
        *g = (_GLFWIBUSCursorGeometry){.x = x, .y = y, .w = w, .h = h, .valid = true};
    }
}

void
key_event_processed(DBusMessage *msg, const DBusError *err, void *data) {
    uint32_t handled = 0;
    _GLFWIBUSKeyEvent *ev = (_GLFWIBUSKeyEvent *)data;
    // Restore key's text from the text embedded in the structure.
    ev->glfw_ev.text = ev->__embedded_text;
    bool is_release = ev->glfw_ev.action == GLFW_RELEASE;
    bool failed = false;
    if (err) {
        _glfwInputError(GLFW_PLATFORM_ERROR, "IBUS: Failed to process key with error: %s: %s", err->name, err->message);
        failed = true;
    } else {
        glfw_dbus_get_args(msg, "Failed to get IBUS handled key from reply", DBUS_TYPE_BOOLEAN, &handled, DBUS_TYPE_INVALID);
        debug("IBUS processed native_key: 0x%x release: %d handled: %u\n", ev->glfw_ev.native_key, is_release, handled);
    }
    glfw_xkb_key_from_ime(ev, handled ? true : false, failed);
    free(ev);
}

bool
ibus_process_key(const _GLFWIBUSKeyEvent *ev_, _GLFWIBUSData *ibus) {
    if (ibus->backend == GLFW_IME_BACKEND_FCITX) return fcitx_process_key(ev_, ibus);
    if (!check_connection(ibus)) return false;
    _GLFWIBUSKeyEvent *ev = calloc(1, sizeof(_GLFWIBUSKeyEvent));
    if (!ev) return false;
    memcpy(ev, ev_, sizeof(_GLFWIBUSKeyEvent));
    // Put the key's text in a field IN the structure, for proper serialization.
    if (ev->glfw_ev.text) strncpy(ev->__embedded_text, ev->glfw_ev.text, sizeof(ev->__embedded_text) - 1);
    ev->glfw_ev.text = NULL;
    uint32_t state = ibus_key_state_from_glfw(ev->glfw_ev.mods, ev->glfw_ev.action);
    if (!glfw_dbus_call_method_with_reply(
            ibus->conn,
            IBUS_SERVICE,
            ibus->input_ctx_path,
            IBUS_INPUT_INTERFACE,
            "ProcessKeyEvent",
            3000,
            key_event_processed,
            ev,
            DBUS_TYPE_UINT32,
            &ev->ibus_keysym,
            DBUS_TYPE_UINT32,
            &ev->ibus_keycode,
            DBUS_TYPE_UINT32,
            &state,
            DBUS_TYPE_INVALID)) {
        free(ev);
        return false;
    }
    return true;
}
