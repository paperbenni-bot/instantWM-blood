/*
 * x11_tray.c - XEmbed tray window/selection helpers and message slice forms.
 *
 * Split from x11_host.c; behaviour is unchanged. The private interface
 * shared with the other modules is x11_host.h.
 */

#include "x11_host.h"

#include <dlfcn.h>

/* ------------------------------------------------------------------------- */
/* System tray (XEmbed)                                                      */
/* ------------------------------------------------------------------------- */

/* Create an override-redirect tray manager window (unmapped). Unlike a bar it
 * selects SubstructureNotify (icon reparent/map/destroy) plus its own
 * Structure/Property/Exposure/Button events. Returns the window id. */
uint64_t wm_create_tray_window(int32_t x, int32_t y, int32_t w, int32_t h,
                              uint32_t background) {
    if (!host_ready()) return 0;
    xcb_window_t win = xcb_generate_id(g_host.conn);
    uint32_t values[3] = {background, 1u /* override_redirect */,
                          XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                              XCB_EVENT_MASK_STRUCTURE_NOTIFY |
                              XCB_EVENT_MASK_PROPERTY_CHANGE |
                              XCB_EVENT_MASK_EXPOSURE |
                              XCB_EVENT_MASK_BUTTON_PRESS |
                              XCB_EVENT_MASK_BUTTON_RELEASE};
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

/* ------------------------------------------------------------------------- */
/* Live tray bridge                                                           */
/* ------------------------------------------------------------------------- */
/*
 * The X11 event loop lives in backend/x11_core_host.blood and the Blood runtime cannot take
 * an XcbHost effect (the shared runtime also serves Wayland). The tray
 * protocol itself stays in backend/systray.blood; this section is the thin C
 * plumbing: it starts the manager when the root WM subscription is installed
 * (or on the first dock message), tracks the bar window, and feeds raw
 * tray-relevant X events into the Blood @c_fn callbacks. Raw libxcb entry
 * points are interposed so the existing event pump needs no edits.
 */

typedef struct TrayIconC {
    uint32_t win;
    int32_t w;
    int32_t h;
    uint8_t mapped;
    uint8_t pad[3];
} TrayIconC;

/* Keep in sync with XEmbedTrayCState in backend/systray.blood. */
typedef struct TrayCState {
    uint64_t tray_win;
    uint32_t bar_win;
    uint32_t count;
    int32_t bar_h;
    int32_t padding;
    int32_t bar_x;
    int32_t bar_y;
    int32_t bar_w;
    int32_t bar_rect_h;
    uint8_t bar_visible;
    uint8_t pad[3];
    TrayIconC icons[32];
} TrayCState;

_Static_assert(sizeof(TrayCState) == 560, "TrayCState layout");

/* Blood-owned tray bridge policy/state hooks (backend/x11_host_policy.blood
 * and systray.blood). The struct layouts mirror X11TrayBarC/X11TrayBridgeC
 * there field for field. */
typedef struct X11TrayBarC {
    uint32_t win;
    int32_t x, y, w, h;
    uint8_t mapped;
    uint8_t pad[3];
} X11TrayBarC;

typedef struct X11TrayBridgeC {
    int32_t enabled;
    int32_t spacing;
    uint32_t bar_count;
    uint32_t active_bar;
    uint32_t target_bar;
    X11TrayBarC bars[16];
} X11TrayBridgeC;

_Static_assert(sizeof(X11TrayBarC) == 24, "X11TrayBarC layout");
_Static_assert(sizeof(X11TrayBridgeC) == 404, "X11TrayBridgeC layout");

extern void wm_x11_tray_bridge_reset(X11TrayBridgeC *st);
extern int32_t wm_x11_tray_bridge_configure(X11TrayBridgeC *st, int32_t show,
                                            int32_t spacing);
extern int32_t wm_x11_tray_bridge_track_bar(X11TrayBridgeC *st, uint32_t win,
                                            int32_t x, int32_t y, int32_t w,
                                            int32_t h);
extern int32_t wm_x11_tray_bridge_set_target(X11TrayBridgeC *st, uint32_t win);
extern int32_t wm_x11_tray_bridge_configure_bar(X11TrayBridgeC *st, uint32_t win,
                                                int32_t x, int32_t y, int32_t w,
                                                int32_t h);
extern int32_t wm_x11_tray_bridge_set_mapped(X11TrayBridgeC *st, uint32_t win,
                                             int32_t mapped);
extern int32_t wm_x11_tray_bridge_find_bar(const X11TrayBridgeC *st,
                                           uint32_t win);
extern int32_t wm_x11_tray_bar_create_matches(int32_t parent_is_root,
                                              uint32_t value_mask,
                                              uint32_t event_mask,
                                              int32_t width, int32_t height);
extern uint32_t wm_x11_tray_event_kind(uint32_t xcb_type);
extern int32_t wm_tray_c_has_icon(const TrayCState *st, uint32_t win);

/* Event kinds mirror TRAY_C_EV_* in backend/systray.blood; the raw XCB
 * event-type -> kind table lives in x11_tray_event_kind (Blood). */
enum {
    TRAY_KIND_CLIENT_MESSAGE = 1,
    TRAY_KIND_PROPERTY = 2,
    TRAY_KIND_CONFIGURE_REQUEST = 3,
    TRAY_KIND_DESTROY = 4,
    TRAY_KIND_UNMAP = 5,
    TRAY_KIND_MAP_REQUEST = 6,
    TRAY_KIND_BUTTON_PRESS = 7,
    TRAY_KIND_BUTTON_RELEASE = 8,
    TRAY_KIND_RESIZE_REQUEST = 9,
};

extern int32_t wm_tray_c_start(TrayCState *st, uint32_t root, int32_t bar_h,
                               int32_t padding, uint32_t bg);
extern int32_t wm_tray_c_bar(TrayCState *st, uint32_t win, int32_t x, int32_t y,
                             int32_t w, int32_t h, int32_t visible);
extern int32_t wm_tray_c_event(TrayCState *st, uint32_t kind, uint32_t win,
                               uint64_t atom, int32_t x, int32_t y, int32_t w,
                               int32_t h, int32_t button, int32_t mods, int64_t d0,
                               int64_t d1, int64_t d2, int64_t d3, int64_t d4);
extern int32_t wm_tray_c_width(TrayCState *st);

static TrayCState g_tray_state;
static xcb_connection_t *g_tray_conn;
static int g_tray_ensuring;
static X11TrayBridgeC g_tray_bridge = { .enabled = 1 };

static void tray_load_real(void **slot, const char *name) {
    if (*slot == NULL) *slot = dlsym(RTLD_NEXT, name);
}

static void tray_reset_state(xcb_connection_t *c) {
    memset(&g_tray_state, 0, sizeof g_tray_state);
    wm_x11_tray_bridge_reset(&g_tray_bridge);
    g_tray_conn = c;
}

static void tray_sync_active_bar(uint32_t win) {
    if (g_tray_bridge.enabled == 0) return;
    if (g_tray_state.tray_win == 0u || g_tray_bridge.active_bar != win) return;
    int32_t idx = wm_x11_tray_bridge_find_bar(&g_tray_bridge, win);
    if (idx < 0 || idx >= 16) return;
    const X11TrayBarC *b = &g_tray_bridge.bars[idx];
    (void)wm_tray_c_bar(&g_tray_state, win, b->x, b->y, b->w, b->h,
                        b->mapped ? 1 : 0);
}

static void tray_ensure_started(void) {
    if (!host_ready() || g_tray_ensuring || g_tray_bridge.enabled == 0) return;
    if (g_tray_state.tray_win != 0u) return;
    if (g_tray_conn != g_host.conn) tray_reset_state(g_host.conn);
    g_tray_ensuring = 1;
    (void)wm_tray_c_start(&g_tray_state, g_host.root, 24, g_tray_bridge.spacing,
                          0x1E1E2Eu);
    g_tray_ensuring = 0;
    if (g_tray_state.tray_win != 0u && g_tray_bridge.active_bar != 0u) {
        tray_sync_active_bar(g_tray_bridge.active_bar);
    }
}

static void tray_track_bar(uint32_t win, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (!host_ready()) return;
    if (g_tray_conn != g_host.conn) tray_reset_state(g_host.conn);
    if (wm_x11_tray_bridge_track_bar(&g_tray_bridge, win, x, y, w, h) == 0) return;
    tray_sync_active_bar(g_tray_bridge.active_bar);
}

static int tray_is_icon(uint32_t win) {
    return wm_tray_c_has_icon(&g_tray_state, win) != 0;
}

static void tray_forward_button(xcb_connection_t *c, xcb_generic_event_t *raw,
                                uint32_t target) {
    uint8_t type = raw->response_type & 0x7Fu;
    if (type == XCB_BUTTON_PRESS) {
        xcb_button_press_event_t ev = *(xcb_button_press_event_t *)raw;
        ev.response_type = (uint8_t)(XCB_BUTTON_PRESS | 0x80u);
        ev.event = (xcb_window_t)target;
        ev.child = XCB_NONE;
        ev.same_screen = 1;
        (void)xcb_send_event(c, 0, (xcb_window_t)target, XCB_EVENT_MASK_NO_EVENT,
                             (const char *)&ev);
    } else if (type == XCB_BUTTON_RELEASE) {
        xcb_button_release_event_t ev = *(xcb_button_release_event_t *)raw;
        ev.response_type = (uint8_t)(XCB_BUTTON_RELEASE | 0x80u);
        ev.event = (xcb_window_t)target;
        ev.child = XCB_NONE;
        ev.same_screen = 1;
        (void)xcb_send_event(c, 0, (xcb_window_t)target, XCB_EVENT_MASK_NO_EVENT,
                             (const char *)&ev);
    }
    xcb_flush(c);
}

/* Return 1 when the raw event was consumed by the tray. */
static int tray_inspect_event(xcb_connection_t *c, xcb_generic_event_t *raw) {
    if (!host_ready() || c != g_host.conn || raw == NULL) return 0;
    if (g_tray_bridge.enabled == 0) return 0;
    uint8_t type = raw->response_type & 0x7Fu;
    uint32_t kind = wm_x11_tray_event_kind((uint32_t)type);
    switch (kind) {
        case TRAY_KIND_CLIENT_MESSAGE: {
            xcb_client_message_event_t *e = (xcb_client_message_event_t *)raw;
            int32_t r = wm_tray_c_event(
                &g_tray_state, kind, (uint32_t)e->window, (uint64_t)e->type,
                0, 0, 0, 0, 0, 0,
                (int64_t)(uint32_t)e->data.data32[0],
                (int64_t)(uint32_t)e->data.data32[1],
                (int64_t)(uint32_t)e->data.data32[2],
                (int64_t)(uint32_t)e->data.data32[3],
                (int64_t)(uint32_t)e->data.data32[4]);
            return r != 0;
        }
        case TRAY_KIND_PROPERTY: {
            xcb_property_notify_event_t *e = (xcb_property_notify_event_t *)raw;
            if (!tray_is_icon(e->window)) return 0;
            int32_t r = wm_tray_c_event(
                &g_tray_state, kind, (uint32_t)e->window, (uint64_t)e->atom,
                0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            return r != 0;
        }
        case TRAY_KIND_CONFIGURE_REQUEST: {
            xcb_configure_request_event_t *e = (xcb_configure_request_event_t *)raw;
            if (!tray_is_icon(e->window)) return 0;
            int32_t r = wm_tray_c_event(
                &g_tray_state, kind, (uint32_t)e->window, 0u,
                (int32_t)e->x, (int32_t)e->y, (int32_t)e->width,
                (int32_t)e->height, 0, 0, 0, 0, 0, 0, 0);
            return r != 0;
        }
        case TRAY_KIND_RESIZE_REQUEST: {
            xcb_resize_request_event_t *e = (xcb_resize_request_event_t *)raw;
            if (!tray_is_icon(e->window)) return 0;
            int32_t r = wm_tray_c_event(
                &g_tray_state, kind, (uint32_t)e->window, 0u,
                0, 0, (int32_t)e->width, (int32_t)e->height,
                0, 0, 0, 0, 0, 0, 0);
            return r != 0;
        }
        case TRAY_KIND_DESTROY: {
            xcb_destroy_notify_event_t *e = (xcb_destroy_notify_event_t *)raw;
            if (!tray_is_icon(e->window)) return 0;
            int32_t r = wm_tray_c_event(
                &g_tray_state, kind, (uint32_t)e->window, 0u,
                0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            return r != 0;
        }
        case TRAY_KIND_UNMAP: {
            xcb_unmap_notify_event_t *e = (xcb_unmap_notify_event_t *)raw;
            if (!tray_is_icon(e->window)) return 0;
            int32_t r = wm_tray_c_event(
                &g_tray_state, kind, (uint32_t)e->window, 0u,
                0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            return r != 0;
        }
        case TRAY_KIND_MAP_REQUEST: {
            xcb_map_request_event_t *e = (xcb_map_request_event_t *)raw;
            if (!tray_is_icon(e->window)) return 0;
            int32_t r = wm_tray_c_event(
                &g_tray_state, kind, (uint32_t)e->window, 0u,
                0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            return r != 0;
        }
        case TRAY_KIND_BUTTON_PRESS:
        case TRAY_KIND_BUTTON_RELEASE: {
            xcb_button_press_event_t *e = (xcb_button_press_event_t *)raw;
            if (g_tray_state.tray_win == 0u) return 0;
            if ((uint64_t)e->event != g_tray_state.tray_win) return 0;
            int32_t r = wm_tray_c_event(
                &g_tray_state, kind, (uint32_t)e->event, 0u,
                (int32_t)e->event_x, (int32_t)e->event_y, 0, 0,
                (int32_t)e->detail, (int32_t)e->state,
                (int64_t)(uint32_t)e->child, 0, 0, 0, 0);
            if (r != 0) {
                tray_forward_button(c, raw, (uint32_t)r);
                return 1;
            }
            return 0;
        }
        default:
            return 0;
    }
}

/* Configure systray visibility/spacing from the WM config. Called before the
 * root subscription starts the host so systray.show=false never creates the
 * manager, and again when a runtime config change touches these keys. */
int32_t wm_tray_configure(int32_t show, int32_t spacing) {
    int32_t enabled = wm_x11_tray_bridge_configure(&g_tray_bridge, show, spacing);
    if (!host_ready()) { return enabled; }
    if (g_tray_conn != g_host.conn) tray_reset_state(g_host.conn);
    if (!enabled) {
        if (g_tray_state.tray_win != 0u) {
            xcb_unmap_window(g_host.conn, (xcb_window_t)g_tray_state.tray_win);
            (void)xcb_flush(g_host.conn);
            g_tray_state.bar_visible = 0u;
        }
        return 0;
    }
    if (g_tray_state.tray_win == 0u) {
        tray_ensure_started();
    } else {
        g_tray_state.padding = g_tray_bridge.spacing;
        if (g_tray_bridge.active_bar != 0u) tray_sync_active_bar(g_tray_bridge.active_bar);
    }
    return 1;
}

/* Select the bar window whose monitor hosts the tray (selected or pinned
 * monitor). The window may not be created yet; remember it until tracked. */
int32_t wm_tray_set_bar(uint32_t win) {
    if (!host_ready()) return 0;
    if (g_tray_conn != g_host.conn) tray_reset_state(g_host.conn);
    if (wm_x11_tray_bridge_set_target(&g_tray_bridge, win) == 0) return 0;
    if (g_tray_state.tray_win != 0u) tray_sync_active_bar(win);
    return 1;
}

/* Width the bar must reserve for embedded XEmbed icons (0 when hidden or
 * empty). The layout math stays in backend/systray.blood via wm_tray_c_width. */
int32_t wm_tray_width(void) {
    if (!host_ready() || g_tray_bridge.enabled == 0) return 0;
    if (g_tray_conn != g_host.conn || g_tray_state.tray_win == 0u) return 0;
    return wm_tray_c_width(&g_tray_state);
}

/* Interposed libxcb entry points. Each resolves the real implementation from
 * the next object (libxcb) once and delegates, with the tray hooks around it. */
xcb_connection_t *xcb_connect(const char *displayname, int *screenp) {
    static xcb_connection_t *(*real)(const char *, int *);
    tray_load_real((void **)&real, "xcb_connect");
    if (real == NULL) return NULL;
    xcb_connection_t *c = real(displayname, screenp);
    tray_reset_state(c);
    return c;
}

xcb_void_cookie_t xcb_change_window_attributes_checked(
    xcb_connection_t *c, xcb_window_t window, uint32_t value_mask,
    const void *value_list) {
    static xcb_void_cookie_t (*real)(xcb_connection_t *, xcb_window_t, uint32_t,
                                     const void *);
    tray_load_real((void **)&real, "xcb_change_window_attributes_checked");
    if (real == NULL) {
        xcb_void_cookie_t ck = {0};
        return ck;
    }
    if (host_ready() && c == g_host.conn && window == g_host.root &&
        value_mask == XCB_CW_EVENT_MASK && value_list != NULL &&
        !g_tray_ensuring) {
        uint32_t mask = *(const uint32_t *)value_list;
        if (mask & XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT) tray_ensure_started();
    }
    return real(c, window, value_mask, value_list);
}

xcb_void_cookie_t xcb_create_window_checked(
    xcb_connection_t *c, uint8_t depth, xcb_window_t wid, xcb_window_t parent,
    int16_t x, int16_t y, uint16_t width, uint16_t height,
    uint16_t border_width, uint16_t _class, xcb_visualid_t visual,
    uint32_t value_mask, const void *value_list) {
    static xcb_void_cookie_t (*real)(xcb_connection_t *, uint8_t, xcb_window_t,
                                     xcb_window_t, int16_t, int16_t, uint16_t,
                                     uint16_t, uint16_t, uint16_t,
                                     xcb_visualid_t, uint32_t, const void *);
    tray_load_real((void **)&real, "xcb_create_window_checked");
    if (real == NULL) {
        xcb_void_cookie_t ck = {0};
        return ck;
    }
    xcb_void_cookie_t ck = real(c, depth, wid, parent, x, y, width, height,
                                border_width, _class, visual, value_mask,
                                value_list);
    if (host_ready() && c == g_host.conn && value_list != NULL &&
        value_mask == (XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT |
                       XCB_CW_EVENT_MASK)) {
        /* Safe to read the three-value list only under the matching mask;
         * the policy predicate itself lives in Blood. */
        const uint32_t *v = (const uint32_t *)value_list;
        uint32_t event_mask = v[2];
        if (wm_x11_tray_bar_create_matches(
                parent == g_host.root ? 1 : 0, value_mask, event_mask,
                (int32_t)width, (int32_t)height) != 0) {
            tray_track_bar((uint32_t)wid, (int32_t)x, (int32_t)y,
                           (int32_t)width, (int32_t)height);
        }
    }
    return ck;
}

xcb_void_cookie_t xcb_configure_window_checked(
    xcb_connection_t *c, xcb_window_t window, uint16_t value_mask,
    const void *value_list) {
    static xcb_void_cookie_t (*real)(xcb_connection_t *, xcb_window_t, uint16_t,
                                     const void *);
    tray_load_real((void **)&real, "xcb_configure_window_checked");
    if (real == NULL) {
        xcb_void_cookie_t ck = {0};
        return ck;
    }
    xcb_void_cookie_t ck = real(c, window, value_mask, value_list);
    if (host_ready() && c == g_host.conn && value_list != NULL) {
        int32_t idx = wm_x11_tray_bridge_find_bar(&g_tray_bridge, (uint32_t)window);
        if (idx >= 0 && idx < 16) {
            const X11TrayBarC *b = &g_tray_bridge.bars[idx];
            int32_t x = b->x, y = b->y, w = b->w, h = b->h;
            const uint32_t *v = (const uint32_t *)value_list;
            for (int bit = 0; bit < 7; bit++) {
                if ((value_mask & (1u << bit)) == 0u) continue;
                uint32_t val = *v++;
                if (bit == 0) x = (int32_t)val;
                else if (bit == 1) y = (int32_t)val;
                else if (bit == 2) w = (int32_t)val;
                else if (bit == 3) h = (int32_t)val;
            }
            if (wm_x11_tray_bridge_configure_bar(
                    &g_tray_bridge, (uint32_t)window, x, y, w, h) != 0) {
                tray_sync_active_bar((uint32_t)window);
            }
        }
    }
    return ck;
}

xcb_void_cookie_t xcb_map_window_checked(xcb_connection_t *c,
                                         xcb_window_t window) {
    static xcb_void_cookie_t (*real)(xcb_connection_t *, xcb_window_t);
    tray_load_real((void **)&real, "xcb_map_window_checked");
    if (real == NULL) {
        xcb_void_cookie_t ck = {0};
        return ck;
    }
    if (host_ready() && c == g_host.conn &&
        wm_x11_tray_bridge_find_bar(&g_tray_bridge, (uint32_t)window) >= 0) {
        tray_ensure_started();
    }
    xcb_void_cookie_t ck = real(c, window);
    if (host_ready() && c == g_host.conn) {
        if (wm_x11_tray_bridge_set_mapped(&g_tray_bridge, (uint32_t)window, 1) != 0) {
            tray_sync_active_bar((uint32_t)window);
        }
    }
    return ck;
}

xcb_void_cookie_t xcb_unmap_window_checked(xcb_connection_t *c,
                                           xcb_window_t window) {
    static xcb_void_cookie_t (*real)(xcb_connection_t *, xcb_window_t);
    tray_load_real((void **)&real, "xcb_unmap_window_checked");
    if (real == NULL) {
        xcb_void_cookie_t ck = {0};
        return ck;
    }
    xcb_void_cookie_t ck = real(c, window);
    if (host_ready() && c == g_host.conn) {
        if (wm_x11_tray_bridge_set_mapped(&g_tray_bridge, (uint32_t)window, 0) != 0) {
            tray_sync_active_bar((uint32_t)window);
        }
    }
    return ck;
}

xcb_generic_event_t *xcb_poll_for_event(xcb_connection_t *c) {
    static xcb_generic_event_t *(*real)(xcb_connection_t *);
    tray_load_real((void **)&real, "xcb_poll_for_event");
    if (real == NULL) return NULL;
    for (;;) {
        xcb_generic_event_t *raw = real(c);
        if (raw == NULL) return NULL;
        if (tray_inspect_event(c, raw) != 0) {
            free(raw);
            continue;
        }
        return raw;
    }
}
