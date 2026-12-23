/*
 * x11_tray.c - XEmbed tray window/selection helpers and message slice forms.
 *
 * Split from x11_host.c; behaviour is unchanged. The private interface
 * shared with the other modules is x11_host.h.
 */

#include "x11_host.h"

/* ------------------------------------------------------------------------- */
/* System tray (XEmbed)                                                      */
/* ------------------------------------------------------------------------- */

/* Create an override-redirect tray manager window (unmapped). Unlike a bar it
 * selects SubstructureNotify (icon reparent/map/destroy) plus its own
 * Structure/Property/Exposure events. Returns the window id. */
uint64_t wm_create_tray_window(int32_t x, int32_t y, int32_t w, int32_t h,
                              uint32_t background) {
    if (!host_ready()) return 0;
    xcb_window_t win = xcb_generate_id(g_host.conn);
    uint32_t values[3] = {background, 1u /* override_redirect */,
                          XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                              XCB_EVENT_MASK_STRUCTURE_NOTIFY |
                              XCB_EVENT_MASK_PROPERTY_CHANGE |
                              XCB_EVENT_MASK_EXPOSURE};
    xcb_void_cookie_t cookie = xcb_create_window_checked(
        g_host.conn, XCB_COPY_FROM_PARENT, win, g_host.root, (int16_t)x, (int16_t)y,
        (uint16_t)w, (uint16_t)h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
        XCB_CW_OVERRIDE_REDIRECT | XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);
    if (!check_void(cookie)) return 0;
    return win;
}

/* Reparent `win` into `parent` at (x, y). */
int32_t wm_reparent_window(uint64_t win, uint64_t parent, int32_t x, int32_t y) {
    if (!host_ready()) return 0;
    return check_void(xcb_reparent_window_checked(
        g_host.conn, (xcb_window_t)win, (xcb_window_t)parent, (int16_t)x, (int16_t)y));
}

/* Children of an arbitrary window (`win == 0` means the root). Returns the
 * total child count; copies at most out_len ids. */
uint32_t wm_query_tree_of(uint64_t win, uint32_t *out, size_t out_len) {
    if (!host_ready()) return 0;
    xcb_window_t target = win != 0 ? (xcb_window_t)win : g_host.root;
    xcb_query_tree_reply_t *reply = xcb_query_tree_reply(
        g_host.conn, xcb_query_tree(g_host.conn, target), NULL);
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

/* Current owner of selection `atom`, or 0 when unowned. */
uint64_t wm_get_selection_owner(uint64_t atom) {
    if (!host_ready()) return 0;
    xcb_get_selection_owner_reply_t *reply = xcb_get_selection_owner_reply(
        g_host.conn, xcb_get_selection_owner(g_host.conn, (xcb_atom_t)atom), NULL);
    if (reply == NULL) return 0;
    uint32_t owner = reply->owner;
    free(reply);
    return owner;
}

/* Slice forms of the message sends for the Blood extern ops: a fixed-size
 * array is not an FFI argument shape, so the length travels explicitly and is
 * validated against the five protocol words. */
int32_t wm_send_client_message_slice(uint64_t win, uint64_t type_atom,
                                     const int64_t *data, size_t data_len) {
    if (data == NULL || data_len < 5) return 0;
    return wm_send_client_message(win, type_atom, data);
}

int32_t wm_send_manager_message_slice(uint64_t win, uint64_t manager_atom,
                                      const int64_t *data, size_t data_len) {
    if (data == NULL || data_len < 5) return 0;
    return wm_send_manager_message(win, manager_atom, data);
}
