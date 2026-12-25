/*
 * wayland_xwayland.c - XWayland display reservation, XWM over xcb, xwayland-shell, X11 clipboard bridge.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"
/* Defined with the XWayland section: drop X11 back-references to a surface,
 * and apply a committed xwayland_shell serial. */
void xwl_surface_gone(WmwlHost *h, WmwlSurface *s);
void xwl_surface_serial_committed(WmwlHost *h, WmwlSurface *s);


/* ------------------------------------------------------------------------- */
/* Display setup / teardown                                                   */
/* ------------------------------------------------------------------------- */

/* Defined with the XWayland section below. */
void xwayland_shell_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);


/* ------------------------------------------------------------------------- */
/* XWayland                                                                  */
/* ------------------------------------------------------------------------- */

static const char *const xwl_atom_names[XWL_A_COUNT] = {
    "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_STATE", "WM_CHANGE_STATE",
    "WM_TAKE_FOCUS", "WM_NAME", "_NET_WM_NAME", "UTF8_STRING",
    "WM_CLASS", "WM_TRANSIENT_FOR", "WM_NORMAL_HINTS", "WM_HINTS",
    "_NET_WM_WINDOW_TYPE", "_NET_WM_STATE", "_NET_WM_STATE_FULLSCREEN",
    "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ",
    "_NET_WM_STATE_HIDDEN", "_NET_ACTIVE_WINDOW", "_NET_CLOSE_WINDOW",
    "_WL_SURFACE_ID", "_NET_WM_PID", "_NET_WM_DESKTOP",
    "CLIPBOARD", "TARGETS", "TIMESTAMP", "TEXT", "INCR",
    "_INSTANTWM_SELECTION", "WM_S0", "WL_SURFACE_SERIAL",
    "_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK", "_NET_NUMBER_OF_DESKTOPS",
    "_NET_CURRENT_DESKTOP", "_NET_DESKTOP_NAMES", "_NET_DESKTOP_VIEWPORT",
    "_NET_DESKTOP_GEOMETRY", "_NET_WORKAREA", "_NET_CLIENT_LIST",
    "_NET_CLIENT_INFO", "_NET_WM_STATE_MODAL", "_NET_SYSTEM_TRAY_S0",
    "_NET_SYSTEM_TRAY_OPCODE", "_NET_SYSTEM_TRAY_ORIENTATION",
    "_NET_WM_WINDOW_TYPE_DIALOG", "_NET_STARTUP_ID",
    "_NET_WM_MOVERESIZE",
};

/* Forward declarations within this section (mutually recursive lifecycle). */
static void xwl_start(WmwlHost *h);
static void xwl_stop(WmwlHost *h, int failed);
static int xwl_setup_conn(WmwlHost *h);
static int xwl_listen_cb(int fd, uint32_t mask, void *data);
int32_t xwl_map_win(WmwlHost *h, XwlWindow *w);
int32_t xwl_focus_win(WmwlHost *h, XwlWindow *w);
static void xwl_net_wm_state_update(WmwlHost *h, XwlWindow *w, xcb_atom_t atom, int on);

/* --- Blood policy hooks (backend/xwayland.blood) -------------------------
 * The XWM reports raw decisions (an override-focus request, a _NET_WM_STATE
 * atom pair, a WM_STATE event, window props state flags and -displayfd
 * bytes) and Blood owns the policy. Slots start NULL; every call site keeps
 * a correct C fallback for that window, and native tests cross-check both. */
typedef int32_t (*XwlOverrideFocusFn)(const uint8_t *app_id, size_t len);
typedef uint64_t (*XwlNetWmStateFn)(uint32_t action, uint32_t first, uint32_t second,
    uint32_t modal_atom, uint32_t max_vert_atom, uint32_t max_horz_atom,
    uint32_t fullscreen_atom);
typedef uint64_t (*XwlWmStateStepFn)(uint32_t current, uint32_t ev);
typedef uint32_t (*XwlPropsFlagsFn)(uint32_t mapped, uint32_t configured,
    uint32_t fullscreen, uint32_t maximized_v, uint32_t maximized_h,
    uint32_t transient, uint32_t activated);

static XwlOverrideFocusFn g_wmwl_xwl_override_focus = NULL;
static XwlNetWmStateFn g_wmwl_xwl_net_wm_state = NULL;
static XwlWmStateStepFn g_wmwl_xwl_wm_state_step = NULL;
static XwlPropsFlagsFn g_wmwl_xwl_props_flags = NULL;

void wmwl_set_xwayland_hooks(XwlOverrideFocusFn override_focus,
                             XwlNetWmStateFn net_wm_state,
                             XwlWmStateStepFn wm_state_step,
                             XwlPropsFlagsFn props_flags) {
    g_wmwl_xwl_override_focus = override_focus;
    g_wmwl_xwl_net_wm_state = net_wm_state;
    g_wmwl_xwl_wm_state_step = wm_state_step;
    g_wmwl_xwl_props_flags = props_flags;
}

/* Blood @c_fn entries (backend/xwayland.blood). Installed as defaults on open
 * so production runs the Blood policy; the NULL fallbacks remain for
 * hosts/tests that never install. */
extern int32_t wmwl_xwl_override_focus(const uint8_t *app_id, size_t len);
extern uint64_t wmwl_xwl_net_wm_state(uint32_t action, uint32_t first, uint32_t second,
    uint32_t modal_atom, uint32_t max_vert_atom, uint32_t max_horz_atom,
    uint32_t fullscreen_atom);
extern uint64_t wmwl_xwl_wm_state_step(uint32_t current, uint32_t ev);
extern uint32_t wmwl_xwl_props_flags(uint32_t mapped, uint32_t configured,
    uint32_t fullscreen, uint32_t maximized_v, uint32_t maximized_h,
    uint32_t transient, uint32_t activated);
extern int32_t wmwl_xwl_parse_display(const uint8_t *raw, size_t len);

static void xwl_install_default_hooks(void) {
    if (g_wmwl_xwl_override_focus == NULL) g_wmwl_xwl_override_focus = wmwl_xwl_override_focus;
    if (g_wmwl_xwl_net_wm_state == NULL) g_wmwl_xwl_net_wm_state = wmwl_xwl_net_wm_state;
    if (g_wmwl_xwl_wm_state_step == NULL) g_wmwl_xwl_wm_state_step = wmwl_xwl_wm_state_step;
    if (g_wmwl_xwl_props_flags == NULL) g_wmwl_xwl_props_flags = wmwl_xwl_props_flags;
}

static uint8_t xwl_ascii_lower(uint8_t c) {
    return c >= 65u && c <= 90u ? (uint8_t)(c + 32u) : c;
}

/* Launcher focus request: C emits the class bytes; Blood decides. */
static int xwl_override_focus_ref(const uint8_t *app_id, size_t len) {
    static const char *const launchers[] = {
        "dmenu", "instantmenu", "rofi", "bemenu", "xmessage",
    };
    if (app_id == NULL) return 0;
    for (size_t k = 0u; k < sizeof launchers / sizeof launchers[0]; k++) {
        size_t need = strlen(launchers[k]);
        if (len < need) continue;
        size_t i = 0u;
        while (i < need && xwl_ascii_lower(app_id[i]) == xwl_ascii_lower((uint8_t)launchers[k][i])) i++;
        if (i == need) return 1;
    }
    return 0;
}

static int32_t xwl_override_focus_apply(int use_hook, const uint8_t *app_id, size_t len) {
    if (use_hook && g_wmwl_xwl_override_focus != NULL) {
        return g_wmwl_xwl_override_focus(app_id, len) != 0 ? 1 : 0;
    }
    return xwl_override_focus_ref(app_id, len) ? 1 : 0;
}

/* _NET_WM_STATE decode: validate/normalize action + map raw atoms to runtime
 * slots (low byte first slot, next byte second slot, bit 16 valid, bits 24..
 * canonical action). */
static uint32_t xwl_net_wm_state_slot_ref(uint32_t atom, uint32_t modal,
                                           uint32_t max_v, uint32_t max_h,
                                           uint32_t fullscreen) {
    if (atom == 0u) return 0u;
    if (atom == modal) return 1u;
    if (atom == max_v) return 2u;
    if (atom == max_h) return 3u;
    if (atom == fullscreen) return 4u;
    return 0u;
}

static uint64_t xwl_net_wm_state_decode_ref(uint32_t action, uint32_t first, uint32_t second,
                                            uint32_t modal, uint32_t max_v,
                                            uint32_t max_h, uint32_t fullscreen) {
    if (action > 2u) return 0u;
    uint32_t f = xwl_net_wm_state_slot_ref(first, modal, max_v, max_h, fullscreen);
    uint32_t s = xwl_net_wm_state_slot_ref(second, modal, max_v, max_h, fullscreen);
    return ((uint64_t)1u << 16u) | ((uint64_t)action << 24u)
        | ((uint64_t)s << 8u) | (uint64_t)f;
}

static uint64_t xwl_net_wm_state_decode_atoms(int use_hook, uint32_t action,
                                              uint32_t first, uint32_t second,
                                              uint32_t modal, uint32_t max_v,
                                              uint32_t max_h, uint32_t fullscreen) {
    if (use_hook && g_wmwl_xwl_net_wm_state != NULL) {
        return g_wmwl_xwl_net_wm_state(action, first, second, modal, max_v, max_h, fullscreen);
    }
    return xwl_net_wm_state_decode_ref(action, first, second, modal, max_v, max_h, fullscreen);
}

static xcb_atom_t g_xwl_modal_atom = XCB_ATOM_NONE;

static uint64_t xwl_net_wm_state_decode(WmwlHost *h, uint32_t action,
                                         xcb_atom_t first, xcb_atom_t second) {
    Xwl *x = &h->xwl;
    return xwl_net_wm_state_decode_atoms(1, action, (uint32_t)first, (uint32_t)second,
        (uint32_t)g_xwl_modal_atom,
        x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_VERT],
        x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_HORZ],
        x->atoms[XWL_A_NET_WM_STATE_FULLSCREEN]);
}

/* WM_STATE transition: event -> (state, notify, unmanage) packed. */
#define XWL_WM_STATE_EV_MAP 1u
#define XWL_WM_STATE_EV_HIDE 2u
#define XWL_WM_STATE_EV_ICONIFY 3u
#define XWL_WM_STATE_EV_UNMAP 4u
#define XWL_WM_STATE_EV_DESTROY 5u

static uint64_t xwl_wm_state_step_ref(uint32_t current, uint32_t ev) {
    uint32_t state = current;
    uint32_t notify = 0u;
    uint32_t unmanage = 0u;
    switch (ev) {
    case XWL_WM_STATE_EV_MAP:
        state = XWL_WM_STATE_NORMAL;
        notify = current != state;
        break;
    case XWL_WM_STATE_EV_HIDE:
    case XWL_WM_STATE_EV_ICONIFY:
        state = XWL_WM_STATE_ICONIC;
        notify = current != state;
        break;
    case XWL_WM_STATE_EV_UNMAP:
        state = XWL_WM_STATE_WITHDRAWN;
        notify = current != state;
        unmanage = 1u;
        break;
    case XWL_WM_STATE_EV_DESTROY:
        state = XWL_WM_STATE_WITHDRAWN;
        notify = 0u;
        unmanage = 1u;
        break;
    default:
        break;
    }
    return (uint64_t)state | ((uint64_t)notify << 32u) | ((uint64_t)unmanage << 33u);
}

static uint64_t xwl_wm_state_step_apply(int use_hook, uint32_t current, uint32_t ev) {
    if (use_hook && g_wmwl_xwl_wm_state_step != NULL) {
        return g_wmwl_xwl_wm_state_step(current, ev);
    }
    return xwl_wm_state_step_ref(current, ev);
}

/* Window props flags: Blood owns WM_PROP_* assembly from raw window state. */
static uint32_t xwl_props_flags_ref(uint32_t mapped, uint32_t configured,
                                    uint32_t fullscreen, uint32_t max_v,
                                    uint32_t max_h, uint32_t transient,
                                    uint32_t activated) {
    uint32_t flags = 0u;
    if (mapped != 0u) flags |= WM_PROP_MAPPED;
    if (configured != 0u) flags |= WM_PROP_CONFIGURED;
    if (fullscreen != 0u) flags |= WM_PROP_FULLSCREEN;
    if (max_v != 0u && max_h != 0u) flags |= WM_PROP_MAXIMIZED;
    if (transient != 0u) flags |= WM_PROP_TRANSIENT;
    if (activated != 0u) flags |= WM_PROP_ACTIVATED;
    return flags;
}

static uint32_t xwl_props_flags_apply(int use_hook, uint32_t mapped, uint32_t configured,
                                      uint32_t fullscreen, uint32_t max_v,
                                      uint32_t max_h, uint32_t transient,
                                      uint32_t activated) {
    if (use_hook && g_wmwl_xwl_props_flags != NULL) {
        return g_wmwl_xwl_props_flags(mapped, configured, fullscreen, max_v,
                                      max_h, transient, activated);
    }
    return xwl_props_flags_ref(mapped, configured, fullscreen, max_v, max_h,
                               transient, activated);
}

XwlWindow *xwl_win_by_id(WmwlHost *h, uint32_t id) {
    if (id == 0) return NULL;
    for (int i = 0; i < h->xwl.win_count; i++) {
        if (h->xwl.wins[i].id == id) return &h->xwl.wins[i];
    }
    return NULL;
}

static XwlWindow *xwl_win_by_xid(WmwlHost *h, xcb_window_t xid) {
    if (xid == 0) return NULL;
    for (int i = 0; i < h->xwl.win_count; i++) {
        if (h->xwl.wins[i].xid == xid) return &h->xwl.wins[i];
    }
    return NULL;
}

static XwlWindow *xwl_win_alloc(WmwlHost *h, xcb_window_t xid) {
    if (h->xwl.win_count >= XWL_MAX_WINDOWS) return NULL;
    XwlWindow *w = &h->xwl.wins[h->xwl.win_count++];
    memset(w, 0, sizeof *w);
    w->xid = xid;
    w->id = h->next_win++;
    w->wm_state = XWL_WM_STATE_WITHDRAWN;
    return w;
}

static void xwl_win_remove(WmwlHost *h, XwlWindow *w) {
    if (w->surface != NULL && w->surface->id == w->id) w->surface->id = 0;
    int idx = (int)(w - h->xwl.wins);
    if (idx < 0 || idx >= h->xwl.win_count) return;
    h->xwl.wins[idx] = h->xwl.wins[h->xwl.win_count - 1];
    h->xwl.win_count--;
}

/* The Xwayland wl_surface for an X11 window: Xwayland publishes the
 * wl_surface resource id in _WL_SURFACE_ID (the legacy association used when
 * xwayland-shell-v1 is not advertised, which this compositor does not). */
static WmwlSurface *xwl_surface_for_xid(WmwlHost *h, xcb_window_t xid) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return NULL;
    xcb_get_property_cookie_t c = xcb_get_property(x->conn, 0, xid,
                                                  x->atoms[XWL_A_WL_SURFACE_ID],
                                                  XCB_ATOM_CARDINAL, 0, 1);
    xcb_get_property_reply_t *r = xcb_get_property_reply(x->conn, c, NULL);
    if (r == NULL) return NULL;
    WmwlSurface *found = NULL;
    if (r->format == 32 && xcb_get_property_value_length(r) >= 4) {
        uint32_t sid = *(uint32_t *)xcb_get_property_value(r);
        if (sid != 0) {
            WmwlSurface *s;
            wl_list_for_each(s, &h->surfaces, link) {
                if (s->resource != NULL && wl_resource_get_id(s->resource) == sid) { found = s; break; }
            }
        }
    }
    free(r);
    return found;
}

/* Forget X11 back-references to a surface that is going away. */
void xwl_surface_gone(WmwlHost *h, WmwlSurface *s) {
    if (s != NULL && h->xwl_kbd_id == s->id) {
        /* An override-redirect menu surface died with the keyboard focus on
         * it: hand the seat back before the id disappears. */
        h->xwl_kbd_id = 0;
        keyboard_focus_update(h);
    }
    for (int i = 0; i < h->xwl.win_count; i++) {
        if (h->xwl.wins[i].surface == s) h->xwl.wins[i].surface = NULL;
    }
}

/* Defined below with the association helpers. */
static void xwl_surface_show(WmwlHost *h, XwlWindow *w);
static void xwl_surface_place(WmwlHost *h, XwlWindow *w);
static void xwl_overlay_focus(WmwlHost *h, XwlWindow *w);

/* ------------------------------------------------------------------------- */
/* xwayland_shell_v1: the modern X11 window <-> wl_surface association       */
/* ------------------------------------------------------------------------- */
/*
 * Xwayland creates one wl_surface per X11 window, gives it the
 * xwayland_surface_v1 role and calls set_serial(lo, hi). The same 64-bit
 * serial is delivered as a WL_SURFACE_SERIAL client message on the X11
 * window, so matching either side against the other associates them without
 * the id-recycling race of the legacy _WL_SURFACE_ID message (which is also
 * handled below for older Xwayland).
 */

static void xwayland_surface_set_serial(struct wl_client *client, struct wl_resource *res,
                          uint32_t serial_lo, uint32_t serial_hi) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->xwl_serial_pending = ((uint64_t)serial_hi << 32) | (uint64_t)serial_lo;
    s->xwl_serial_pending_valid = s->xwl_serial_pending != 0;
    NESTED_DEBUG("xws set_serial %llx on surface id=%u\n", (unsigned long long)s->xwl_serial_pending, (unsigned)s->id);
}

static void xwayland_surface_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct xwayland_surface_v1_interface xwayland_surface_impl = {
    .destroy = xwayland_surface_destroy_req,
    .set_serial = xwayland_surface_set_serial,
};

static void xwayland_surface_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL && s->xwl_surface_res == res) s->xwl_surface_res = NULL;
}

static void xwayland_shell_get_surface(struct wl_client *client, struct wl_resource *res,
                                      uint32_t id, struct wl_resource *surface_res) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(surface_res);
    struct wl_resource *r = wl_resource_create(client, &xwayland_surface_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    if (s != NULL) s->xwl_surface_res = r;
    wl_resource_set_implementation(r, &xwayland_surface_impl, s, xwayland_surface_resource_destroy);
}

static void xwayland_shell_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct xwayland_shell_v1_interface xwayland_shell_impl = {
    .destroy = xwayland_shell_destroy_req,
    .get_xwayland_surface = xwayland_shell_get_surface,
};

void xwayland_shell_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    NESTED_DEBUG("xwayland_shell bind v=%u id=%u\n", (unsigned)version, (unsigned)id);
    struct wl_resource *res = wl_resource_create(client, &xwayland_shell_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &xwayland_shell_impl, NULL, NULL);
}

/* Find the surface that committed `serial` (0 when none). */
static WmwlSurface *xwl_surface_for_serial(WmwlHost *h, uint64_t serial) {
    if (serial == 0) return NULL;
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->xwl_serial_valid && s->xwl_serial == serial) return s;
    }
    return NULL;
}

/* Called when a serial is committed on the Wayland side. */
void xwl_surface_serial_committed(WmwlHost *h, WmwlSurface *s) {
    if (!s->xwl_serial_valid) return;
    for (int i = 0; i < h->xwl.win_count; i++) {
        XwlWindow *w = &h->xwl.wins[i];
        if (w->surface == NULL && w->serial_valid && w->serial == s->xwl_serial) {
            w->surface = s;
            if (s->id == 0) s->id = w->id;
            if (!w->presentation_hidden && (!w->managed || w->mapped)) xwl_surface_show(h, w);
            else xwl_surface_place(h, w);
            if (w->override_redirect && w->map_requested) xwl_overlay_focus(h, w);
            return;
        }
    }
}

/* Called when WL_SURFACE_SERIAL arrives on the X11 side. */
static void xwl_window_serial_set(WmwlHost *h, XwlWindow *w, uint64_t serial) {
    if (serial == 0) return;
    w->serial = serial;
    w->serial_valid = 1;
    if (w->surface != NULL) return;
    WmwlSurface *s = xwl_surface_for_serial(h, serial);
    if (s == NULL) return;
    w->surface = s;
    if (s->id == 0) s->id = w->id;
    if (!w->presentation_hidden && (!w->managed || w->mapped)) xwl_surface_show(h, w);
    else xwl_surface_place(h, w);
    if (w->override_redirect && w->map_requested) xwl_overlay_focus(h, w);
}

static void xwl_set_wm_state(WmwlHost *h, XwlWindow *w, uint32_t ev) {
    Xwl *x = &h->xwl;
    uint64_t step = xwl_wm_state_step_apply(1, w->wm_state, ev);
    uint32_t state = (uint32_t)(step & 0xFFFFFFFFu);
    int notify = (int)((step >> 32u) & 1u);
    if (x->conn == NULL || w->wm_state == state) return;
    w->wm_state = state;
    if (!notify) return;
    uint32_t data[2] = { state, 0 };
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, w->xid, x->atoms[XWL_A_WM_STATE],
                        x->atoms[XWL_A_WM_STATE], 32, 2, data);
    xwl_net_wm_state_update(h, w, x->atoms[XWL_A_NET_WM_STATE_HIDDEN],
                            state == XWL_WM_STATE_ICONIC ? 1 : 0);
    xcb_flush(x->conn);
}

/* --- X property helpers --- */

static int xwl_get_cardinal(WmwlHost *h, xcb_window_t xid, xcb_atom_t prop, uint32_t *out) {
    xcb_get_property_cookie_t c = xcb_get_property(h->xwl.conn, 0, xid, prop,
                                                  XCB_GET_PROPERTY_TYPE_ANY, 0, 1);
    xcb_get_property_reply_t *r = xcb_get_property_reply(h->xwl.conn, c, NULL);
    if (r == NULL) return 0;
    int ok = 0;
    if (r->format == 32 && xcb_get_property_value_length(r) >= 4) {
        *out = *(uint32_t *)xcb_get_property_value(r);
        ok = 1;
    }
    free(r);
    return ok;
}

static int xwl_get_window_prop(WmwlHost *h, xcb_window_t xid, xcb_atom_t prop, xcb_window_t *out) {
    xcb_get_property_cookie_t c = xcb_get_property(h->xwl.conn, 0, xid, prop,
                                                  XCB_ATOM_WINDOW, 0, 1);
    xcb_get_property_reply_t *r = xcb_get_property_reply(h->xwl.conn, c, NULL);
    if (r == NULL) return 0;
    int ok = 0;
    if (r->format == 32 && xcb_get_property_value_length(r) >= 4) {
        *out = *(xcb_window_t *)xcb_get_property_value(r);
        ok = 1;
    }
    free(r);
    return ok;
}

/* Text property into `out` (NUL terminated). WM_NAME may be STRING/latin-1;
 * bytes are copied as-is. */
static int xwl_get_text_prop(WmwlHost *h, xcb_window_t xid, xcb_atom_t prop, char *out, size_t cap) {
    if (cap == 0) return 0;
    out[0] = 0;
    xcb_get_property_cookie_t c = xcb_get_property(h->xwl.conn, 0, xid, prop,
                                                  XCB_GET_PROPERTY_TYPE_ANY, 0, 256);
    xcb_get_property_reply_t *r = xcb_get_property_reply(h->xwl.conn, c, NULL);
    if (r == NULL) return 0;
    int len = xcb_get_property_value_length(r);
    int ok = 0;
    if (len > 0) {
        size_t n = (size_t)len < cap - 1 ? (size_t)len : cap - 1;
        memcpy(out, xcb_get_property_value(r), n);
        out[n] = 0;
        ok = 1;
    }
    free(r);
    return ok;
}

static void xwl_refresh_props(WmwlHost *h, XwlWindow *w) {
    Xwl *x = &h->xwl;
    w->title[0] = 0;
    if (!xwl_get_text_prop(h, w->xid, x->atoms[XWL_A_NET_WM_NAME], w->title, sizeof w->title))
        xwl_get_text_prop(h, w->xid, x->atoms[XWL_A_WM_NAME], w->title, sizeof w->title);

    w->app_id[0] = 0;
    char klass[256];
    if (xwl_get_text_prop(h, w->xid, x->atoms[XWL_A_WM_CLASS], klass, sizeof klass)) {
        /* WM_CLASS is instance\0class\0: prefer the class (second field). */
        size_t first = strlen(klass);
        const char *second = klass + first + 1;
        const char *pick = (first + 1 < sizeof klass && second[0] != 0) ? second : klass;
        snprintf(w->app_id, sizeof w->app_id, "%s", pick);
    }

    w->parent_xid = 0;
    xwl_get_window_prop(h, w->xid, x->atoms[XWL_A_WM_TRANSIENT_FOR], &w->parent_xid);
    w->pid = 0;
    xwl_get_cardinal(h, w->xid, x->atoms[XWL_A_NET_WM_PID], &w->pid);
    w->startup_id[0] = 0;
    xwl_get_text_prop(h, w->xid, x->atoms[XWL_A_NET_STARTUP_ID],
                      w->startup_id, sizeof w->startup_id);

    w->min_w = w->min_h = w->max_w = w->max_h = 0;
    xcb_get_property_cookie_t hc = xcb_get_property(x->conn, 0, w->xid,
                                                   x->atoms[XWL_A_WM_NORMAL_HINTS],
                                                   XCB_ATOM_WM_SIZE_HINTS, 0, 18);
    xcb_get_property_reply_t *hr = xcb_get_property_reply(x->conn, hc, NULL);
    if (hr != NULL) {
        if (hr->format == 32 && xcb_get_property_value_length(hr) >= 9 * 4) {
            const uint32_t *v = xcb_get_property_value(hr);
            uint32_t flags = v[0];
            if (flags & 0x10u) { w->min_w = (int32_t)v[5]; w->min_h = (int32_t)v[6]; }
            if (flags & 0x20u) { w->max_w = (int32_t)v[7]; w->max_h = (int32_t)v[8]; }
        }
        free(hr);
    }

    /* _NET_WM_STATE: remember fullscreen/maximized for the props snapshot. */
    w->state_fullscreen = w->state_max_v = w->state_max_h = 0;
    xcb_get_property_cookie_t sc = xcb_get_property(x->conn, 0, w->xid,
                                                   x->atoms[XWL_A_NET_WM_STATE],
                                                   XCB_ATOM_ATOM, 0, 16);
    xcb_get_property_reply_t *sr = xcb_get_property_reply(x->conn, sc, NULL);
    if (sr != NULL) {
        int n = xcb_get_property_value_length(sr) / 4;
        const xcb_atom_t *atoms = xcb_get_property_value(sr);
        for (int i = 0; i < n; i++) {
            if (atoms[i] == x->atoms[XWL_A_NET_WM_STATE_FULLSCREEN]) w->state_fullscreen = 1;
            else if (atoms[i] == x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_VERT]) w->state_max_v = 1;
            else if (atoms[i] == x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_HORZ]) w->state_max_h = 1;
        }
        free(sr);
    }
}

static void xwl_refresh_geometry(WmwlHost *h, XwlWindow *w) {
    if (h->xwl.conn == NULL) return;
    xcb_get_geometry_cookie_t c = xcb_get_geometry(h->xwl.conn, w->xid);
    xcb_get_geometry_reply_t *r = xcb_get_geometry_reply(h->xwl.conn, c, NULL);
    if (r != NULL) {
        w->x = r->x;
        w->y = r->y;
        w->w = r->width;
        w->h = r->height;
        free(r);
    }
}

static void xwl_select_window_events(WmwlHost *h, xcb_window_t xid) {
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_FOCUS_CHANGE
                  | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(h->xwl.conn, xid, XCB_CW_EVENT_MASK, &mask);
}

/* Position the X window's surface in the compositor scene. `w->x/w->y` are
 * the modelled outer origin; the content surface is inset by the WM-drawn
 * border ring so the ring occupies the outer rect like every other surface. */
static void xwl_surface_place(WmwlHost *h, XwlWindow *w) {
    WmwlSurface *s = w->surface;
    if (s == NULL) return;
    int32_t border = s->border_w > 0 ? s->border_w : 0;
    s->sx = w->x + border;
    s->sy = w->y + border;
    if (w->w > 0) s->sw = w->w;
    if (w->h > 0) s->sh = w->h;
    mark_dirty(h);
}

static void xwl_surface_show(WmwlHost *h, XwlWindow *w) {
    WmwlSurface *s = w->surface;
    NESTED_DEBUG("xwl surface show win=%u surface=%p buffer=%p\n", (unsigned)w->id, (void *)s, s != NULL ? (void *)s->buffer : NULL);
    if (s == NULL) return;
    xwl_surface_place(h, w);
    s->wm_presentation_hidden = 0;
    w->presentation_hidden = 0;
    s->wm_mapped = 1;
    if (!s->in_stack) {
        wl_list_insert(&h->stack, &s->link_stack);
        s->in_stack = 1;
    }
    mark_dirty(h);
}

/* --- override-redirect X11 menus --- */
/*
 * An X11 menu (dmenu/instantmenu/rofi) maps override-redirect and usually
 * grabs the keyboard in the X server. A grab is only honoured if wl_keyboard
 * events reach Xwayland at all, so the compositor has to seat-focus the menu
 * surface: the WM's selected window keeps its own state and is restored when
 * the overlay goes away.
 */

static int xwl_is_launcher(const XwlWindow *w) {
    return xwl_override_focus_apply(1, (const uint8_t *)w->app_id, strlen(w->app_id)) != 0;
}

static void xwl_overlay_focus(WmwlHost *h, XwlWindow *w) {
    if (w->surface == NULL || !xwl_is_launcher(w)) return;
    if (h->session_lock != NULL && h->session_lock->active) return;
    h->xwl_kbd_id = w->surface->id;
    xwl_set_input_focus(h, w->xid);
    keyboard_focus_update(h);
}

/* Drop the overlay seat focus and hand X focus back to the WM selection. */
static void xwl_overlay_unfocus(WmwlHost *h, XwlWindow *w) {
    WmwlSurface *s = w->surface;
    if (s == NULL || h->xwl_kbd_id != s->id) return;
    h->xwl_kbd_id = 0;
    keyboard_focus_update(h);
    xwl_set_input_focus(h, XCB_NONE);
    if (h->focused != NULL) {
        for (int i = 0; i < h->xwl.win_count; i++) {
            if (h->xwl.wins[i].surface == h->focused) {
                xwl_set_input_focus(h, h->xwl.wins[i].xid);
                break;
            }
        }
    }
}

static void xwl_surface_hide(WmwlHost *h, XwlWindow *w) {
    WmwlSurface *s = w->surface;
    if (s == NULL) return;
    xwl_overlay_unfocus(h, w);
    stack_remove(s);
    s->wm_presentation_hidden = 0;
    w->presentation_hidden = 0;
    s->wm_mapped = 0;
    focus_clear_if(h, s);
    mark_dirty(h);
}

static void xwl_associate(WmwlHost *h, XwlWindow *w) {
    if (w->surface != NULL) return;
    WmwlSurface *s = xwl_surface_for_xid(h, w->xid);
    if (s == NULL && w->serial_valid) s = xwl_surface_for_serial(h, w->serial);
    NESTED_DEBUG("xwl associate xid=%u surface=%p\n", (unsigned)w->xid, (void *)s);
    if (s == NULL) return;
    w->surface = s;
    /* Pointer/hit-test events name the surface by id: for X11 windows that is
     * the WM-visible window id (roleless surfaces have none of their own). */
    if (s->id == 0) s->id = w->id;
    if (!w->presentation_hidden && (!w->managed || w->mapped)) xwl_surface_show(h, w);
    else xwl_surface_place(h, w);
    if (w->override_redirect && w->map_requested) xwl_overlay_focus(h, w);
}

/* --- XWM focus/stacking helpers --- */

static void xwl_set_active_prop(WmwlHost *h, xcb_window_t xid) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return;
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_ACTIVE_WINDOW], XCB_ATOM_WINDOW, 32, 1, &xid);
}

/* ICCCM WM_TAKE_FOCUS: X11 clients advertising the protocol receive the
 * ClientMessage alongside the server-side SetInputFocus, mirroring the X11
 * backend's send_take_focus (Rust focus::send_event + set_focus). */
static void xwl_send_take_focus(WmwlHost *h, xcb_window_t xid) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL || xid == XCB_NONE) return;
    xcb_atom_t protocols = x->atoms[XWL_A_WM_PROTOCOLS];
    xcb_atom_t take = x->atoms[XWL_A_WM_TAKE_FOCUS];
    if (protocols == XCB_ATOM_NONE || take == XCB_ATOM_NONE) return;
    xcb_get_property_reply_t *reply = xcb_get_property_reply(
        x->conn,
        xcb_get_property(x->conn, 0, xid, protocols, XCB_ATOM_ATOM, 0, 32),
        NULL);
    if (reply == NULL) return;
    int advertised = 0;
    if (reply->format == 32) {
        int n = xcb_get_property_value_length(reply) / 4;
        const xcb_atom_t *list = xcb_get_property_value(reply);
        for (int i = 0; i < n; i++) {
            if (list[i] == take) { advertised = 1; break; }
        }
    }
    free(reply);
    if (!advertised) return;
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = xid;
    ev.type = protocols;
    ev.data.data32[0] = take;
    ev.data.data32[1] = XCB_CURRENT_TIME;
    xcb_send_event(x->conn, 0, xid, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    xcb_flush(x->conn);
}

void xwl_set_input_focus(WmwlHost *h, xcb_window_t xid) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return;
    if (x->focused_xid == (int32_t)xid) return;
    if (xid != XCB_NONE) {
        xcb_set_input_focus(x->conn, XCB_INPUT_FOCUS_PARENT, xid, XCB_CURRENT_TIME);
    } else {
        xcb_set_input_focus(x->conn, XCB_INPUT_FOCUS_POINTER_ROOT, XCB_NONE, XCB_CURRENT_TIME);
    }
    x->focused_xid = (int32_t)xid;
    xcb_flush(x->conn);
}

/* Shared focus bookkeeping for a host surface (Wayland or Xwayland). */
static void focus_surface_set(WmwlHost *h, WmwlSurface *s) {
    if (h->focused == s) return;
    WmwlSurface *old = h->focused;
    if (old != NULL) {
        old->state_activated = 0;
        if (old->xdg_toplevel != NULL) toplevel_configure_send(old);
    }
    h->focused = s;
    if (s != NULL) {
        s->state_activated = 1;
        if (s->xdg_toplevel != NULL) toplevel_configure_send(s);
    }
    keyboard_focus_update(h);
}

/* --- XWM event handling --- */

static void xwl_configure_x_window(WmwlHost *h, XwlWindow *w) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return;
    uint32_t values[4] = { (uint32_t)w->x, (uint32_t)w->y,
                          (uint32_t)(w->w > 0 ? w->w : 1), (uint32_t)(w->h > 0 ? w->h : 1) };
    xcb_configure_window(x->conn, w->xid,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y
                         | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, values);
    xcb_flush(x->conn);
}

static void xwl_handle_client_message(WmwlHost *h, xcb_client_message_event_t *e) {
    Xwl *x = &h->xwl;
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    NESTED_DEBUG("xwm clientmsg win=%u type=%u d0=%u d1=%u\n", (unsigned)e->window, (unsigned)e->type, (unsigned)e->data.data32[0], (unsigned)e->data.data32[1]);

    /* Root _NET_CURRENT_DESKTOP: event.window is the root window and the
     * requested desktop index is data.l[0]. */
    if (e->type == x->atoms[XWL_A_NET_CURRENT_DESKTOP]) {
        WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, 0);
        ev.data[0] = 5; /* semantic enum: NetCurrentDesktop */
        ev.data[1] = (int64_t)(uint32_t)e->data.data32[0];
        push_event(h, ev);
        return;
    }
    /* Some _NET_ACTIVE_WINDOW senders address the message to root with the
     * target window in data.l[0]; others set event.window to the client. */
    if (e->type == x->atoms[XWL_A_NET_ACTIVE_WINDOW] && w == NULL && e->window == x->root) {
        XwlWindow *target = xwl_win_by_xid(h, (xcb_window_t)e->data.data32[0]);
        if (target != NULL) {
            WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, target->id);
            ev.data[0] = 2; /* NetActiveWindow */
            ev.data[1] = (int64_t)target->id;
            push_event(h, ev);
        }
        return;
    }
    if (w == NULL) return;
    WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, w->id);
    if (e->type == x->atoms[XWL_A_WM_CHANGE_STATE]) {
        if (e->data.data32[0] == XWL_WM_STATE_ICONIC) {
            ev.kind = WM_EVENT_CONFIGURE_REQUEST;
            ev.mode = WM_CONFIGURE_MINIMIZE;
            ev.data[0] = 1;
            push_event(h, ev);
        }
        return;
    }
    if (e->type == x->atoms[XWL_A_NET_WM_STATE]) {
        uint64_t decoded = xwl_net_wm_state_decode(h, e->data.data32[0],
            (xcb_atom_t)e->data.data32[1], (xcb_atom_t)e->data.data32[2]);
        uint32_t valid = (uint32_t)((decoded >> 16u) & 1u);
        uint32_t action = (uint32_t)((decoded >> 24u) & 0xFFu);
        uint32_t f = (uint32_t)(decoded & 0xFFu);
        uint32_t s = (uint32_t)((decoded >> 8u) & 0xFFu);
        if (valid != 0u && (f != 0u || s != 0u)) {
            ev.data[0] = 1; /* semantic enum: NetWmState */
            ev.data[1] = (int64_t)action;
            ev.data[2] = (int64_t)f;
            ev.data[3] = (int64_t)s;
            push_event(h, ev);
        }
        return;
    }
    if (e->type == x->atoms[XWL_A_WL_SURFACE_SERIAL]) {
        uint64_t serial = ((uint64_t)(uint32_t)e->data.data32[1] << 32)
                        | (uint64_t)(uint32_t)e->data.data32[0];
        xwl_window_serial_set(h, w, serial);
        return;
    }
    if (e->type == x->atoms[XWL_A_WL_SURFACE_ID]) {
        /* Legacy association: data32[0] is the wl_surface resource id. */
        uint32_t sid = (uint32_t)e->data.data32[0];
        WmwlSurface *s;
        wl_list_for_each(s, &h->surfaces, link) {
            if (s->resource != NULL && wl_resource_get_id(s->resource) == sid) {
                if (w->surface == NULL) {
                    w->surface = s;
                    if (s->id == 0) s->id = w->id;
                    if (!w->presentation_hidden && (!w->managed || w->mapped)) xwl_surface_show(h, w);
                    else xwl_surface_place(h, w);
                }
                break;
            }
        }
        return;
    }
    if (e->type == x->atoms[XWL_A_NET_ACTIVE_WINDOW]) {
        ev.data[0] = 2; /* NetActiveWindow */
        ev.data[1] = (int64_t)w->id;
        push_event(h, ev);
        return;
    }
    if (e->type == x->atoms[XWL_A_NET_WM_DESKTOP]) {
        ev.data[0] = 6; /* semantic enum: NetWmDesktop */
        ev.data[1] = (int64_t)(uint32_t)e->data.data32[0];
        push_event(h, ev);
        return;
    }
    if (e->type == x->atoms[XWL_A_NET_WM_MOVERESIZE]) {
        /* EWMH _NET_WM_MOVERESIZE: x_root, y_root, direction, button,
         * source indication. Coordinates are signed X root coordinates; the
         * runtime mirrors the X11 backend's CSD edge-grip handling. */
        ev.data[0] = 7; /* semantic enum: NetWmMoveresize */
        ev.x = (int32_t)e->data.data32[0];
        ev.y = (int32_t)e->data.data32[1];
        ev.data[1] = (int64_t)(uint32_t)e->data.data32[2];
        ev.data[2] = (int64_t)(uint32_t)e->data.data32[3];
        push_event(h, ev);
        return;
    }
    if (e->type == x->atoms[XWL_A_NET_CLOSE_WINDOW]) {
        ev.data[0] = 3; /* close request */
        push_event(h, ev);
    }
}

static void xwl_handle_property(WmwlHost *h, xcb_property_notify_event_t *e) {
    Xwl *x = &h->xwl;
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (w == NULL) return;
    xcb_atom_t a = e->atom;
    NESTED_DEBUG("xwl prop xid=%u atom=%u wlsurf_atom=%u\n", (unsigned)w->xid, (unsigned)a, (unsigned)x->atoms[XWL_A_WL_SURFACE_ID]);
    if (a == x->atoms[XWL_A_WL_SURFACE_ID]) {
        xwl_associate(h, w);
        return;
    }
    if (a == x->atoms[XWL_A_WM_STATE]) {
        uint32_t st = 0;
        if (xwl_get_cardinal(h, w->xid, x->atoms[XWL_A_WM_STATE], &st)) w->wm_state = st;
        return;
    }
    xwl_refresh_props(h, w);
    uint32_t mode = 0;
    if (a == x->atoms[XWL_A_WM_NAME] || a == x->atoms[XWL_A_NET_WM_NAME]) mode = WM_PROP_ID_TITLE;
    else if (a == x->atoms[XWL_A_WM_CLASS]) mode = WM_PROP_ID_APP_ID;
    else if (a == x->atoms[XWL_A_WM_TRANSIENT_FOR]) mode = WM_PROP_ID_PARENT;
    else if (a == x->atoms[XWL_A_WM_NORMAL_HINTS]) mode = WM_PROP_ID_SIZE;
    else if (a == x->atoms[XWL_A_NET_WM_STATE]) mode = WM_PROP_ID_SIZE;
    if (mode != 0 && w->managed && w->map_requested) {
        WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, w->id);
        ev.mode = mode;
        push_event(h, ev);
    }
}

/* Windows are tracked from CreateNotify on: Xwayland sends the surface
 * association client message around window creation, before MapRequest, so
 * the event mask must be selected this early. Unmapped entries stay
 * invisible to the WM (managed is set only by MapRequest). */
static void xwl_handle_create_notify(WmwlHost *h, xcb_create_notify_event_t *e) {
    if (xwl_win_by_xid(h, e->window) != NULL) return;
    XwlWindow *w = xwl_win_alloc(h, e->window);
    if (w == NULL) return;
    w->override_redirect = e->override_redirect;
    xwl_select_window_events(h, e->window);
}

static void xwl_handle_map_request(WmwlHost *h, xcb_map_request_event_t *e) {
    Xwl *x = &h->xwl;
    xcb_get_window_attributes_cookie_t ac = xcb_get_window_attributes(x->conn, e->window);
    xcb_get_window_attributes_reply_t *ar = xcb_get_window_attributes_reply(x->conn, ac, NULL);
    int override = ar != NULL && ar->override_redirect;
    free(ar);

    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (override) {
        /* Normally override-redirect windows map without a request; if one
         * arrives, treat it as an unmanaged overlay. */
        if (w == NULL) w = xwl_win_alloc(h, e->window);
        if (w == NULL) { xcb_map_window(x->conn, e->window); return; }
        w->override_redirect = 1;
        w->managed = 0;
        w->map_requested = 1;
        xwl_select_window_events(h, e->window);
        xwl_refresh_geometry(h, w);
        xwl_refresh_props(h, w);
        xwl_associate(h, w);
        xcb_map_window(x->conn, e->window);
        xwl_surface_show(h, w);
        xwl_overlay_focus(h, w);
        xcb_flush(x->conn);
        return;
    }
    if (w == NULL) w = xwl_win_alloc(h, e->window);
    if (w == NULL) { xcb_map_window(x->conn, e->window); return; }
    int remap = w->managed && w->map_requested;
    w->override_redirect = 0;
    w->managed = 1;
    w->map_requested = 1;
    xwl_select_window_events(h, e->window);
    xwl_refresh_geometry(h, w);
    xwl_refresh_props(h, w);
    xwl_associate(h, w);
    if (remap) {
        /* The client is still in the model: re-map it in place instead of
         * asking the WM to manage it again (which is a no-op). */
        xwl_map_win(h, w);
        xwl_focus_win(h, w);
        push_event(h, event_new(WM_EVENT_EXPOSE, w->id));
        return;
    }
    WmwlEvent ev = event_new(WM_EVENT_MAP_REQUEST, w->id);
    ev.x = w->x;
    ev.y = w->y;
    ev.w = w->w;
    ev.h = w->h;
    push_event(h, ev);
}

static void xwl_handle_map_notify(WmwlHost *h, xcb_map_notify_event_t *e) {
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (w == NULL) {
        w = xwl_win_alloc(h, e->window);
        if (w == NULL) return;
        w->override_redirect = e->override_redirect;
        xwl_select_window_events(h, e->window);
    }
    if (w->managed) return; /* our own XMapWindow completed */
    if (!w->override_redirect || w->map_requested) return;
    w->managed = 0;
    w->map_requested = 1;
    xwl_refresh_geometry(h, w);
    xwl_refresh_props(h, w);
    xwl_associate(h, w);
    xwl_surface_show(h, w);
    /* Launchers (dmenu and friends) are override-redirect and need the
     * keyboard immediately; focus them instead of the last managed client. */
    xwl_overlay_focus(h, w);
}

static void xwl_handle_unmap_notify(WmwlHost *h, xcb_unmap_notify_event_t *e) {
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (w == NULL) return;
    if (w->ignore_unmap > 0) { w->ignore_unmap--; return; }
    if (!w->managed) {
        xwl_surface_hide(h, w);
        return;
    }
    if (w->mapped) {
        w->mapped = 0;
        /* A client unmapping itself withdraws from WM management (the
         * runtime unmanages on this event); WM-driven hides use wmwl_unmap,
         * which sets Iconic instead. */
        xwl_set_wm_state(h, w, XWL_WM_STATE_EV_UNMAP);
        WmwlEvent ev = event_new(WM_EVENT_UNMAP_NOTIFY, w->id);
        ev.mode = 0; /* client initiated */
        push_event(h, ev);
    }
}

static void xwl_handle_destroy_notify(WmwlHost *h, xcb_destroy_notify_event_t *e) {
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (w == NULL) return;
    if (w->managed && w->map_requested) {
        push_event(h, event_new(WM_EVENT_DESTROY_NOTIFY, w->id));
    } else {
        xwl_surface_hide(h, w);
    }
    xwl_win_remove(h, w);
}

static void xwl_handle_configure_request(WmwlHost *h, xcb_configure_request_event_t *e) {
    Xwl *x = &h->xwl;
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (w != NULL && w->managed) {
        /* The WM owns managed geometry; let it re-assert the layout. */
        WmwlEvent ev = event_new(WM_EVENT_CONFIGURE_REQUEST, w->id);
        ev.x = e->x;
        ev.y = e->y;
        ev.w = (int32_t)e->width;
        ev.h = (int32_t)e->height;
        push_event(h, ev);
        return;
    }
    uint32_t values[7];
    int i = 0;
    uint32_t mask = e->value_mask & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y
                                    | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT
                                    | XCB_CONFIG_WINDOW_BORDER_WIDTH | XCB_CONFIG_WINDOW_SIBLING
                                    | XCB_CONFIG_WINDOW_STACK_MODE);
    if (e->value_mask & XCB_CONFIG_WINDOW_X) values[i++] = (uint32_t)e->x;
    if (e->value_mask & XCB_CONFIG_WINDOW_Y) values[i++] = (uint32_t)e->y;
    if (e->value_mask & XCB_CONFIG_WINDOW_WIDTH) values[i++] = e->width;
    if (e->value_mask & XCB_CONFIG_WINDOW_HEIGHT) values[i++] = e->height;
    if (e->value_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) values[i++] = e->border_width;
    if (e->value_mask & XCB_CONFIG_WINDOW_SIBLING) values[i++] = e->sibling;
    if (e->value_mask & XCB_CONFIG_WINDOW_STACK_MODE) values[i++] = e->stack_mode;
    if (mask != 0) xcb_configure_window(x->conn, e->window, mask, values);
    if (w != NULL) { xwl_refresh_geometry(h, w); xwl_surface_place(h, w); }
    xcb_flush(x->conn);
}

static void xwl_handle_focus_in(WmwlHost *h, xcb_focus_in_event_t *e) {
    Xwl *x = &h->xwl;
    if ((int32_t)e->event == x->focused_xid) return; /* our own request */
    XwlWindow *w = xwl_win_by_xid(h, e->event);
    if (w == NULL || !w->managed) return;
    WmwlEvent ev = event_new(WM_EVENT_FOCUS_IN, w->id);
    ev.mode = (uint32_t)e->mode;
    push_event(h, ev);
}

/* --- clipboard bridge (X11 <-> Wayland text) --- */

/* Blood owns the bridge ownership state machine (selection_step in
 * backend/selection.blood). The C fallback below is used while the hook is
 * NULL; native tests cross-check hook and fallback against selection_step. */
static uint64_t xwl_selection_step_ref(uint32_t owner, uint32_t ev) {
    if (owner > XWL_SEL_OWNER_WAYLAND) owner = XWL_SEL_OWNER_NONE;
    uint32_t next = owner;
    uint32_t action = XWL_SEL_ACT_NOTHING;
    switch (ev) {
    case XWL_SEL_EV_X11_CHANGED:
        if (owner == XWL_SEL_OWNER_X11) {
            next = XWL_SEL_OWNER_X11;
            action = XWL_SEL_ACT_IGNORE_ECHO;
        } else {
            next = XWL_SEL_OWNER_X11;
            action = XWL_SEL_ACT_READ_X11;
        }
        break;
    case XWL_SEL_EV_X11_CLEARED:
        if (owner == XWL_SEL_OWNER_X11) next = XWL_SEL_OWNER_NONE;
        action = XWL_SEL_ACT_NOTHING;
        break;
    case XWL_SEL_EV_WAYLAND_CHANGED:
        if (owner == XWL_SEL_OWNER_WAYLAND) {
            next = XWL_SEL_OWNER_WAYLAND;
            action = XWL_SEL_ACT_IGNORE_ECHO;
        } else {
            next = XWL_SEL_OWNER_WAYLAND;
            action = XWL_SEL_ACT_SERVE_X11;
        }
        break;
    case XWL_SEL_EV_WAYLAND_CLEARED:
        if (owner == XWL_SEL_OWNER_WAYLAND) {
            next = XWL_SEL_OWNER_NONE;
            action = XWL_SEL_ACT_CLEAR_BOTH;
        } else {
            next = owner;
            action = XWL_SEL_ACT_NOTHING;
        }
        break;
    default:
        break;
    }
    return (uint64_t)next | ((uint64_t)action << 8u);
}

static uint64_t xwl_selection_step_apply(int use_hook, uint32_t owner, uint32_t ev) {
    if (use_hook && g_wmwl_selection_step != NULL) {
        return g_wmwl_selection_step(owner, ev);
    }
    return xwl_selection_step_ref(owner, ev);
}

static uint32_t xwl_sel_step(WmwlHost *h, uint32_t ev) {
    Xwl *x = &h->xwl;
    uint64_t step = xwl_selection_step_apply(1, (uint32_t)x->sel_owner, ev);
    x->sel_owner = (int)(step & 0xFFu);
    return (uint32_t)((step >> 8u) & 0xFFu);
}

void xwl_selection_notify_wayland(WmwlHost *h, int cleared) {
    uint32_t action = xwl_sel_step(h, cleared ? XWL_SEL_EV_WAYLAND_CLEARED
                                              : XWL_SEL_EV_WAYLAND_CHANGED);
    if (action == XWL_SEL_ACT_SERVE_X11 || action == XWL_SEL_ACT_CLEAR_BOTH) {
        h->xwl.sel_push_wayland = 1;
    }
}

uint64_t wmwl_test_xwayland_selection_step(uint32_t owner, uint32_t ev) {
    return xwl_selection_step_apply(1, owner, ev);
}

uint64_t wmwl_test_xwayland_selection_step_fallback(uint32_t owner, uint32_t ev) {
    return xwl_selection_step_apply(0, owner, ev);
}

static void xwl_sel_data_set(WmwlHost *h, const char *mime, const uint8_t *data, size_t len) {
    Xwl *x = &h->xwl;
    free(x->sel_mime);
    free(x->sel_data);
    x->sel_mime = mime != NULL ? strdup(mime) : NULL;
    x->sel_data = NULL;
    x->sel_len = 0;
    if (data != NULL && len > 0) {
        x->sel_data = malloc(len);
        if (x->sel_data != NULL) {
            memcpy(x->sel_data, data, len);
            x->sel_len = len;
        }
    }
}

static void xwl_sel_data_clear(WmwlHost *h) {
    xwl_sel_data_set(h, NULL, NULL, 0);
    h->xwl.sel_owned = 0;
    h->xwl.sel_owner = XWL_SEL_OWNER_NONE;
}

/* Install text read from an X11 owner as the WM-owned Wayland selection.
 * The WM data holder lives in wayland_data.c; its owner transition runs the
 * Blood selection owner model and triggers the X11 mirror push. */
static void xwl_install_wayland_clip(WmwlHost *h, const uint8_t *data, size_t len) {
    if (len == 0) return;
    static const uint8_t mime[] = "text/plain;charset=utf-8";
    h->xwl.sel_syncing = 1;
    (void)wmwl_selection_write(host_handle(), 0, mime, sizeof mime - 1u, data, len);
    h->xwl.sel_syncing = 0;
}

/* Serve one X11 SelectionRequest from the data we hold. */
static void xwl_handle_selection_request(WmwlHost *h, xcb_selection_request_event_t *e) {
    Xwl *x = &h->xwl;
    xcb_atom_t property = e->property != XCB_NONE ? e->property : e->target;
    int served = 0;
    if (e->selection == x->atoms[XWL_A_CLIPBOARD] && x->sel_owned) {
        if (e->target == x->atoms[XWL_A_TARGETS]) {
            xcb_atom_t targets[5];
            int n = 0;
            targets[n++] = x->atoms[XWL_A_TIMESTAMP];
            targets[n++] = x->atoms[XWL_A_TARGETS];
            targets[n++] = x->atoms[XWL_A_UTF8_STRING];
            targets[n++] = x->atoms[XWL_A_TEXT];
            if (x->sel_mime != NULL) {
                xcb_intern_atom_cookie_t c = xcb_intern_atom(x->conn, 0, (uint16_t)strlen(x->sel_mime), x->sel_mime);
                xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(x->conn, c, NULL);
                if (r != NULL) { targets[n++] = r->atom; free(r); }
            }
            xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, e->requestor, property,
                                XCB_ATOM_ATOM, 32, (uint32_t)n, targets);
            served = 1;
        } else if (x->sel_data != NULL
                   && (e->target == x->atoms[XWL_A_UTF8_STRING]
                       || e->target == x->atoms[XWL_A_TEXT]
                       || e->target == XCB_ATOM_STRING)) {
            xcb_atom_t type = e->target == XCB_ATOM_STRING ? XCB_ATOM_STRING : x->atoms[XWL_A_UTF8_STRING];
            xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, e->requestor, property,
                                type, 8, (uint32_t)x->sel_len, x->sel_data);
            served = 1;
        }
    }
    xcb_selection_notify_event_t ne;
    memset(&ne, 0, sizeof ne);
    ne.response_type = XCB_SELECTION_NOTIFY;
    ne.requestor = e->requestor;
    ne.selection = e->selection;
    ne.target = e->target;
    ne.property = served ? property : XCB_NONE;
    ne.time = e->time;
    xcb_send_event(x->conn, 0, e->requestor, 0, (const char *)&ne);
    xcb_flush(x->conn);
}

static void xwl_handle_selection_notify(WmwlHost *h, xcb_selection_notify_event_t *e) {
    Xwl *x = &h->xwl;
    if (e->requestor != x->sel_window) return;
    if (e->property == XCB_NONE) {
        /* UTF8_STRING unsupported: retry with TEXT once. */
        if (e->target == x->atoms[XWL_A_UTF8_STRING]) {
            xcb_convert_selection(x->conn, x->sel_window, x->atoms[XWL_A_CLIPBOARD],
                                  x->atoms[XWL_A_TEXT], x->sel_prop, XCB_CURRENT_TIME);
            xcb_flush(x->conn);
        }
        return;
    }
    xcb_get_property_cookie_t c = xcb_get_property(x->conn, 1, x->sel_window, x->sel_prop,
                                                  XCB_GET_PROPERTY_TYPE_ANY, 0, 0x1FFFFF);
    xcb_get_property_reply_t *r = xcb_get_property_reply(x->conn, c, NULL);
    if (r == NULL) return;
    int len = xcb_get_property_value_length(r);
    if (len > 0) {
        xwl_install_wayland_clip(h, xcb_get_property_value(r), (size_t)len);
    }
    free(r);
    xcb_flush(x->conn);
}

/* Poll the X11 clipboard owner and pull new content into Wayland. */
static void xwl_selection_check_x11(WmwlHost *h) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return;
    xcb_get_selection_owner_cookie_t c = xcb_get_selection_owner(x->conn, x->atoms[XWL_A_CLIPBOARD]);
    xcb_get_selection_owner_reply_t *r = xcb_get_selection_owner_reply(x->conn, c, NULL);
    if (r == NULL) return;
    xcb_window_t owner = r->owner;
    free(r);
    if (owner == x->sel_last_owner) return;
    x->sel_last_owner = owner;
    if (owner == x->sel_window) return; /* our own serving side */
    if (owner == XCB_NONE) {
        /* Keep the Wayland copy: the data was already transferred (a
         * clipboard-manager style bridge), and xclip-style owners exit after
         * one transfer. */
        (void)xwl_sel_step(h, XWL_SEL_EV_X11_CLEARED);
        return;
    }
    uint32_t action = xwl_sel_step(h, XWL_SEL_EV_X11_CHANGED);
    if (action == XWL_SEL_ACT_READ_X11) {
        xcb_convert_selection(x->conn, x->sel_window, x->atoms[XWL_A_CLIPBOARD],
                              x->atoms[XWL_A_UTF8_STRING], x->sel_prop, XCB_CURRENT_TIME);
        xcb_flush(x->conn);
    }
}

/* Push the current Wayland selection into X11 (runs outside dispatch). */
static void xwl_selection_push_wayland(WmwlHost *h) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return;
    uint8_t *data = NULL;
    size_t len = 0;
    const char *mime = NULL;
    if (h->selection_source != NULL && h->selection_source->alive) {
        for (int i = 0; i < h->selection_source->mime_count && mime == NULL; i++) {
            const char *m = h->selection_source->mimes[i];
            if (strstr(m, "text/plain") != NULL || strcmp(m, "UTF8_STRING") == 0
                || strcmp(m, "TEXT") == 0) mime = m;
        }
        if (mime != NULL) {
            uint8_t buf[65536];
            int32_t n = selection_transfer(h, h->selection_source, mime, buf, sizeof buf);
            if (n > 0) {
                data = malloc((size_t)n);
                if (data != NULL) { memcpy(data, buf, (size_t)n); len = (size_t)n; }
            }
        }
    } else if (h->wm_clip_owned && h->wm_clip_data != NULL && h->wm_clip_mime != NULL) {
        mime = h->wm_clip_mime;
        data = malloc(h->wm_clip_len);
        if (data != NULL) { memcpy(data, h->wm_clip_data, h->wm_clip_len); len = h->wm_clip_len; }
    }

    if (data == NULL || len == 0) {
        if (x->sel_owned) {
            xcb_set_selection_owner(x->conn, XCB_NONE, x->atoms[XWL_A_CLIPBOARD], XCB_CURRENT_TIME);
            xwl_sel_data_clear(h);
            x->sel_last_owner = XCB_NONE;
            xcb_flush(x->conn);
        }
        free(data);
        return;
    }
    xwl_sel_data_set(h, mime, data, len);
    free(data);
    x->sel_owned = 1;
    xcb_set_selection_owner(x->conn, x->sel_window, x->atoms[XWL_A_CLIPBOARD], XCB_CURRENT_TIME);
    x->sel_last_owner = x->sel_window;
    xcb_flush(x->conn);
}

/* Deferred work: clipboard sync decides outside protocol dispatch, and layer
 * keyboard ownership is re-derived once per loop tick (a layer maps on buffer
 * commit, which has no hook here). */
void xwl_process_pending(WmwlHost *h) {
    layer_focus_reconcile(h);
    Xwl *x = &h->xwl;
    if (!x->ready) return;
    if (x->sel_check_x11) {
        x->sel_check_x11 = 0;
        xwl_selection_check_x11(h);
    }
    if (x->sel_push_wayland) {
        x->sel_push_wayland = 0;
        xwl_selection_push_wayland(h);
    }
}

static int xwl_sel_timer_cb(void *data) {
    WmwlHost *h = data;
    h->xwl.sel_check_x11 = 1;
    wl_event_source_timer_update(h->xwl.sel_timer, 250);
    return 0;
}

/* --- xcb connection pump --- */

static void xwl_handle_event(WmwlHost *h, xcb_generic_event_t *ge) {
    uint8_t type = ge->response_type & 0x7Fu;
    NESTED_DEBUG("xwm event %u\n", (unsigned)type);
    switch (type) {
    case XCB_CREATE_NOTIFY: NESTED_DEBUG("xwm create win=%u\n", (unsigned)((xcb_create_notify_event_t *)ge)->window); xwl_handle_create_notify(h, (xcb_create_notify_event_t *)ge); break;
    case XCB_MAP_REQUEST: NESTED_DEBUG("xwm maprequest win=%u\n", (unsigned)((xcb_map_request_event_t *)ge)->window); xwl_handle_map_request(h, (xcb_map_request_event_t *)ge); break;
    case XCB_MAP_NOTIFY: NESTED_DEBUG("xwm mapnotify win=%u\n", (unsigned)((xcb_map_notify_event_t *)ge)->window); xwl_handle_map_notify(h, (xcb_map_notify_event_t *)ge); break;
    case XCB_UNMAP_NOTIFY: xwl_handle_unmap_notify(h, (xcb_unmap_notify_event_t *)ge); break;
    case XCB_DESTROY_NOTIFY: xwl_handle_destroy_notify(h, (xcb_destroy_notify_event_t *)ge); break;
    case XCB_CONFIGURE_REQUEST: xwl_handle_configure_request(h, (xcb_configure_request_event_t *)ge); break;
    case XCB_PROPERTY_NOTIFY: xwl_handle_property(h, (xcb_property_notify_event_t *)ge); break;
    case XCB_CLIENT_MESSAGE: xwl_handle_client_message(h, (xcb_client_message_event_t *)ge); break;
    case XCB_FOCUS_IN: xwl_handle_focus_in(h, (xcb_focus_in_event_t *)ge); break;
    case XCB_SELECTION_REQUEST: xwl_handle_selection_request(h, (xcb_selection_request_event_t *)ge); break;
    case XCB_SELECTION_NOTIFY: xwl_handle_selection_notify(h, (xcb_selection_notify_event_t *)ge); break;
    default: break;
    }
}

static int xwl_xcb_cb(int fd, uint32_t mask, void *data) {
    (void)fd;
    (void)mask;
    WmwlHost *h = data;
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return 0;
    xcb_generic_event_t *ge;
    while ((ge = xcb_poll_for_event(x->conn)) != NULL) {
        xwl_handle_event(h, ge);
        free(ge);
    }
    if (xcb_connection_has_error(x->conn)) {
        /* The X server went away: keep the reservation, rearm activation. */
        xwl_stop(h, 1);
    }
    return 0;
}

/* --- process lifecycle --- */

static void xwl_release_display(WmwlHost *h) {
    Xwl *x = &h->xwl;
    for (int i = 0; i < x->listen_count; i++) {
        if (x->listen_fd[i] >= 0) close(x->listen_fd[i]);
        x->listen_fd[i] = -1;
    }
    x->listen_count = 0;
    if (x->display_number >= 0) {
        char sock[64];
        snprintf(sock, sizeof sock, "/tmp/.X11-unix/X%d", x->display_number);
        unlink(sock);
    }
    if (x->lock_fd >= 0) close(x->lock_fd);
    x->lock_fd = -1;
    if (x->lock_path[0] != 0) unlink(x->lock_path);
    x->lock_path[0] = 0;
    x->display_number = -1;
    x->available = 0;
}

static int xwl_reserve_display(WmwlHost *h) {
    Xwl *x = &h->xwl;
    mkdir("/tmp/.X11-unix", 01777);
    for (int n = 0; n < 64; n++) {
        char lock[64];
        snprintf(lock, sizeof lock, "/tmp/.X%d-lock", n);
        int fd = open(lock, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0) {
            if (errno != EEXIST) continue;
            /* Existing lock: stale when its pid is gone. */
            int rfd = open(lock, O_RDONLY | O_CLOEXEC);
            char buf[64] = { 0 };
            if (rfd >= 0) { ssize_t r = read(rfd, buf, sizeof buf - 1); (void)r; close(rfd); }
            long pid = strtol(buf, NULL, 10);
            if (pid > 0 && (kill((pid_t)pid, 0) == 0 || errno == EPERM)) continue;
            unlink(lock);
            fd = open(lock, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (fd < 0) continue;
        }
        char pidbuf[32];
        int pn = snprintf(pidbuf, sizeof pidbuf, "%10ld\n", (long)getpid());
        if (write(fd, pidbuf, (size_t)pn) != pn) { close(fd); unlink(lock); continue; }

        char sock[64];
        snprintf(sock, sizeof sock, "/tmp/.X11-unix/X%d", n);
        int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (lfd < 0) { close(fd); unlink(lock); continue; }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof addr);
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof addr.sun_path, "%s", sock);
        unlink(sock);
        if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(lfd, 16) != 0) {
            close(lfd); unlink(sock); close(fd); unlink(lock); continue;
        }
        x->listen_fd[0] = lfd;
        x->listen_count = 1;
        /* Abstract socket as well (Linux): same name without the leading '/'
         * path semantics; clients try both. */
        int afd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (afd >= 0) {
            struct sockaddr_un aaddr;
            memset(&aaddr, 0, sizeof aaddr);
            aaddr.sun_family = AF_UNIX;
            aaddr.sun_path[0] = 0;
            memcpy(aaddr.sun_path + 1, sock, strlen(sock));
            socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(sock));
            if (bind(afd, (struct sockaddr *)&aaddr, alen) == 0 && listen(afd, 16) == 0) {
                x->listen_fd[x->listen_count++] = afd;
            } else {
                close(afd);
            }
        }
        x->lock_fd = fd;
        x->display_number = n;
        snprintf(x->lock_path, sizeof x->lock_path, "%s", lock);
        x->available = 1;
        return 1;
    }
    return 0;
}

static int xwl_listen_cb(int fd, uint32_t mask, void *data);

/* Accumulate one chunk from Xwayland's -displayfd pipe. Xwayland's
 * NotifyParentProcess() writes the display number, then the newline with a
 * second write() call. The compositor must keep the read end open until the
 * line is complete: closing as soon as the digits arrive turns the newline
 * write into EPIPE and Xwayland exits with "Cannot write display number to
 * fd N". Returns 1 when a newline completes the line, 0 when more bytes are
 * needed, -1 when the buffer overflows. */
static int xwl_displayfd_accumulate(char *buf, size_t *len, size_t cap,
                                    const char *data, size_t n) {
    if (buf == NULL || len == NULL || cap == 0 || (data == NULL && n > 0)) return -1;
    for (size_t i = 0; i < n; i++) {
        if (*len + 1u >= cap) return -1;
        buf[*len] = data[i];
        (*len)++;
        if (data[i] == '\n') {
            buf[*len] = 0;
            return 1;
        }
    }
    buf[*len] = 0;
    return 0;
}

/* The display number line is complete: validate it, close the pipe and wire
 * the XWM connection on the -wm socketpair end. */
static int xwl_displayfd_complete(WmwlHost *h) {
    Xwl *x = &h->xwl;
    int32_t num = wmwl_xwl_parse_display((const uint8_t *)x->displayfd_buf, x->displayfd_len);
    if (num < 0 || num != x->display_number) {
        xwl_stop(h, 1);
        return 0;
    }
    if (x->displayfd_src != NULL) { wl_event_source_remove(x->displayfd_src); x->displayfd_src = NULL; }
    if (x->displayfd[0] >= 0) close(x->displayfd[0]);
    x->displayfd[0] = -1;
    if (x->displayfd[1] >= 0) close(x->displayfd[1]);
    x->displayfd[1] = -1;
    x->displayfd_len = 0;
    x->displayfd_buf[0] = 0;
    /* Connect the XWM on the -wm socketpair end. */
    if (x->wm_src != NULL) { wl_event_source_remove(x->wm_src); x->wm_src = NULL; }
    x->conn = xcb_connect_to_fd(x->wm_fd, NULL);
    x->wm_fd = -1; /* owned by xcb now */
    if (x->conn == NULL || xcb_connection_has_error(x->conn)) {
        xwl_stop(h, 1);
        return 0;
    }
    if (!xwl_setup_conn(h)) {
        xwl_stop(h, 1);
        return 0;
    }
    x->xcb_src = wl_event_loop_add_fd(h->loop, xcb_get_file_descriptor(x->conn),
                                     WL_EVENT_READABLE, xwl_xcb_cb, h);
    x->ready = 1;
    x->failures = 0;
    x->sel_last_owner = x->sel_window;
    if (x->sel_timer == NULL) {
        x->sel_timer = wl_event_loop_add_timer(h->loop, xwl_sel_timer_cb, h);
        wl_event_source_timer_update(x->sel_timer, 250);
    }
    return 0;
}

static int xwl_displayfd_cb(int fd, uint32_t mask, void *data) {
    (void)mask;
    WmwlHost *h = data;
    Xwl *x = &h->xwl;
    char chunk[32];
    ssize_t n = read(fd, chunk, sizeof chunk);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        xwl_stop(h, 1);
        return 0;
    }
    if (n == 0) {
        /* EOF without a newline: accept a bare number if one was buffered. */
        if (x->displayfd_len == 0) { xwl_stop(h, 1); return 0; }
        return xwl_displayfd_complete(h);
    }
    int state = xwl_displayfd_accumulate(x->displayfd_buf, &x->displayfd_len,
                                         sizeof x->displayfd_buf, chunk, (size_t)n);
    if (state < 0) {
        xwl_stop(h, 1);
        return 0;
    }
    if (state == 0) return 0;
    return xwl_displayfd_complete(h);
}

static void xwl_close_fd(int *fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

static void xwl_stop(WmwlHost *h, int failed) {
    Xwl *x = &h->xwl;
    if (x->xcb_src != NULL) { wl_event_source_remove(x->xcb_src); x->xcb_src = NULL; }
    if (x->displayfd_src != NULL) { wl_event_source_remove(x->displayfd_src); x->displayfd_src = NULL; }
    if (x->wm_src != NULL) { wl_event_source_remove(x->wm_src); x->wm_src = NULL; }
    if (x->sel_timer != NULL) { wl_event_source_remove(x->sel_timer); x->sel_timer = NULL; }
    if (x->conn != NULL) { xcb_disconnect(x->conn); x->conn = NULL; }
    xwl_close_fd(&x->wm_fd);
    xwl_close_fd(&x->displayfd[0]);
    xwl_close_fd(&x->displayfd[1]);
    if (x->started) {
        if (x->pid > 0) {
            kill(x->pid, SIGTERM);
            int status = 0;
            for (int i = 0; i < 100; i++) {
                pid_t r = waitpid(x->pid, &status, WNOHANG);
                if (r == x->pid || r < 0) break;
                usleep(10000);
            }
            if (waitpid(x->pid, &status, WNOHANG) == 0) {
                kill(x->pid, SIGKILL);
                waitpid(x->pid, &status, 0);
            }
        }
        x->pid = -1;
    }
    x->started = 0;
    x->ready = 0;
    x->displayfd_len = 0;
    x->displayfd_buf[0] = 0;
    if (failed) x->failures++;
    x->focused_xid = 0;
    x->wm_check_window = 0;
    xwl_sel_data_clear(h);
    /* Tell the WM every managed X11 window is gone, then forget them. */
    for (int i = 0; i < x->win_count; i++) {
        if (x->wins[i].managed && x->wins[i].map_requested) {
            push_event(h, event_new(WM_EVENT_DESTROY_NOTIFY, x->wins[i].id));
        } else if (x->wins[i].surface != NULL) {
            xwl_surface_hide(h, &x->wins[i]);
        }
    }
    x->win_count = 0;
    /* Rearm the activation sockets for the next instance. */
    for (int i = 0; i < x->listen_count; i++) {
        if (x->listen_src[i] != NULL) wl_event_source_fd_update(x->listen_src[i], WL_EVENT_READABLE);
    }
}

static void xwl_start(WmwlHost *h) {
    Xwl *x = &h->xwl;
    if (!x->available || x->started) return;
    x->displayfd_len = 0;
    x->displayfd_buf[0] = 0;
    int wl_pair[2] = { -1, -1 };
    int wm_pair[2] = { -1, -1 };
    int dfd[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wl_pair) != 0) return;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wm_pair) != 0) goto fail;
    if (pipe2(dfd, O_CLOEXEC) != 0) goto fail;
    int flags = fcntl(dfd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(dfd[0], F_SETFL, flags | O_NONBLOCK);

    /* The Wayland side of Xwayland is a client of our server. */
    if (wl_client_create(h->display, wl_pair[0]) == NULL) goto fail;
    wl_pair[0] = -1; /* owned by the display now */

    /* Stop watching activation sockets while a server exists. */
    for (int i = 0; i < x->listen_count; i++) {
        if (x->listen_src[i] != NULL) wl_event_source_fd_update(x->listen_src[i], 0);
    }

    pid_t pid = fork();
    if (pid < 0) goto fail;
    if (pid == 0) {
        fcntl(wl_pair[1], F_SETFD, 0);
        fcntl(wm_pair[0], F_SETFD, 0);
        fcntl(dfd[1], F_SETFD, 0);
        char nbuf[32], wmbuf[32], dfbuf[32];
        snprintf(nbuf, sizeof nbuf, ":%d", x->display_number);
        snprintf(wmbuf, sizeof wmbuf, "%d", wm_pair[0]);
        snprintf(dfbuf, sizeof dfbuf, "%d", dfd[1]);
        char wlsock[32];
        snprintf(wlsock, sizeof wlsock, "%d", wl_pair[1]);
        setenv("WAYLAND_SOCKET", wlsock, 1);
        /* Build the argument list: display, -wm, -displayfd, -listenfd xN,
         * -rootless, -shm, -nolock (the reservation owns the lock),
         * -terminate 10 (idle termination; the reservation survives). */
        char *argv[24];
        int ai = 0;
        static char lfargs[2][32];
        argv[ai++] = (char *)"Xwayland";
        argv[ai++] = nbuf;
        argv[ai++] = (char *)"-wm";
        argv[ai++] = wmbuf;
        argv[ai++] = (char *)"-displayfd";
        argv[ai++] = dfbuf;
        for (int i = 0; i < x->listen_count && ai + 2 < 20; i++) {
            snprintf(lfargs[i], sizeof lfargs[i], "%d", x->listen_fd[i]);
            fcntl(x->listen_fd[i], F_SETFD, 0);
            argv[ai++] = (char *)"-listenfd";
            argv[ai++] = lfargs[i];
        }
        argv[ai++] = (char *)"-rootless";
        argv[ai++] = (char *)"-shm";
        argv[ai++] = (char *)"-ac";
        argv[ai++] = (char *)"-nolock";
        argv[ai++] = (char *)"-terminate";
        argv[ai++] = (char *)"10";
        argv[ai] = NULL;
        execvp("Xwayland", argv);
        _exit(127);
    }
    /* parent */
    close(wl_pair[1]);
    wl_pair[1] = -1;
    close(wm_pair[0]);
    wm_pair[0] = -1;
    close(dfd[1]);
    dfd[1] = -1;
    x->pid = pid;
    x->started = 1;
    x->wm_fd = wm_pair[1];
    wm_pair[1] = -1;
    x->displayfd[0] = dfd[0];
    dfd[0] = -1;
    x->displayfd_src = wl_event_loop_add_fd(h->loop, x->displayfd[0], WL_EVENT_READABLE,
                                           xwl_displayfd_cb, h);
    if (x->displayfd_src == NULL) {
        xwl_stop(h, 1);
        return;
    }
    return;
fail:
    for (int i = 0; i < 2; i++) {
        if (wl_pair[i] >= 0) close(wl_pair[i]);
        if (wm_pair[i] >= 0) close(wm_pair[i]);
        if (dfd[i] >= 0) close(dfd[i]);
    }
    for (int i = 0; i < x->listen_count; i++) {
        if (x->listen_src[i] != NULL) wl_event_source_fd_update(x->listen_src[i], WL_EVENT_READABLE);
    }
}

static int xwl_listen_cb(int fd, uint32_t mask, void *data) {
    (void)fd;
    (void)mask;
    WmwlHost *h = data;
    if (!h->xwl.started) xwl_start(h);
    return 0;
}

/* --- EWMH root/client properties --- */

/* Write the cached EWMH snapshot to the current XWM connection. Client ids in
 * the snapshot are WM-visible ids; X11 properties carry the X window ids. */
static void xwl_ewmh_write(WmwlHost *h) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL || x->root == 0 || !x->ewmh_valid) return;

    uint32_t count = x->ewmh_desktop_count;
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_NUMBER_OF_DESKTOPS], XCB_ATOM_CARDINAL,
                        32, 1, &count);
    uint32_t current = x->ewmh_current_desktop;
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_CURRENT_DESKTOP], XCB_ATOM_CARDINAL,
                        32, 1, &current);
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_DESKTOP_NAMES],
                        x->atoms[XWL_A_UTF8_STRING], 8,
                        (uint32_t)x->ewmh_names_len, x->ewmh_names);

    uint32_t viewport[XWL_EWMH_DESKTOPS_MAX * 2];
    memset(viewport, 0, sizeof viewport);
    uint32_t viewport_desktops = count > XWL_EWMH_DESKTOPS_MAX ? XWL_EWMH_DESKTOPS_MAX : count;
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_DESKTOP_VIEWPORT], XCB_ATOM_CARDINAL,
                        32, viewport_desktops * 2u, viewport);
    uint32_t geometry[2] = { x->ewmh_desktop_w, x->ewmh_desktop_h };
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_DESKTOP_GEOMETRY], XCB_ATOM_CARDINAL,
                        32, 2, geometry);
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_WORKAREA], XCB_ATOM_CARDINAL,
                        32, (uint32_t)x->ewmh_workarea_count, x->ewmh_workareas);

    xcb_window_t client_list[XWL_EWMH_CLIENTS_MAX];
    uint32_t client_n = 0;
    for (size_t i = 0; i < x->ewmh_client_count; i++) {
        XwlWindow *w = xwl_win_by_id(h, x->ewmh_clients[i].win);
        if (w == NULL || !w->managed) continue;
        if (client_n < XWL_EWMH_CLIENTS_MAX) client_list[client_n++] = w->xid;
        uint32_t info[2] = { x->ewmh_clients[i].tags, x->ewmh_clients[i].monitor_num };
        xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, w->xid,
                            x->atoms[XWL_A_NET_CLIENT_INFO], XCB_ATOM_CARDINAL,
                            32, 2, info);
        uint32_t desk = x->ewmh_clients[i].desktop;
        xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, w->xid,
                            x->atoms[XWL_A_NET_WM_DESKTOP], XCB_ATOM_CARDINAL,
                            32, 1, &desk);
    }
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_CLIENT_LIST], XCB_ATOM_WINDOW,
                        32, client_n, client_list);

    XwlWindow *active = xwl_win_by_id(h, x->ewmh_active_window);
    if (active != NULL && active->managed) {
        xcb_window_t active_xid = active->xid;
        xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                            x->atoms[XWL_A_NET_ACTIVE_WINDOW], XCB_ATOM_WINDOW,
                            32, 1, &active_xid);
    } else {
        xcb_delete_property(x->conn, x->root, x->atoms[XWL_A_NET_ACTIVE_WINDOW]);
    }
}

/* One-time EWMH setup for a fresh XWM connection (Rust setup_root): publish
 * _NET_SUPPORTING_WM_CHECK + _NET_WM_NAME and _NET_SUPPORTED, then clear
 * stale client properties and apply the cached snapshot. */
static void xwl_ewmh_setup_root(WmwlHost *h) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL || x->root == 0) return;
    x->wm_check_window = xcb_generate_id(x->conn);
    xcb_create_window(x->conn, 0, x->wm_check_window, x->root, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                      0, NULL);
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->wm_check_window,
                        x->atoms[XWL_A_NET_SUPPORTING_WM_CHECK], XCB_ATOM_WINDOW,
                        32, 1, &x->wm_check_window);
    static const char wm_name[] = "instantwm";
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->wm_check_window,
                        x->atoms[XWL_A_NET_WM_NAME], x->atoms[XWL_A_UTF8_STRING],
                        8, (uint32_t)(sizeof wm_name - 1u), wm_name);
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_SUPPORTING_WM_CHECK], XCB_ATOM_WINDOW,
                        32, 1, &x->wm_check_window);
    xcb_atom_t supported[] = {
        x->atoms[XWL_A_NET_ACTIVE_WINDOW],
        x->atoms[XWL_A_NET_SUPPORTED],
        x->atoms[XWL_A_NET_SYSTEM_TRAY_S0],
        x->atoms[XWL_A_NET_SYSTEM_TRAY_OPCODE],
        x->atoms[XWL_A_NET_SYSTEM_TRAY_ORIENTATION],
        x->atoms[XWL_A_NET_WM_NAME],
        x->atoms[XWL_A_NET_WM_STATE],
        x->atoms[XWL_A_NET_SUPPORTING_WM_CHECK],
        x->atoms[XWL_A_NET_WM_STATE_FULLSCREEN],
        x->atoms[XWL_A_NET_WM_STATE_MODAL],
        x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_VERT],
        x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_HORZ],
        x->atoms[XWL_A_NET_WM_WINDOW_TYPE],
        x->atoms[XWL_A_NET_WM_WINDOW_TYPE_DIALOG],
        x->atoms[XWL_A_NET_CLIENT_LIST],
        x->atoms[XWL_A_NET_CLIENT_INFO],
        x->atoms[XWL_A_NET_NUMBER_OF_DESKTOPS],
        x->atoms[XWL_A_NET_CURRENT_DESKTOP],
        x->atoms[XWL_A_NET_DESKTOP_NAMES],
        x->atoms[XWL_A_NET_DESKTOP_VIEWPORT],
        x->atoms[XWL_A_NET_DESKTOP_GEOMETRY],
        x->atoms[XWL_A_NET_WORKAREA],
        x->atoms[XWL_A_NET_WM_DESKTOP],
        x->atoms[XWL_A_NET_WM_MOVERESIZE],
    };
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->root,
                        x->atoms[XWL_A_NET_SUPPORTED], XCB_ATOM_ATOM, 32,
                        (uint32_t)(sizeof supported / sizeof supported[0]),
                        supported);
    xcb_delete_property(x->conn, x->root, x->atoms[XWL_A_NET_CLIENT_LIST]);
    xcb_delete_property(x->conn, x->root, x->atoms[XWL_A_NET_CLIENT_INFO]);
    xcb_delete_property(x->conn, x->root, x->atoms[XWL_A_NET_ACTIVE_WINDOW]);
    xwl_ewmh_write(h);
}

int32_t wmwl_xwl_sync_ewmh(uint64_t handle, uint32_t desktop_count, uint32_t current_desktop,
                           const uint8_t *names, size_t names_len,
                           uint32_t desktop_w, uint32_t desktop_h,
                           const uint32_t *workareas, size_t workareas_len,
                           const WmwlEwmhClient *clients, size_t clients_len,
                           uint32_t active_window) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return 0;
    Xwl *x = &h->xwl;
    x->ewmh_desktop_count = desktop_count;
    x->ewmh_current_desktop = current_desktop;
    x->ewmh_desktop_w = desktop_w;
    x->ewmh_desktop_h = desktop_h;
    x->ewmh_active_window = active_window;
    if (names_len > XWL_EWMH_NAMES_MAX) names_len = XWL_EWMH_NAMES_MAX;
    if (names != NULL && names_len > 0) memcpy(x->ewmh_names, names, names_len);
    x->ewmh_names_len = names_len;
    size_t wa_cap = XWL_EWMH_DESKTOPS_MAX * 4u;
    if (workareas_len > wa_cap) workareas_len = wa_cap;
    if (workareas != NULL && workareas_len > 0) {
        memcpy(x->ewmh_workareas, workareas, workareas_len * sizeof(uint32_t));
    }
    x->ewmh_workarea_count = workareas_len;
    if (clients_len > XWL_EWMH_CLIENTS_MAX) clients_len = XWL_EWMH_CLIENTS_MAX;
    if (clients != NULL && clients_len > 0) {
        memcpy(x->ewmh_clients, clients, clients_len * sizeof(WmwlEwmhClient));
    }
    x->ewmh_client_count = clients_len;
    x->ewmh_valid = 1;
    if (x->conn != NULL && x->root != 0) {
        xwl_ewmh_write(h);
        xcb_flush(x->conn);
    }
    return 1;
}

int32_t wmwl_xwl_set_modal_atom(uint64_t handle, uint32_t win, int32_t modal) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->xwl.conn == NULL) return 0;
    XwlWindow *w = xwl_win_by_id(h, win);
    if (w == NULL) return 0;
    xcb_atom_t atom = h->xwl.atoms[XWL_A_NET_WM_STATE_MODAL];
    if (atom == XCB_ATOM_NONE) return 0;
    xwl_net_wm_state_update(h, w, atom, modal != 0);
    return 1;
}

/* --- connection setup --- */

static int xwl_setup_conn(WmwlHost *h) {
    Xwl *x = &h->xwl;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(x->conn)).data;
    if (scr == NULL) return 0;
    x->root = scr->root;
    g_xwl_modal_atom = XCB_ATOM_NONE;
    for (int i = 0; i < XWL_A_COUNT; i++) {
        const char *name = xwl_atom_names[i];
        xcb_intern_atom_cookie_t c = xcb_intern_atom(x->conn, 0, (uint16_t)strlen(name), name);
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(x->conn, c, NULL);
        if (r == NULL) return 0;
        x->atoms[i] = r->atom;
        free(r);
    }
    g_xwl_modal_atom = x->atoms[XWL_A_NET_WM_STATE_MODAL];
    uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY
                  | XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_FOCUS_CHANGE;
    xcb_change_window_attributes(x->conn, x->root, XCB_CW_EVENT_MASK, &mask);
    xcb_get_window_attributes_cookie_t ac = xcb_get_window_attributes(x->conn, x->root);
    xcb_get_window_attributes_reply_t *ar = xcb_get_window_attributes_reply(x->conn, ac, NULL);
    int ok = ar != NULL && (ar->your_event_mask & XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT) != 0;
    free(ar);
    if (!ok) return 0;

    x->sel_window = xcb_generate_id(x->conn);
    uint32_t ov = 1;
    xcb_create_window(x->conn, 0, x->sel_window, x->root, -10, -10, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                      XCB_CW_OVERRIDE_REDIRECT, &ov);
    x->sel_prop = x->atoms[XWL_A_INSTANTWM_SELECTION];
    /* Publish the EWMH root identity and cached desktop/client snapshot
     * before advertising the WM_S0 selection: Xwayland serves queued client
     * connections as soon as that selection is owned. */
    xwl_ewmh_setup_root(h);
    /* Xwayland registers the -listenfd sockets only once the WM owns the
     * WM_S0 manager selection (hw/xwayland/xwayland.c: wm_selection_callback).
     * Until then clients queue in the socket backlog and are never served. */
    xcb_set_selection_owner(x->conn, x->sel_window, x->atoms[XWL_A_WM_S0], XCB_CURRENT_TIME);
    /* Redirect the root's children so Xwayland realizes a wl_surface for each
     * toplevel (it requires redirectDraw == Manual in rootless mode). This is
     * the composite-manager role Smithay's X11Wm takes as well. */
    const xcb_query_extension_reply_t *composite = xcb_get_extension_data(x->conn, &xcb_composite_id);
    if (composite != NULL && composite->present) {
        xcb_composite_redirect_subwindows(x->conn, x->root, XCB_COMPOSITE_REDIRECT_MANUAL);
    }
    xcb_flush(x->conn);
    NESTED_DEBUG("xwm connected root=%u\n", (unsigned)x->root);
    xcb_query_tree_cookie_t tc = xcb_query_tree(x->conn, x->root);
    xcb_query_tree_reply_t *tr = xcb_query_tree_reply(x->conn, tc, NULL);
    if (tr != NULL) { NESTED_DEBUG("xwm root children=%u\n", (unsigned)tr->children_len); free(tr); }
    return 1;
}

int xwl_init(WmwlHost *h) {
    Xwl *x = &h->xwl;
    if (x->inited) return 1;
    xwl_install_default_hooks();
    x->inited = 1;
    if (!xwl_reserve_display(h)) return 0;
    for (int i = 0; i < x->listen_count; i++) {
        x->listen_src[i] = wl_event_loop_add_fd(h->loop, x->listen_fd[i], WL_EVENT_READABLE,
                                               xwl_listen_cb, h);
    }
    return 1;
}

void xwl_shutdown(WmwlHost *h) {
    Xwl *x = &h->xwl;
    if (!x->inited) return;
    if (x->started) xwl_stop(h, 0);
    for (int i = 0; i < x->listen_count; i++) {
        if (x->listen_src[i] != NULL) { wl_event_source_remove(x->listen_src[i]); x->listen_src[i] = NULL; }
    }
    xwl_release_display(h);
    xwl_sel_data_clear(h);
    x->inited = 0;
}

/* --- Backend op routing (the public API below delegates here) --- */

int32_t xwl_configure_win(WmwlHost *h, XwlWindow *w, int32_t x, int32_t y,
                                int32_t width, int32_t height) {
    w->x = x;
    w->y = y;
    if (width > 0) w->w = width;
    if (height > 0) w->h = height;
    xwl_surface_place(h, w);
    xwl_configure_x_window(h, w);
    return 1;
}

int32_t xwl_map_win(WmwlHost *h, XwlWindow *w) {
    if (h->xwl.conn == NULL) return 0;
    NESTED_DEBUG("xwl map win=%u surface=%p\n", (unsigned)w->id, (void *)w->surface);
    if (!w->mapped) {
        xwl_configure_x_window(h, w);
        xwl_set_wm_state(h, w, XWL_WM_STATE_EV_MAP);
        xcb_map_window(h->xwl.conn, w->xid);
        w->mapped = 1;
        xwl_surface_show(h, w);
        xcb_flush(h->xwl.conn);
    }
    return 1;
}

int32_t xwl_unmap_win(WmwlHost *h, XwlWindow *w) {
    if (h->xwl.conn == NULL) return 0;
    if (w->mapped) {
        w->ignore_unmap++;
        w->mapped = 0;
        xcb_unmap_window(h->xwl.conn, w->xid);
        xwl_set_wm_state(h, w, XWL_WM_STATE_EV_HIDE);
        xwl_surface_hide(h, w);
        xcb_flush(h->xwl.conn);
    }
    return 1;
}

int32_t xwl_raise_win(WmwlHost *h, XwlWindow *w) {
    WmwlSurface *s = w->surface;
    if (s != NULL && s->in_stack) {
        wl_list_remove(&s->link_stack);
        wl_list_insert(&h->stack, &s->link_stack);
    }
    if (h->xwl.conn != NULL) {
        uint32_t above = XCB_STACK_MODE_ABOVE;
        xcb_configure_window(h->xwl.conn, w->xid, XCB_CONFIG_WINDOW_STACK_MODE, &above);
        xcb_flush(h->xwl.conn);
    }
    mark_dirty(h);
    return 1;
}

int32_t xwl_focus_win(WmwlHost *h, XwlWindow *w) {
    if (h->session_lock != NULL && h->session_lock->active) return 0;
    /* A WM focus request supersedes an override-redirect menu's seat focus;
     * focus_surface_set below reconciles the keyboard afterwards. */
    if (h->xwl_kbd_id != 0 && (w->surface == NULL || w->surface->id != h->xwl_kbd_id)) {
        h->xwl_kbd_id = 0;
    }
    focus_surface_set(h, w->surface);
    xwl_set_input_focus(h, w->xid);
    xwl_send_take_focus(h, w->xid);
    xwl_set_active_prop(h, w->xid);
    return 1;
}

int32_t xwl_kill_win(WmwlHost *h, XwlWindow *w) {
    if (h->xwl.conn == NULL) return 0;
    xcb_kill_client(h->xwl.conn, w->xid);
    xcb_flush(h->xwl.conn);
    return 1;
}

int32_t xwl_close_win(WmwlHost *h, XwlWindow *w) {
    if (h->xwl.conn == NULL) return 0;
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = w->xid;
    ev.type = h->xwl.atoms[XWL_A_WM_PROTOCOLS];
    ev.data.data32[0] = h->xwl.atoms[XWL_A_WM_DELETE_WINDOW];
    ev.data.data32[1] = XCB_CURRENT_TIME;
    xcb_send_event(h->xwl.conn, 0, w->xid, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    xcb_flush(h->xwl.conn);
    return 1;
}

/* Add or remove one atom from _NET_WM_STATE. */
static void xwl_net_wm_state_update(WmwlHost *h, XwlWindow *w, xcb_atom_t atom, int on) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return;
    xcb_atom_t list[16];
    int n = 0;
    xcb_get_property_cookie_t c = xcb_get_property(x->conn, 0, w->xid, x->atoms[XWL_A_NET_WM_STATE],
                                                  XCB_ATOM_ATOM, 0, 16);
    xcb_get_property_reply_t *r = xcb_get_property_reply(x->conn, c, NULL);
    if (r != NULL) {
        int have = xcb_get_property_value_length(r) / 4;
        const xcb_atom_t *atoms = xcb_get_property_value(r);
        for (int i = 0; i < have && n < 15; i++) {
            if (atoms[i] != atom) list[n++] = atoms[i];
        }
        free(r);
    }
    if (on && n < 16) list[n++] = atom;
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, w->xid, x->atoms[XWL_A_NET_WM_STATE],
                        XCB_ATOM_ATOM, 32, (uint32_t)n, list);
    xcb_flush(x->conn);
}

int32_t xwl_set_fullscreen_win(WmwlHost *h, XwlWindow *w, int on) {
    w->state_fullscreen = on != 0;
    xwl_net_wm_state_update(h, w, h->xwl.atoms[XWL_A_NET_WM_STATE_FULLSCREEN], on != 0);
    return 1;
}

int32_t xwl_set_maximized_win(WmwlHost *h, XwlWindow *w, int vert, int horz) {
    w->state_max_v = vert != 0;
    w->state_max_h = horz != 0;
    xwl_net_wm_state_update(h, w, h->xwl.atoms[XWL_A_NET_WM_STATE_MAXIMIZED_VERT], vert != 0);
    xwl_net_wm_state_update(h, w, h->xwl.atoms[XWL_A_NET_WM_STATE_MAXIMIZED_HORZ], horz != 0);
    return 1;
}

int32_t xwl_set_border_win(WmwlHost *h, XwlWindow *w, int32_t width, uint32_t argb) {
    if (w->surface != NULL) {
        w->surface->border_w = width;
        w->surface->border_argb = argb;
        /* Border width changes shift the content inset. */
        xwl_surface_place(h, w);
    }
    return w->surface != NULL ? 1 : 0;
}

int32_t xwl_read_props_win(WmwlHost *h, XwlWindow *w, WmwlProps *out) {
    memset(out, 0, sizeof *out);
    out->win = w->id;
    XwlWindow *parent = w->parent_xid != 0 ? xwl_win_by_xid(h, w->parent_xid) : NULL;
    out->parent = parent != NULL ? parent->id : 0;
    out->x = w->x;
    out->y = w->y;
    out->w = w->w;
    out->h = w->h;
    out->min_w = w->min_w;
    out->min_h = w->min_h;
    out->max_w = w->max_w;
    out->max_h = w->max_h;
    out->flags |= xwl_props_flags_apply(1,
        w->mapped != 0, w->map_requested != 0, w->state_fullscreen != 0,
        w->state_max_v != 0, w->state_max_h != 0, w->parent_xid != 0,
        w->surface != NULL && w->surface->state_activated);
    out->pid = w->pid;
    snprintf((char *)out->title, sizeof out->title, "%s", w->title);
    snprintf((char *)out->app_id, sizeof out->app_id, "%s", w->app_id);
    snprintf((char *)out->startup_id, sizeof out->startup_id, "%s", w->startup_id);
    return 1;
}

/* --- Pure policy test hooks (native cross-checks in xwayland_tests.blood) --- */

int32_t wmwl_test_xwayland_launcher_focus(const uint8_t *app_id, size_t len) {
    return xwl_override_focus_apply(1, app_id, len);
}

int32_t wmwl_test_xwayland_launcher_focus_fallback(const uint8_t *app_id, size_t len) {
    return xwl_override_focus_apply(0, app_id, len);
}

uint64_t wmwl_test_xwayland_net_wm_state(uint32_t action, uint32_t first, uint32_t second,
    uint32_t modal_atom, uint32_t max_vert_atom, uint32_t max_horz_atom,
    uint32_t fullscreen_atom) {
    return xwl_net_wm_state_decode_atoms(1, action, first, second,
        modal_atom, max_vert_atom, max_horz_atom, fullscreen_atom);
}

uint64_t wmwl_test_xwayland_net_wm_state_fallback(uint32_t action, uint32_t first, uint32_t second,
    uint32_t modal_atom, uint32_t max_vert_atom, uint32_t max_horz_atom,
    uint32_t fullscreen_atom) {
    return xwl_net_wm_state_decode_atoms(0, action, first, second,
        modal_atom, max_vert_atom, max_horz_atom, fullscreen_atom);
}

uint64_t wmwl_test_xwayland_wm_state_step(uint32_t current, uint32_t ev) {
    return xwl_wm_state_step_apply(1, current, ev);
}

uint64_t wmwl_test_xwayland_wm_state_step_fallback(uint32_t current, uint32_t ev) {
    return xwl_wm_state_step_apply(0, current, ev);
}

uint32_t wmwl_test_xwayland_props_flags(uint32_t mapped, uint32_t configured,
    uint32_t fullscreen, uint32_t max_v, uint32_t max_h, uint32_t transient,
    uint32_t activated) {
    return xwl_props_flags_apply(1, mapped, configured, fullscreen, max_v,
                                 max_h, transient, activated);
}

uint32_t wmwl_test_xwayland_props_flags_fallback(uint32_t mapped, uint32_t configured,
    uint32_t fullscreen, uint32_t max_v, uint32_t max_h, uint32_t transient,
    uint32_t activated) {
    return xwl_props_flags_apply(0, mapped, configured, fullscreen, max_v,
                                 max_h, transient, activated);
}

int32_t wmwl_test_xwayland_display_number(const uint8_t *raw, size_t len) {
    return wmwl_xwl_parse_display(raw, len);
}

/* Feed a split -displayfd write ("<digits>" then "\n", as Xwayland does) through
 * the same line accumulator as xwl_displayfd_cb. Returns the parsed display
 * number when the first chunk is incomplete and the second completes a valid
 * line; -1 when a chunk boundary or parse is wrong. */
int32_t wmwl_test_xwayland_displayfd_chunks(const uint8_t *first, size_t n1,
                                            const uint8_t *second, size_t n2) {
    char buf[32];
    size_t len = 0;
    int a = xwl_displayfd_accumulate(buf, &len, sizeof buf, (const char *)first, n1);
    if (a != 0) return -1;
    int b = xwl_displayfd_accumulate(buf, &len, sizeof buf, (const char *)second, n2);
    if (b != 1) return -1;
    int32_t num = wmwl_xwl_parse_display((const uint8_t *)buf, len);
    return num >= 0 ? num : -1;
}

/* --- XWayland hooks --- */

/* The reserved X11 display (:N), or -1 when none could be reserved. */
int32_t wmwl_x11_display(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    return h->xwl.display_number;
}

/* 1 once Xwayland is running and the XWM connection is established. */
int32_t wmwl_x11_ready(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    return h->xwl.ready ? 1 : 0;
}

/* Force Xwayland to start (normally the first connection on the reserved
 * sockets does this). */
int32_t wmwl_x11_start(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return 0;
    xwl_start(h);
    return 1;
}

/* Stop Xwayland and keep the display reservation for the next instance. */
int32_t wmwl_x11_stop(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    xwl_stop(h, 0);
    return 1;
}

/* Start Xwayland if needed and pump the loop until the XWM is ready. */
static int xwl_ensure_ready(WmwlHost *h, int timeout_ms) {
    if (h->xwl.ready) return 1;
    if (!h->xwl.available) return 0;
    xwl_start(h);
    uint64_t deadline = (uint64_t)now_ms() + (uint64_t)timeout_ms;
    while (!h->xwl.ready && (uint64_t)now_ms() < deadline) {
        wl_event_loop_dispatch(h->loop, 10);
        wl_display_flush_clients(h->display);
    }
    return h->xwl.ready;
}

/* Run a child with DISPLAY set to the XWayland display. `input` is fed on
 * stdin when non-NULL; up to `out_cap` bytes of stdout are returned in `out`
 * (the host loop is pumped while waiting so the clipboard bridge runs). */
static int xwl_run_child(WmwlHost *h, char *const argv[], const char *input, size_t input_len,
                         char *out, size_t out_cap) {
    int in[2] = { -1, -1 };
    int op[2] = { -1, -1 };
    if (input != NULL && pipe2(in, O_CLOEXEC) != 0) return -1;
    if (pipe2(op, O_CLOEXEC) != 0) {
        if (in[0] >= 0) { close(in[0]); close(in[1]); }
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (in[0] >= 0) { close(in[0]); close(in[1]); }
        close(op[0]); close(op[1]);
        return -1;
    }
    if (pid == 0) {
        if (input != NULL) { dup2(in[0], 0); close(in[0]); close(in[1]); }
        dup2(op[1], 1);
        close(op[0]);
        close(op[1]);
        char disp[32];
        snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
        setenv("DISPLAY", disp, 1);
        execvp(argv[0], argv);
        _exit(127);
    }
    if (input != NULL) {
        close(in[0]);
        if (input_len > 0) {
            ssize_t wr = write(in[1], input, input_len);
            (void)wr;
        }
        close(in[1]);
    }
    close(op[1]);
    size_t got = 0;
    uint64_t deadline = (uint64_t)now_ms() + 4000u;
    while (got < out_cap && (uint64_t)now_ms() < deadline) {
        struct pollfd pfds[2];
        pfds[0].fd = op[0];
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = wl_event_loop_get_fd(h->loop);
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int pr = poll(pfds, 2, 20);
        if (pr <= 0) continue;
        if (pfds[1].revents & POLLIN) wl_event_loop_dispatch(h->loop, 0);
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(op[0], out + got, out_cap - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
    }
    close(op[0]);
    int status = 0;
    for (int i = 0; i < 200; i++) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) { pid = -1; break; }
        usleep(10000);
    }
    if (pid > 0) { kill(pid, SIGTERM); waitpid(pid, NULL, 0); }
    return (int)got;
}

/* Clipboard bridge roundtrip: X11 -> Wayland (an xclip owner is pulled into
 * the WM-owned Wayland selection) and Wayland -> X11 (the WM selection is
 * served to an X11 requestor). Returns 1 on success, 0 on mismatch, -1 when
 * XWayland/xclip are unavailable. */
int32_t wmwl_test_xwayland_clipboard(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwl_ensure_ready(h, 5000)) return -1;

    /* X11 -> Wayland. -loops 1 makes the owner exit after one transfer. */
    char *set_argv[] = { (char *)"xclip", (char *)"-selection", (char *)"clipboard",
                        (char *)"-loops", (char *)"1", (char *)"-i", NULL };
    const char *x11_text = "from-x11";
    if (xwl_run_child(h, set_argv, x11_text, strlen(x11_text), NULL, 0) < 0) return -1;

    char mime[] = "text/plain;charset=utf-8";
    uint8_t buf[256];
    int32_t n = -1;
    for (int i = 0; i < 300 && n <= 0; i++) {
        wl_event_loop_dispatch(h->loop, 10);
        h->xwl.sel_check_x11 = 1;
        xwl_process_pending(h);
        n = wmwl_selection_read(handle, 0, (const uint8_t *)mime, strlen(mime), buf, sizeof buf);
    }
    NESTED_DEBUG("clip x11->wl n=%d data=%.*s\n", (int)n, n > 0 ? (int)n : 0, (const char *)buf);
    if (n != (int32_t)strlen(x11_text) || memcmp(buf, x11_text, (size_t)n) != 0) return 0;

    /* Wayland -> X11: own the WM clipboard, let the bridge take X11, read it
     * back with an X11 client. */
    const char *wl_text = "from-wayland";
    if (!wmwl_selection_write(handle, 0, (const uint8_t *)mime, strlen(mime),
                              (const uint8_t *)wl_text, strlen(wl_text))) return 0;
    h->xwl.sel_push_wayland = 1;
    xwl_process_pending(h);
    char out[64];
    memset(out, 0, sizeof out);
    char *get_argv[] = { (char *)"xclip", (char *)"-selection", (char *)"clipboard",
                        (char *)"-o", NULL };
    int got = xwl_run_child(h, get_argv, NULL, 0, out, sizeof out - 1);
    NESTED_DEBUG("clip wl->x11 got=%d data=%.*s\n", got, got > 0 ? got : 0, out);
    if (got != (int)strlen(wl_text) || memcmp(out, wl_text, (size_t)got) != 0) return 0;
    return 1;
}

/* Seat routing to an X11 client: an xev window is mapped and focused through
 * the WM path, a pointer motion and a key are injected through the nested
 * seat, and the X11 client must report EnterNotify and KeyPress. Returns 1 on
 * success, 0 when the events did not arrive, -1 when XWayland is unavailable.
 */
int32_t wmwl_test_xwayland_input(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwl_ensure_ready(h, 5000)) return -1;
    int op[2];
    if (pipe2(op, O_CLOEXEC) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) { close(op[0]); close(op[1]); return 0; }
    if (pid == 0) {
        dup2(op[1], 1);
        close(op[0]);
        close(op[1]);
        char disp[32];
        snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
        setenv("DISPLAY", disp, 1);
        /* -oL: xev's stdout is a pipe, unbuffer it per line. */
        execlp("stdbuf", "stdbuf", "-oL", "xev", "-name", "xevtest",
               "-geometry", "200x120+30+30", (char *)NULL);
        _exit(127);
    }
    close(op[1]);
    fcntl(op[0], F_SETFL, O_NONBLOCK);

    XwlWindow *w = NULL;
    uint64_t deadline = (uint64_t)now_ms() + 5000u;
    while (w == NULL && (uint64_t)now_ms() < deadline) {
        wl_event_loop_dispatch(h->loop, 10);
        for (int i = 0; i < h->xwl.win_count; i++) {
            XwlWindow *c = &h->xwl.wins[i];
            /* The newest managed window is xev's: WM_CLASS may only appear
             * after the MapRequest, and this test owns a fresh host. */
            if (c->managed) w = c;
        }
    }
    int ok = 0;
    if (w != NULL) {
        xwl_configure_win(h, w, 30, 30, 200, 120);
        xwl_map_win(h, w);
        xwl_focus_win(h, w);
        /* The wl_surface association arrives asynchronously (serial client
         * message), and the client's first buffer later still; input can only
         * be routed once both exist. */
        uint64_t adeadline = (uint64_t)now_ms() + 3000u;
        while ((w->surface == NULL || w->surface->buffer == NULL)
               && (uint64_t)now_ms() < adeadline) {
            wl_event_loop_dispatch(h->loop, 10);
        }
        NESTED_DEBUG("xev surface=%p buffer=%p\n", (void *)w->surface,
                     w->surface != NULL ? (void *)w->surface->buffer : NULL);
        if (w->surface != NULL) {
            xwl_focus_win(h, w);
            host_pointer_motion(h, 60, 60);
            host_key(h, 38 /* KEY_A */, 1);
            host_key(h, 38, 0);
            wl_display_flush_clients(h->display);
            xcb_query_pointer_reply_t *qp = xcb_query_pointer_reply(h->xwl.conn,
                xcb_query_pointer(h->xwl.conn, h->xwl.root), NULL);
            if (qp != NULL) {
                NESTED_DEBUG("x pointer %d,%d child=%u\n", (int)qp->root_x, (int)qp->root_y, (unsigned)qp->child);
                free(qp);
            }
            xcb_get_input_focus_reply_t *fp = xcb_get_input_focus_reply(h->xwl.conn,
                xcb_get_input_focus(h->xwl.conn), NULL);
            if (fp != NULL) {
                NESTED_DEBUG("x focus=%u want=%u\n", (unsigned)fp->focus, (unsigned)w->xid);
                free(fp);
            }
        }

        char out[4096];
        size_t got = 0;
        deadline = (uint64_t)now_ms() + 3000u;
        while (got < sizeof out - 1 && (uint64_t)now_ms() < deadline) {
            wl_event_loop_dispatch(h->loop, 10);
            wl_display_flush_clients(h->display);
            ssize_t n = read(op[0], out + got, sizeof out - 1 - got);
            if (n > 0) got += (size_t)n;
            else usleep(5000);
        }
        out[got] = 0;
        NESTED_DEBUG("xev reported: %s\n", out);
        if (strstr(out, "EnterNotify") != NULL && strstr(out, "KeyPress") != NULL) ok = 1;
    }
    close(op[0]);
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    return ok;
}

/* Override-redirect X11 menu focus: an override window with a launcher class
 * takes the seat keyboard (wl_keyboard.enter to Xwayland) and the X input
 * focus, receives an injected key, and releases both when destroyed.
 * Returns 1 on success, 0 on mismatch, -1 without XWayland. */
int32_t wmwl_test_xwayland_overlay(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwl_ensure_ready(h, 5000)) return -1;
    char disp[32];
    snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
    int screen = 0;
    xcb_connection_t *cc = xcb_connect(disp, &screen);
    if (cc == NULL || xcb_connection_has_error(cc)) {
        if (cc != NULL) xcb_disconnect(cc);
        return -1;
    }
    int32_t rc = 0;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(cc)).data;
    if (scr == NULL) goto out;
    xcb_window_t xid = xcb_generate_id(cc);
    uint32_t values[2];
    values[0] = 1u; /* override-redirect */
    values[1] = XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE;
    xcb_create_window(cc, XCB_COPY_FROM_PARENT, xid, scr->root, 10, 10, 240, 120, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                      XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, values);
    xcb_intern_atom_reply_t *ar = xcb_intern_atom_reply(cc,
        xcb_intern_atom(cc, 0, 8, "WM_CLASS"), NULL);
    if (ar == NULL) goto out;
    xcb_atom_t wm_class = ar->atom;
    free(ar);
    /* NUL-separated instance\0class, exactly what XWM's app_id picks up. */
    const char klass[] = "instantmenu\0instantmenu";
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, xid, wm_class, XCB_ATOM_STRING, 8,
                        (uint32_t)(sizeof klass - 1u), klass);
    xcb_map_window(cc, xid);
    xcb_flush(cc);

    int focused = 0;
    uint64_t deadline = (uint64_t)now_ms() + 3000u;
    while ((uint64_t)now_ms() < deadline && !focused) {
        wl_event_loop_dispatch(h->loop, 10);
        focused = h->xwl_kbd_id != 0;
    }
    int xfocus = 0;
    if (focused) {
        xcb_get_input_focus_reply_t *fr =
            xcb_get_input_focus_reply(cc, xcb_get_input_focus(cc), NULL);
        if (fr != NULL) { xfocus = fr->focus == xid; free(fr); }
    }
    int got_key = 0;
    if (focused) {
        host_key(h, 38 /* KEY_A */, 1);
        wl_display_flush_clients(h->display);
        deadline = (uint64_t)now_ms() + 2000u;
        while ((uint64_t)now_ms() < deadline && !got_key) {
            wl_event_loop_dispatch(h->loop, 10);
            wl_display_flush_clients(h->display);
            xcb_generic_event_t *ge;
            while ((ge = xcb_poll_for_event(cc)) != NULL) {
                if ((ge->response_type & 0x7Fu) == XCB_KEY_PRESS) got_key = 1;
                free(ge);
            }
        }
        host_key(h, 38, 0);
    }
    xcb_destroy_window(cc, xid);
    xcb_flush(cc);
    deadline = (uint64_t)now_ms() + 2000u;
    while ((uint64_t)now_ms() < deadline && h->xwl_kbd_id != 0) wl_event_loop_dispatch(h->loop, 10);
    int cleared = h->xwl_kbd_id == 0;
    NESTED_DEBUG("overlay focus=%d xfocus=%d key=%d cleared=%d\n", focused, xfocus, got_key, cleared);
    rc = (focused && xfocus && got_key && cleared) ? 1 : 0;
out:
    xcb_disconnect(cc);
    return rc;
}

/* Send one X11 ClientMessage to root with SubstructureRedirect|Notify so the
 * XWM receives it exactly like a real EWMH client, with an explicit event
 * window. Returns 1 on delivery, 0 on mismatch, -1 when the XWM is not up. */
int32_t wmwl_test_xwayland_send_root_message(uint64_t handle, uint32_t window,
                                             const uint8_t *kind, size_t kind_len,
                                             uint32_t d0, uint32_t d1, uint32_t d2,
                                             uint32_t d3) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available || !h->xwl.ready || kind == NULL || kind_len == 0) {
        return -1;
    }
    char disp[32];
    snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
    int screen = 0;
    xcb_connection_t *cc = xcb_connect(disp, &screen);
    if (cc == NULL || xcb_connection_has_error(cc)) {
        if (cc != NULL) xcb_disconnect(cc);
        return -1;
    }
    int32_t rc = 0;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(cc)).data;
    xcb_intern_atom_reply_t *ar = xcb_intern_atom_reply(cc,
        xcb_intern_atom(cc, 0, (uint16_t)kind_len, (const char *)kind), NULL);
    if (scr != NULL && ar != NULL) {
        xcb_client_message_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.response_type = XCB_CLIENT_MESSAGE;
        ev.format = 32;
        ev.window = (xcb_window_t)window;
        ev.type = ar->atom;
        ev.data.data32[0] = d0;
        ev.data.data32[1] = d1;
        ev.data.data32[2] = d2;
        ev.data.data32[3] = d3;
        uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
        xcb_send_event(cc, 0, scr->root, mask, (const char *)&ev);
        xcb_flush(cc);
        xcb_get_input_focus_reply_t *fr =
            xcb_get_input_focus_reply(cc, xcb_get_input_focus(cc), NULL);
        if (fr != NULL) { rc = 1; free(fr); }
    }
    if (ar != NULL) free(ar);
    xcb_disconnect(cc);
    return rc;
}

/* Stop Xwayland and start it again on the same reservation: the display stays
 * reserved across server instances. Returns 1 when the second instance is
 * ready on the same display, 0 otherwise, -1 without a reservation. */
int32_t wmwl_test_xwayland_restart(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwl_ensure_ready(h, 5000)) return 0;
    int first = h->xwl.display_number;
    xwl_stop(h, 0);
    if (h->xwl.ready) return 0;
    if (!xwl_ensure_ready(h, 5000)) return 0;
    return h->xwl.display_number == first ? 1 : 0;
}

