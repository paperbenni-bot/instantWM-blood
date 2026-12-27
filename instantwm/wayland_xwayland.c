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
 * bytes) and Blood owns the policy. Blood defaults are valid before host initialization.
 * Passing NULL resets an override to the corresponding default. */
typedef int32_t (*XwlOverrideFocusFn)(const uint8_t *app_id, size_t len);
typedef uint64_t (*XwlNetWmStateFn)(uint32_t action, uint32_t first, uint32_t second,
    uint32_t modal_atom, uint32_t max_vert_atom, uint32_t max_horz_atom,
    uint32_t fullscreen_atom);
typedef uint64_t (*XwlWmStateStepFn)(uint32_t current, uint32_t ev);
typedef uint32_t (*XwlPropsFlagsFn)(uint32_t mapped, uint32_t configured,
    uint32_t fullscreen, uint32_t maximized_v, uint32_t maximized_h,
    uint32_t transient, uint32_t activated);

extern int32_t wmwl_xwl_override_focus(const uint8_t *app_id, size_t len);
extern uint64_t wmwl_xwl_net_wm_state(uint32_t action, uint32_t first, uint32_t second,
    uint32_t modal_atom, uint32_t max_vert_atom, uint32_t max_horz_atom,
    uint32_t fullscreen_atom);
extern uint64_t wmwl_xwl_wm_state_step(uint32_t current, uint32_t ev);
extern uint32_t wmwl_xwl_props_flags(uint32_t mapped, uint32_t configured,
    uint32_t fullscreen, uint32_t maximized_v, uint32_t maximized_h,
    uint32_t transient, uint32_t activated);
extern int32_t wmwl_xwl_parse_display(const uint8_t *raw, size_t len);

/* Shared XWM policy transitions (backend/xwayland_xwm.blood). */
extern void wmwl_xwl_policy_init(XwlWindowPolicy *state);
extern uint64_t wmwl_xwl_surface_set_serial(XwlSurfaceAssocState *state, uint32_t lo, uint32_t hi);
extern uint32_t wmwl_xwl_surface_commit_serial(XwlSurfaceAssocState *state);
extern uint32_t wmwl_xwl_surface_has_serial(const XwlSurfaceAssocState *state);
extern uint32_t wmwl_xwl_serial_match(const XwlSurfaceAssocState *surface,
                                      uint64_t window_serial, uint32_t window_valid);
extern uint32_t wmwl_xwl_window_serial_step(XwlWindowPolicy *state, uint64_t serial);
extern uint32_t wmwl_xwl_associate_step(XwlWindowPolicy *state, uint32_t surface_matched,
                                        uint32_t surface_id_zero);
extern void wmwl_xwl_surface_detach_step(XwlWindowPolicy *state);
extern void wmwl_xwl_wm_state_observe(XwlWindowPolicy *state, uint32_t value);
extern uint32_t wmwl_xwl_create_step(XwlWindowPolicy *state, uint32_t override_redirect);
extern uint32_t wmwl_xwl_map_request_step(XwlWindowPolicy *state, uint32_t override_redirect);
extern uint32_t wmwl_xwl_map_notify_step(XwlWindowPolicy *state);
extern uint32_t wmwl_xwl_unmap_notify_step(XwlWindowPolicy *state);
extern uint32_t wmwl_xwl_destroy_notify_step(XwlWindowPolicy *state);
extern uint32_t wmwl_xwl_stop_window_step(XwlWindowPolicy *state);
extern uint32_t wmwl_xwl_map_step(XwlWindowPolicy *state);
extern uint32_t wmwl_xwl_unmap_step(XwlWindowPolicy *state);
extern uint32_t wmwl_xwl_configure_request_step(XwlWindowPolicy *state);
extern uint32_t wmwl_xwl_configure_request_action(uint32_t managed);
extern int32_t wmwl_xwl_clamp_i16(int32_t value);
extern int32_t wmwl_xwl_clamp_u16_nonzero(int32_t value);
extern int32_t wmwl_xwl_clamp_border(int32_t value);
extern uint32_t wmwl_xwl_fullscreen_step(XwlWindowPolicy *state, uint32_t on);
extern uint32_t wmwl_xwl_maximized_step(XwlWindowPolicy *state, uint32_t vert, uint32_t horz);
extern uint32_t wmwl_xwl_overlay_focus_step(const XwlWindowPolicy *state,
                                            uint32_t surface_present, uint32_t launcher,
                                            uint32_t session_locked);
extern uint32_t wmwl_xwl_overlay_unfocus_step(uint32_t surface_present,
                                              uint32_t kbd_matches_surface);
extern uint32_t wmwl_xwl_surface_gone_kbd_step(uint32_t kbd_matches);
extern uint32_t wmwl_xwl_focus_win_step(uint32_t surface_present,
                                        uint32_t overlay_kbd_active,
                                        uint32_t overlay_matches_surface,
                                        uint32_t session_locked);
extern uint32_t wmwl_xwl_focus_in_step(uint32_t own_request, uint32_t window_present,
                                       uint32_t managed);
extern uint64_t wmwl_xwl_property_plan(uint32_t atom, uint32_t wl_surface_id,
                                       uint32_t wm_state_atom, uint32_t wm_name,
                                       uint32_t net_wm_name, uint32_t wm_class,
                                       uint32_t transient_for, uint32_t normal_hints,
                                       uint32_t net_wm_state, uint32_t managed,
                                       uint32_t map_requested);
extern uint32_t wmwl_xwl_title_pick(const uint8_t *first, size_t first_len,
                                    const uint8_t *second, size_t second_len,
                                    uint8_t *out, size_t out_len);
extern uint32_t wmwl_xwl_wm_class_pick(const uint8_t *raw, size_t raw_len,
                                       uint8_t *out, size_t out_len);
extern uint32_t wmwl_xwl_normal_hints(uint32_t flags, uint32_t word5, uint32_t word6,
                                      uint32_t word7, uint32_t word8,
                                      XwlSizeHints *out);
extern uint32_t wmwl_xwl_net_wm_state_props(const uint32_t *atoms, size_t atoms_len,
                                            uint32_t fullscreen_atom, uint32_t max_vert_atom,
                                            uint32_t max_horz_atom, XwlWindowPolicy *state);
extern uint32_t wmwl_xwl_parent_id(uint32_t parent_xid, uint32_t parent_found,
                                   uint32_t parent_id);
extern uint32_t wmwl_xwl_assemble_props_flags(uint32_t mapped, uint32_t configured,
                                              uint32_t fullscreen, uint32_t max_v,
                                              uint32_t max_h, uint32_t transient,
                                              uint32_t activated, uint32_t has_desktop);
extern void wmwl_xwl_desktop_hint_step(XwlWindowPolicy *state, uint32_t present,
                                       uint32_t value);
extern uint64_t wmwl_xwl_net_wm_state_action(uint32_t current, uint32_t action);
extern uint64_t wmwl_xwl_net_wm_state_request(uint32_t action, uint32_t first,
                                              uint32_t second, uint32_t modal,
                                              uint32_t max_vert, uint32_t max_horz,
                                              uint32_t fullscreen);
extern uint32_t wmwl_xwl_net_wm_state_list_update(const uint32_t *existing,
                                                  size_t existing_len, uint32_t atom,
                                                  uint32_t on, uint32_t *out,
                                                  size_t out_len);
extern void wmwl_xwl_clipboard_init(XwlClipboardState *state);
extern uint32_t wmwl_xwl_clipboard_notify_wayland(XwlClipboardState *state, uint32_t cleared);
extern uint32_t wmwl_xwl_clipboard_check_x11(XwlClipboardState *state, uint32_t owner_xid,
                                             uint32_t self_xid);
extern uint32_t wmwl_xwl_clipboard_push(XwlClipboardState *state, uint32_t has_data,
                                        uint32_t self_xid);
extern uint32_t wmwl_xwl_clipboard_pending_step(XwlClipboardState *state, uint32_t ready);
extern void wmwl_xwl_clipboard_data_clear(XwlClipboardState *state);
extern void wmwl_xwl_clipboard_ready(XwlClipboardState *state, uint32_t self_xid);
extern void wmwl_xwl_clipboard_schedule_check(XwlClipboardState *state);
extern void wmwl_xwl_displayfd_init(XwlDisplayFdState *state);
extern int32_t wmwl_xwl_displayfd_accumulate(XwlDisplayFdState *state,
                                             const uint8_t *data, size_t data_len);
extern int32_t wmwl_xwl_displayfd_chunks(const uint8_t *first, size_t n1,
                                         const uint8_t *second, size_t n2,
                                         uint8_t *out, size_t out_len);
extern uint32_t wmwl_xwl_reserve_limit(void);
extern uint32_t wmwl_xwl_stale_lock_keep(int64_t pid, uint32_t alive);
extern uint32_t wmwl_xwl_display_lock_path(uint32_t n, uint8_t *out, size_t out_len);
extern uint32_t wmwl_xwl_display_socket_path(uint32_t n, uint8_t *out, size_t out_len);
extern uint32_t wmwl_xwl_display_env(uint32_t n, uint8_t *out, size_t out_len);

_Static_assert(sizeof(XwlSurfaceAssocState) == 24, "XwlSurfaceAssocState layout");
_Static_assert(sizeof(XwlWindowPolicy) == 64, "XwlWindowPolicy layout");
_Static_assert(sizeof(XwlClipboardState) == 24, "XwlClipboardState layout");
_Static_assert(sizeof(XwlDisplayFdState) == 40, "XwlDisplayFdState layout");
_Static_assert(sizeof(XwlSizeHints) == 16, "XwlSizeHints layout");

static void xwl_apply_window_actions(WmwlHost *h, XwlWindow *w, uint32_t actions);
static void xwl_apply_surface_association(WmwlHost *h, XwlWindow *w, WmwlSurface *s);
static void xwl_overlay_focus(WmwlHost *h, XwlWindow *w);
static void xwl_surface_show(WmwlHost *h, XwlWindow *w);
static void xwl_surface_place(WmwlHost *h, XwlWindow *w);
static void xwl_surface_hide(WmwlHost *h, XwlWindow *w);
static WmwlSurface *xwl_surface_for_serial(WmwlHost *h, uint64_t serial);
static void xwl_refresh_geometry(WmwlHost *h, XwlWindow *w);
static void xwl_refresh_props(WmwlHost *h, XwlWindow *w);
static void xwl_configure_x_window(WmwlHost *h, XwlWindow *w);
static void xwl_write_wm_state(WmwlHost *h, XwlWindow *w);

static XwlOverrideFocusFn g_wmwl_xwl_override_focus = wmwl_xwl_override_focus;
static XwlNetWmStateFn g_wmwl_xwl_net_wm_state = wmwl_xwl_net_wm_state;
static XwlWmStateStepFn g_wmwl_xwl_wm_state_step = wmwl_xwl_wm_state_step;
static XwlPropsFlagsFn g_wmwl_xwl_props_flags = wmwl_xwl_props_flags;

void wmwl_set_xwayland_hooks(XwlOverrideFocusFn override_focus,
                             XwlNetWmStateFn net_wm_state,
                             XwlWmStateStepFn wm_state_step,
                             XwlPropsFlagsFn props_flags) {
    g_wmwl_xwl_override_focus = override_focus ? override_focus : wmwl_xwl_override_focus;
    g_wmwl_xwl_net_wm_state = net_wm_state ? net_wm_state : wmwl_xwl_net_wm_state;
    g_wmwl_xwl_wm_state_step = wm_state_step ? wm_state_step : wmwl_xwl_wm_state_step;
    g_wmwl_xwl_props_flags = props_flags ? props_flags : wmwl_xwl_props_flags;
}

static xcb_atom_t g_xwl_modal_atom = XCB_ATOM_NONE;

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
    wmwl_xwl_policy_init(&w->policy);
    w->xid = xid;
    w->id = h->next_win++;
    return w;
}

static void xwl_win_remove(WmwlHost *h, XwlWindow *w, int clear_surface_id) {
    if (clear_surface_id && w->surface != NULL && w->surface->id == w->id) w->surface->id = 0;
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
    uint32_t acts = wmwl_xwl_surface_gone_kbd_step(
        s != NULL && h->xwl_kbd_id == s->id ? 1u : 0u);
    if ((acts & XWL_OVERLAY_ACT_CLEAR_KBD) != 0u) {
        /* An override-redirect menu surface died with the keyboard focus on
         * it: hand the seat back before the id disappears. */
        h->xwl_kbd_id = 0;
        if ((acts & XWL_OVERLAY_ACT_KBD_UPDATE) != 0u) keyboard_focus_update(h);
    }
    for (int i = 0; i < h->xwl.win_count; i++) {
        if (h->xwl.wins[i].surface == s) {
            h->xwl.wins[i].surface = NULL;
            wmwl_xwl_surface_detach_step(&h->xwl.wins[i].policy);
        }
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
    uint64_t pending = wmwl_xwl_surface_set_serial(&s->xwl_assoc, serial_lo, serial_hi);
    NESTED_DEBUG("xws set_serial %llx on surface id=%u\n", (unsigned long long)pending, (unsigned)s->id);
}

static const struct xwayland_surface_v1_interface xwayland_surface_impl = {
    .destroy = wmwl_resource_release,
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

static const struct xwayland_shell_v1_interface xwayland_shell_impl = {
    .destroy = wmwl_resource_release,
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
        if (wmwl_xwl_serial_match(&s->xwl_assoc, serial, 1u) != 0u) return s;
    }
    return NULL;
}

static void xwl_apply_surface_association(WmwlHost *h, XwlWindow *w, WmwlSurface *s) {
    if (s == NULL) return;
    uint32_t acts = wmwl_xwl_associate_step(&w->policy, 1u, s->id == 0 ? 1u : 0u);
    if ((acts & XWL_ASSOC_ACT_BIND) != 0u) w->surface = s;
    if ((acts & XWL_ASSOC_ACT_SET_SURFACE_ID) != 0u && s->id == 0) s->id = w->id;
    if ((acts & XWL_ASSOC_ACT_SHOW) != 0u) xwl_surface_show(h, w);
    else if ((acts & XWL_ASSOC_ACT_PLACE) != 0u) xwl_surface_place(h, w);
    if ((acts & XWL_ASSOC_ACT_OVERLAY_FOCUS) != 0u) xwl_overlay_focus(h, w);
}

/* Called when a serial is committed on the Wayland side. */
void xwl_surface_serial_committed(WmwlHost *h, WmwlSurface *s) {
    if (wmwl_xwl_surface_has_serial(&s->xwl_assoc) == 0u) return;
    for (int i = 0; i < h->xwl.win_count; i++) {
        XwlWindow *w = &h->xwl.wins[i];
        if (w->surface != NULL) continue;
        if (wmwl_xwl_serial_match(&s->xwl_assoc, w->policy.serial,
                                  w->policy.serial_valid) == 0u) continue;
        xwl_apply_surface_association(h, w, s);
        return;
    }
}

/* Called when WL_SURFACE_SERIAL arrives on the X11 side. */
static void xwl_window_serial_set(WmwlHost *h, XwlWindow *w, uint64_t serial) {
    uint32_t acts = wmwl_xwl_window_serial_step(&w->policy, serial);
    if ((acts & XWL_SERIAL_ACT_LOOKUP_SURFACE) == 0u) return;
    WmwlSurface *s = xwl_surface_for_serial(h, w->policy.serial);
    if (s == NULL) return;
    xwl_apply_surface_association(h, w, s);
}

static void xwl_write_wm_state(WmwlHost *h, XwlWindow *w) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return;
    uint32_t data[2] = { w->policy.wm_state, 0 };
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, w->xid, x->atoms[XWL_A_WM_STATE],
                        x->atoms[XWL_A_WM_STATE], 32, 2, data);
    xwl_net_wm_state_update(h, w, x->atoms[XWL_A_NET_WM_STATE_HIDDEN],
                            w->policy.wm_state == XWL_WM_STATE_ICONIC ? 1 : 0);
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

/* Text property into `out` (NUL terminated). Returns the copied byte count
 * (0 when absent or empty). WM_NAME may be STRING/latin-1; bytes are copied
 * as-is and the policy decode runs in backend/xwayland_xwm.blood. */
static int xwl_get_text_prop(WmwlHost *h, xcb_window_t xid, xcb_atom_t prop, char *out, size_t cap) {
    if (cap == 0) return 0;
    out[0] = 0;
    xcb_get_property_cookie_t c = xcb_get_property(h->xwl.conn, 0, xid, prop,
                                                  XCB_GET_PROPERTY_TYPE_ANY, 0, 256);
    xcb_get_property_reply_t *r = xcb_get_property_reply(h->xwl.conn, c, NULL);
    if (r == NULL) return 0;
    int len = xcb_get_property_value_length(r);
    int copied = 0;
    if (len > 0) {
        size_t n = (size_t)len < cap - 1 ? (size_t)len : cap - 1;
        memcpy(out, xcb_get_property_value(r), n);
        out[n] = 0;
        copied = (int)n;
    }
    free(r);
    return copied;
}

static void xwl_refresh_props(WmwlHost *h, XwlWindow *w) {
    Xwl *x = &h->xwl;
    char title_net[256];
    char title_wm[256];
    title_wm[0] = 0;
    int net_len = xwl_get_text_prop(h, w->xid, x->atoms[XWL_A_NET_WM_NAME],
                                    title_net, sizeof title_net);
    int wm_len = 0;
    if (net_len == 0) {
        wm_len = xwl_get_text_prop(h, w->xid, x->atoms[XWL_A_WM_NAME],
                                   title_wm, sizeof title_wm);
    }
    wmwl_xwl_title_pick((const uint8_t *)title_net, (size_t)net_len,
                        (const uint8_t *)title_wm, (size_t)wm_len,
                        (uint8_t *)w->title, sizeof w->title);

    w->app_id[0] = 0;
    char klass[256];
    int klass_len = xwl_get_text_prop(h, w->xid, x->atoms[XWL_A_WM_CLASS],
                                      klass, sizeof klass);
    if (klass_len > 0) {
        wmwl_xwl_wm_class_pick((const uint8_t *)klass, (size_t)klass_len,
                               (uint8_t *)w->app_id, sizeof w->app_id);
    }

    w->parent_xid = 0;
    xwl_get_window_prop(h, w->xid, x->atoms[XWL_A_WM_TRANSIENT_FOR], &w->parent_xid);
    w->pid = 0;
    xwl_get_cardinal(h, w->xid, x->atoms[XWL_A_NET_WM_PID], &w->pid);
    w->startup_id[0] = 0;
    xwl_get_text_prop(h, w->xid, x->atoms[XWL_A_NET_STARTUP_ID],
                      w->startup_id, sizeof w->startup_id);

    /* _NET_WM_DESKTOP presence matters: absent keeps normal placement, an
     * explicit 0 selects desktop 0 (Rust has_explicit_net_wm_desktop). */
    uint32_t desktop = 0;
    int have_desktop = xwl_get_cardinal(h, w->xid, x->atoms[XWL_A_NET_WM_DESKTOP], &desktop);
    wmwl_xwl_desktop_hint_step(&w->policy, have_desktop ? 1u : 0u, desktop);

    w->min_w = w->min_h = w->max_w = w->max_h = 0;
    xcb_get_property_cookie_t hc = xcb_get_property(x->conn, 0, w->xid,
                                                   x->atoms[XWL_A_WM_NORMAL_HINTS],
                                                   XCB_ATOM_WM_SIZE_HINTS, 0, 18);
    xcb_get_property_reply_t *hr = xcb_get_property_reply(x->conn, hc, NULL);
    if (hr != NULL) {
        if (hr->format == 32 && xcb_get_property_value_length(hr) >= 9 * 4) {
            const uint32_t *v = xcb_get_property_value(hr);
            XwlSizeHints hints;
            memset(&hints, 0, sizeof hints);
            wmwl_xwl_normal_hints(v[0], v[5], v[6], v[7], v[8], &hints);
            w->min_w = hints.min_w;
            w->min_h = hints.min_h;
            w->max_w = hints.max_w;
            w->max_h = hints.max_h;
        }
        free(hr);
    }

    /* _NET_WM_STATE: remember fullscreen/maximized for the props snapshot. */
    xcb_get_property_cookie_t sc = xcb_get_property(x->conn, 0, w->xid,
                                                   x->atoms[XWL_A_NET_WM_STATE],
                                                   XCB_ATOM_ATOM, 0, 16);
    xcb_get_property_reply_t *sr = xcb_get_property_reply(x->conn, sc, NULL);
    if (sr != NULL) {
        int n = xcb_get_property_value_length(sr) / 4;
        const uint32_t *atoms = xcb_get_property_value(sr);
        wmwl_xwl_net_wm_state_props(atoms, n > 0 ? (size_t)n : 0u,
            x->atoms[XWL_A_NET_WM_STATE_FULLSCREEN],
            x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_VERT],
            x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_HORZ], &w->policy);
        free(sr);
    } else {
        const uint32_t empty = 0u;
        wmwl_xwl_net_wm_state_props(&empty, 0u,
            x->atoms[XWL_A_NET_WM_STATE_FULLSCREEN],
            x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_VERT],
            x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_HORZ], &w->policy);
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
    w->policy.presentation_hidden = 0;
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
    return g_wmwl_xwl_override_focus((const uint8_t *)w->app_id, strlen(w->app_id)) != 0;
}

static void xwl_overlay_focus(WmwlHost *h, XwlWindow *w) {
    int locked = h->session_lock != NULL && h->session_lock->active;
    uint32_t acts = wmwl_xwl_overlay_focus_step(&w->policy, w->surface != NULL ? 1u : 0u,
                                                xwl_is_launcher(w) ? 1u : 0u,
                                                locked ? 1u : 0u);
    if ((acts & XWL_OVERLAY_ACT_SET_KBD) == 0u || w->surface == NULL) return;
    if ((acts & XWL_OVERLAY_ACT_SET_KBD) != 0u) h->xwl_kbd_id = w->surface->id;
    if ((acts & XWL_OVERLAY_ACT_X_FOCUS) != 0u) xwl_set_input_focus(h, w->xid);
    if ((acts & XWL_OVERLAY_ACT_KBD_UPDATE) != 0u) keyboard_focus_update(h);
}

/* Drop the overlay seat focus and hand X focus back to the WM selection. */
static void xwl_overlay_unfocus(WmwlHost *h, XwlWindow *w) {
    WmwlSurface *s = w->surface;
    uint32_t acts = wmwl_xwl_overlay_unfocus_step(
        s != NULL ? 1u : 0u, s != NULL && h->xwl_kbd_id == s->id ? 1u : 0u);
    if (acts == XWL_OVERLAY_ACT_NONE) return;
    if ((acts & XWL_OVERLAY_ACT_CLEAR_KBD) != 0u) h->xwl_kbd_id = 0;
    if ((acts & XWL_OVERLAY_ACT_KBD_UPDATE) != 0u) keyboard_focus_update(h);
    if ((acts & XWL_OVERLAY_ACT_X_FOCUS_NONE) != 0u) xwl_set_input_focus(h, XCB_NONE);
    if ((acts & XWL_OVERLAY_ACT_RESTORE_X_FOCUS) != 0u && h->focused != NULL) {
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
    w->policy.presentation_hidden = 0;
    s->wm_mapped = 0;
    focus_clear_if(h, s);
    mark_dirty(h);
}

static void xwl_associate(WmwlHost *h, XwlWindow *w) {
    if (w->surface != NULL || w->policy.associated != 0u) return;
    WmwlSurface *s = xwl_surface_for_xid(h, w->xid);
    if (s == NULL && w->policy.serial_valid) s = xwl_surface_for_serial(h, w->policy.serial);
    NESTED_DEBUG("xwl associate xid=%u surface=%p\n", (unsigned)w->xid, (void *)s);
    if (s == NULL) return;
    xwl_apply_surface_association(h, w, s);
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

/* Apply the policy action mask from backend/xwayland_xwm.blood in the same
 * order as the original host handlers: map-state writes precede XMapWindow,
 * unmap requests precede WM_STATE Iconic, and window removal is last. */
static void xwl_apply_window_actions(WmwlHost *h, XwlWindow *w, uint32_t actions) {
    Xwl *x = &h->xwl;
    if (actions == XWL_WIN_ACT_NONE) return;
    if ((actions & XWL_WIN_ACT_SELECT_EVENTS) != 0u) xwl_select_window_events(h, w->xid);
    if ((actions & XWL_WIN_ACT_REFRESH_GEOMETRY) != 0u) xwl_refresh_geometry(h, w);
    if ((actions & XWL_WIN_ACT_REFRESH_PROPS) != 0u) xwl_refresh_props(h, w);
    if ((actions & XWL_WIN_ACT_ASSOCIATE) != 0u) xwl_associate(h, w);
    if ((actions & XWL_WIN_ACT_CONFIGURE_X) != 0u) xwl_configure_x_window(h, w);
    if ((actions & XWL_WIN_ACT_UNMAP_X) != 0u && x->conn != NULL) {
        xcb_unmap_window(x->conn, w->xid);
    }
    if ((actions & XWL_WIN_ACT_WM_STATE_WRITE) != 0u) xwl_write_wm_state(h, w);
    if ((actions & XWL_WIN_ACT_MAP_X) != 0u && x->conn != NULL) {
        xcb_map_window(x->conn, w->xid);
    }
    if ((actions & XWL_WIN_ACT_SURFACE_HIDE) != 0u) xwl_surface_hide(h, w);
    if ((actions & XWL_WIN_ACT_SURFACE_SHOW) != 0u) xwl_surface_show(h, w);
    else if ((actions & XWL_WIN_ACT_SURFACE_PLACE) != 0u) xwl_surface_place(h, w);
    if ((actions & XWL_WIN_ACT_OVERLAY_FOCUS) != 0u) xwl_overlay_focus(h, w);
    if ((actions & XWL_WIN_ACT_FOCUS) != 0u) xwl_focus_win(h, w);
    if ((actions & XWL_WIN_ACT_PUSH_MAP_REQUEST) != 0u) {
        WmwlEvent ev = event_new(WM_EVENT_MAP_REQUEST, w->id);
        ev.x = w->x;
        ev.y = w->y;
        ev.w = w->w;
        ev.h = w->h;
        push_event(h, ev);
    }
    if ((actions & XWL_WIN_ACT_PUSH_EXPOSE) != 0u) {
        push_event(h, event_new(WM_EVENT_EXPOSE, w->id));
    }
    if ((actions & XWL_WIN_ACT_PUSH_UNMAP_NOTIFY) != 0u) {
        WmwlEvent ev = event_new(WM_EVENT_UNMAP_NOTIFY, w->id);
        ev.mode = 0; /* client initiated */
        push_event(h, ev);
    }
    if ((actions & XWL_WIN_ACT_PUSH_DESTROY_NOTIFY) != 0u) {
        push_event(h, event_new(WM_EVENT_DESTROY_NOTIFY, w->id));
    }
    if ((actions & XWL_WIN_ACT_FLUSH) != 0u && x->conn != NULL) xcb_flush(x->conn);
    if ((actions & XWL_WIN_ACT_REMOVE) != 0u) {
        int clear_id = (actions & XWL_WIN_ACT_CLEAR_SURFACE_ID) != 0u;
        xwl_win_remove(h, w, clear_id);
    }
}

static void xwl_configure_x_window(WmwlHost *h, XwlWindow *w) {
    Xwl *x = &h->xwl;
    if (x->conn == NULL) return;
    uint32_t values[4] = { (uint32_t)wmwl_xwl_clamp_i16(w->x),
                           (uint32_t)wmwl_xwl_clamp_i16(w->y),
                           (uint32_t)wmwl_xwl_clamp_u16_nonzero(w->w),
                           (uint32_t)wmwl_xwl_clamp_u16_nonzero(w->h) };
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
        /* Decode through the shared xwayland.blood + xwayland_xwm plan. */
        uint64_t decoded = wmwl_xwl_net_wm_state_request(
            e->data.data32[0], e->data.data32[1], e->data.data32[2],
            (uint32_t)g_xwl_modal_atom,
            x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_VERT],
            x->atoms[XWL_A_NET_WM_STATE_MAXIMIZED_HORZ],
            x->atoms[XWL_A_NET_WM_STATE_FULLSCREEN]);
        if (decoded != 0u) {
            uint32_t action = (uint32_t)((decoded >> 24u) & 0xFFu);
            uint32_t f = (uint32_t)(decoded & 0xFFu);
            uint32_t s = (uint32_t)((decoded >> 8u) & 0xFFu);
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
                if (w->surface == NULL) xwl_apply_surface_association(h, w, s);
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
    uint64_t plan = wmwl_xwl_property_plan(
        (uint32_t)a,
        x->atoms[XWL_A_WL_SURFACE_ID], x->atoms[XWL_A_WM_STATE],
        x->atoms[XWL_A_WM_NAME], x->atoms[XWL_A_NET_WM_NAME],
        x->atoms[XWL_A_WM_CLASS], x->atoms[XWL_A_WM_TRANSIENT_FOR],
        x->atoms[XWL_A_WM_NORMAL_HINTS], x->atoms[XWL_A_NET_WM_STATE],
        w->policy.managed, w->policy.map_requested);
    uint32_t action = (uint32_t)(plan & 0xFFu);
    if (action == XWL_PROP_ACT_ASSOCIATE) {
        xwl_associate(h, w);
        return;
    }
    if (action == XWL_PROP_ACT_READ_WM_STATE) {
        uint32_t st = 0;
        if (xwl_get_cardinal(h, w->xid, x->atoms[XWL_A_WM_STATE], &st)) {
            wmwl_xwl_wm_state_observe(&w->policy, st);
        }
        return;
    }
    xwl_refresh_props(h, w);
    uint32_t mode = (uint32_t)((plan >> 8u) & 0xFFu);
    uint32_t emit = (uint32_t)((plan >> 16u) & 1u);
    if (action == XWL_PROP_ACT_REFRESH && mode != 0u && emit != 0u) {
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
    uint32_t actions = wmwl_xwl_create_step(&w->policy, e->override_redirect ? 1u : 0u);
    xwl_apply_window_actions(h, w, actions);
}

static void xwl_handle_map_request(WmwlHost *h, xcb_map_request_event_t *e) {
    Xwl *x = &h->xwl;
    xcb_get_window_attributes_cookie_t ac = xcb_get_window_attributes(x->conn, e->window);
    xcb_get_window_attributes_reply_t *ar = xcb_get_window_attributes_reply(x->conn, ac, NULL);
    int override = ar != NULL && ar->override_redirect;
    free(ar);

    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (w == NULL) w = xwl_win_alloc(h, e->window);
    if (w == NULL) { xcb_map_window(x->conn, e->window); return; }
    uint32_t actions = wmwl_xwl_map_request_step(&w->policy, override ? 1u : 0u);
    xwl_apply_window_actions(h, w, actions);
}

static void xwl_handle_map_notify(WmwlHost *h, xcb_map_notify_event_t *e) {
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (w == NULL) {
        w = xwl_win_alloc(h, e->window);
        if (w == NULL) return;
        uint32_t created = wmwl_xwl_create_step(&w->policy, e->override_redirect ? 1u : 0u);
        xwl_apply_window_actions(h, w, created);
    }
    uint32_t actions = wmwl_xwl_map_notify_step(&w->policy);
    xwl_apply_window_actions(h, w, actions);
}

static void xwl_handle_unmap_notify(WmwlHost *h, xcb_unmap_notify_event_t *e) {
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (w == NULL) return;
    uint32_t actions = wmwl_xwl_unmap_notify_step(&w->policy);
    xwl_apply_window_actions(h, w, actions);
}

static void xwl_handle_destroy_notify(WmwlHost *h, xcb_destroy_notify_event_t *e) {
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    if (w == NULL) return;
    uint32_t actions = wmwl_xwl_destroy_notify_step(&w->policy);
    xwl_apply_window_actions(h, w, actions);
}

static void xwl_handle_configure_request(WmwlHost *h, xcb_configure_request_event_t *e) {
    Xwl *x = &h->xwl;
    XwlWindow *w = xwl_win_by_xid(h, e->window);
    uint32_t action = w != NULL
        ? wmwl_xwl_configure_request_step(&w->policy)
        : wmwl_xwl_configure_request_action(0u);
    if ((action & XWL_WIN_ACT_PUSH_CONFIGURE_REQUEST) != 0u && w != NULL) {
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
    if (e->value_mask & XCB_CONFIG_WINDOW_X) values[i++] = (uint32_t)wmwl_xwl_clamp_i16(e->x);
    if (e->value_mask & XCB_CONFIG_WINDOW_Y) values[i++] = (uint32_t)wmwl_xwl_clamp_i16(e->y);
    if (e->value_mask & XCB_CONFIG_WINDOW_WIDTH) values[i++] = (uint32_t)wmwl_xwl_clamp_u16_nonzero(e->width);
    if (e->value_mask & XCB_CONFIG_WINDOW_HEIGHT) values[i++] = (uint32_t)wmwl_xwl_clamp_u16_nonzero(e->height);
    if (e->value_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) {
        values[i++] = (uint32_t)wmwl_xwl_clamp_border(e->border_width);
    }
    if (e->value_mask & XCB_CONFIG_WINDOW_SIBLING) values[i++] = e->sibling;
    if (e->value_mask & XCB_CONFIG_WINDOW_STACK_MODE) values[i++] = e->stack_mode;
    if (mask != 0) xcb_configure_window(x->conn, e->window, mask, values);
    if (w != NULL) { xwl_refresh_geometry(h, w); xwl_surface_place(h, w); }
    xcb_flush(x->conn);
}

static void xwl_handle_focus_in(WmwlHost *h, xcb_focus_in_event_t *e) {
    Xwl *x = &h->xwl;
    XwlWindow *w = xwl_win_by_xid(h, e->event);
    uint32_t action = wmwl_xwl_focus_in_step(
        (int32_t)e->event == x->focused_xid ? 1u : 0u,
        w != NULL ? 1u : 0u,
        w != NULL && w->policy.managed ? 1u : 0u);
    if ((action & XWL_FOCUS_IN_ACT_PUSH) == 0u || w == NULL) return;
    WmwlEvent ev = event_new(WM_EVENT_FOCUS_IN, w->id);
    ev.mode = (uint32_t)e->mode;
    push_event(h, ev);
}

/* --- clipboard bridge (X11 <-> Wayland text) --- */

void xwl_selection_notify_wayland(WmwlHost *h, int cleared) {
    (void)wmwl_xwl_clipboard_notify_wayland(&h->xwl.clip, cleared ? 1u : 0u);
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
    wmwl_xwl_clipboard_data_clear(&h->xwl.clip);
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
    if (e->selection == x->atoms[XWL_A_CLIPBOARD] && x->clip.sel_owned) {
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
    uint32_t action = wmwl_xwl_clipboard_check_x11(
        &x->clip, (uint32_t)owner, (uint32_t)x->sel_window);
    if ((action & XWL_CLIP_ACT_READ_X11) != 0u) {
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

    int has_data = data != NULL && len > 0u;
    uint32_t acts = wmwl_xwl_clipboard_push(
        &x->clip, has_data ? 1u : 0u, (uint32_t)x->sel_window);
    if ((acts & XWL_CLIP_ACT_CLEAR_X11_OWNER) != 0u) {
        xcb_set_selection_owner(x->conn, XCB_NONE, x->atoms[XWL_A_CLIPBOARD], XCB_CURRENT_TIME);
        xwl_sel_data_clear(h);
        xcb_flush(x->conn);
        free(data);
        return;
    }
    if ((acts & XWL_CLIP_ACT_SET_X11_OWNER_SELF) != 0u) {
        xwl_sel_data_set(h, mime, data, len);
        free(data);
        xcb_set_selection_owner(x->conn, x->sel_window, x->atoms[XWL_A_CLIPBOARD], XCB_CURRENT_TIME);
        xcb_flush(x->conn);
        return;
    }
    free(data);
}

/* Clipboard sync runs after protocol dispatch. */
void xwl_process_pending(WmwlHost *h) {
    Xwl *x = &h->xwl;
    uint32_t acts = wmwl_xwl_clipboard_pending_step(&x->clip, x->ready ? 1u : 0u);
    if ((acts & XWL_CLIP_ACT_CHECK_X11) != 0u) xwl_selection_check_x11(h);
    if ((acts & XWL_CLIP_ACT_PUSH_WAYLAND) != 0u) xwl_selection_push_wayland(h);
}

static int xwl_sel_timer_cb(void *data) {
    WmwlHost *h = data;
    wmwl_xwl_clipboard_schedule_check(&h->xwl.clip);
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
        if (wmwl_xwl_display_socket_path((uint32_t)x->display_number,
                                         (uint8_t *)sock, sizeof sock) != 0u) {
            unlink(sock);
        }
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
    uint32_t limit = wmwl_xwl_reserve_limit();
    for (uint32_t n = 0; n < limit; n++) {
        char lock[64];
        if (wmwl_xwl_display_lock_path(n, (uint8_t *)lock, sizeof lock) == 0u) continue;
        int fd = open(lock, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0) {
            if (errno != EEXIST) continue;
            /* Existing lock: stale when its pid is gone. */
            int rfd = open(lock, O_RDONLY | O_CLOEXEC);
            char buf[64] = { 0 };
            if (rfd >= 0) { ssize_t r = read(rfd, buf, sizeof buf - 1); (void)r; close(rfd); }
            long pid = strtol(buf, NULL, 10);
            int alive = 0;
            if (pid > 0 && (kill((pid_t)pid, 0) == 0 || errno == EPERM)) alive = 1;
            if (wmwl_xwl_stale_lock_keep((int64_t)pid, alive ? 1u : 0u) != 0u) continue;
            unlink(lock);
            fd = open(lock, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (fd < 0) continue;
        }
        char pidbuf[32];
        int pn = snprintf(pidbuf, sizeof pidbuf, "%10ld\n", (long)getpid());
        if (write(fd, pidbuf, (size_t)pn) != pn) { close(fd); unlink(lock); continue; }

        char sock[64];
        if (wmwl_xwl_display_socket_path(n, (uint8_t *)sock, sizeof sock) == 0u) {
            close(fd);
            unlink(lock);
            continue;
        }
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

/* The display number line is complete: validate it, close the pipe and wire
 * the XWM connection on the -wm socketpair end. */
static int xwl_displayfd_complete(WmwlHost *h) {
    Xwl *x = &h->xwl;
    int32_t num = wmwl_xwl_parse_display((const uint8_t *)x->displayfd_line.buf, x->displayfd_line.len);
    if (num < 0 || num != x->display_number) {
        xwl_stop(h, 1);
        return 0;
    }
    if (x->displayfd_src != NULL) { wl_event_source_remove(x->displayfd_src); x->displayfd_src = NULL; }
    if (x->displayfd[0] >= 0) close(x->displayfd[0]);
    x->displayfd[0] = -1;
    if (x->displayfd[1] >= 0) close(x->displayfd[1]);
    x->displayfd[1] = -1;
    wmwl_xwl_displayfd_init(&x->displayfd_line);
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
    wmwl_xwl_clipboard_ready(&x->clip, (uint32_t)x->sel_window);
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
        if (x->displayfd_line.len == 0) { xwl_stop(h, 1); return 0; }
        return xwl_displayfd_complete(h);
    }
    int state = wmwl_xwl_displayfd_accumulate(&x->displayfd_line,
                                              (const uint8_t *)chunk, (size_t)n);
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
    wmwl_xwl_displayfd_init(&x->displayfd_line);
    if (failed) x->failures++;
    x->focused_xid = 0;
    x->wm_check_window = 0;
    xwl_sel_data_clear(h);
    /* Tell the WM every managed X11 window is gone, then forget them. */
    for (int i = 0; i < x->win_count; i++) {
        uint32_t acts = wmwl_xwl_stop_window_step(&x->wins[i].policy);
        xwl_apply_window_actions(h, &x->wins[i], acts);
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
    wmwl_xwl_displayfd_init(&x->displayfd_line);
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
        if (wmwl_xwl_display_env((uint32_t)x->display_number,
                                 (uint8_t *)nbuf, sizeof nbuf) == 0u) {
            nbuf[0] = 0;
        }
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
        if (w == NULL || !w->policy.managed) continue;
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
    if (active != NULL && active->policy.managed) {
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
    x->inited = 1;
    wmwl_xwl_clipboard_init(&x->clip);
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
    uint32_t actions = wmwl_xwl_map_step(&w->policy);
    xwl_apply_window_actions(h, w, actions);
    return 1;
}

int32_t xwl_unmap_win(WmwlHost *h, XwlWindow *w) {
    if (h->xwl.conn == NULL) return 0;
    uint32_t actions = wmwl_xwl_unmap_step(&w->policy);
    xwl_apply_window_actions(h, w, actions);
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
    int locked = h->session_lock != NULL && h->session_lock->active;
    uint32_t acts = wmwl_xwl_focus_win_step(
        w->surface != NULL ? 1u : 0u,
        h->xwl_kbd_id != 0 ? 1u : 0u,
        w->surface != NULL && w->surface->id == h->xwl_kbd_id ? 1u : 0u,
        locked ? 1u : 0u);
    if (locked || acts == XWL_FOCUS_ACT_NONE) return 0;
    /* A WM focus request supersedes an override-redirect menu's seat focus;
     * focus_surface_set below reconciles the keyboard afterwards. */
    if ((acts & XWL_FOCUS_ACT_CLEAR_OVERLAY) != 0u) h->xwl_kbd_id = 0;
    if ((acts & XWL_FOCUS_ACT_FOCUS_SURFACE) != 0u) focus_surface_set(h, w->surface);
    if ((acts & XWL_FOCUS_ACT_SET_X_FOCUS) != 0u) xwl_set_input_focus(h, w->xid);
    if ((acts & XWL_FOCUS_ACT_TAKE_FOCUS) != 0u) xwl_send_take_focus(h, w->xid);
    if ((acts & XWL_FOCUS_ACT_ACTIVE_PROP) != 0u) xwl_set_active_prop(h, w->xid);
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
    uint32_t list[16];
    memset(list, 0, sizeof list);
    xcb_get_property_cookie_t c = xcb_get_property(x->conn, 0, w->xid, x->atoms[XWL_A_NET_WM_STATE],
                                                  XCB_ATOM_ATOM, 0, 16);
    xcb_get_property_reply_t *r = xcb_get_property_reply(x->conn, c, NULL);
    const uint32_t empty = 0u;
    const uint32_t *existing = &empty;
    size_t have = 0u;
    if (r != NULL) {
        int len = xcb_get_property_value_length(r);
        have = len > 0 ? (size_t)(len / 4) : 0u;
        existing = (const uint32_t *)xcb_get_property_value(r);
    }
    uint32_t n = wmwl_xwl_net_wm_state_list_update(
        existing, have, (uint32_t)atom, on ? 1u : 0u, list, 16u);
    if (r != NULL) free(r);
    xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, w->xid, x->atoms[XWL_A_NET_WM_STATE],
                        XCB_ATOM_ATOM, 32, n, (const xcb_atom_t *)list);
    xcb_flush(x->conn);
}

int32_t xwl_set_fullscreen_win(WmwlHost *h, XwlWindow *w, int on) {
    (void)wmwl_xwl_fullscreen_step(&w->policy, on != 0 ? 1u : 0u);
    xwl_net_wm_state_update(h, w, h->xwl.atoms[XWL_A_NET_WM_STATE_FULLSCREEN], on != 0);
    return 1;
}

int32_t xwl_set_maximized_win(WmwlHost *h, XwlWindow *w, int vert, int horz) {
    (void)wmwl_xwl_maximized_step(&w->policy, vert != 0 ? 1u : 0u, horz != 0 ? 1u : 0u);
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
    out->parent = wmwl_xwl_parent_id(w->parent_xid, parent != NULL ? 1u : 0u,
                                     parent != NULL ? parent->id : 0u);
    out->x = w->x;
    out->y = w->y;
    out->w = w->w;
    out->h = w->h;
    out->min_w = w->min_w;
    out->min_h = w->min_h;
    out->max_w = w->max_w;
    out->max_h = w->max_h;
    out->flags |= wmwl_xwl_assemble_props_flags(
        w->policy.mapped != 0 ? 1u : 0u, w->policy.map_requested != 0 ? 1u : 0u,
        w->policy.state_fullscreen != 0 ? 1u : 0u, w->policy.state_max_v != 0 ? 1u : 0u,
        w->policy.state_max_h != 0 ? 1u : 0u, w->parent_xid != 0 ? 1u : 0u,
        w->surface != NULL && w->surface->state_activated ? 1u : 0u,
        w->policy.has_desktop_hint != 0 ? 1u : 0u);
    if (w->policy.has_desktop_hint) {
        out->desktop_hint = w->policy.desktop_hint;
    }
    out->pid = w->pid;
    snprintf((char *)out->title, sizeof out->title, "%s", w->title);
    snprintf((char *)out->app_id, sizeof out->app_id, "%s", w->app_id);
    snprintf((char *)out->startup_id, sizeof out->startup_id, "%s", w->startup_id);
    return 1;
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

