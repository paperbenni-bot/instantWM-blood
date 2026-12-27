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
