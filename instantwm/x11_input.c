/*
 * x11_input.c - keyboard/modifier mapping, key/button/pointer grabs, server grabs, XInput2.
 *
 * Split from x11_host.c; behaviour is unchanged. The private interface
 * shared with the other modules is x11_host.h.
 */

#include "x11_host.h"
#include <xcb/xcb_cursor.h>

/* Blood-owned X11 host policy hooks (backend/x11_host_policy.blood). */
extern int64_t wm_x11_keysym_offset(uint8_t code, uint8_t column,
                                    uint8_t min_keycode, uint8_t max_keycode,
                                    uint8_t per_code);
extern int32_t wm_x11_cursor_name(uint32_t shape, uint8_t *out, size_t out_len);
extern int32_t wm_x11_grab_lock_masks(uint16_t numlock_mask, uint16_t *out,
                                      size_t out_len);

/* ------------------------------------------------------------------------- */
/* Keyboard                                                                   */
/* ------------------------------------------------------------------------- */

static int fetch_keymap(void) {
    if (!host_ready()) return 0;
    g_host.numlock_mask = 0;
    const xcb_setup_t *setup = xcb_get_setup(g_host.conn);
    uint8_t min = setup->min_keycode;
    uint8_t max = setup->max_keycode;
    xcb_get_keyboard_mapping_reply_t *reply = xcb_get_keyboard_mapping_reply(
        g_host.conn,
        xcb_get_keyboard_mapping(g_host.conn, min, (uint8_t)(max - min + 1)), NULL);
    if (reply == NULL) return 0;
    uint32_t per = reply->keysyms_per_keycode;
    uint32_t count = (uint32_t)(max - min + 1) * per;
    const uint32_t *syms = xcb_get_keyboard_mapping_keysyms(reply);
    uint32_t *copy = malloc((size_t)count * sizeof(uint32_t));
    if (copy == NULL) {
        free(reply);
        return 0;
    }
    memcpy(copy, syms, (size_t)count * sizeof(uint32_t));
    free(g_host.keysyms);
    g_host.keysyms = copy;
    g_host.min_keycode = min;
    g_host.max_keycode = max;
    g_host.keysyms_per_code = (uint8_t)per;
    free(reply);
    return 1;
}

static int fetch_modmap(void) {
    if (!host_ready()) return 0;
    g_host.numlock_mask = 0;
    xcb_get_modifier_mapping_reply_t *reply = xcb_get_modifier_mapping_reply(
        g_host.conn, xcb_get_modifier_mapping(g_host.conn), NULL);
    if (reply == NULL) return 0;
    uint32_t per = reply->keycodes_per_modifier;
    uint32_t n = 8u * per;
    if (n > sizeof g_host.modmap) n = sizeof g_host.modmap;
    memcpy(g_host.modmap, xcb_get_modifier_mapping_keycodes(reply), n);
    g_host.modmap_len = n;
    g_host.modmap_per = per;
    free(reply);
    return 1;
}

static uint32_t keysym_of(uint8_t code, uint8_t column) {
    if (g_host.keysyms == NULL) return 0;
    int64_t off = wm_x11_keysym_offset(code, column, g_host.min_keycode,
                                       g_host.max_keycode, g_host.keysyms_per_code);
    if (off < 0) return 0;
    return g_host.keysyms[(size_t)off];
}

/* Copy the server keyboard mapping and return packed metadata:
 * min_keycode | max_keycode << 8 | keysyms_per_keycode << 16. */
uint32_t wm_get_keymap(uint32_t *out, size_t out_len) {
    if (!fetch_keymap()) return 0;
    uint32_t count = (uint32_t)(g_host.max_keycode - g_host.min_keycode + 1) *
                     g_host.keysyms_per_code;
    uint32_t copy = count < (uint32_t)out_len ? count : (uint32_t)out_len;
    if (out != NULL) {
        for (uint32_t i = 0; i < copy; i++) out[i] = g_host.keysyms[i];
    }
    return (uint32_t)g_host.min_keycode | ((uint32_t)g_host.max_keycode << 8) |
           ((uint32_t)g_host.keysyms_per_code << 16);
}

/* Copy the modifier mapping (8 modifiers x keycodes_per_modifier bytes).
 * Returns keycodes_per_modifier. */
uint32_t wm_get_modifier_mapping(uint8_t *out, size_t out_len) {
    if (!fetch_modmap()) return 0;
    uint32_t copy = g_host.modmap_len < (uint32_t)out_len ? g_host.modmap_len
                                                         : (uint32_t)out_len;
    if (out != NULL) {
        for (uint32_t i = 0; i < copy; i++) out[i] = g_host.modmap[i];
    }
    return g_host.modmap_per;
}

uint32_t wm_keysym_from_code(uint64_t handle, uint8_t code, uint8_t column) {
    (void)handle;
    if (g_host.keysyms == NULL && !fetch_keymap()) return 0;
    return keysym_of(code, column);
}

/* Modifier bit Num Lock occupies (0 when the server maps no Num Lock key). */
uint16_t wm_numlock_mask(uint64_t handle) {
    (void)handle;
    if (g_host.numlock_mask != 0) return g_host.numlock_mask;
    if (g_host.keysyms == NULL && !fetch_keymap()) return 0;
    if (g_host.modmap_len == 0 && !fetch_modmap()) return 0;
    uint16_t mask = 0;
    for (uint32_t i = 0; i < g_host.modmap_len; i++) {
        if (keysym_of(g_host.modmap[i], 0) == 0xFF7F) { /* XK_Num_Lock */
            uint32_t mod = i / g_host.modmap_per;
            if (mod < 8) mask = (uint16_t)(1u << mod);
            break;
        }
    }
    g_host.numlock_mask = mask;
    return mask;
}

/* Passive key grab on the root window; 1 on success. */
int32_t wm_grab_key(uint16_t mods, uint8_t keycode) {
    if (!host_ready()) return 0;
    return check_void(xcb_grab_key_checked(g_host.conn, 0, g_host.root, mods, keycode,
                                          XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC));
}

int32_t wm_ungrab_key(uint16_t mods, uint8_t keycode) {
    if (!host_ready()) return 0;
    xcb_ungrab_key(g_host.conn, keycode, g_host.root, mods);
    return 1;
}

/* One passive button grab on `win`; 1 on success.
 * The pointer mode is synchronous so the WM can focus/raise (and install an
 * active drag grab) before replaying a plain click to the client; the backend
 * thaws it with XAllowEvents. The keyboard stays asynchronous so a frozen
 * pointer never blocks keyboard input. */
int32_t wm_grab_button(uint64_t win, uint8_t button, uint16_t mods, uint32_t event_mask) {
    if (!host_ready()) return 0;
    return check_void(xcb_grab_button_checked(
        g_host.conn, 0, (xcb_window_t)win,
        event_mask != 0 ? event_mask : (XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE),
        XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE, button, mods));
}

int32_t wm_ungrab_button(uint64_t win, uint8_t button, uint16_t mods) {
    if (!host_ready()) return 0;
    xcb_ungrab_button(g_host.conn, button, (xcb_window_t)win, mods);
    return 1;
}

/* Grab buttons 1..3 with the four CapsLock/NumLock lock combinations.
 * `base_mask` is the chord modifier set, `numlock_mask` the server's Num Lock
 * bit. Stops and returns 0 on the first failed grab. */
int32_t wm_grab_buttons(uint64_t win, uint16_t base_mask, uint16_t numlock_mask) {
    uint16_t locks[4] = {0, 0, 0, 0};
    int32_t lock_count = wm_x11_grab_lock_masks(numlock_mask, locks, 4u);
    if (lock_count <= 0) return 0;
    for (uint8_t button = 1; button <= 3; button++) {
        for (int32_t i = 0; i < lock_count; i++) {
            if (!wm_grab_button(win, button, (uint16_t)(base_mask | locks[i]), 0)) return 0;
        }
    }
    return 1;
}

/* Release every button grab this WM owns on `win`. */
int32_t wm_ungrab_buttons(uint64_t win) {
    if (!host_ready()) return 0;
    xcb_ungrab_button(g_host.conn, XCB_BUTTON_INDEX_ANY, (xcb_window_t)win,
                      XCB_MOD_MASK_ANY);
    return 1;
}

/* Themed cursor cache shared by root/bar cursor changes and active pointer
 * grabs. xcb-cursor loads the user's configured Xcursor theme (falling back
 * to the core "cursor" font), so both paths display the same glyph and size
 * on the same xcb connection. */
static xcb_connection_t *g_cursor_conn = NULL;
static xcb_cursor_context_t *g_cursor_ctx = NULL;
static uint32_t g_cursor_shapes[WM_MAX_CURSORS];
static xcb_cursor_t g_cursor_ids[WM_MAX_CURSORS];
static int g_cursor_count = 0;
static uint32_t g_last_root_cursor = 0;
static uint32_t g_last_grab_cursor = 0;

void wm_cursors_release(void) {
    if (g_cursor_ctx != NULL) {
        xcb_cursor_context_free(g_cursor_ctx);
        g_cursor_ctx = NULL;
    }
    g_cursor_conn = NULL;
    g_cursor_count = 0;
    g_last_root_cursor = 0;
    g_last_grab_cursor = 0;
}

void wm_cursor_note_root(xcb_cursor_t cursor) { g_last_root_cursor = (uint32_t)cursor; }
void wm_cursor_note_grab(xcb_cursor_t cursor) { g_last_grab_cursor = (uint32_t)cursor; }
uint32_t wm_test_last_root_cursor(void) { return g_last_root_cursor; }
uint32_t wm_test_last_grab_cursor(void) { return g_last_grab_cursor; }

xcb_cursor_t wm_cursor_for_shape(uint32_t shape) {
    if (!host_ready() || shape == 0u) return XCB_NONE;
    if (g_cursor_conn != g_host.conn) {
        wm_cursors_release();
        g_cursor_conn = g_host.conn;
    }
    for (int i = 0; i < g_cursor_count; i++) {
        if (g_cursor_shapes[i] == shape) return g_cursor_ids[i];
    }
    if (g_cursor_ctx == NULL && g_host.screen != NULL) {
        if (xcb_cursor_context_new(g_host.conn, g_host.screen, &g_cursor_ctx) < 0) {
            g_cursor_ctx = NULL;
        }
    }
    xcb_cursor_t cursor = XCB_NONE;
    if (g_cursor_ctx != NULL) {
        char namebuf[32];
        int32_t name_len = wm_x11_cursor_name(shape, (uint8_t *)namebuf,
                                              sizeof namebuf - 1u);
        if (name_len > 0 && (size_t)name_len < sizeof namebuf) {
            namebuf[name_len] = 0;
            cursor = xcb_cursor_load_cursor(g_cursor_ctx, namebuf);
        }
    }
    if (cursor == XCB_NONE) {
        /* Same-connection core-font fallback (kept for servers/themes where
         * libxcb-cursor cannot resolve the name). */
        xcb_font_t font = xcb_generate_id(g_host.conn);
        xcb_open_font(g_host.conn, font, (uint16_t)(sizeof("cursor") - 1), "cursor");
        cursor = xcb_generate_id(g_host.conn);
        xcb_create_glyph_cursor(g_host.conn, cursor, font, font, (uint16_t)shape,
                                (uint16_t)(shape + 1), 0xffff, 0xffff, 0xffff, 0, 0, 0);
        xcb_close_font(g_host.conn, font);
    }
    if (cursor != XCB_NONE && g_cursor_count < WM_MAX_CURSORS) {
        g_cursor_shapes[g_cursor_count] = shape;
        g_cursor_ids[g_cursor_count] = cursor;
        g_cursor_count++;
    }
    return cursor;
}

/* Active pointer grab with press/release/motion delivery. 1 on success.
 * `cursor_shape` is an X cursor-font shape (0 = no grab cursor override); a
 * non-zero cursor is displayed for the whole grab, even over client windows,
 * matching the Rust backend's active-grab cursor projection. */
int32_t wm_grab_pointer(uint64_t win, uint32_t cursor_shape) {
    if (!host_ready()) return 0;
    xcb_cursor_t cursor = XCB_NONE;
    if (cursor_shape != 0u) cursor = wm_cursor_for_shape(cursor_shape);
    wm_cursor_note_grab(cursor);
    xcb_grab_pointer_reply_t *reply = xcb_grab_pointer_reply(
        g_host.conn,
        xcb_grab_pointer(g_host.conn, 0, (xcb_window_t)win,
                         XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                             XCB_EVENT_MASK_POINTER_MOTION,
                         XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, cursor,
                         XCB_CURRENT_TIME),
        NULL);
    if (reply == NULL) return 0;
    int ok = reply->status == XCB_GRAB_STATUS_SUCCESS;
    free(reply);
    return ok;
}

int32_t wm_ungrab_pointer(void) {
    if (!host_ready()) return 0;
    xcb_ungrab_pointer(g_host.conn, XCB_CURRENT_TIME);
    return 1;
}

/* Replay/freeze the pointer after a grab (xcb_allow_events mode). */
int32_t wm_allow_events(uint8_t mode) {
    if (!host_ready()) return 0;
    xcb_allow_events(g_host.conn, mode, XCB_CURRENT_TIME);
    return 1;
}

int32_t wm_warp_pointer(int32_t x, int32_t y) {
    if (!host_ready()) return 0;
    xcb_warp_pointer(g_host.conn, XCB_NONE, g_host.root, 0, 0, 0, 0, (int16_t)x,
                     (int16_t)y);
    return 1;
}

/* Root-relative pointer position. */
int32_t wm_query_pointer(WmPoint *out) {
    if (!host_ready() || out == NULL) return 0;
    xcb_query_pointer_reply_t *reply = xcb_query_pointer_reply(
        g_host.conn, xcb_query_pointer(g_host.conn, g_host.root), NULL);
    if (reply == NULL) return 0;
    out->x = reply->root_x;
    out->y = reply->root_y;
    free(reply);
    return 1;
}

int32_t wm_grab_server(void) {
    if (!host_ready()) return 0;
    return check_void(xcb_grab_server_checked(g_host.conn));
}

int32_t wm_ungrab_server(void) {
    if (!host_ready()) return 0;
    xcb_ungrab_server(g_host.conn);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* XInput2                                                                   */
/* ------------------------------------------------------------------------- */

/* Packed XI2 version (major << 16 | minor), or 0 when unavailable. */
uint32_t wm_xi_query_version(uint64_t handle) {
    (void)handle;
    if (!host_ready()) return 0;
    xcb_input_xi_query_version_reply_t *reply = xcb_input_xi_query_version_reply(
        g_host.conn, xcb_input_xi_query_version(g_host.conn, 2, 2), NULL);
    if (reply == NULL) return 0;
    uint32_t v = ((uint32_t)reply->major_version << 16) | reply->minor_version;
    free(reply);
    return v;
}

/* Select XI2 pointer motion events on one client window. 1 on success. */
int32_t wm_xi_select_window_motion(uint64_t win) {
    if (!host_ready() || g_host.xinput_event_base == 0) return 0;
    struct {
        xcb_input_event_mask_t mask;
        uint32_t bits;
    } selection;
    selection.mask.deviceid = XCB_INPUT_DEVICE_ALL_MASTER;
    selection.mask.mask_len = 1;
    selection.bits = XCB_INPUT_XI_EVENT_MASK_MOTION;
    return check_void(xcb_input_xi_select_events_checked(
        g_host.conn, (xcb_window_t)win, 1, &selection.mask));
}

/* Subscribe to XI2 raw motion on `root` (0 = the default root). 1 on success. */
int32_t wm_xi_select_raw_motion(uint64_t handle, uint32_t root) {
    (void)handle;
    if (!host_ready()) return 0;
    struct {
        xcb_input_event_mask_t mask;
        uint32_t bits;
    } selection;
    selection.mask.deviceid = XCB_INPUT_DEVICE_ALL_MASTER;
    selection.mask.mask_len = 1;
    selection.bits = XCB_INPUT_XI_EVENT_MASK_RAW_MOTION;
    return check_void(xcb_input_xi_select_events_checked(
        g_host.conn, root != 0 ? root : g_host.root, 1, &selection.mask));
}
