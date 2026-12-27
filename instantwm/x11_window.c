/*
 * x11_window.c - window management requests, properties, focus, message sends, cursors, selections.
 *
 * Split from x11_host.c; behaviour is unchanged. The private interface
 * shared with the other modules is x11_host.h.
 */

#include "x11_host.h"

/* ------------------------------------------------------------------------- */
/* Window management requests                                                 */
/* ------------------------------------------------------------------------- */

int32_t wm_configure(uint64_t win, int32_t x, int32_t y, int32_t w, int32_t h,
                     int32_t border) {
    if (!host_ready()) return 0;
    /* Protocol bounds: x/y are INT16, width/height nonzero CARD16, border
     * CARD16. Never send a BadValue request even if the model is corrupt. */
    if (x < -32768) x = -32768;
    if (x > 32767) x = 32767;
    if (y < -32768) y = -32768;
    if (y > 32767) y = 32767;
    if (w < 1) w = 1;
    if (w > 65535) w = 65535;
    if (h < 1) h = 1;
    if (h > 65535) h = 65535;
    if (border < 0) border = 0;
    if (border > 65535) border = 65535;
    uint32_t values[5] = {(uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h,
                          (uint32_t)border};
    uint16_t mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                    XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_BORDER_WIDTH;
    return check_void(xcb_configure_window_checked(g_host.conn, (xcb_window_t)win, mask, values));
}

int32_t wm_map(uint64_t win) {
    if (!host_ready()) return 0;
    return check_void(xcb_map_window_checked(g_host.conn, (xcb_window_t)win));
}

int32_t wm_unmap(uint64_t win) {
    if (!host_ready()) return 0;
    return check_void(xcb_unmap_window_checked(g_host.conn, (xcb_window_t)win));
}

/* Minimal test/diagnostic mirror of the last border pixel set per window.
 * The X11 protocol has no query for a window's border pixel (GetWindowAttributes
 * omits it), so the host records it when wm_set_border_color succeeds. */
static struct {
    uint32_t win;
    uint32_t pixel;
    int used;
} g_border_colors[512];
static uint32_t g_border_color_count;

static void border_color_remember(uint32_t win, uint32_t pixel) {
    for (uint32_t i = 0; i < g_border_color_count; i++) {
        if (g_border_colors[i].used && g_border_colors[i].win == win) {
            g_border_colors[i].pixel = pixel;
            return;
        }
    }
    if (g_border_color_count < 512u) {
        g_border_colors[g_border_color_count].win = win;
        g_border_colors[g_border_color_count].pixel = pixel;
        g_border_colors[g_border_color_count].used = 1;
        g_border_color_count++;
    }
}

/* Set the border pixel color of `win`. */
int32_t wm_set_border_color(uint64_t win, uint32_t pixel) {
    if (!host_ready()) return 0;
    uint32_t values[1] = {pixel};
    int32_t rc = check_void(xcb_change_window_attributes_checked(
        g_host.conn, (xcb_window_t)win, XCB_CW_BORDER_PIXEL, values));
    if (rc) border_color_remember((uint32_t)win, pixel);
    return rc;
}

/* Last border pixel set on `win`, or ~0ull when unknown (test hook). */
uint64_t wm_get_border_color(uint64_t win) {
    if (!host_ready()) return ~0ull;
    for (uint32_t i = 0; i < g_border_color_count; i++) {
        if (g_border_colors[i].used && g_border_colors[i].win == (uint32_t)win)
            return (uint64_t)g_border_colors[i].pixel;
    }
    return ~0ull;
}

/* Raise `win` to the top of the stack. */
int32_t wm_raise(uint64_t win) {
    if (!host_ready()) return 0;
    uint32_t values[1] = {XCB_STACK_MODE_ABOVE};
    return check_void(xcb_configure_window_checked(
        g_host.conn, (xcb_window_t)win, XCB_CONFIG_WINDOW_STACK_MODE, values));
}

/* Give `win` the keyboard focus (Parent focus). `win == 0` focuses
 * PointerRoot instead, the ICCCM hand-back used when nothing is focused. */
int32_t wm_focus(uint64_t win) {
    if (!host_ready()) return 0;
    if (win == 0) {
        return check_void(xcb_set_input_focus_checked(
            g_host.conn, XCB_INPUT_FOCUS_POINTER_ROOT, g_host.root, XCB_CURRENT_TIME));
    }
    return check_void(xcb_set_input_focus_checked(g_host.conn, XCB_INPUT_FOCUS_POINTER_ROOT,
                                                 (xcb_window_t)win, XCB_CURRENT_TIME));
}

/* Current keyboard-focus window, or 0 for PointerRoot/None. */
uint64_t wm_get_focus(uint64_t handle) {
    (void)handle;
    if (!host_ready()) return 0;
    xcb_get_input_focus_reply_t *reply =
        xcb_get_input_focus_reply(g_host.conn, xcb_get_input_focus(g_host.conn), NULL);
    if (reply == NULL) return 0;
    uint32_t focus = reply->focus;
    free(reply);
    if (focus == XCB_NONE || focus == XCB_INPUT_FOCUS_POINTER_ROOT) return 0;
    return focus;
}

/* True when `win` is a resource of this connection (a WM-owned bar, overlay
 * or helper window) rather than an external client's window. XKillClient on a
 * resource owned by the requesting client closes the WM's own connection, so
 * WM-owned windows must be destroyed instead. */
static int window_is_ours(uint32_t win) {
    const xcb_setup_t *setup = xcb_get_setup(g_host.conn);
    if (setup == NULL) return 0;
    return (win & ~setup->resource_id_mask) == setup->resource_id_base;
}

/* Terminate every client owning `win` (XKillClient), or destroy `win` when it
 * belongs to this WM connection. Safe for both client and WM-owned windows. */
int32_t wm_kill(uint64_t win) {
    if (!host_ready()) return 0;
    xcb_window_t xwin = (xcb_window_t)win;
    if (window_is_ours(xwin)) {
        return check_void(xcb_destroy_window_checked(g_host.conn, xwin));
    }
    return check_void(xcb_kill_client_checked(g_host.conn, xwin));
}

/* Send a 32-bit ClientMessage. Root-directed messages use the substructure
 * masks a WM subscribes to; client-directed messages use no event mask. */
int32_t wm_send_client_message(uint64_t win, uint64_t type_atom, const int64_t *data) {
    if (!host_ready() || data == NULL) return 0;
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = (xcb_window_t)win;
    ev.type = (xcb_atom_t)type_atom;
    for (int i = 0; i < 5; i++) ev.data.data32[i] = (uint32_t)data[i];
    uint32_t mask = (xcb_window_t)win == g_host.root
                       ? (XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
                          XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY)
                       : XCB_EVENT_MASK_NO_EVENT;
    return check_void(xcb_send_event_checked(g_host.conn, 0, (xcb_window_t)win, mask,
                                             (const char *)&ev));
}

/* Send a synthetic ConfigureNotify (ICCCM: tell a window where it ended up). */
int32_t wm_send_configure(uint64_t win, int32_t x, int32_t y, int32_t w, int32_t h,
                         int32_t border) {
    if (!host_ready()) return 0;
    xcb_configure_notify_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CONFIGURE_NOTIFY;
    ev.event = (xcb_window_t)win;
    ev.window = (xcb_window_t)win;
    ev.x = (int16_t)x;
    ev.y = (int16_t)y;
    ev.width = (uint16_t)w;
    ev.height = (uint16_t)h;
    ev.border_width = (uint16_t)border;
    return check_void(xcb_send_event_checked(g_host.conn, 0, (xcb_window_t)win,
                                             XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                                             (const char *)&ev));
}

/* MANAGER client message used by the XEmbed tray protocol. */
int32_t wm_send_manager_message(uint64_t win, uint64_t manager_atom, const int64_t *data) {
    if (!host_ready() || data == NULL) return 0;
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = (xcb_window_t)win;
    ev.type = (xcb_atom_t)manager_atom;
    for (int i = 0; i < 5; i++) ev.data.data32[i] = (uint32_t)data[i];
    return check_void(xcb_send_event_checked(g_host.conn, 0, g_host.root,
                                             XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                                             (const char *)&ev));
}

/* Publish _NET_ACTIVE_WINDOW on the root window (0 clears it). */
int32_t wm_set_active_window(uint64_t win) {
    if (!host_ready()) return 0;
    uint32_t atom = atom_intern_cached("_NET_ACTIVE_WINDOW");
    if (atom == 0) return 0;
    if (win == 0) {
        return check_void(xcb_delete_property_checked(g_host.conn, g_host.root, atom));
    }
    uint32_t value[1] = {(uint32_t)win};
    return check_void(xcb_change_property_checked(
        g_host.conn, XCB_PROP_MODE_REPLACE, g_host.root, atom, XCB_ATOM_WINDOW, 32, 1,
        value));
}

/* Replace a 32-bit property. `values` is (ptr, count). */
int32_t wm_change_property32(uint64_t win, uint64_t prop, uint64_t type_atom,
                             const uint32_t *values, size_t values_len) {
    if (!host_ready()) return 0;
    return check_void(xcb_change_property_checked(
        g_host.conn, XCB_PROP_MODE_REPLACE, (xcb_window_t)win, (xcb_atom_t)prop,
        (xcb_atom_t)type_atom, 32, (uint32_t)values_len, values));
}

/* Replace an 8-bit property. `data` is (ptr, length in bytes). */
int32_t wm_change_property8(uint64_t win, uint64_t prop, uint64_t type_atom,
                            const uint8_t *data, size_t data_len) {
    if (!host_ready()) return 0;
    return check_void(xcb_change_property_checked(
        g_host.conn, XCB_PROP_MODE_REPLACE, (xcb_window_t)win, (xcb_atom_t)prop,
        (xcb_atom_t)type_atom, 8, (uint32_t)data_len, data));
}

/* Read a 32-bit property into `out` (capacity out_len elements).
 * Returns the property's element count (may exceed out_len when truncated). */
uint32_t wm_get_property32(uint64_t win, uint64_t prop, uint32_t *out, size_t out_len) {
    if (!host_ready()) return 0;
    if (out == NULL) out_len = 0;
    xcb_get_property_reply_t *reply = xcb_get_property_reply(
        g_host.conn,
        xcb_get_property(g_host.conn, 0, (xcb_window_t)win, (xcb_atom_t)prop, XCB_ATOM_ANY,
                         0, (uint32_t)out_len),
        NULL);
    if (reply == NULL) return 0;
    uint32_t total = 0;
    if (reply->format == 32) {
        uint32_t n = (uint32_t)xcb_get_property_value_length(reply) / 4u;
        const uint32_t *vals = (const uint32_t *)xcb_get_property_value(reply);
        total = n;
        uint32_t copy = n < (uint32_t)out_len ? n : (uint32_t)out_len;
        for (uint32_t i = 0; i < copy; i++) out[i] = vals[i];
    }
    free(reply);
    return total;
}

/* Read an 8-bit property into `out` (capacity out_len bytes).
 * Returns the property's byte count (may exceed out_len when truncated). */
uint32_t wm_get_property8(uint64_t win, uint64_t prop, uint8_t *out, size_t out_len) {
    if (!host_ready()) return 0;
    if (out == NULL) out_len = 0;
    xcb_get_property_reply_t *reply = xcb_get_property_reply(
        g_host.conn,
        xcb_get_property(g_host.conn, 0, (xcb_window_t)win, (xcb_atom_t)prop, XCB_ATOM_ANY,
                         0, (uint32_t)((out_len + 3u) / 4u)),
        NULL);
    if (reply == NULL) return 0;
    uint32_t total = 0;
    if (reply->format == 8) {
        uint32_t n = (uint32_t)xcb_get_property_value_length(reply);
        const uint8_t *vals = (const uint8_t *)xcb_get_property_value(reply);
        total = n;
        uint32_t copy = n < (uint32_t)out_len ? n : (uint32_t)out_len;
        for (uint32_t i = 0; i < copy; i++) out[i] = vals[i];
    }
    free(reply);
    return total;
}

int32_t wm_delete_property(uint64_t win, uint64_t prop) {
    if (!host_ready()) return 0;
    return check_void(
        xcb_delete_property_checked(g_host.conn, (xcb_window_t)win, (xcb_atom_t)prop));
}

/* Window class / override-redirect / viewable state. */
int32_t wm_get_window_attributes(uint64_t win, WmWinAttrs *out) {
    if (!host_ready() || out == NULL) return 0;
    xcb_get_window_attributes_reply_t *reply = xcb_get_window_attributes_reply(
        g_host.conn, xcb_get_window_attributes(g_host.conn, (xcb_window_t)win), NULL);
    if (reply == NULL) return 0;
    out->class_ = (int32_t)reply->_class;
    out->override_redirect = reply->override_redirect ? 1 : 0;
    out->mapped = reply->map_state == XCB_MAP_STATE_VIEWABLE ? 1 : 0;
    out->pad[0] = 0;
    out->pad[1] = 0;
    free(reply);
    return 1;
}

/* Children of the root window. Returns the total child count; copies at most
 * out_len ids (call again with a larger buffer when truncated). */
uint32_t wm_query_tree(uint64_t handle, uint32_t *out, size_t out_len) {
    (void)handle;
    if (!host_ready()) return 0;
    xcb_query_tree_reply_t *reply = xcb_query_tree_reply(
        g_host.conn, xcb_query_tree(g_host.conn, g_host.root), NULL);
    if (reply == NULL) return 0;
    uint32_t n = (uint32_t)xcb_query_tree_children_length(reply);
    xcb_window_t *kids = xcb_query_tree_children(reply);
    uint32_t copy = n < (uint32_t)out_len ? n : (uint32_t)out_len;
    if (out != NULL) {
        for (uint32_t i = 0; i < copy; i++) out[i] = kids[i];
    }
    free(reply);
    return n;
}

int32_t wm_get_geometry(uint64_t win, WmGeometry *out) {
    if (!host_ready() || out == NULL) return 0;
    xcb_get_geometry_reply_t *reply = xcb_get_geometry_reply(
        g_host.conn, xcb_get_geometry(g_host.conn, (xcb_window_t)win), NULL);
    if (reply == NULL) return 0;
    out->x = reply->x;
    out->y = reply->y;
    out->w = (int32_t)reply->width;
    out->h = (int32_t)reply->height;
    out->border = reply->border_width;
    free(reply);
    return 1;
}

/* Subscribe `win` to an xcb event mask. */
int32_t wm_select_input(uint64_t win, uint32_t mask) {
    if (!host_ready()) return 0;
    uint32_t values[1] = {mask};
    int ok = check_void(xcb_change_window_attributes_checked(
        g_host.conn, (xcb_window_t)win, XCB_CW_EVENT_MASK, values));
    if (ok && win == g_host.root && g_host.randr_event_base &&
        (mask & XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT)) {
        /* RandR subscriptions are independent of core root events. Avoid
         * property notifications triggered by our own VRR writes. */
        xcb_randr_select_input(g_host.conn, g_host.root,
            XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE |
            XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);
        xcb_flush(g_host.conn);
    }
    return ok;
}

/* Event mask this connection selected on `win`, or 0 when unreadable. */
uint32_t wm_get_event_mask(uint64_t win) {
    if (!host_ready()) return 0;
    xcb_get_window_attributes_reply_t *reply = xcb_get_window_attributes_reply(
        g_host.conn, xcb_get_window_attributes(g_host.conn, (xcb_window_t)win), NULL);
    if (reply == NULL) return 0;
    uint32_t mask = reply->your_event_mask;
    free(reply);
    return mask;
}

/* Deliver a synthetic button event through the server's event-mask selection.
 * `kind` 1 = ButtonPress, 2 = ButtonRelease. Passing the matching event mask to
 * XSendEvent means the event is discarded unless `win` actually selected that
 * event type, which is exactly the bar-click regression this exercises. */
int32_t wm_test_send_button(uint64_t win, uint32_t kind, int32_t x, int32_t y,
                            uint8_t button, uint16_t state) {
    if (!host_ready()) return 0;
    xcb_button_press_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.event = (xcb_window_t)win;
    ev.root = g_host.root;
    ev.child = XCB_NONE;
    ev.time = XCB_CURRENT_TIME;
    ev.event_x = (int16_t)x;
    ev.event_y = (int16_t)y;
    ev.root_x = (int16_t)x;
    ev.root_y = (int16_t)y;
    ev.state = state;
    ev.detail = button;
    ev.same_screen = 1;
    uint16_t mask;
    if (kind == 2u) {
        ev.response_type = XCB_BUTTON_RELEASE;
        mask = XCB_EVENT_MASK_BUTTON_RELEASE;
    } else {
        ev.response_type = XCB_BUTTON_PRESS;
        mask = XCB_EVENT_MASK_BUTTON_PRESS;
    }
    return check_void(xcb_send_event_checked(g_host.conn, 0, (xcb_window_t)win, mask,
                                             (const char *)&ev));
}

/* ------------------------------------------------------------------------- */
/* Windows, cursors, selections                                               */
/* ------------------------------------------------------------------------- */

/* Create an override-redirect bar window (unmapped). Returns the window id. */
uint64_t wm_create_bar_window(int32_t x, int32_t y, int32_t w, int32_t h,
                             uint32_t background) {
    if (!host_ready()) return 0;
    xcb_window_t win = xcb_generate_id(g_host.conn);
    /* values[] follows the lowest set bit of the mask:
     * BACK_PIXEL(bit 1), OVERRIDE_REDIRECT(bit 9), EVENT_MASK(bit 11). */
    uint32_t values[3] = {background, 1u /* override_redirect */,
                          XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                              XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_LEAVE_WINDOW};
    xcb_void_cookie_t cookie = xcb_create_window_checked(
        g_host.conn, XCB_COPY_FROM_PARENT, win, g_host.root, (int16_t)x, (int16_t)y,
        (uint16_t)w, (uint16_t)h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
        XCB_CW_OVERRIDE_REDIRECT | XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);
    if (!check_void(cookie)) return 0;
    return win;
}

/* Create an override-redirect helper window for WM overlays (insertion
 * preview strips, slop path surface, pointer-grab window). Unlike a bar it is
 * not mapped here and selects only Exposure: callers drive it with the
 * ordinary wm_configure/wm_map/wm_unmap/drawing requests. Returns the window
 * id, or 0 on failure. */
uint64_t wm_create_overlay_window(int32_t x, int32_t y, int32_t w, int32_t h,
                                  uint32_t background) {
    if (!host_ready()) return 0;
    xcb_window_t win = xcb_generate_id(g_host.conn);
    uint32_t values[3] = {background, 1u /* override_redirect */,
                          XCB_EVENT_MASK_EXPOSURE};
    xcb_void_cookie_t cookie = xcb_create_window_checked(
        g_host.conn, XCB_COPY_FROM_PARENT, win, g_host.root, (int16_t)x, (int16_t)y,
        (uint16_t)(w > 0 ? w : 1), (uint16_t)(h > 0 ? h : 1), 0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
        XCB_CW_OVERRIDE_REDIRECT | XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);
    if (!check_void(cookie)) return 0;
    return win;
}

/* Test helper: create an ordinary mapped-by-caller client window on this
 * connection (not override-redirect), so native XWayland tests can advertise
 * WM_PROTOCOLS and watch ClientMessages arrive on this connection. */
uint64_t wm_test_create_client_window(int32_t w, int32_t h) {
    if (!host_ready()) return 0;
    xcb_window_t win = xcb_generate_id(g_host.conn);
    xcb_void_cookie_t cookie = xcb_create_window_checked(
        g_host.conn, XCB_COPY_FROM_PARENT, win, g_host.root, 0, 0,
        (uint16_t)(w > 0 ? w : 1), (uint16_t)(h > 0 ? h : 1), 0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
    if (!check_void(cookie)) return 0;
    return (uint64_t)win;
}

/* Install the root cursor for an X cursor shape through the same themed
 * cache used by active pointer grabs (x11_input.c). */
int32_t wm_set_cursor(uint32_t shape) {
    if (!host_ready()) return 0;
    xcb_cursor_t cursor = wm_cursor_for_shape(shape);
    if (cursor == XCB_NONE) return 0;
    uint32_t values[1] = { cursor };
    int32_t rc = check_void(xcb_change_window_attributes_checked(
        g_host.conn, g_host.root, XCB_CW_CURSOR, values));
    wm_cursor_note_root(cursor);
    xcb_flush(g_host.conn);
    return rc;
}

/* Insert (1) or delete (0) `win` from the save set. */
int32_t wm_change_save_set(uint64_t win, uint32_t insert) {
    if (!host_ready()) return 0;
    return check_void(xcb_change_save_set_checked(
        g_host.conn, insert != 0 ? XCB_SET_MODE_INSERT : XCB_SET_MODE_DELETE,
        (xcb_window_t)win));
}

int32_t wm_set_selection_owner(uint64_t win, uint64_t atom) {
    if (!host_ready()) return 0;
    return check_void(xcb_set_selection_owner_checked(
        g_host.conn, (xcb_window_t)win, (xcb_atom_t)atom, XCB_CURRENT_TIME));
}

/* ------------------------------------------------------------------------- */
/* EWMH / visibility transaction helpers                                      */
/* ------------------------------------------------------------------------- */

/* Create the small 1x1 window advertised by _NET_SUPPORTING_WM_CHECK. It is
 * an ordinary (not override-redirect) unmapped InputOutput window, like the
 * Rust backend's wmcheckwin. */
uint64_t wm_create_wm_check_window(void) {
    if (!host_ready()) return 0;
    xcb_window_t win = xcb_generate_id(g_host.conn);
    xcb_void_cookie_t cookie = xcb_create_window_checked(
        g_host.conn, XCB_COPY_FROM_PARENT, win, g_host.root, 0, 0, 1, 1, 0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
    if (!check_void(cookie)) return 0;
    return (uint64_t)win;
}

static void set_window_event_mask_unchecked(xcb_window_t win, uint32_t mask) {
    uint32_t values[1] = {mask};
    xcb_change_window_attributes(g_host.conn, win, XCB_CW_EVENT_MASK, values);
}

/* Map a managed client while hiding the resulting MapNotify from this WM:
 * temporarily clear SUBSTRUCTURE_NOTIFY on the root and STRUCTURE_NOTIFY on
 * the client under a server grab, map, restore both masks, then release the
 * grab. The server never queues the suppressed notification for us; the
 * caller's masks are restored before another client can run. */
int32_t wm_map_client(uint64_t win, uint32_t root_mask, uint32_t client_mask) {
    if (!host_ready()) return 0;
    xcb_window_t xwin = (xcb_window_t)win;
    xcb_grab_server(g_host.conn);
    set_window_event_mask_unchecked(
        g_host.root, root_mask & ~(uint32_t)XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY);
    set_window_event_mask_unchecked(
        xwin, client_mask & ~(uint32_t)XCB_EVENT_MASK_STRUCTURE_NOTIFY);
    xcb_map_window(g_host.conn, xwin);
    set_window_event_mask_unchecked(g_host.root, root_mask);
    set_window_event_mask_unchecked(xwin, client_mask);
    xcb_ungrab_server(g_host.conn);
    xcb_flush(g_host.conn);
    return 1;
}

/* Unmap a managed client with the same notification suppression as
 * wm_map_client (ICCCM minimize/hide and WM-initiated unmaps). */
int32_t wm_unmap_client(uint64_t win, uint32_t root_mask, uint32_t client_mask) {
    if (!host_ready()) return 0;
    xcb_window_t xwin = (xcb_window_t)win;
    xcb_grab_server(g_host.conn);
    set_window_event_mask_unchecked(
        g_host.root, root_mask & ~(uint32_t)XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY);
    set_window_event_mask_unchecked(
        xwin, client_mask & ~(uint32_t)XCB_EVENT_MASK_STRUCTURE_NOTIFY);
    xcb_unmap_window(g_host.conn, xwin);
    set_window_event_mask_unchecked(g_host.root, root_mask);
    set_window_event_mask_unchecked(xwin, client_mask);
    xcb_ungrab_server(g_host.conn);
    xcb_flush(g_host.conn);
    return 1;
}

/* Apply the whole visibility transaction under one server grab. The caller
 * orders entries visible-first so incoming windows cover their destination
 * before outgoing windows are parked. No per-window round trips are issued;
 * the grab keeps other clients (compositors) from observing intermediate
 * frames. */
int32_t wm_apply_visibility(const WmVisEntry *entries, size_t len) {
    if (!host_ready()) return 0;
    xcb_grab_server(g_host.conn);
    for (size_t i = 0; i < len; i++) {
        const WmVisEntry *e = &entries[i];
        xcb_window_t xwin = (xcb_window_t)e->win;
        uint16_t mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                        XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT;
        int32_t x = e->x;
        int32_t y = e->y;
        int32_t w = e->w;
        int32_t h = e->h;
        if (w < 1) w = 1;
        if (w > 65535) w = 65535;
        if (h < 1) h = 1;
        if (h > 65535) h = 65535;
        if (!e->visible) {
            int32_t border = e->border > 0 ? e->border : 0;
            int64_t total_width = (int64_t)w + 2 * (int64_t)border;
            int64_t parked = -2 * total_width;
            if (parked < -32768) parked = -32768;
            if (parked > 32767) parked = 32767;
            x = (int32_t)parked;
        }
        if (x < -32768) x = -32768;
        if (x > 32767) x = 32767;
        if (y < -32768) y = -32768;
        if (y > 32767) y = 32767;
        uint32_t values[4] = {(uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h};
        xcb_configure_window(g_host.conn, xwin, mask, values);
    }
    xcb_ungrab_server(g_host.conn);
    xcb_flush(g_host.conn);
    return 1;
}
