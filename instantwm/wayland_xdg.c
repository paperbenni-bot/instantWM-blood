/*
 * wayland_xdg.c - xdg-shell server side: wm_base, surface, toplevel, popup, positioner.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"
/* Defined with the popup machinery in the xdg section. */
static void popup_reactive_update(WmwlHost *h, WmwlSurface *root);
/* wayland_input_ext.c: focus/configure transitions re-evaluate lock/confine. */
void pointer_constraint_focus_changed(WmwlHost *h);

/* xdg-shell role/geometry/configure/positioner/popup transitions live in
 * backend/xdg_shell.blood. This host keeps live wl_resource/wl_client
 * pointers, wl_lists and surface pointers, string bytes and wire sends.
 * Action/event constants below mirror xdg_shell.blood. */
#define XDG_GEOMETRY_ACT_NONE 0u
#define XDG_GEOMETRY_ACT_STAGED 1u
#define XDG_GEOMETRY_ACT_LATCHED 2u
#define XDG_GEOMETRY_ACT_INVALID_SIZE 3u

#define XDG_POS_ACT_OK 0u
#define XDG_POS_ACT_INVALID 1u

#define XDG_SURF_ACT_NONE 0u
#define XDG_SURF_ACT_CREATE 1u
#define XDG_SURF_ACT_ERR_ROLE 2u
#define XDG_SURF_ACT_ERR_ALREADY 4u
#define XDG_SURF_ACT_ERR_POSITIONER 8u
#define XDG_SURF_ACT_ERR_PARENT 16u
#define XDG_SURF_ACT_CLEAR_ROLE 32u
#define XDG_SURF_ACT_CLEAR_RUNTIME 64u
#define XDG_SURF_ACT_CLEAR_GEOMETRY 128u
#define XDG_SURF_ACT_RESET_SERIALS 256u
#define XDG_SURF_ACT_TRACK_SERIAL 512u
#define XDG_SURF_ACT_ACK_OK 1024u
#define XDG_SURF_ACT_ERR_SERIAL 2048u

#define XDG_SURF_EV_GET_SURFACE 1u
#define XDG_SURF_EV_GET_TOPLEVEL 2u
#define XDG_SURF_EV_GET_POPUP 3u
#define XDG_SURF_EV_DESTROY_SURFACE 4u
#define XDG_SURF_EV_DESTROY_TOPLEVEL 5u
#define XDG_SURF_EV_DESTROY_POPUP 6u

#define XDG_TL_ACT_NONE 0u
#define XDG_TL_ACT_PARENT_NOTIFY 1u
#define XDG_TL_ACT_SET_TITLE 2u
#define XDG_TL_ACT_TITLE_NOTIFY 4u
#define XDG_TL_ACT_SET_APP_ID 8u
#define XDG_TL_ACT_APP_ID_NOTIFY 16u
#define XDG_TL_ACT_EXT_PROPS 32u
#define XDG_TL_ACT_SIZE_NOTIFY 64u
#define XDG_TL_ACT_REQUEST 128u
#define XDG_TL_ACT_REQUEST_UNSET 256u

#define XDG_TL_EV_SET_PARENT 1u
#define XDG_TL_EV_SET_TITLE 2u
#define XDG_TL_EV_SET_APP_ID 3u
#define XDG_TL_EV_SET_MAX_SIZE 4u
#define XDG_TL_EV_SET_MIN_SIZE 5u
#define XDG_TL_EV_SET_MAXIMIZED 6u
#define XDG_TL_EV_SET_FULLSCREEN 7u
#define XDG_TL_EV_SET_MINIMIZED 8u

#define XDG_CFG_FLAG_BOUNDS 1u
#define XDG_CFG_FLAG_CAPS 2u

#define XDG_POPUP_ACT_NONE 0u
#define XDG_POPUP_ACT_CONFIGURE 1u
#define XDG_POPUP_ACT_REPOSITIONED 2u
#define XDG_POPUP_ACT_DESTROY 4u
#define XDG_POPUP_ACT_ERR_NOT_TOPMOST 8u
#define XDG_POPUP_ACT_ERR_INVALID_POSITIONER 16u
#define XDG_POPUP_ACT_ERR_INVALID_SURFACE_STATE 32u
#define XDG_POPUP_ACT_IGNORE 64u
#define XDG_POPUP_ACT_REPOSITION 128u

#define XDG_GRAB_ACT_NONE 0u
#define XDG_GRAB_ACT_INVALID 1u
#define XDG_GRAB_ACT_TOP 2u
#define XDG_GRAB_ACT_NESTED 4u
#define XDG_GRAB_ACT_FOCUS 8u
#define XDG_GRAB_ACT_CLEAR_SELF 16u
#define XDG_GRAB_ACT_RESTORE_PARENT 32u
#define XDG_GRAB_ACT_CLEAR_GRAB 64u
#define XDG_GRAB_ACT_SEND_DONE 128u
#define XDG_GRAB_ACT_CLEAR_CHAIN 256u

typedef struct XdgGeometryState {
    uint32_t has_geometry;
    int32_t geo_x, geo_y, geo_w, geo_h;
    uint32_t pending_valid;
    int32_t pending_x, pending_y, pending_w, pending_h;
} XdgGeometryState;

typedef struct XdgPositionerState {
    int32_t width, height;
    int32_t anchor_x, anchor_y, anchor_w, anchor_h;
    uint32_t anchor, gravity, constraint;
    int32_t offset_x, offset_y;
    int32_t parent_w, parent_h;
    uint32_t parent_configure;
    uint32_t reactive;
} XdgPositionerState;

typedef struct XdgSurfaceState {
    uint32_t role;
    uint32_t has_surface;
    uint32_t configured;
    uint32_t configure_serial;
} XdgSurfaceState;

typedef struct XdgToplevelState {
    uint32_t parent_id;
    int32_t min_w, min_h, max_w, max_h;
    uint32_t state_fullscreen, state_maximized_v, state_maximized_h;
    uint32_t state_activated, state_tiled;
    uint32_t layout_assigned;
    int32_t configure_w, configure_h;
    int32_t sw, sh;
} XdgToplevelState;

typedef struct XdgConfigurePlan {
    int32_t width, height;
    uint32_t state_count, flags;
    uint32_t states[8];
    uint32_t cap_count;
    uint32_t caps[4];
} XdgConfigurePlan;

typedef struct XdgPopupState {
    uint32_t popup_configured;
    uint32_t popup_grabbed;
    uint32_t pad;
    uint32_t pad2;
} XdgPopupState;

typedef struct XdgPopupPlace {
    int32_t popup_x, popup_y, popup_w, popup_h;
    int32_t sw, sh;
    int32_t sx, sy;
} XdgPopupPlace;

_Static_assert(sizeof(XdgGeometryState) == 40, "XdgGeometryState layout");
_Static_assert(sizeof(XdgPositionerState) == 60, "XdgPositionerState layout");
_Static_assert(sizeof(XdgSurfaceState) == 16, "XdgSurfaceState layout");
_Static_assert(sizeof(XdgToplevelState) == 60, "XdgToplevelState layout");
_Static_assert(sizeof(XdgConfigurePlan) == 68, "XdgConfigurePlan layout");
_Static_assert(sizeof(XdgPopupState) == 16, "XdgPopupState layout");
_Static_assert(sizeof(XdgPopupPlace) == 32, "XdgPopupPlace layout");
_Static_assert(sizeof(XdgPositionerState) == sizeof(WmwlPositioner),
               "positioner mirror layout");

extern uint32_t wmwl_xdg_geometry_set(XdgGeometryState *state, int32_t x, int32_t y,
                                      int32_t w, int32_t h);
extern uint32_t wmwl_xdg_geometry_commit(XdgGeometryState *state);
extern void wmwl_xdg_geometry_reset(XdgGeometryState *state);
extern uint32_t wmwl_xdg_positioner_set_size(XdgPositionerState *state, int32_t w, int32_t h);
extern uint32_t wmwl_xdg_positioner_set_anchor_rect(XdgPositionerState *state,
                                                     int32_t x, int32_t y, int32_t w, int32_t h);
extern uint32_t wmwl_xdg_positioner_set_anchor(XdgPositionerState *state, uint32_t anchor);
extern uint32_t wmwl_xdg_positioner_set_gravity(XdgPositionerState *state, uint32_t gravity);
extern uint32_t wmwl_xdg_positioner_set_constraint(XdgPositionerState *state, uint32_t adj);
extern void wmwl_xdg_positioner_set_offset(XdgPositionerState *state, int32_t x, int32_t y);
extern void wmwl_xdg_positioner_set_reactive(XdgPositionerState *state);
extern void wmwl_xdg_positioner_set_parent_size(XdgPositionerState *state, int32_t w, int32_t h);
extern void wmwl_xdg_positioner_set_parent_configure(XdgPositionerState *state, uint32_t serial);
extern uint32_t wmwl_xdg_positioner_valid(const XdgPositionerState *state);
extern uint32_t wmwl_xdg_surface_role_step(XdgSurfaceState *state, uint32_t event,
                                           uint32_t pos_valid, uint32_t parent_present,
                                           uint32_t parent_role);
extern uint32_t wmwl_xdg_get_popup_step(XdgSurfaceState *state,
                                        const XdgPositionerState *positioner,
                                        uint32_t parent_present, uint32_t parent_role);
extern int32_t wmwl_xdg_surface_ack_configure(XdgSurfaceState *state, uint32_t *pending,
                                              size_t pending_len, uint32_t count, uint32_t serial);
extern uint32_t wmwl_xdg_surface_configure_sent(XdgSurfaceState *state, uint32_t serial);
extern uint32_t wmwl_xdg_toplevel_request_step(XdgToplevelState *state, uint32_t event,
                                               int32_t a, int32_t b, int32_t c);
extern void wmwl_xdg_toplevel_configure_plan(const XdgToplevelState *state,
                                             uint32_t version, XdgConfigurePlan *out);
extern void wmwl_xdg_toplevel_configure_record(XdgToplevelState *state,
                                               int32_t width, int32_t height);
extern uint32_t wmwl_xdg_popup_configure_sent(XdgPopupState *state, uint32_t version,
                                              uint32_t has_token);
extern uint32_t wmwl_xdg_popup_destroy_action(uint32_t has_child);
extern uint32_t wmwl_xdg_popup_reposition_check(uint32_t version,
                                                const XdgPositionerState *positioner,
                                                uint32_t popup_configured, uint32_t has_parent);
extern void wmwl_xdg_popup_place(const XdgPositionerState *positioner, int32_t parent_sx,
                                 int32_t parent_sy, int32_t output_w, int32_t output_h,
                                 XdgPopupPlace *out);
extern uint32_t wmwl_popup_has_child(uint32_t parent, const WmwlPopupNode *nodes,
                                     size_t nodes_len);
extern uint32_t wmwl_xdg_popup_grab_step(uint32_t last_pointer_serial, uint32_t last_key_serial,
                                         uint32_t serial, uint32_t has_grab,
                                         uint32_t parent_present, uint32_t parent_is_current,
                                         uint32_t parent_grabbed, uint32_t parent_role);
extern uint32_t wmwl_xdg_popup_grab_serial_valid(uint32_t last_pointer_serial,
                                                 uint32_t last_key_serial, uint32_t serial);
extern uint32_t wmwl_xdg_popup_grab_forget(uint32_t has_grab, uint32_t forget_is_grab,
                                           uint32_t parent_present, uint32_t parent_grabbed,
                                           uint32_t parent_is_popup);
extern uint32_t wmwl_xdg_popup_grab_end(uint32_t has_grab, uint32_t dismissed,
                                        uint32_t top_has_popup);

static XdgGeometryState geometry_state_load(const WmwlSurface *s) {
    XdgGeometryState g;
    g.has_geometry = s->has_geometry ? 1u : 0u;
    g.geo_x = s->geo_x;
    g.geo_y = s->geo_y;
    g.geo_w = s->geo_w;
    g.geo_h = s->geo_h;
    g.pending_valid = s->geo_pending_valid ? 1u : 0u;
    g.pending_x = s->geo_pending_x;
    g.pending_y = s->geo_pending_y;
    g.pending_w = s->geo_pending_w;
    g.pending_h = s->geo_pending_h;
    return g;
}

static void geometry_state_store(WmwlSurface *s, const XdgGeometryState *g) {
    s->has_geometry = g->has_geometry != 0u ? 1 : 0;
    s->geo_x = g->geo_x;
    s->geo_y = g->geo_y;
    s->geo_w = g->geo_w;
    s->geo_h = g->geo_h;
    s->geo_pending_valid = g->pending_valid != 0u ? 1 : 0;
    s->geo_pending_x = g->pending_x;
    s->geo_pending_y = g->pending_y;
    s->geo_pending_w = g->pending_w;
    s->geo_pending_h = g->pending_h;
}

static XdgSurfaceState surface_state_load(const WmwlSurface *s) {
    XdgSurfaceState st;
    st.role = (uint32_t)s->role;
    st.has_surface = s->xdg_surface != NULL ? 1u : 0u;
    st.configured = s->configured ? 1u : 0u;
    st.configure_serial = s->configure_serial;
    return st;
}

static void surface_state_store(WmwlSurface *s, const XdgSurfaceState *st) {
    s->role = (int)st->role;
    s->configured = st->configured != 0u ? 1 : 0;
    s->configure_serial = st->configure_serial;
}

static XdgPositionerState positioner_state_load(const WmwlPositioner *p) {
    XdgPositionerState st;
    memset(&st, 0, sizeof st);
    if (p == NULL) return st;
    st.width = p->width;
    st.height = p->height;
    st.anchor_x = p->anchor_x;
    st.anchor_y = p->anchor_y;
    st.anchor_w = p->anchor_w;
    st.anchor_h = p->anchor_h;
    st.anchor = p->anchor;
    st.gravity = p->gravity;
    st.constraint = p->constraint;
    st.offset_x = p->offset_x;
    st.offset_y = p->offset_y;
    st.parent_w = p->parent_w;
    st.parent_h = p->parent_h;
    st.parent_configure = p->parent_configure;
    st.reactive = p->reactive != 0 ? 1u : 0u;
    return st;
}

static void positioner_state_store(WmwlPositioner *p, const XdgPositionerState *st) {
    p->width = st->width;
    p->height = st->height;
    p->anchor_x = st->anchor_x;
    p->anchor_y = st->anchor_y;
    p->anchor_w = st->anchor_w;
    p->anchor_h = st->anchor_h;
    p->anchor = st->anchor;
    p->gravity = st->gravity;
    p->constraint = st->constraint;
    p->offset_x = st->offset_x;
    p->offset_y = st->offset_y;
    p->parent_w = st->parent_w;
    p->parent_h = st->parent_h;
    p->parent_configure = st->parent_configure;
    p->reactive = st->reactive != 0u ? 1 : 0;
}

static XdgToplevelState toplevel_state_load(const WmwlSurface *s) {
    XdgToplevelState st;
    st.parent_id = s->parent_id;
    st.min_w = s->min_w;
    st.min_h = s->min_h;
    st.max_w = s->max_w;
    st.max_h = s->max_h;
    st.state_fullscreen = s->state_fullscreen ? 1u : 0u;
    st.state_maximized_v = s->state_maximized_v ? 1u : 0u;
    st.state_maximized_h = s->state_maximized_h ? 1u : 0u;
    st.state_activated = s->state_activated ? 1u : 0u;
    st.state_tiled = s->state_tiled ? 1u : 0u;
    st.layout_assigned = s->layout_assigned ? 1u : 0u;
    st.configure_w = s->configure_w;
    st.configure_h = s->configure_h;
    st.sw = s->sw;
    st.sh = s->sh;
    return st;
}

static void toplevel_state_store(WmwlSurface *s, const XdgToplevelState *st) {
    s->parent_id = st->parent_id;
    s->min_w = st->min_w;
    s->min_h = st->min_h;
    s->max_w = st->max_w;
    s->max_h = st->max_h;
    s->state_fullscreen = st->state_fullscreen != 0u ? 1 : 0;
    s->state_maximized_v = st->state_maximized_v != 0u ? 1 : 0;
    s->state_maximized_h = st->state_maximized_h != 0u ? 1 : 0;
    s->state_activated = st->state_activated != 0u ? 1 : 0;
    s->state_tiled = st->state_tiled != 0u ? 1 : 0;
    s->layout_assigned = st->layout_assigned != 0u ? 1 : 0;
    s->configure_w = st->configure_w;
    s->configure_h = st->configure_h;
    s->sw = st->sw;
    s->sh = st->sh;
}

static XdgPopupState popup_state_load(const WmwlSurface *s) {
    XdgPopupState st;
    st.popup_configured = s->popup_configured ? 1u : 0u;
    st.popup_grabbed = s->popup_grabbed ? 1u : 0u;
    st.pad = 0u;
    st.pad2 = 0u;
    return st;
}

static void popup_state_store(WmwlSurface *s, const XdgPopupState *st) {
    s->popup_configured = st->popup_configured != 0u ? 1 : 0;
    s->popup_grabbed = st->popup_grabbed != 0u ? 1 : 0;
}

/* Track live xdg_wm_base resources by client so errors defined on the
 * xdg_wm_base interface (e.g. not_the_topmost_popup) can be posted on the
 * wm_base object even when the offending request arrived on an xdg_popup. */
typedef struct WmwlWmBaseRes {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
} WmwlWmBaseRes;

static struct wl_list g_wm_bases;
static int g_wm_bases_ready;

static void wm_base_list_ensure(void) {
    if (!g_wm_bases_ready) {
        wl_list_init(&g_wm_bases);
        g_wm_bases_ready = 1;
    }
}

static struct wl_resource *wm_base_for_client(struct wl_client *client) {
    if (client == NULL) return NULL;
    wm_base_list_ensure();
    WmwlWmBaseRes *b;
    wl_list_for_each(b, &g_wm_bases, link) {
        if (b->client == client && b->resource != NULL) return b->resource;
    }
    return NULL;
}

static void xdg_wm_base_resource_destroy(struct wl_resource *res) {
    wm_base_list_ensure();
    WmwlWmBaseRes *b, *tmp;
    wl_list_for_each_safe(b, tmp, &g_wm_bases, link) {
        if (b->resource != res) continue;
        wl_list_remove(&b->link);
        free(b);
        return;
    }
}

extern int32_t wmwl_configure_dimension(uint32_t assigned, int32_t dimension);

void toplevel_configure_send(WmwlSurface *s) {
    WmwlHost *h = s->host;
    if (s->xdg_toplevel == NULL || s->xdg_surface == NULL) return;
    uint32_t tl_version = wl_resource_get_version(s->xdg_toplevel);
    XdgToplevelState ts = toplevel_state_load(s);
    XdgConfigurePlan plan;
    memset(&plan, 0, sizeof plan);
    wmwl_xdg_toplevel_configure_plan(&ts, tl_version, &plan);
    int32_t w = plan.width;
    int32_t ht = plan.height;
    struct wl_array states;
    wl_array_init(&states);
    uint32_t *st;
    for (uint32_t i = 0; i < plan.state_count; i++) {
        st = wl_array_add(&states, sizeof *st);
        if (st) *st = plan.states[i];
    }
    /* v4 configure_bounds and v5 wm_capabilities must precede toplevel
     * configure. Values in the plan are version-gated by Blood. */
    if ((plan.flags & XDG_CFG_FLAG_BOUNDS) != 0u) {
        int32_t bw = 0, bh = 0;
        wmwl_output_logical_size(h, &bw, &bh);
        xdg_toplevel_send_configure_bounds(s->xdg_toplevel,
                                           bw > 0 ? bw : 0, bh > 0 ? bh : 0);
    }
    if ((plan.flags & XDG_CFG_FLAG_CAPS) != 0u) {
        struct wl_array caps;
        wl_array_init(&caps);
        uint32_t *cap;
        /* Maximize, fullscreen and minimize requests are forwarded to the
         * WM. Window menu is not advertised while show_window_menu is a
         * no-op. */
        for (uint32_t i = 0; i < plan.cap_count; i++) {
            cap = wl_array_add(&caps, sizeof *cap);
            if (cap != NULL) *cap = plan.caps[i];
        }
        xdg_toplevel_send_wm_capabilities(s->xdg_toplevel, &caps);
        wl_array_release(&caps);
    }
    xdg_toplevel_send_configure(s->xdg_toplevel, w, ht, &states);
    wl_array_release(&states);
    uint32_t serial = wl_display_next_serial(h->display);
    xdg_surface_send_configure(s->xdg_surface, serial);
    XdgSurfaceState ss = surface_state_load(s);
    uint32_t sact = wmwl_xdg_surface_configure_sent(&ss, serial);
    surface_state_store(s, &ss);
    if ((sact & XDG_SURF_ACT_TRACK_SERIAL) != 0u) surface_track_configure(s, serial);
    wmwl_xdg_toplevel_configure_record(&ts, w, ht);
    toplevel_state_store(s, &ts);
    popup_reactive_update(h, s);
    pointer_constraint_focus_changed(h);
}

void popup_grab_forget(WmwlHost *h, WmwlSurface *s);
void popup_dismiss_tree(WmwlHost *h, WmwlSurface *root);
void popup_place(WmwlSurface *s);
void popup_configure_send(WmwlSurface *s);
static WmwlRect positioner_solve(WmwlPositioner p, WmwlRect target);

/* ------------------------------------------------------------------------- */
/* xdg-shell (server side)                                                    */
/* ------------------------------------------------------------------------- */

static void srv_xdg_toplevel_set_parent(struct wl_client *client, struct wl_resource *res,
                                   struct wl_resource *parent) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    WmwlSurface *p = parent != NULL ? wl_resource_get_user_data(parent) : NULL;
    uint32_t parent_id = p != NULL ? p->id : 0u;
    XdgToplevelState st = toplevel_state_load(s);
    uint32_t act = wmwl_xdg_toplevel_request_step(
        &st, XDG_TL_EV_SET_PARENT, (int32_t)parent_id, 0, 0);
    toplevel_state_store(s, &st);
    if ((act & XDG_TL_ACT_PARENT_NOTIFY) == 0u) return;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_PARENT;
    push_event(s->host, ev);
}

static void srv_xdg_toplevel_set_title(struct wl_client *client, struct wl_resource *res, const char *title) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    XdgToplevelState st = toplevel_state_load(s);
    uint32_t act = wmwl_xdg_toplevel_request_step(&st, XDG_TL_EV_SET_TITLE, 0, 0, 0);
    toplevel_state_store(s, &st);
    if ((act & XDG_TL_ACT_SET_TITLE) != 0u) {
        free(s->title);
        s->title = strdup(title != NULL ? title : "");
    }
    if ((act & XDG_TL_ACT_TITLE_NOTIFY) != 0u) {
        WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
        ev.mode = WM_PROP_ID_TITLE;
        push_event(s->host, ev);
    }
    if ((act & XDG_TL_ACT_EXT_PROPS) != 0u) toplevel_ext_props(s);
}

static void srv_xdg_toplevel_set_app_id(struct wl_client *client, struct wl_resource *res, const char *app_id) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    XdgToplevelState st = toplevel_state_load(s);
    uint32_t act = wmwl_xdg_toplevel_request_step(&st, XDG_TL_EV_SET_APP_ID, 0, 0, 0);
    toplevel_state_store(s, &st);
    if ((act & XDG_TL_ACT_SET_APP_ID) != 0u) {
        free(s->app_id);
        s->app_id = strdup(app_id != NULL ? app_id : "");
    }
    if ((act & XDG_TL_ACT_APP_ID_NOTIFY) != 0u) {
        WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
        ev.mode = WM_PROP_ID_APP_ID;
        push_event(s->host, ev);
    }
    if ((act & XDG_TL_ACT_EXT_PROPS) != 0u) toplevel_ext_props(s);
}

static void srv_xdg_toplevel_show_window_menu(struct wl_client *client, struct wl_resource *res,
                                         struct wl_resource *seat, uint32_t serial, int32_t x, int32_t y) {
    (void)client; (void)res; (void)seat; (void)serial; (void)x; (void)y; /* TODO */
}

/* Interactive move/resize requests are handed to the WM runtime through the
 * existing EWMH moveresize client-message path: x/y carry the host pointer
 * root coordinates, direction 0 = move and 1..8 = clockwise resize edges,
 * button 1 = left. The request serial must match the latest pointer button or
 * key event serial (never 0) and is consumed on success so a duplicate request
 * cannot start a second drag; stale/zero serials and invalid seats are ignored
 * per xdg-shell, while an unknown resize_edge raises invalid_resize_edge. */
static int xdg_toplevel_seat_valid(WmwlHost *h, struct wl_client *client,
                                   struct wl_resource *seat) {
    if (h == NULL || client == NULL || seat == NULL) return 0;
    if (wl_resource_get_client(seat) != client) return 0;
    const char *cls = wl_resource_get_class(seat);
    if (cls == NULL || strcmp(cls, wl_seat_interface.name) != 0) return 0;
    WmwlSeatRes *sr;
    wl_list_for_each(sr, &h->seat_resources, link) {
        if (sr != NULL && sr->resource == seat && sr->host == h) return 1;
    }
    return 0;
}

/* The serial must be the latest pointer-button or key serial and must have
 * been delivered to this client on this toplevel tree (subsurfaces included),
 * so another client cannot replay a guessed global serial. */
static int xdg_toplevel_take_serial(WmwlHost *h, struct wl_client *client,
                                    WmwlSurface *s, uint32_t serial) {
    if (h == NULL || client == NULL || s == NULL || serial == 0u) return 0;
    if (h->last_pointer_serial != 0u && serial == h->last_pointer_serial) {
        WmwlPtr *p;
        wl_list_for_each(p, &h->pointer_resources, link) {
            if (p->resource == NULL || p->focused == NULL) continue;
            if (wl_resource_get_client(p->resource) != client) continue;
            if (surface_root(p->focused) == s) {
                h->last_pointer_serial = 0u;
                return 1;
            }
        }
    }
    if (h->last_key_serial != 0u && serial == h->last_key_serial) {
        WmwlKbd *k;
        wl_list_for_each(k, &h->keyboard_resources, link) {
            if (k->resource == NULL || k->focused == NULL) continue;
            if (wl_resource_get_client(k->resource) != client) continue;
            if (surface_root(k->focused) == s) {
                h->last_key_serial = 0u;
                return 1;
            }
        }
    }
    return 0;
}

static int xdg_resize_edges_valid(uint32_t edges) {
    switch (edges) {
    case XDG_TOPLEVEL_RESIZE_EDGE_NONE:
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP:
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM:
    case XDG_TOPLEVEL_RESIZE_EDGE_LEFT:
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT:
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT:
    case XDG_TOPLEVEL_RESIZE_EDGE_RIGHT:
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT:
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT:
        return 1;
    default:
        return 0;
    }
}

/* xdg_toplevel resize_edge enum -> EWMH _NET_WM_MOVERESIZE direction. */
static uint32_t xdg_resize_edge_direction(uint32_t edges) {
    switch (edges) {
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT: return 1u;
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP: return 2u;
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT: return 3u;
    case XDG_TOPLEVEL_RESIZE_EDGE_RIGHT: return 4u;
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT: return 5u;
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM: return 6u;
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT: return 7u;
    case XDG_TOPLEVEL_RESIZE_EDGE_LEFT: return 8u;
    default: return 0u;
    }
}

static void xdg_toplevel_start_interaction(WmwlSurface *s, uint32_t direction) {
    WmwlHost *h = s->host;
    WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, s->id);
    ev.x = (int32_t)h->pointer_x;
    ev.y = (int32_t)h->pointer_y;
    ev.data[0] = WM_CLIENT_MSG_NET_WM_MOVERESIZE;
    ev.data[1] = (int64_t)direction;
    ev.data[2] = 1; /* left button */
    push_event(h, ev);
}

static void srv_xdg_toplevel_move(struct wl_client *client, struct wl_resource *res,
                             struct wl_resource *seat, uint32_t serial) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL || s->host == NULL || s->xdg_toplevel != res
        || s->role != WM_ROLE_TOPLEVEL) return;
    WmwlHost *h = s->host;
    if (!xdg_toplevel_seat_valid(h, client, seat)) return;
    if (!xdg_toplevel_take_serial(h, client, s, serial)) return;
    xdg_toplevel_start_interaction(s, 0u);
}

static void srv_xdg_toplevel_resize(struct wl_client *client, struct wl_resource *res,
                               struct wl_resource *seat, uint32_t serial, uint32_t edges) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL || s->host == NULL || s->xdg_toplevel != res
        || s->role != WM_ROLE_TOPLEVEL) return;
    if (!xdg_resize_edges_valid(edges)) {
        wl_resource_post_error(res, XDG_TOPLEVEL_ERROR_INVALID_RESIZE_EDGE,
                               "invalid resize edge");
        return;
    }
    WmwlHost *h = s->host;
    if (!xdg_toplevel_seat_valid(h, client, seat)) return;
    uint32_t direction = xdg_resize_edge_direction(edges);
    /* resize_edge.none is a valid enum value but requests no edge drag. */
    if (direction == 0u) return;
    if (!xdg_toplevel_take_serial(h, client, s, serial)) return;
    xdg_toplevel_start_interaction(s, direction);
}

static void srv_xdg_toplevel_set_max_size(struct wl_client *client, struct wl_resource *res, int32_t w, int32_t h) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    XdgToplevelState st = toplevel_state_load(s);
    uint32_t act = wmwl_xdg_toplevel_request_step(&st, XDG_TL_EV_SET_MAX_SIZE, w, h, 0);
    toplevel_state_store(s, &st);
    if ((act & XDG_TL_ACT_SIZE_NOTIFY) == 0u) return;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_SIZE;
    push_event(s->host, ev);
}

static void srv_xdg_toplevel_set_min_size(struct wl_client *client, struct wl_resource *res, int32_t w, int32_t h) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    XdgToplevelState st = toplevel_state_load(s);
    uint32_t act = wmwl_xdg_toplevel_request_step(&st, XDG_TL_EV_SET_MIN_SIZE, w, h, 0);
    toplevel_state_store(s, &st);
    if ((act & XDG_TL_ACT_SIZE_NOTIFY) == 0u) return;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_SIZE;
    push_event(s->host, ev);
}

static void xdg_toplevel_request_event(WmwlSurface *s, uint32_t event, int on, uint32_t kind) {
    XdgToplevelState st = toplevel_state_load(s);
    uint32_t act = wmwl_xdg_toplevel_request_step(&st, event, on ? 1 : 0, 0, 0);
    toplevel_state_store(s, &st);
    if ((act & XDG_TL_ACT_REQUEST) == 0u) return;
    int actual_on = (act & XDG_TL_ACT_REQUEST_UNSET) != 0u ? 0 : 1;
    WmwlEvent ev = event_new(WM_EVENT_CONFIGURE_REQUEST, s->id);
    ev.mode = kind;
    ev.data[0] = actual_on ? 1 : 0;
    push_event(s->host, ev);
}

static void srv_xdg_toplevel_set_maximized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request_event(s, XDG_TL_EV_SET_MAXIMIZED, 1, WM_CONFIGURE_MAXIMIZE);
}

static void srv_xdg_toplevel_unset_maximized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request_event(s, XDG_TL_EV_SET_MAXIMIZED, 0, WM_CONFIGURE_MAXIMIZE);
}

static void srv_xdg_toplevel_set_fullscreen(struct wl_client *client, struct wl_resource *res, struct wl_resource *output) {
    (void)client; (void)output;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request_event(s, XDG_TL_EV_SET_FULLSCREEN, 1, WM_CONFIGURE_FULLSCREEN);
}

static void srv_xdg_toplevel_unset_fullscreen(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request_event(s, XDG_TL_EV_SET_FULLSCREEN, 0, WM_CONFIGURE_FULLSCREEN);
}

static void srv_xdg_toplevel_set_minimized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request_event(s, XDG_TL_EV_SET_MINIMIZED, 1, WM_CONFIGURE_MINIMIZE);
}

static const struct xdg_toplevel_interface xdg_toplevel_impl = {
    .destroy = wmwl_resource_release,
    .set_parent = srv_xdg_toplevel_set_parent,
    .set_title = srv_xdg_toplevel_set_title,
    .set_app_id = srv_xdg_toplevel_set_app_id,
    .show_window_menu = srv_xdg_toplevel_show_window_menu,
    .move = srv_xdg_toplevel_move,
    .resize = srv_xdg_toplevel_resize,
    .set_max_size = srv_xdg_toplevel_set_max_size,
    .set_min_size = srv_xdg_toplevel_set_min_size,
    .set_maximized = srv_xdg_toplevel_set_maximized,
    .unset_maximized = srv_xdg_toplevel_unset_maximized,
    .set_fullscreen = srv_xdg_toplevel_set_fullscreen,
    .unset_fullscreen = srv_xdg_toplevel_unset_fullscreen,
    .set_minimized = srv_xdg_toplevel_set_minimized,
};

static void xdg_toplevel_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->xdg_toplevel = NULL;
    XdgSurfaceState st = surface_state_load(s);
    uint32_t act = wmwl_xdg_surface_role_step(
        &st, XDG_SURF_EV_DESTROY_TOPLEVEL, 0, 0, 0);
    surface_state_store(s, &st);
    if ((act & XDG_SURF_ACT_CLEAR_RUNTIME) != 0u) {
        toplevel_ext_unmap(s);
        surface_emit_destroy(s);
        stack_remove(s);
        s->wm_mapped = 0;
        s->drawable = 0;
        s->map_requested = 0;
        s->layout_assigned = 0;
        s->ever_committed = 0;
        focus_clear_if(s->host, s);
    }
}

#define WM_POPUP_NODES_MAX 128

static uint32_t popup_index_of(WmwlSurface **ptrs, size_t count, WmwlSurface *s) {
    if (s == NULL) return 0u;
    for (size_t i = 0; i < count; i++) {
        if (ptrs[i] == s) return (uint32_t)(i + 1u);
    }
    return 0u;
}

/* Fill a 1-based surface-node table; returns 0 when the surface list exceeds
 * the bounded table (callers keep their conservative pointer fallback). */
static size_t popup_build_nodes(WmwlHost *h, WmwlSurface **ptrs, WmwlPopupNode *nodes,
                                size_t cap) {
    size_t count = 0;
    WmwlSurface *it;
    wl_list_for_each(it, &h->surfaces, link) {
        if (count >= cap) return 0;
        ptrs[count++] = it;
    }
    for (size_t i = 0; i < count; i++) {
        WmwlSurface *cur = ptrs[i];
        nodes[i].id = cur->id;
        nodes[i].role = (uint32_t)cur->role;
        nodes[i].parent = popup_index_of(ptrs, count, cur->parent);
        nodes[i].popup_parent = popup_index_of(ptrs, count, cur->popup_parent);
    }
    return count;
}

static int popup_has_child_popup(WmwlHost *h, WmwlSurface *parent) {
    if (h == NULL || parent == NULL) return 0;
    WmwlSurface *ptrs[WM_POPUP_NODES_MAX];
    WmwlPopupNode nodes[WM_POPUP_NODES_MAX];
    size_t count = popup_build_nodes(h, ptrs, nodes, WM_POPUP_NODES_MAX);
    if (count > 0) {
        uint32_t parent_idx = popup_index_of(ptrs, count, parent);
        if (parent_idx != 0u) {
            return wmwl_popup_has_child(parent_idx, nodes, count) != 0u;
        }
    }
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s == parent || s->xdg_popup == NULL) continue;
        WmwlSurface *cur = s->popup_parent;
        int guard = 0;
        while (cur != NULL && guard++ < 4096) {
            if (cur == parent) return 1;
            cur = cur->popup_parent;
        }
    }
    return 0;
}

static void xdg_popup_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    int has_child = s != NULL && popup_has_child_popup(s->host, s);
    uint32_t act = wmwl_xdg_popup_destroy_action(has_child ? 1u : 0u);
    if ((act & XDG_POPUP_ACT_ERR_NOT_TOPMOST) != 0u) {
        struct wl_resource *wm_base = wm_base_for_client(wl_resource_get_client(res));
        wl_resource_post_error(wm_base != NULL ? wm_base : res,
                               XDG_WM_BASE_ERROR_NOT_THE_TOPMOST_POPUP,
                               "popup is not the topmost popup");
        return;
    }
    wl_resource_destroy(res);
}

/* --- popup placement and grabs --- */

void popup_place(WmwlSurface *s) {
    if (s->popup_parent == NULL) return;
    WmwlHost *h = s->host;
    WmwlSurface *p = s->popup_parent;
    XdgPositionerState pos = positioner_state_load(&s->positioner);
    XdgPopupPlace placed;
    memset(&placed, 0, sizeof placed);
    wmwl_xdg_popup_place(&pos, p->sx, p->sy, h->width, h->height, &placed);
    s->popup_x = placed.popup_x;
    s->popup_y = placed.popup_y;
    s->popup_w = placed.popup_w;
    s->popup_h = placed.popup_h;
    s->sw = placed.sw;
    s->sh = placed.sh;
    s->sx = placed.sx;
    s->sy = placed.sy;
}

static void popup_configure_send_with_token(WmwlSurface *s, int has_token, uint32_t token) {
    if (s->xdg_popup == NULL || s->xdg_surface == NULL) return;
    int32_t w = s->sw > 0 ? s->sw : 1;
    int32_t ht = s->sh > 0 ? s->sh : 1;
    XdgPopupState pop = popup_state_load(s);
    uint32_t pact = wmwl_xdg_popup_configure_sent(
        &pop, wl_resource_get_version(s->xdg_popup), has_token ? 1u : 0u);
    popup_state_store(s, &pop);
    if ((pact & XDG_POPUP_ACT_REPOSITIONED) != 0u)
        xdg_popup_send_repositioned(s->xdg_popup, token);
    xdg_popup_send_configure(s->xdg_popup, s->popup_x, s->popup_y,
                             (uint32_t)w, (uint32_t)ht);
    uint32_t serial = wl_display_next_serial(s->host->display);
    xdg_surface_send_configure(s->xdg_surface, serial);
    XdgSurfaceState ss = surface_state_load(s);
    uint32_t sact = wmwl_xdg_surface_configure_sent(&ss, serial);
    surface_state_store(s, &ss);
    if ((sact & XDG_SURF_ACT_TRACK_SERIAL) != 0u) surface_track_configure(s, serial);
}

void popup_configure_send(WmwlSurface *s) {
    popup_configure_send_with_token(s, 0, 0);
}

static WmwlSurface *popup_root(WmwlSurface *s) {
    WmwlSurface *cur = s;
    while (cur != NULL && cur->popup_parent != NULL) cur = cur->popup_parent;
    return cur;
}

/* Blood owns popup-grab membership (popup_grab_member in wayland.blood):
 * the host reports the surface-parent table and the two endpoints; the hook
 * walks the popup/subsurface chain. The C loop below is the NULL-hook fallback. */
WmwlPopupMemberFn g_wmwl_popup_member = NULL;

void wmwl_set_popup_hooks(WmwlPopupMemberFn popup) {
    g_wmwl_popup_member = popup;
}

static int popup_member_ref(uint32_t grab_idx, uint32_t target_idx,
                            const WmwlPopupNode *nodes, size_t nodes_len) {
    if (grab_idx == 0u) return 1;
    uint32_t cur = target_idx;
    size_t steps = 0;
    while (cur != 0u && steps <= nodes_len) {
        if (cur == grab_idx) return 1;
        if (nodes == NULL || cur > nodes_len) return 0;
        const WmwlPopupNode *n = &nodes[cur - 1u];
        cur = n->role == (uint32_t)WM_ROLE_SUBSURFACE ? n->parent : n->popup_parent;
        steps++;
    }
    return 0;
}

int32_t wmwl_test_popup_member(uint32_t grab_idx, uint32_t target_idx,
                               const WmwlPopupNode *nodes, size_t nodes_len) {
    if (g_wmwl_popup_member != NULL) {
        return g_wmwl_popup_member(grab_idx, target_idx, nodes, nodes_len) != 0u ? 1 : 0;
    }
    return popup_member_ref(grab_idx, target_idx, nodes, nodes_len);
}

int32_t wmwl_test_popup_member_fallback(uint32_t grab_idx, uint32_t target_idx,
                                        const WmwlPopupNode *nodes, size_t nodes_len) {
    return popup_member_ref(grab_idx, target_idx, nodes, nodes_len);
}

/* Is `s` part of the grab popup's surface tree (popup chain + subsurfaces)? */
int popup_within_grab(WmwlHost *h, WmwlSurface *s) {
    if (h->popup_grab == NULL) return 1;
    if (g_wmwl_popup_member != NULL) {
        WmwlSurface *ptrs[WM_POPUP_NODES_MAX];
        WmwlPopupNode nodes[WM_POPUP_NODES_MAX];
        size_t count = popup_build_nodes(h, ptrs, nodes, WM_POPUP_NODES_MAX);
        if (count > 0) {
            uint32_t grab_idx = popup_index_of(ptrs, count, h->popup_grab);
            uint32_t target_idx = popup_index_of(ptrs, count, s);
            if (grab_idx != 0 && (s == NULL || target_idx != 0)) {
                return g_wmwl_popup_member(grab_idx, target_idx, nodes, count) != 0u ? 1 : 0;
            }
        }
    }
    WmwlSurface *cur = s;
    while (cur != NULL) {
        if (cur == h->popup_grab) return 1;
        if (cur->role == WM_ROLE_SUBSURFACE) cur = cur->parent;
        else cur = cur->popup_parent;
    }
    return 0;
}

void popup_grab_forget(WmwlHost *h, WmwlSurface *s);

void popup_grab_end(WmwlHost *h, int dismissed) {
    WmwlSurface *s = h->popup_grab;
    uint32_t act = wmwl_xdg_popup_grab_end(
        s != NULL ? 1u : 0u, dismissed ? 1u : 0u,
        (s != NULL && s->xdg_popup != NULL) ? 1u : 0u);
    if ((act & XDG_GRAB_ACT_CLEAR_CHAIN) == 0u) return;
    if ((act & XDG_GRAB_ACT_SEND_DONE) != 0u) xdg_popup_send_popup_done(s->xdg_popup);
    /* Clear grab flags on the whole nested chain so no parent is left
     * thinking it still owns a grab after a compositor-initiated dismissal. */
    while (s != NULL) {
        s->popup_grabbed = 0;
        WmwlSurface *parent = s->popup_grab_parent;
        s->popup_grab_parent = NULL;
        s = parent;
    }
    h->popup_grab = NULL;
    h->popup_grab_seat = NULL;
    if ((act & XDG_GRAB_ACT_FOCUS) != 0u) {
        keyboard_focus_update(h);
        pointer_focus_update(h, 0);
        pointer_constraint_focus_changed(h);
    }
}

void popup_grab_forget(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL) return;
    WmwlSurface *parent = s->popup_grab_parent;
    uint32_t act = wmwl_xdg_popup_grab_forget(
        h->popup_grab != NULL ? 1u : 0u,
        h->popup_grab == s ? 1u : 0u,
        parent != NULL ? 1u : 0u,
        (parent != NULL && parent->popup_grabbed) ? 1u : 0u,
        (parent != NULL && parent->xdg_popup != NULL) ? 1u : 0u);
    if ((act & XDG_GRAB_ACT_CLEAR_SELF) != 0u) {
        s->popup_grabbed = 0;
        s->popup_grab_parent = NULL;
    }
    if ((act & XDG_GRAB_ACT_RESTORE_PARENT) != 0u) {
        /* Explicit destroy of a nested grabbing popup returns the grab to
         * its grabbing parent popup. */
        h->popup_grab = parent;
    } else if ((act & XDG_GRAB_ACT_CLEAR_GRAB) != 0u) {
        h->popup_grab = NULL;
        h->popup_grab_seat = NULL;
    }
    if ((act & XDG_GRAB_ACT_FOCUS) != 0u) {
        keyboard_focus_update(h);
        pointer_focus_update(h, 0);
        pointer_constraint_focus_changed(h);
    }
}

static void popup_dismiss(WmwlSurface *s) {
    if (s->xdg_popup != NULL) xdg_popup_send_popup_done(s->xdg_popup);
    popup_grab_forget(s->host, s);
    popup_remove(s);
    s->popup_parent = NULL;
}

/* Dismiss every popup in the tree rooted at `root` (parent going away).
 * Walk down the parent links before clearing them: dismissing a parent first
 * used to detach nested children from the tree check and leave them in
 * h->popups pointing at the dismissed parent. */
static void popup_dismiss_subtree(WmwlHost *h, WmwlSurface *parent) {
    /* Restart the scan after each removal: popup_remove() self-links the
     * removed node, so a safe iterator modelled on it would loop forever. */
    for (;;) {
        WmwlSurface *found = NULL;
        WmwlSurface *s;
        wl_list_for_each(s, &h->popups, link_popup) {
            if (s->popup_parent == parent) { found = s; break; }
        }
        if (found == NULL) break;
        popup_dismiss_subtree(h, found);
        popup_dismiss(found);
    }
}

void popup_dismiss_tree(WmwlHost *h, WmwlSurface *root) {
    popup_dismiss_subtree(h, root);
}

/* Re-place reactive popups after their root's geometry changed. */
static void popup_reactive_update(WmwlHost *h, WmwlSurface *root) {
    WmwlSurface *s;
    wl_list_for_each(s, &h->popups, link_popup) {
        if (popup_root(s) != root) continue;
        if (!s->positioner.reactive) continue;
        popup_place(s);
        /* Popup configure may be resent after the initial configure only
         * with xdg-shell v3 (reposition/reactive); v2 clients get it once. */
        if (s->popup_configured && s->xdg_popup != NULL
            && wl_resource_get_version(s->xdg_popup) >= 3)
            popup_configure_send(s);
    }
}

static void srv_xdg_popup_grab(struct wl_client *client, struct wl_resource *res,
                          struct wl_resource *seat, uint32_t serial) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    WmwlHost *h = s != NULL ? s->host : NULL;
    if (s == NULL || h == NULL) return;
    WmwlSurface *parent = s->popup_parent;
    /* Serial 0 is never a valid user-action serial (before any input event
     * the last_* fields are also 0, which used to accept bogus grabs). */
    uint32_t act = wmwl_xdg_popup_grab_step(
        h->last_pointer_serial, h->last_key_serial, serial,
        h->popup_grab != NULL ? 1u : 0u,
        parent != NULL ? 1u : 0u,
        (h->popup_grab != NULL && parent != NULL && parent == h->popup_grab) ? 1u : 0u,
        (parent != NULL && parent->popup_grabbed) ? 1u : 0u,
        parent != NULL ? (uint32_t)parent->role : (uint32_t)WM_ROLE_NONE);
    if ((act & XDG_GRAB_ACT_INVALID) != 0u) {
        wl_resource_post_error(res, XDG_POPUP_ERROR_INVALID_GRAB, "invalid popup grab");
        return;
    }
    if ((act & (XDG_GRAB_ACT_TOP | XDG_GRAB_ACT_NESTED)) == 0u) return;
    if ((act & XDG_GRAB_ACT_NESTED) != 0u) s->popup_grab_parent = parent;
    h->popup_grab = s;
    h->popup_grab_seat = seat;
    s->popup_grabbed = 1;
    if ((act & XDG_GRAB_ACT_FOCUS) != 0u) {
        keyboard_focus_update(h);
        pointer_focus_update(h, 0);
        pointer_constraint_focus_changed(h);
    }
}

static void srv_xdg_popup_reposition(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *positioner, uint32_t token) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    WmwlPositioner *pos = positioner != NULL ? wl_resource_get_user_data(positioner) : NULL;
    XdgPositionerState pst = positioner_state_load(pos);
    uint32_t act = wmwl_xdg_popup_reposition_check(
        wl_resource_get_version(res), &pst,
        s->popup_configured ? 1u : 0u,
        s->popup_parent != NULL ? 1u : 0u);
    if ((act & XDG_POPUP_ACT_IGNORE) != 0u) return;
    if ((act & XDG_POPUP_ACT_ERR_INVALID_POSITIONER) != 0u) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_POSITIONER,
                               "incomplete positioner");
        return;
    }
    if ((act & XDG_POPUP_ACT_ERR_INVALID_SURFACE_STATE) != 0u) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE,
                               "popup is not mapped");
        return;
    }
    if ((act & XDG_POPUP_ACT_REPOSITION) == 0u) return;
    positioner_state_store(&s->positioner, &pst);
    popup_place(s);
    popup_configure_send_with_token(s, 1, token);
}

static const struct xdg_popup_interface xdg_popup_impl = {
    .destroy = xdg_popup_destroy_req,
    .grab = srv_xdg_popup_grab,
    .reposition = srv_xdg_popup_reposition,
};

static void xdg_popup_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    /* Children of a destroyed popup must not keep pointing at it. */
    if (s->host != NULL && s->host->display != NULL) popup_dismiss_tree(s->host, s);
    s->xdg_popup = NULL;
    popup_remove(s);
    s->popup_parent = NULL;
    XdgSurfaceState st = surface_state_load(s);
    uint32_t act = wmwl_xdg_surface_role_step(
        &st, XDG_SURF_EV_DESTROY_POPUP, 0, 0, 0);
    surface_state_store(s, &st);
    if ((act & XDG_SURF_ACT_CLEAR_RUNTIME) != 0u) s->ever_committed = 0;
}

static void srv_xdg_surface_get_toplevel(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    XdgSurfaceState st = surface_state_load(s);
    uint32_t act = wmwl_xdg_surface_role_step(
        &st, XDG_SURF_EV_GET_TOPLEVEL, 0, 0, 0);
    if ((act & XDG_SURF_ACT_ERR_ALREADY) != 0u) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "surface already has a role");
        return;
    }
    if (st.role != WM_ROLE_TOPLEVEL) return;
    surface_state_store(s, &st);
    s->id = g_host.next_win++;
    struct wl_resource *r = wl_resource_create(client, &xdg_toplevel_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    s->xdg_toplevel = r;
    wl_resource_set_implementation(r, &xdg_toplevel_impl, s, xdg_toplevel_resource_destroy);
}

static void srv_xdg_surface_get_popup(struct wl_client *client, struct wl_resource *res, uint32_t id,
                                 struct wl_resource *parent_res, struct wl_resource *positioner_res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    WmwlPositioner *pos = positioner_res != NULL ? wl_resource_get_user_data(positioner_res) : NULL;
    XdgPositionerState pst = positioner_state_load(pos);
    WmwlSurface *parent = parent_res != NULL ? wl_resource_get_user_data(parent_res) : NULL;
    XdgSurfaceState st = surface_state_load(s);
    uint32_t act = wmwl_xdg_get_popup_step(
        &st, &pst, parent != NULL ? 1u : 0u,
        parent != NULL ? (uint32_t)parent->role : (uint32_t)WM_ROLE_NONE);
    if ((act & XDG_SURF_ACT_ERR_ALREADY) != 0u) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "surface already has a role");
        return;
    }
    if ((act & XDG_SURF_ACT_ERR_POSITIONER) != 0u) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_POSITIONER, "incomplete positioner");
        return;
    }
    if ((act & XDG_SURF_ACT_ERR_PARENT) != 0u) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT, "invalid popup parent");
        return;
    }
    if (st.role != WM_ROLE_POPUP) return;
    surface_state_store(s, &st);
    s->id = g_host.next_win++;
    struct wl_resource *r = wl_resource_create(client, &xdg_popup_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    s->xdg_popup = r;
    s->popup_parent = parent;
    positioner_state_store(&s->positioner, &pst);
    wl_resource_set_implementation(r, &xdg_popup_impl, s, xdg_popup_resource_destroy);
    popup_place(s);
}

static void srv_xdg_surface_set_window_geometry(struct wl_client *client, struct wl_resource *res,
                                           int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    XdgGeometryState g = geometry_state_load(s);
    uint32_t act = wmwl_xdg_geometry_set(&g, x, y, w, h);
    if (act == XDG_GEOMETRY_ACT_INVALID_SIZE) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_INVALID_SIZE, "invalid window geometry");
        return;
    }
    /* Pending until the next commit (surface state is double-buffered). */
    geometry_state_store(s, &g);
}

static void srv_xdg_surface_ack_configure(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    /* Only a serial we actually sent can be acknowledged, and each configure
     * is consumed once (pending configures may be acked out of order from
     * the bounded ring; arbitrary/duplicate/zero serials are invalid). */
    XdgSurfaceState st = surface_state_load(s);
    int32_t n = wmwl_xdg_surface_ack_configure(
        &st, s->configure_serials, (size_t)s->configure_serial_capacity,
        (uint32_t)s->configure_serial_count, serial);
    if (n < 0) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_INVALID_SERIAL, "invalid configure serial");
        return;
    }
    s->configure_serial_count = n;
    surface_state_store(s, &st);
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = wmwl_resource_release,
    .get_toplevel = srv_xdg_surface_get_toplevel,
    .get_popup = srv_xdg_surface_get_popup,
    .set_window_geometry = srv_xdg_surface_set_window_geometry,
    .ack_configure = srv_xdg_surface_ack_configure,
};

static void xdg_surface_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->xdg_surface = NULL;
    int was_toplevel = s->role == WM_ROLE_TOPLEVEL;
    XdgSurfaceState st = surface_state_load(s);
    uint32_t act = wmwl_xdg_surface_role_step(
        &st, XDG_SURF_EV_DESTROY_SURFACE, 0, 0, 0);
    surface_state_store(s, &st);
    if ((act & XDG_SURF_ACT_CLEAR_GEOMETRY) != 0u) {
        XdgGeometryState g = geometry_state_load(s);
        wmwl_xdg_geometry_reset(&g);
        geometry_state_store(s, &g);
    }
    if ((act & XDG_SURF_ACT_RESET_SERIALS) != 0u) {
        free(s->configure_serials);
        s->configure_serials = NULL;
        s->configure_serial_count = 0;
        s->configure_serial_capacity = 0;
    }
    if ((act & XDG_SURF_ACT_CLEAR_RUNTIME) != 0u) {
        if (was_toplevel) toplevel_drag_surface_unmapped(s);
        surface_emit_destroy(s);
        stack_remove(s);
        popup_remove(s);
        s->wm_mapped = 0;
        s->drawable = 0;
        s->map_requested = 0;
        s->layout_assigned = 0;
        s->ever_committed = 0;
        focus_clear_if(s->host, s);
    }
}

/* --- xdg_positioner constraint solving --- */
/*
 * Port of Smithay's PositionerState::get_unconstrained_geometry, which the
 * Rust original relies on (compositor/xdg_shell.rs::unconstrain_popup). The
 * same algorithm exists as xdg_positioner_solve in wayland.blood; the native
 * test "wayland positioner solver matches the host" compares both over a
 * grid, so the two implementations cannot drift silently.
 *
 * The anchor/gravity wire enums are ordered enums (0..8), not bitfields.
 */

static int positioner_has_edge(uint32_t value, uint32_t edge) {
    switch (edge) {
    case XDG_POSITIONER_ANCHOR_TOP:
        return value == XDG_POSITIONER_ANCHOR_TOP
            || value == XDG_POSITIONER_ANCHOR_TOP_LEFT
            || value == XDG_POSITIONER_ANCHOR_TOP_RIGHT;
    case XDG_POSITIONER_ANCHOR_BOTTOM:
        return value == XDG_POSITIONER_ANCHOR_BOTTOM
            || value == XDG_POSITIONER_ANCHOR_BOTTOM_LEFT
            || value == XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    case XDG_POSITIONER_ANCHOR_LEFT:
        return value == XDG_POSITIONER_ANCHOR_LEFT
            || value == XDG_POSITIONER_ANCHOR_TOP_LEFT
            || value == XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    case XDG_POSITIONER_ANCHOR_RIGHT:
        return value == XDG_POSITIONER_ANCHOR_RIGHT
            || value == XDG_POSITIONER_ANCHOR_TOP_RIGHT
            || value == XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    }
    return 0;
}

static uint32_t positioner_invert_x(uint32_t v) {
    switch (v) {
    case XDG_POSITIONER_ANCHOR_LEFT: return XDG_POSITIONER_ANCHOR_RIGHT;
    case XDG_POSITIONER_ANCHOR_RIGHT: return XDG_POSITIONER_ANCHOR_LEFT;
    case XDG_POSITIONER_ANCHOR_TOP_LEFT: return XDG_POSITIONER_ANCHOR_TOP_RIGHT;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT: return XDG_POSITIONER_ANCHOR_TOP_LEFT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT: return XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: return XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    }
    return v;
}

static uint32_t positioner_invert_y(uint32_t v) {
    switch (v) {
    case XDG_POSITIONER_ANCHOR_TOP: return XDG_POSITIONER_ANCHOR_BOTTOM;
    case XDG_POSITIONER_ANCHOR_BOTTOM: return XDG_POSITIONER_ANCHOR_TOP;
    case XDG_POSITIONER_ANCHOR_TOP_LEFT: return XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT: return XDG_POSITIONER_ANCHOR_TOP_LEFT;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT: return XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: return XDG_POSITIONER_ANCHOR_TOP_RIGHT;
    }
    return v;
}

typedef struct PositionerGeo64 {
    int64_t x, y, w, h;
} PositionerGeo64;

static int32_t positioner_clamp_i32(int64_t value) {
    if (value > (int64_t)INT32_MAX) return INT32_MAX;
    if (value < (int64_t)INT32_MIN) return INT32_MIN;
    return (int32_t)value;
}

static PositionerGeo64 positioner_geometry64(const WmwlPositioner *p) {
    PositionerGeo64 geo;
    geo.w = (int64_t)p->width;
    geo.h = (int64_t)p->height;

    int64_t ax;
    if (positioner_has_edge(p->anchor, XDG_POSITIONER_ANCHOR_LEFT)) ax = (int64_t)p->anchor_x;
    else if (positioner_has_edge(p->anchor, XDG_POSITIONER_ANCHOR_RIGHT))
        ax = (int64_t)p->anchor_x + (int64_t)p->anchor_w;
    else ax = (int64_t)p->anchor_x + (int64_t)p->anchor_w / 2;
    int64_t ay;
    if (positioner_has_edge(p->anchor, XDG_POSITIONER_ANCHOR_TOP)) ay = (int64_t)p->anchor_y;
    else if (positioner_has_edge(p->anchor, XDG_POSITIONER_ANCHOR_BOTTOM))
        ay = (int64_t)p->anchor_y + (int64_t)p->anchor_h;
    else ay = (int64_t)p->anchor_y + (int64_t)p->anchor_h / 2;
    geo.x = (int64_t)p->offset_x + ax;
    geo.y = (int64_t)p->offset_y + ay;

    if (positioner_has_edge(p->gravity, XDG_POSITIONER_GRAVITY_TOP)) geo.y -= geo.h;
    else if (!positioner_has_edge(p->gravity, XDG_POSITIONER_GRAVITY_BOTTOM)) geo.y -= geo.h / 2;
    if (positioner_has_edge(p->gravity, XDG_POSITIONER_GRAVITY_LEFT)) geo.x -= geo.w;
    else if (!positioner_has_edge(p->gravity, XDG_POSITIONER_GRAVITY_RIGHT)) geo.x -= geo.w / 2;
    return geo;
}

static WmwlRect positioner_rect_from64(PositionerGeo64 geo) {
    WmwlRect out;
    out.x = positioner_clamp_i32(geo.x);
    out.y = positioner_clamp_i32(geo.y);
    out.w = positioner_clamp_i32(geo.w);
    out.h = positioner_clamp_i32(geo.h);
    return out;
}

static WmwlRect positioner_geometry(const WmwlPositioner *p) {
    return positioner_rect_from64(positioner_geometry64(p));
}

static void positioner_offsets64(PositionerGeo64 target, PositionerGeo64 popup,
                                 int64_t *left, int64_t *right,
                                 int64_t *top, int64_t *bottom) {
    *left = target.x - popup.x;
    *right = (popup.x + popup.w) - (target.x + target.w);
    *top = target.y - popup.y;
    *bottom = (popup.y + popup.h) - (target.y + target.h);
}

/* Positioner geometry constrained to `target` (parent-relative usable area):
 * flip, then slide, then resize, per the protocol's declared precedence.
 * All intermediate arithmetic is int64 so attacker-controlled INT32 extrema
 * (anchor rect, offset, size, target) cannot wrap; results are clamped to
 * int32 for the protocol output. */
static WmwlRect positioner_solve(WmwlPositioner p, WmwlRect target_in) {
    WmwlPositioner cur = p;
    PositionerGeo64 target;
    target.x = (int64_t)target_in.x;
    target.y = (int64_t)target_in.y;
    target.w = (int64_t)target_in.w;
    target.h = (int64_t)target_in.h;
    PositionerGeo64 geo = positioner_geometry64(&cur);
    int64_t off_l, off_r, off_t, off_b;
    positioner_offsets64(target, geo, &off_l, &off_r, &off_t, &off_b);

    if ((off_l > 0 || off_r > 0)
        && (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X)) {
        WmwlPositioner flipped = cur;
        flipped.anchor = positioner_invert_x(cur.anchor);
        flipped.gravity = positioner_invert_x(cur.gravity);
        PositionerGeo64 ng = positioner_geometry64(&flipped);
        int64_t nl, nr, nt, nb;
        positioner_offsets64(target, ng, &nl, &nr, &nt, &nb);
        if (nl <= 0 && nr <= 0) {
            cur = flipped;
            geo = ng;
            off_l = 0;
            off_r = 0;
        }
    }

    if ((off_t > 0 || off_b > 0)
        && (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y)) {
        WmwlPositioner flipped = cur;
        flipped.anchor = positioner_invert_y(cur.anchor);
        flipped.gravity = positioner_invert_y(cur.gravity);
        PositionerGeo64 ng = positioner_geometry64(&flipped);
        int64_t nl, nr, nt, nb;
        positioner_offsets64(target, ng, &nl, &nr, &nt, &nb);
        if (nt <= 0 && nb <= 0) {
            cur = flipped;
            geo = ng;
            off_t = 0;
            off_b = 0;
        }
    }

    if ((off_l > 0 || off_r > 0)
        && (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X)) {
        if (off_l > 0) geo.x += off_l;
        else if (off_r > 0) geo.x -= off_r < -off_l ? off_r : -off_l;
        positioner_offsets64(target, geo, &off_l, &off_r, &off_t, &off_b);
    }

    if ((off_t > 0 || off_b > 0)
        && (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y)) {
        if (off_t > 0) geo.y += off_t;
        else if (off_b > 0) geo.y -= off_b < -off_t ? off_b : -off_t;
        positioner_offsets64(target, geo, &off_l, &off_r, &off_t, &off_b);
    }

    if (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X) {
        if (off_l > 0 && off_l < geo.w) { geo.x += off_l; geo.w -= off_l; }
        if (off_r > 0 && off_r < geo.w) geo.w -= off_r;
    }

    if (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y) {
        if (off_t > 0 && off_t < geo.h) { geo.y += off_t; geo.h -= off_t; }
        if (off_b > 0 && off_b < geo.h) geo.h -= off_b;
    }

    WmwlRect out = positioner_rect_from64(geo);
    if (out.w < 1) out.w = 1;
    if (out.h < 1) out.h = 1;
    return out;
}

static WmwlPositioner *positioner_of(struct wl_resource *res) {
    return wl_resource_get_user_data(res);
}

static void srv_xdg_positioner_set_size(struct wl_client *client, struct wl_resource *res, int32_t w, int32_t h) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    XdgPositionerState st = positioner_state_load(pos);
    uint32_t act = wmwl_xdg_positioner_set_size(&st, w, h);
    if ((act & XDG_POS_ACT_INVALID) != 0u) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid size");
        return;
    }
    positioner_state_store(pos, &st);
}
static void srv_xdg_positioner_set_anchor_rect(struct wl_client *client, struct wl_resource *res,
                                          int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    XdgPositionerState st = positioner_state_load(pos);
    uint32_t act = wmwl_xdg_positioner_set_anchor_rect(&st, x, y, w, h);
    if ((act & XDG_POS_ACT_INVALID) != 0u) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "negative anchor rect");
        return;
    }
    positioner_state_store(pos, &st);
}
static void srv_xdg_positioner_set_anchor(struct wl_client *client, struct wl_resource *res, uint32_t anchor) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    XdgPositionerState st = positioner_state_load(pos);
    uint32_t act = wmwl_xdg_positioner_set_anchor(&st, anchor);
    if ((act & XDG_POS_ACT_INVALID) != 0u) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid anchor");
        return;
    }
    positioner_state_store(pos, &st);
}
static void srv_xdg_positioner_set_gravity(struct wl_client *client, struct wl_resource *res, uint32_t gravity) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    XdgPositionerState st = positioner_state_load(pos);
    uint32_t act = wmwl_xdg_positioner_set_gravity(&st, gravity);
    if ((act & XDG_POS_ACT_INVALID) != 0u) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid gravity");
        return;
    }
    positioner_state_store(pos, &st);
}
static void srv_xdg_positioner_set_constraint_adjustment(struct wl_client *client, struct wl_resource *res, uint32_t adj) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    XdgPositionerState st = positioner_state_load(pos);
    uint32_t act = wmwl_xdg_positioner_set_constraint(&st, adj);
    if ((act & XDG_POS_ACT_INVALID) != 0u) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid constraint adjustment");
        return;
    }
    positioner_state_store(pos, &st);
}
static void srv_xdg_positioner_set_offset(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    XdgPositionerState st = positioner_state_load(pos);
    wmwl_xdg_positioner_set_offset(&st, x, y);
    positioner_state_store(pos, &st);
}
static void srv_xdg_positioner_set_reactive(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    XdgPositionerState st = positioner_state_load(pos);
    wmwl_xdg_positioner_set_reactive(&st);
    positioner_state_store(pos, &st);
}
static void srv_xdg_positioner_set_parent_size(struct wl_client *client, struct wl_resource *res, int32_t w, int32_t h) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    XdgPositionerState st = positioner_state_load(pos);
    wmwl_xdg_positioner_set_parent_size(&st, w, h);
    positioner_state_store(pos, &st);
}
static void srv_xdg_positioner_set_parent_configure(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    XdgPositionerState st = positioner_state_load(pos);
    wmwl_xdg_positioner_set_parent_configure(&st, serial);
    positioner_state_store(pos, &st);
}
static const struct xdg_positioner_interface xdg_positioner_impl = {
    .destroy = wmwl_resource_release,
    .set_size = srv_xdg_positioner_set_size,
    .set_anchor_rect = srv_xdg_positioner_set_anchor_rect,
    .set_anchor = srv_xdg_positioner_set_anchor,
    .set_gravity = srv_xdg_positioner_set_gravity,
    .set_constraint_adjustment = srv_xdg_positioner_set_constraint_adjustment,
    .set_offset = srv_xdg_positioner_set_offset,
    .set_reactive = srv_xdg_positioner_set_reactive,
    .set_parent_size = srv_xdg_positioner_set_parent_size,
    .set_parent_configure = srv_xdg_positioner_set_parent_configure,
};

static void xdg_positioner_resource_destroy(struct wl_resource *res) {
    free(wl_resource_get_user_data(res));
}

static void srv_xdg_wm_base_create_positioner(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &xdg_positioner_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlPositioner *pos = calloc(1, sizeof *pos);
    if (pos == NULL) {
        wl_resource_destroy(r);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &xdg_positioner_impl, pos, xdg_positioner_resource_destroy);
}

static void srv_xdg_wm_base_get_xdg_surface(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, struct wl_resource *surface_res) {
    WmwlSurface *s = wl_resource_get_user_data(surface_res);
    if (s == NULL) return;
    XdgSurfaceState st = surface_state_load(s);
    uint32_t act = wmwl_xdg_surface_role_step(
        &st, XDG_SURF_EV_GET_SURFACE, 0, 0, 0);
    if ((act & XDG_SURF_ACT_ERR_ROLE) != 0u) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_ROLE, "surface already has a role");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &xdg_surface_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    surface_state_store(s, &st);
    s->xdg_surface = r;
    /* Window geometry and configure serials belong to this xdg_surface: a
     * fresh one starts clean. */
    if ((act & XDG_SURF_ACT_CLEAR_GEOMETRY) != 0u) {
        XdgGeometryState g = geometry_state_load(s);
        wmwl_xdg_geometry_reset(&g);
        geometry_state_store(s, &g);
    }
    if ((act & XDG_SURF_ACT_RESET_SERIALS) != 0u) {
        free(s->configure_serials);
        s->configure_serials = NULL;
        s->configure_serial_count = 0;
        s->configure_serial_capacity = 0;
    }
    wl_resource_set_implementation(r, &xdg_surface_impl, s, xdg_surface_resource_destroy);
}

static void srv_xdg_wm_base_pong(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client; (void)res; (void)serial;
}

static const struct xdg_wm_base_interface xdg_wm_base_impl = {
    .destroy = wmwl_resource_release,
    .create_positioner = srv_xdg_wm_base_create_positioner,
    .get_xdg_surface = srv_xdg_wm_base_get_xdg_surface,
    .pong = srv_xdg_wm_base_pong,
};

void xdg_wm_base_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &xdg_wm_base_interface, version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wm_base_list_ensure();
    WmwlWmBaseRes *b = calloc(1, sizeof *b);
    if (b != NULL) {
        b->resource = res;
        b->client = client;
        wl_list_insert(&g_wm_bases, &b->link);
    }
    wl_resource_set_implementation(res, &xdg_wm_base_impl, NULL,
                                   xdg_wm_base_resource_destroy);
}

/* --- input from the parent seat --- */

/* Defined with the popup machinery below. */
int popup_within_grab(WmwlHost *h, WmwlSurface *s);
void popup_grab_end(WmwlHost *h, int dismissed);
int32_t wmwl_test_positioner_solve(int32_t width, int32_t height,
                                  int32_t ax, int32_t ay, int32_t aw, int32_t ah,
                                  uint32_t anchor, uint32_t gravity, uint32_t constraint,
                                  int32_t ox, int32_t oy,
                                  int32_t tx, int32_t ty, int32_t tw, int32_t th,
                                  WmwlRect *out) {
    if (out == NULL) return 0;
    WmwlPositioner p;
    memset(&p, 0, sizeof p);
    p.width = width;
    p.height = height;
    p.anchor_x = ax;
    p.anchor_y = ay;
    p.anchor_w = aw;
    p.anchor_h = ah;
    p.anchor = anchor;
    p.gravity = gravity;
    p.constraint = constraint;
    p.offset_x = ox;
    p.offset_y = oy;
    WmwlRect target;
    target.x = tx;
    target.y = ty;
    target.w = tw;
    target.h = th;
    *out = positioner_solve(p, target);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Native xdg-shell protocol regression hooks (Blood integration tests)       */
/* ------------------------------------------------------------------------- */

typedef struct XdgTestClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *xdg;
    int alive;
} XdgTestClient;

static int xt_pump(XdgTestClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(c->display) < 0) { c->alive = 0; return 0; }
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) { c->alive = 0; return 0; }
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return c->alive;
}

static void xt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    XdgTestClient *c = data;
    if (iface == NULL) return;
    if (strcmp(iface, wl_compositor_interface.name) == 0)
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4 ? version : 4);
    else if (strcmp(iface, wl_shm_interface.name) == 0)
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (strcmp(iface, wl_seat_interface.name) == 0)
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   version < 9 ? version : 9);
    else if (strcmp(iface, xdg_wm_base_interface.name) == 0)
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 5 ? version : 5);
}

static void xt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener xt_registry_listener = {
    .global = xt_registry_global,
    .global_remove = xt_registry_remove,
};

static int xt_open(WmwlHost *h, uint64_t handle, XdgTestClient *c) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    if (h == NULL || h->socket[0] == 0) return 0;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { c->alive = 0; return 0; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        return 0;
    }
    wl_registry_add_listener(c->registry, &xt_registry_listener, c);
    xt_pump(c, 6);
    return c->alive && c->compositor != NULL && c->shm != NULL
        && c->xdg != NULL && c->seat != NULL;
}

static void xt_close(XdgTestClient *c) {
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    if (c->host != NULL && c->host->display != NULL && c->host->loop != NULL) {
        for (int i = 0; i < 4; i++) {
            wl_event_loop_dispatch(c->host->loop, 0);
            wl_display_flush_clients(c->host->display);
        }
    }
}

static int xt_expect_error(XdgTestClient *c, const struct wl_interface *iface,
                           uint32_t code, const char *label) {
    if (c == NULL || c->display == NULL) return 0;
    for (int i = 0; i < 24; i++) {
        if (wl_display_get_error(c->display) == EPROTO) break;
        xt_pump(c, 1);
    }
    if (wl_display_get_error(c->display) != EPROTO) {
        fprintf(stderr, "instantwm[xdg-test]: %s: no protocol error (err=%d)\n",
                label, wl_display_get_error(c->display));
        return 0;
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t got_code = wl_display_get_protocol_error(c->display, &got_iface, &got_id);
    if (got_iface != iface || got_code != code) {
        fprintf(stderr, "instantwm[xdg-test]: %s: expected %s(%u), got %s(%u)\n",
                label, iface != NULL ? iface->name : "?", (unsigned)code,
                got_iface != NULL ? got_iface->name : "?", (unsigned)got_code);
        return 0;
    }
    return 1;
}

static void xt_drain_events(WmwlHost *h) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
}

static int xt_wait_map_request(WmwlHost *h, uint32_t *win) {
    WmwlEvent ev;
    for (int i = 0; i < 2048; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { *win = ev.win; return 1; }
    }
    return 0;
}

typedef struct XdgTestBuf {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int32_t w, h;
} XdgTestBuf;

static int xt_buf_new(XdgTestClient *c, XdgTestBuf *b, int32_t w, int32_t h,
                      uint32_t argb) {
    memset(b, 0, sizeof *b);
    if (c->shm == NULL || w <= 0 || h <= 0) return 0;
    size_t size = (size_t)w * (size_t)h * 4u;
    int fd = memfd_create("instantwm-xdg-test", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    for (size_t i = 0; i < size; i += 4) {
        data[i] = (uint8_t)(argb & 0xffu);
        data[i + 1] = (uint8_t)((argb >> 8) & 0xffu);
        data[i + 2] = (uint8_t)((argb >> 16) & 0xffu);
        data[i + 3] = (uint8_t)((argb >> 24) & 0xffu);
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return 0; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (b->buffer == NULL) { munmap(data, size); return 0; }
    b->data = data;
    b->size = size;
    b->w = w;
    b->h = h;
    return 1;
}

static void xt_buf_destroy(XdgTestBuf *b) {
    if (b == NULL) return;
    if (b->buffer != NULL) { wl_buffer_destroy(b->buffer); b->buffer = NULL; }
    if (b->data != NULL) { munmap(b->data, b->size); b->data = NULL; }
}

typedef struct XdgTestTop {
    XdgTestClient *c;
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    uint32_t win;
    int auto_ack;
    int configure_count;
    uint32_t serials[16];
    int serial_count;
    int32_t last_w, last_h;
    uint32_t states[16];
    int state_count;
    int bounds_count;
    int32_t bounds_w, bounds_h;
    int caps_count;
    uint32_t caps[8];
    int close_count;
    XdgTestBuf buf;
    int has_buf;
} XdgTestTop;

static void xt_top_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    XdgTestTop *t = data;
    if (t->serial_count < 16) t->serials[t->serial_count++] = serial;
    if (t->auto_ack) xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener xt_top_xs_listener = {
    .configure = xt_top_xs_configure,
};

static void xt_top_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w,
                                int32_t h, struct wl_array *states) {
    (void)tl;
    XdgTestTop *t = data;
    t->configure_count++;
    t->last_w = w;
    t->last_h = h;
    t->state_count = 0;
    if (states != NULL && states->data != NULL) {
        uint32_t *vals = states->data;
        size_t n = states->size / sizeof(uint32_t);
        for (size_t i = 0; i < n && t->state_count < 16; i++)
            t->states[t->state_count++] = vals[i];
    }
}
static void xt_top_tl_close(void *data, struct xdg_toplevel *tl) {
    (void)tl;
    ((XdgTestTop *)data)->close_count++;
}
static void xt_top_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)tl;
    XdgTestTop *t = data;
    t->bounds_count++;
    t->bounds_w = w;
    t->bounds_h = h;
}
static void xt_top_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)tl;
    XdgTestTop *t = data;
    t->caps_count = 0;
    if (caps != NULL && caps->data != NULL) {
        uint32_t *vals = caps->data;
        size_t n = caps->size / sizeof(uint32_t);
        for (size_t i = 0; i < n && t->caps_count < 8; i++)
            t->caps[t->caps_count++] = vals[i];
    }
}
static const struct xdg_toplevel_listener xt_top_tl_listener = {
    .configure = xt_top_tl_configure,
    .close = xt_top_tl_close,
    .configure_bounds = xt_top_tl_bounds,
    .wm_capabilities = xt_top_tl_caps,
};

static int xt_top_create(XdgTestClient *c, XdgTestTop *t, const char *title) {
    memset(t, 0, sizeof *t);
    t->c = c;
    t->auto_ack = 1;
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    t->surface = wl_compositor_create_surface(c->compositor);
    if (t->surface == NULL) return 0;
    t->xs = xdg_wm_base_get_xdg_surface(c->xdg, t->surface);
    if (t->xs == NULL) return 0;
    xdg_surface_add_listener(t->xs, &xt_top_xs_listener, t);
    t->tl = xdg_surface_get_toplevel(t->xs);
    if (t->tl == NULL) return 0;
    xdg_toplevel_add_listener(t->tl, &xt_top_tl_listener, t);
    if (title != NULL) xdg_toplevel_set_title(t->tl, title);
    wl_surface_commit(t->surface);
    xt_pump(c, 6);
    return xt_wait_map_request(c->host, &t->win);
}

static int xt_top_map(XdgTestClient *c, XdgTestTop *t, int32_t x, int32_t y,
                      int32_t w, int32_t h) {
    if (!wmwl_configure(c->handle, t->win, x, y, w, h)) return 0;
    if (!wmwl_map(c->handle, t->win)) return 0;
    xt_pump(c, 4);
    return 1;
}

static int xt_top_attach(XdgTestClient *c, XdgTestTop *t, int32_t w, int32_t h,
                         uint32_t argb) {
    if (!xt_buf_new(c, &t->buf, w, h, argb)) return 0;
    t->has_buf = 1;
    wl_surface_attach(t->surface, t->buf.buffer, 0, 0);
    wl_surface_damage(t->surface, 0, 0, w, h);
    wl_surface_commit(t->surface);
    xt_pump(c, 4);
    return 1;
}

static void xt_top_destroy(XdgTestTop *t) {
    if (t->tl != NULL) { xdg_toplevel_destroy(t->tl); t->tl = NULL; }
    if (t->xs != NULL) { xdg_surface_destroy(t->xs); t->xs = NULL; }
    if (t->surface != NULL) { wl_surface_destroy(t->surface); t->surface = NULL; }
    if (t->has_buf) { xt_buf_destroy(&t->buf); t->has_buf = 0; }
}

typedef struct XdgTestPopup {
    XdgTestClient *c;
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_popup *pop;
    int auto_ack;
    int configure_count;
    uint32_t serials[8];
    int serial_count;
    int32_t x, y, w, h;
    int repositioned_count;
    uint32_t last_token;
    int done_count;
} XdgTestPopup;

static void xt_popup_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    XdgTestPopup *p = data;
    if (p->serial_count < 8) p->serials[p->serial_count++] = serial;
    if (p->auto_ack) xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener xt_popup_xs_listener = {
    .configure = xt_popup_xs_configure,
};

static void xt_popup_configure(void *data, struct xdg_popup *pop, int32_t x,
                               int32_t y, int32_t w, int32_t h) {
    (void)pop;
    XdgTestPopup *p = data;
    p->configure_count++;
    p->x = x;
    p->y = y;
    p->w = w;
    p->h = h;
}
static void xt_popup_done(void *data, struct xdg_popup *pop) {
    (void)pop;
    ((XdgTestPopup *)data)->done_count++;
}
static void xt_popup_repositioned(void *data, struct xdg_popup *pop, uint32_t token) {
    (void)pop;
    XdgTestPopup *p = data;
    p->repositioned_count++;
    p->last_token = token;
}
static const struct xdg_popup_listener xt_popup_listener = {
    .configure = xt_popup_configure,
    .popup_done = xt_popup_done,
    .repositioned = xt_popup_repositioned,
};

static struct xdg_positioner *xt_positioner(XdgTestClient *c, int32_t w, int32_t h,
                                            int32_t ax, int32_t ay, int32_t aw, int32_t ah,
                                            uint32_t anchor, uint32_t gravity,
                                            uint32_t constraint, int32_t ox, int32_t oy) {
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
    if (pos == NULL) return NULL;
    xdg_positioner_set_size(pos, w, h);
    xdg_positioner_set_anchor_rect(pos, ax, ay, aw, ah);
    xdg_positioner_set_anchor(pos, anchor);
    xdg_positioner_set_gravity(pos, gravity);
    xdg_positioner_set_constraint_adjustment(pos, constraint);
    xdg_positioner_set_offset(pos, ox, oy);
    return pos;
}

static int xt_popup_create(XdgTestClient *c, XdgTestPopup *p, struct xdg_surface *parent,
                           int32_t w, int32_t h, int32_t ax, int32_t ay, int32_t aw, int32_t ah,
                           uint32_t anchor, uint32_t gravity, uint32_t constraint,
                           int32_t ox, int32_t oy, int auto_ack, int commit) {
    memset(p, 0, sizeof *p);
    p->c = c;
    p->auto_ack = auto_ack;
    if (c->compositor == NULL || c->xdg == NULL || parent == NULL) return 0;
    p->surface = wl_compositor_create_surface(c->compositor);
    if (p->surface == NULL) return 0;
    p->xs = xdg_wm_base_get_xdg_surface(c->xdg, p->surface);
    if (p->xs == NULL) return 0;
    xdg_surface_add_listener(p->xs, &xt_popup_xs_listener, p);
    struct xdg_positioner *pos = xt_positioner(c, w, h, ax, ay, aw, ah,
                                               anchor, gravity, constraint, ox, oy);
    if (pos == NULL) return 0;
    p->pop = xdg_surface_get_popup(p->xs, parent, pos);
    xdg_positioner_destroy(pos);
    if (p->pop == NULL) return 0;
    xdg_popup_add_listener(p->pop, &xt_popup_listener, p);
    if (commit) {
        wl_surface_commit(p->surface);
        xt_pump(c, 6);
    }
    return 1;
}

static void xt_popup_destroy(XdgTestPopup *p) {
    if (p->pop != NULL) { xdg_popup_destroy(p->pop); p->pop = NULL; }
    if (p->xs != NULL) { xdg_surface_destroy(p->xs); p->xs = NULL; }
    if (p->surface != NULL) { wl_surface_destroy(p->surface); p->surface = NULL; }
}

static int xt_state_has(XdgTestTop *t, uint32_t state) {
    for (int i = 0; i < t->state_count; i++) {
        if (t->states[i] == state) return 1;
    }
    return 0;
}

static int xt_count_configure_events(WmwlHost *h, uint32_t win, uint32_t *modes,
                                     int64_t *values, int cap) {
    WmwlEvent ev;
    int n = 0;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind != WM_EVENT_CONFIGURE_REQUEST || ev.win != win) continue;
        if (n < cap) {
            modes[n] = ev.mode;
            values[n] = ev.data[0];
        }
        n++;
    }
    return n;
}

static int xt_count_property_events(WmwlHost *h, uint32_t win, uint32_t *modes, int cap) {
    WmwlEvent ev;
    int n = 0;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind != WM_EVENT_PROPERTY_NOTIFY || ev.win != win) continue;
        if (n < cap) modes[n] = ev.mode;
        n++;
    }
    return n;
}

int32_t wmwl_test_xdg_shell_surface(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;

    /* Role conflicts: a second get_toplevel/get_popup errors on the existing
     * role surface; binding xdg_surface for a surface that already has one
     * errors with wm_base.role. */
    {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        (void)xdg_surface_get_toplevel(xs);
        (void)xdg_surface_get_toplevel(xs);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "second get_toplevel")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "role-parent")) { xt_close(&c); return 0; }
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        struct xdg_positioner *pos = xt_positioner(&c, 40, 30, 0, 0, 10, 10,
            XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0);
        (void)xdg_surface_get_popup(xs, t.xs, pos);
        (void)xdg_surface_get_toplevel(xs);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "toplevel after popup role")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        (void)xdg_wm_base_get_xdg_surface(c.xdg, surf);
        (void)xdg_wm_base_get_xdg_surface(c.xdg, surf);
        if (!xt_expect_error(&c, &xdg_wm_base_interface, XDG_WM_BASE_ERROR_ROLE,
                             "second get_xdg_surface")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        (void)xdg_surface_get_toplevel(xs);
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c.xdg);
        (void)xdg_surface_get_popup(xs, NULL, pos);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "get_popup on toplevel role")) ok = 0;
        xt_close(&c);
    }

    /* Window geometry: pending state is not visible until commit; commit
     * latches it; zero/negative sizes raise invalid_size. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "geometry-test")) {
            xt_close(&c); return 0;
        }
        if (!xt_top_map(&c, &t, 10, 20, 120, 80)) { xt_close(&c); return 0; }
        WmwlProps props;
        memset(&props, 0, sizeof props);
        if (!wmwl_read_props(handle, t.win, &props) || props.w != 120 || props.h != 80) {
            fprintf(stderr, "instantwm[xdg-test]: initial geometry %dx%d\n",
                    (int)props.w, (int)props.h);
            ok = 0;
        }
        if (ok) {
            xdg_surface_set_window_geometry(t.xs, 10, 20, 60, 40);
            xt_pump(&c, 4);
            memset(&props, 0, sizeof props);
            if (!wmwl_read_props(handle, t.win, &props) || props.w != 120 || props.h != 80) {
                fprintf(stderr, "instantwm[xdg-test]: pending geometry latched early %dx%d\n",
                        (int)props.w, (int)props.h);
                ok = 0;
            }
        }
        if (ok) {
            wl_surface_commit(t.surface);
            xt_pump(&c, 4);
            memset(&props, 0, sizeof props);
            if (!wmwl_read_props(handle, t.win, &props) || props.w != 60 || props.h != 40) {
                fprintf(stderr, "instantwm[xdg-test]: committed geometry %dx%d\n",
                        (int)props.w, (int)props.h);
                ok = 0;
            }
        }
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        xdg_surface_set_window_geometry(xs, 0, 0, 0, 20);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_INVALID_SIZE, "zero geometry width")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        xdg_surface_set_window_geometry(xs, 0, 0, 20, -1);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_INVALID_SIZE, "negative geometry height")) ok = 0;
        xt_close(&c);
    }

    /* ack_configure: out-of-order pending acks are accepted; duplicate,
     * unknown/stale and zero serials are invalid. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "ack-test")) { xt_close(&c); return 0; }
        t.auto_ack = 0;
        if (!xt_top_map(&c, &t, 0, 0, 120, 90)) { xt_close(&c); return 0; }
        (void)wmwl_configure(handle, t.win, 0, 0, 150, 110);
        xt_pump(&c, 5);
        if (t.serial_count < 2) {
            fprintf(stderr, "instantwm[xdg-test]: expected two configure serials, got %d\n",
                    t.serial_count);
            ok = 0;
        }
        if (ok) {
            xdg_surface_ack_configure(t.xs, t.serials[1]);
            xdg_surface_ack_configure(t.xs, t.serials[0]);
            xt_pump(&c, 4);
            WmwlProps props;
            memset(&props, 0, sizeof props);
            if (!c.alive || wl_display_get_error(c.display) != 0
                || !wmwl_read_props(handle, t.win, &props)
                || (props.flags & WM_PROP_CONFIGURED) == 0u) {
                fprintf(stderr, "instantwm[xdg-test]: out-of-order acks failed\n");
                ok = 0;
            }
        }
        if (ok) {
            xdg_surface_ack_configure(t.xs, t.serials[0]);
            if (!xt_expect_error(&c, &xdg_surface_interface,
                                 XDG_SURFACE_ERROR_INVALID_SERIAL, "duplicate ack")) ok = 0;
        }
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "stale-ack")) { xt_close(&c); return 0; }
        t.auto_ack = 0;
        if (!xt_top_map(&c, &t, 0, 0, 120, 90)) { xt_close(&c); return 0; }
        xt_pump(&c, 4);
        if (t.serial_count < 1) ok = 0;
        if (ok) {
            xdg_surface_ack_configure(t.xs, t.serials[0] + 424242u);
            if (!xt_expect_error(&c, &xdg_surface_interface,
                                 XDG_SURFACE_ERROR_INVALID_SERIAL, "stale ack")) ok = 0;
        }
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        xdg_surface_ack_configure(xs, 0);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_INVALID_SERIAL, "zero ack")) ok = 0;
        xt_close(&c);
    }
    return ok ? 1 : 0;
}

int32_t wmwl_test_xdg_shell_toplevel(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "top-props")) { xt_close(&c); return 0; }
        if (!xt_top_map(&c, &t, 20, 30, 200, 150)) { xt_close(&c); return 0; }
        if (!xt_top_attach(&c, &t, 200, 150, 0xFF224466u)) { xt_close(&c); return 0; }
        xt_drain_events(h);
        xdg_toplevel_set_title(t.tl, "new-title");
        xdg_toplevel_set_app_id(t.tl, "new.app");
        xdg_toplevel_set_max_size(t.tl, 640, 480);
        xdg_toplevel_set_min_size(t.tl, 200, 150);
        xt_pump(&c, 5);
        uint32_t modes[8];
        int n = xt_count_property_events(h, t.win, modes, 8);
        if (n != 4 || modes[0] != WM_PROP_ID_TITLE || modes[1] != WM_PROP_ID_APP_ID
            || modes[2] != WM_PROP_ID_SIZE || modes[3] != WM_PROP_ID_SIZE) {
            fprintf(stderr, "instantwm[xdg-test]: property event order n=%d\n", n);
            ok = 0;
        }
        WmwlProps props;
        memset(&props, 0, sizeof props);
        if (ok && (!wmwl_read_props(handle, t.win, &props)
                   || strcmp((const char *)props.title, "new-title") != 0
                   || strcmp((const char *)props.app_id, "new.app") != 0
                   || props.min_w != 200 || props.min_h != 150
                   || props.max_w != 640 || props.max_h != 480)) {
            fprintf(stderr, "instantwm[xdg-test]: toplevel props mismatch\n");
            ok = 0;
        }
        if (ok) {
            /* Configure requests preserve order and set/unset flags. */
            xt_drain_events(h);
            xdg_toplevel_set_maximized(t.tl);
            xdg_toplevel_unset_maximized(t.tl);
            xdg_toplevel_set_fullscreen(t.tl, NULL);
            xdg_toplevel_unset_fullscreen(t.tl);
            xdg_toplevel_set_minimized(t.tl);
            xt_pump(&c, 4);
            uint32_t req_modes[8] = { 0 };
            int64_t req_vals[8] = { 0 };
            n = xt_count_configure_events(h, t.win, req_modes, req_vals, 8);
            if (n != 5
                || req_modes[0] != WM_CONFIGURE_MAXIMIZE || req_vals[0] != 1
                || req_modes[1] != WM_CONFIGURE_MAXIMIZE || req_vals[1] != 0
                || req_modes[2] != WM_CONFIGURE_FULLSCREEN || req_vals[2] != 1
                || req_modes[3] != WM_CONFIGURE_FULLSCREEN || req_vals[3] != 0
                || req_modes[4] != WM_CONFIGURE_MINIMIZE || req_vals[4] != 1) {
                fprintf(stderr, "instantwm[xdg-test]: configure request events n=%d\n", n);
                ok = 0;
            }
        }
        if (ok) {
            /* Parent property transition points at the parent window id. */
            xt_drain_events(h);
            XdgTestTop child;
            if (!xt_top_create(&c, &child, "top-child")) { xt_close(&c); return 0; }
            xt_drain_events(h);
            xdg_toplevel_set_parent(child.tl, t.tl);
            xt_pump(&c, 4);
            n = xt_count_property_events(h, child.win, modes, 8);
            memset(&props, 0, sizeof props);
            if (n != 1 || modes[0] != WM_PROP_ID_PARENT
                || !wmwl_read_props(handle, child.win, &props)
                || props.parent != t.win) {
                fprintf(stderr, "instantwm[xdg-test]: set_parent event/state failed n=%d parent=%u\n",
                        n, props.parent);
                ok = 0;
            }
            if (ok) {
                xt_drain_events(h);
                xdg_toplevel_set_parent(child.tl, NULL);
                xt_pump(&c, 4);
                n = xt_count_property_events(h, child.win, modes, 8);
                memset(&props, 0, sizeof props);
                if (n != 1 || modes[0] != WM_PROP_ID_PARENT
                    || !wmwl_read_props(handle, child.win, &props)
                    || props.parent != 0u) {
                    fprintf(stderr, "instantwm[xdg-test]: clear_parent failed\n");
                    ok = 0;
                }
            }
            if (ok) xt_top_destroy(&child);
        }
        if (ok) {
            /* v5 configure_bounds / wm_capabilities and state flags. */
            if (t.bounds_count < 1 || t.bounds_w != 640 || t.bounds_h != 480
                || t.caps_count != 3 || t.caps[0] != 2u
                || t.caps[1] != 3u || t.caps[2] != 4u) {
                fprintf(stderr, "instantwm[xdg-test]: bounds %d (%d x %d) caps %d\n",
                        t.bounds_count, (int)t.bounds_w, (int)t.bounds_h, t.caps_count);
                ok = 0;
            }
        }
        if (ok) {
            int before = t.configure_count;
            (void)wmwl_set_fullscreen(handle, t.win, 1);
            xt_pump(&c, 4);
            if (t.configure_count <= before || t.state_count != 1
                || !xt_state_has(&t, XDG_TOPLEVEL_STATE_FULLSCREEN)
                || t.last_w != 200 || t.last_h != 150) {
                fprintf(stderr, "instantwm[xdg-test]: fullscreen configure failed\n");
                ok = 0;
            }
            if (ok) {
                (void)wmwl_set_fullscreen(handle, t.win, 0);
                xt_pump(&c, 4);
                if (xt_state_has(&t, XDG_TOPLEVEL_STATE_FULLSCREEN)) {
                    fprintf(stderr, "instantwm[xdg-test]: fullscreen state stuck\n");
                    ok = 0;
                }
            }
            if (ok) {
                (void)wmwl_set_maximized(handle, t.win, 1, 1);
                xt_pump(&c, 4);
                if (t.state_count != 1 || !xt_state_has(&t, XDG_TOPLEVEL_STATE_MAXIMIZED)) {
                    fprintf(stderr, "instantwm[xdg-test]: maximized configure failed\n");
                    ok = 0;
                }
                (void)wmwl_set_maximized(handle, t.win, 1, 0);
                xt_pump(&c, 4);
                if (xt_state_has(&t, XDG_TOPLEVEL_STATE_MAXIMIZED)) {
                    fprintf(stderr, "instantwm[xdg-test]: half-maximized advertised\n");
                    ok = 0;
                }
                (void)wmwl_set_maximized(handle, t.win, 0, 0);
                xt_pump(&c, 2);
            }
            if (ok) {
                (void)wmwl_set_tiled(handle, t.win, 1);
                xt_pump(&c, 4);
                if (!xt_state_has(&t, XDG_TOPLEVEL_STATE_TILED_LEFT)
                    || !xt_state_has(&t, XDG_TOPLEVEL_STATE_TILED_RIGHT)
                    || !xt_state_has(&t, XDG_TOPLEVEL_STATE_TILED_TOP)
                    || !xt_state_has(&t, XDG_TOPLEVEL_STATE_TILED_BOTTOM)) {
                    fprintf(stderr, "instantwm[xdg-test]: tiled states missing\n");
                    ok = 0;
                }
                (void)wmwl_set_tiled(handle, t.win, 0);
                xt_pump(&c, 2);
            }
            if (ok) {
                (void)wmwl_focus(handle, t.win);
                xt_pump(&c, 4);
                if (!xt_state_has(&t, XDG_TOPLEVEL_STATE_ACTIVATED)) {
                    fprintf(stderr, "instantwm[xdg-test]: activated state missing\n");
                    ok = 0;
                }
                (void)wmwl_focus(handle, 0);
                xt_pump(&c, 2);
            }
        }
        xt_close(&c);
    }
    /* Compositor states are omitted when the configure size is unusable
     * (an unassigned toplevel maps with 0x0), and appear once a size is set. */
    if (ok) {
        /* Fresh client whose toplevel is mapped without layout_assigned. */
        XdgTestClient z;
        if (!xt_open(h, handle, &z)) return 0;
        xt_drain_events(h);
        XdgTestTop zt;
        if (!xt_top_create(&z, &zt, "zero-two")) { xt_close(&z); return 0; }
        if (!wmwl_map(handle, zt.win)) { xt_close(&z); return 0; }
        xt_pump(&z, 4);
        if (zt.last_w != 0 || zt.last_h != 0
            || zt.state_count != 0) {
            fprintf(stderr, "instantwm[xdg-test]: unassigned configure %dx%d states=%d\n",
                    (int)zt.last_w, (int)zt.last_h, zt.state_count);
            ok = 0;
        }
        if (ok) {
            (void)wmwl_set_fullscreen(handle, zt.win, 1);
            xt_pump(&z, 4);
            if (zt.last_w != 0 || zt.last_h != 0
                || xt_state_has(&zt, XDG_TOPLEVEL_STATE_FULLSCREEN)) {
                fprintf(stderr, "instantwm[xdg-test]: fullscreen advertised at 0x0\n");
                ok = 0;
            }
        }
        if (ok) {
            (void)wmwl_configure(handle, zt.win, 0, 0, 180, 120);
            xt_pump(&z, 4);
            if (zt.last_w != 180 || zt.last_h != 120
                || !xt_state_has(&zt, XDG_TOPLEVEL_STATE_FULLSCREEN)) {
                fprintf(stderr, "instantwm[xdg-test]: fullscreen missing after size %dx%d\n",
                        (int)zt.last_w, (int)zt.last_h);
                ok = 0;
            }
        }
        (void)wmwl_set_fullscreen(handle, zt.win, 0);
        xt_close(&z);
    }
    return ok ? 1 : 0;
}

int32_t wmwl_test_xdg_shell_popup(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    /* Incomplete positioner at get_popup. */
    {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "pop-pos")) { xt_close(&c); return 0; }
        struct wl_surface *psurf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c.xdg, psurf);
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c.xdg);
        (void)xdg_surface_get_popup(pxs, t.xs, pos);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_WM_BASE_ERROR_INVALID_POSITIONER, "incomplete positioner")) ok = 0;
        xt_close(&c);
    }
    /* Roleless parent. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *plain = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *plain_xs = xdg_wm_base_get_xdg_surface(c.xdg, plain);
        struct wl_surface *psurf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c.xdg, psurf);
        struct xdg_positioner *pos = xt_positioner(&c, 40, 30, 0, 0, 10, 10,
            XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0);
        (void)xdg_surface_get_popup(pxs, plain_xs, pos);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT, "roleless parent")) ok = 0;
        xt_close(&c);
    }
    /* Positioner setter validation errors. */
    struct {
        int kind;
        const char *label;
    } perr[] = {
        { 0, "positioner zero size" },
        { 1, "positioner negative anchor rect" },
        { 2, "positioner invalid anchor" },
        { 3, "positioner invalid gravity" },
        { 4, "positioner invalid constraint mask" },
    };
    for (size_t i = 0; ok && i < sizeof perr / sizeof perr[0]; i++) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c.xdg);
        if (perr[i].kind == 0) xdg_positioner_set_size(pos, 0, 10);
        else if (perr[i].kind == 1) xdg_positioner_set_anchor_rect(pos, 0, 0, -1, 10);
        else if (perr[i].kind == 2) xdg_positioner_set_anchor(pos, 99u);
        else if (perr[i].kind == 3) xdg_positioner_set_gravity(pos, 99u);
        else xdg_positioner_set_constraint_adjustment(pos, 0x40u);
        if (!xt_expect_error(&c, &xdg_positioner_interface,
                             XDG_POSITIONER_ERROR_INVALID_INPUT, perr[i].label)) ok = 0;
        xt_close(&c);
    }
    /* Reposition errors: incomplete positioner before unmapped state, then
     * unmapped popup error. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "repos-err")) { xt_close(&c); return 0; }
        XdgTestPopup p;
        if (!xt_popup_create(&c, &p, t.xs, 40, 30, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 0)) {
            xt_close(&c); return 0;
        }
        struct xdg_positioner *bad = xdg_wm_base_create_positioner(c.xdg);
        xdg_popup_reposition(p.pop, bad, 7u);
        if (!xt_expect_error(&c, &xdg_popup_interface,
                             XDG_WM_BASE_ERROR_INVALID_POSITIONER, "reposition bad positioner")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "repos-unmapped")) { xt_close(&c); return 0; }
        XdgTestPopup p;
        if (!xt_popup_create(&c, &p, t.xs, 40, 30, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 0)) {
            xt_close(&c); return 0;
        }
        struct xdg_positioner *good = xt_positioner(&c, 40, 30, 5, 5, 10, 10,
            XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0);
        xdg_popup_reposition(p.pop, good, 7u);
        if (!xt_expect_error(&c, &xdg_popup_interface,
                             XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE, "reposition unmapped popup")) ok = 0;
        xt_close(&c);
    }
    /* Successful reposition emits repositioned(token), configure and a new
     * xdg_surface configure for the new positioner geometry. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "repos-ok")) { xt_close(&c); return 0; }
        XdgTestPopup p;
        if (!xt_popup_create(&c, &p, t.xs, 40, 30, 0, 0, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        if (!p.configure_count || p.w != 40 || p.h != 30) {
            fprintf(stderr, "instantwm[xdg-test]: initial popup configure %dx%d count=%d\n",
                    (int)p.w, (int)p.h, p.configure_count);
            ok = 0;
        }
        if (ok) {
            struct xdg_positioner *pos = xt_positioner(&c, 50, 20, 10, 10, 5, 5,
                XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
                0, 20, 30);
            xdg_popup_reposition(p.pop, pos, 0x1234u);
            xdg_positioner_destroy(pos);
            xt_pump(&c, 6);
            if (p.repositioned_count != 1 || p.last_token != 0x1234u
                || p.x != 30 || p.y != 40 || p.w != 50 || p.h != 20
                || p.serial_count < 2) {
                fprintf(stderr, "instantwm[xdg-test]: reposition result rep=%d tok=%u at %d,%d %dx%d serials=%d\n",
                        p.repositioned_count, (unsigned)p.last_token,
                        (int)p.x, (int)p.y, (int)p.w, (int)p.h, p.serial_count);
                ok = 0;
            }
        }
        xt_close(&c);
    }
    /* Constraint adjustment: unconstrained bottom-right placement versus
     * flip-x/flip-y after the parent sits at the output edge. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "place-parent")) { xt_close(&c); return 0; }
        if (!xt_top_map(&c, &t, 400, 300, 200, 100)) { xt_close(&c); return 0; }
        XdgTestPopup p1;
        if (!xt_popup_create(&c, &p1, t.xs, 100, 80, 180, 92, 20, 10,
                             XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        if (p1.x != 200 || p1.y != 102 || p1.w != 100 || p1.h != 80) {
            fprintf(stderr, "instantwm[xdg-test]: unconstrained popup at %d,%d %dx%d\n",
                    (int)p1.x, (int)p1.y, (int)p1.w, (int)p1.h);
            ok = 0;
        }
        if (ok) {
            XdgTestPopup p2;
            if (!xt_popup_create(&c, &p2, t.xs, 100, 80, 180, 92, 20, 10,
                                 XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
                                 XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
                                 XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X
                                 | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
                                 0, 0, 1, 1)) {
                xt_close(&c); return 0;
            }
            if (p2.x != 80 || p2.y != 12 || p2.w != 100 || p2.h != 80) {
                fprintf(stderr, "instantwm[xdg-test]: flipped popup at %d,%d %dx%d\n",
                        (int)p2.x, (int)p2.y, (int)p2.w, (int)p2.h);
                ok = 0;
            }
            xt_popup_destroy(&p2);
        }
        xt_close(&c);
    }
    return ok ? 1 : 0;
}

int32_t wmwl_test_xdg_shell_grab(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    /* Serial 0 grab error. */
    {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "grab-zero")) { xt_close(&c); return 0; }
        XdgTestPopup p;
        if (!xt_popup_create(&c, &p, t.xs, 50, 40, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        xdg_popup_grab(p.pop, c.seat, 0u);
        if (!xt_expect_error(&c, &xdg_popup_interface,
                             XDG_POPUP_ERROR_INVALID_GRAB, "popup grab serial 0")) ok = 0;
        xt_close(&c);
    }
    /* Valid top grab, nested child grab, destroy child restores parent, then
     * destroy parent clears the grab. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "grab-tree")) { xt_close(&c); return 0; }
        if (!xt_top_map(&c, &t, 10, 10, 200, 150)) { xt_close(&c); return 0; }
        if (!xt_top_attach(&c, &t, 200, 150, 0xFF224466u)) { xt_close(&c); return 0; }
        xt_pump(&c, 5);
        (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 1);
        (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 0);
        xt_pump(&c, 6);
        uint32_t serial = h->last_pointer_serial;
        if (serial == 0u) {
            fprintf(stderr, "instantwm[xdg-test]: no pointer serial\n");
            ok = 0;
        }
        XdgTestPopup p1, p2;
        memset(&p1, 0, sizeof p1);
        memset(&p2, 0, sizeof p2);
        if (ok && !xt_popup_create(&c, &p1, t.xs, 60, 40, 5, 5, 10, 10,
                                   XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                   XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            ok = 0;
        }
        if (ok && !xt_popup_create(&c, &p2, p1.xs, 40, 30, 0, 0, 10, 10,
                                   XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                   XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            ok = 0;
        }
        WmwlSurface *top_s = surface_by_id(h, t.win);
        XdgTestBuf b1 = { 0 }, b2 = { 0 };
        if (ok && (!xt_buf_new(&c, &b1, 60, 40, 0xFF00AA00u)
                   || !xt_buf_new(&c, &b2, 40, 30, 0xFF0000AAu))) ok = 0;
        if (ok) {
            wl_surface_attach(p1.surface, b1.buffer, 0, 0);
            wl_surface_damage(p1.surface, 0, 0, 60, 40);
            wl_surface_commit(p1.surface);
            wl_surface_attach(p2.surface, b2.buffer, 0, 0);
            wl_surface_damage(p2.surface, 0, 0, 40, 30);
            wl_surface_commit(p2.surface);
            xt_pump(&c, 5);
            xdg_popup_grab(p1.pop, c.seat, serial);
            xt_pump(&c, 4);
            WmwlSurface *p1_s = h->popup_grab;
            if (p1_s == NULL || p1_s->popup_parent != top_s
                || p1_s->popup_grabbed != 1 || !c.alive) {
                fprintf(stderr, "instantwm[xdg-test]: top grab failed\n");
                ok = 0;
            }
            if (ok) {
                xdg_popup_grab(p2.pop, c.seat, serial);
                xt_pump(&c, 4);
                WmwlSurface *p2_s = h->popup_grab;
                if (p2_s == NULL || p2_s == p1_s
                    || p2_s->popup_parent != p1_s
                    || p2_s->popup_grab_parent != p1_s
                    || p2_s->popup_grabbed != 1
                    || h->popup_grab_seat == NULL) {
                    fprintf(stderr, "instantwm[xdg-test]: nested grab failed\n");
                    ok = 0;
                }
                if (ok) {
                    xdg_popup_destroy(p2.pop);
                    p2.pop = NULL;
                    xt_pump(&c, 4);
                    if (h->popup_grab != p1_s || p1_s->popup_grabbed != 1) {
                        fprintf(stderr, "instantwm[xdg-test]: grab not restored to parent\n");
                        ok = 0;
                    }
                    xdg_popup_destroy(p1.pop);
                    p1.pop = NULL;
                    xt_pump(&c, 4);
                    if (h->popup_grab != NULL || h->popup_grab_seat != NULL) {
                        fprintf(stderr, "instantwm[xdg-test]: grab not cleared\n");
                        ok = 0;
                    }
                }
            }
        }
        xt_buf_destroy(&b1);
        xt_buf_destroy(&b2);
        if (p2.xs != NULL) { xdg_surface_destroy(p2.xs); p2.xs = NULL; }
        if (p2.surface != NULL) { wl_surface_destroy(p2.surface); p2.surface = NULL; }
        if (p1.xs != NULL) { xdg_surface_destroy(p1.xs); p1.xs = NULL; }
        if (p1.surface != NULL) { wl_surface_destroy(p1.surface); p1.surface = NULL; }
        xt_close(&c);
    }
    /* Non-topmost destroy raises not_the_topmost_popup; parent/child
     * destruction then works child-first. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "destroy-top")) { xt_close(&c); return 0; }
        XdgTestPopup p1, p2;
        if (!xt_popup_create(&c, &p1, t.xs, 50, 40, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)
            || !xt_popup_create(&c, &p2, p1.xs, 40, 30, 0, 0, 10, 10,
                                XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        xdg_popup_destroy(p1.pop);
        if (!xt_expect_error(&c, &xdg_wm_base_interface,
                             XDG_WM_BASE_ERROR_NOT_THE_TOPMOST_POPUP, "non-topmost destroy")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "destroy-ok")) { xt_close(&c); return 0; }
        XdgTestPopup p1, p2;
        if (!xt_popup_create(&c, &p1, t.xs, 50, 40, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)
            || !xt_popup_create(&c, &p2, p1.xs, 40, 30, 0, 0, 10, 10,
                                XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        xdg_popup_destroy(p2.pop);
        p2.pop = NULL;
        xdg_popup_destroy(p1.pop);
        p1.pop = NULL;
        xt_pump(&c, 4);
        if (!c.alive || wl_display_get_error(c.display) != 0) ok = 0;
        xt_close(&c);
    }
    /* Destroying the parent toplevel dismisses the whole nested popup tree
     * with popup_done for each child. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "dismiss-tree")) { xt_close(&c); return 0; }
        if (!xt_top_map(&c, &t, 40, 40, 200, 120)) { xt_close(&c); return 0; }
        if (!xt_top_attach(&c, &t, 200, 120, 0xFF101010u)) { xt_close(&c); return 0; }
        XdgTestPopup p1, p2;
        if (!xt_popup_create(&c, &p1, t.xs, 80, 60, 10, 10, 20, 10,
                             XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)
            || !xt_popup_create(&c, &p2, p1.xs, 40, 30, 0, 0, 20, 10,
                                XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        XdgTestBuf b1 = { 0 }, b2 = { 0 };
        if (!xt_buf_new(&c, &b1, 80, 60, 0xFF00FF00u)
            || !xt_buf_new(&c, &b2, 40, 30, 0xFF0000FFu)) {
            xt_close(&c); return 0;
        }
        wl_surface_attach(p1.surface, b1.buffer, 0, 0);
        wl_surface_damage(p1.surface, 0, 0, 80, 60);
        wl_surface_commit(p1.surface);
        wl_surface_attach(p2.surface, b2.buffer, 0, 0);
        wl_surface_damage(p2.surface, 0, 0, 40, 30);
        wl_surface_commit(p2.surface);
        xt_pump(&c, 6);
        wl_surface_destroy(t.surface);
        t.surface = NULL;
        t.xs = NULL;
        t.tl = NULL;
        xt_pump(&c, 8);
        if (p1.done_count < 1 || p2.done_count < 1 || !c.alive
            || wl_display_get_error(c.display) != 0) {
            fprintf(stderr, "instantwm[xdg-test]: tree dismiss done=%d/%d alive=%d\n",
                    p1.done_count, p2.done_count, c.alive);
            ok = 0;
        }
        xt_buf_destroy(&b1);
        xt_buf_destroy(&b2);
        xt_close(&c);
    }
    return ok ? 1 : 0;
}
