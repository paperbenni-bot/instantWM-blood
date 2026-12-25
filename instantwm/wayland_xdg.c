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

void toplevel_configure_send(WmwlSurface *s) {
    WmwlHost *h = s->host;
    if (s->xdg_toplevel == NULL || s->xdg_surface == NULL) return;
    int32_t w = s->sw > 0 ? s->sw : 1;
    int32_t ht = s->sh > 0 ? s->sh : 1;
    struct wl_array states;
    wl_array_init(&states);
    uint32_t *st;
    if (s->state_fullscreen) { st = wl_array_add(&states, sizeof *st); if (st) *st = XDG_TOPLEVEL_STATE_FULLSCREEN; }
    if (s->state_maximized_v && s->state_maximized_h) { st = wl_array_add(&states, sizeof *st); if (st) *st = XDG_TOPLEVEL_STATE_MAXIMIZED; }
    if (s->state_activated) { st = wl_array_add(&states, sizeof *st); if (st) *st = XDG_TOPLEVEL_STATE_ACTIVATED; }
    xdg_toplevel_send_configure(s->xdg_toplevel, w, ht, &states);
    wl_array_release(&states);
    uint32_t serial = wl_display_next_serial(h->display);
    xdg_surface_send_configure(s->xdg_surface, serial);
    s->configure_serial = serial;
    surface_track_configure(s, serial);
    s->configure_w = w;
    s->configure_h = ht;
    popup_reactive_update(h, s);
}

void popup_grab_forget(WmwlHost *h, WmwlSurface *s);
void popup_dismiss_tree(WmwlHost *h, WmwlSurface *root);
void popup_place(WmwlSurface *s);
void popup_configure_send(WmwlSurface *s);
static WmwlRect positioner_solve(WmwlPositioner p, WmwlRect target);

/* ------------------------------------------------------------------------- */
/* xdg-shell (server side)                                                    */
/* ------------------------------------------------------------------------- */

static void xdg_toplevel_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void srv_xdg_toplevel_set_parent(struct wl_client *client, struct wl_resource *res,
                                   struct wl_resource *parent) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    WmwlSurface *p = parent != NULL ? wl_resource_get_user_data(parent) : NULL;
    s->parent_id = p != NULL ? p->id : 0u;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_PARENT;
    push_event(s->host, ev);
}

static void srv_xdg_toplevel_set_title(struct wl_client *client, struct wl_resource *res, const char *title) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    free(s->title);
    s->title = strdup(title != NULL ? title : "");
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_TITLE;
    push_event(s->host, ev);
    toplevel_ext_props(s);
}

static void srv_xdg_toplevel_set_app_id(struct wl_client *client, struct wl_resource *res, const char *app_id) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    free(s->app_id);
    s->app_id = strdup(app_id != NULL ? app_id : "");
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_APP_ID;
    push_event(s->host, ev);
    toplevel_ext_props(s);
}

static void srv_xdg_toplevel_show_window_menu(struct wl_client *client, struct wl_resource *res,
                                         struct wl_resource *seat, uint32_t serial, int32_t x, int32_t y) {
    (void)client; (void)res; (void)seat; (void)serial; (void)x; (void)y; /* TODO */
}

static void srv_xdg_toplevel_move(struct wl_client *client, struct wl_resource *res,
                             struct wl_resource *seat, uint32_t serial) {
    (void)client; (void)res; (void)seat; (void)serial;
    /* TODO: interactive move (would need a pointer grab + the WM loop). */
}

static void srv_xdg_toplevel_resize(struct wl_client *client, struct wl_resource *res,
                               struct wl_resource *seat, uint32_t serial, uint32_t edges) {
    (void)client; (void)res; (void)seat; (void)serial; (void)edges; /* TODO */
}

static void srv_xdg_toplevel_set_max_size(struct wl_client *client, struct wl_resource *res, int32_t w, int32_t h) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->max_w = w;
    s->max_h = h;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_SIZE;
    push_event(s->host, ev);
}

static void srv_xdg_toplevel_set_min_size(struct wl_client *client, struct wl_resource *res, int32_t w, int32_t h) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->min_w = w;
    s->min_h = h;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_SIZE;
    push_event(s->host, ev);
}

static void xdg_toplevel_request(WmwlSurface *s, uint32_t kind, int on) {
    WmwlEvent ev = event_new(WM_EVENT_CONFIGURE_REQUEST, s->id);
    ev.mode = kind;
    ev.data[0] = on ? 1 : 0;
    push_event(s->host, ev);
}

static void srv_xdg_toplevel_set_maximized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request(s, WM_CONFIGURE_MAXIMIZE, 1);
}

static void srv_xdg_toplevel_unset_maximized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request(s, WM_CONFIGURE_MAXIMIZE, 0);
}

static void srv_xdg_toplevel_set_fullscreen(struct wl_client *client, struct wl_resource *res, struct wl_resource *output) {
    (void)client; (void)output;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request(s, WM_CONFIGURE_FULLSCREEN, 1);
}

static void srv_xdg_toplevel_unset_fullscreen(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request(s, WM_CONFIGURE_FULLSCREEN, 0);
}

static void srv_xdg_toplevel_set_minimized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) xdg_toplevel_request(s, WM_CONFIGURE_MINIMIZE, 1);
}

static const struct xdg_toplevel_interface xdg_toplevel_impl = {
    .destroy = xdg_toplevel_destroy_req,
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
    if (s->role == WM_ROLE_TOPLEVEL) {
        toplevel_drag_surface_unmapped(s);
        surface_emit_destroy(s);
        stack_remove(s);
        s->wm_mapped = 0;
        s->drawable = 0;
        s->map_requested = 0;
        s->ever_committed = 0;
        s->role = WM_ROLE_NONE;
        focus_clear_if(s->host, s);
    }
}

static void xdg_popup_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

/* --- popup placement and grabs --- */

void popup_place(WmwlSurface *s) {
    if (s->popup_parent == NULL) return;
    WmwlHost *h = s->host;
    WmwlSurface *p = s->popup_parent;
    WmwlRect target;
    /* Usable area in the parent surface's coordinate space: popup geometry is
     * parent-relative, so translate the output rect by the parent's origin. */
    target.x = -p->sx;
    target.y = -p->sy;
    target.w = h->width;
    target.h = h->height;
    WmwlRect geo = positioner_solve(s->positioner, target);
    s->popup_x = geo.x;
    s->popup_y = geo.y;
    s->popup_w = geo.w > 0 ? geo.w : 1;
    s->popup_h = geo.h > 0 ? geo.h : 1;
    s->sw = s->popup_w;
    s->sh = s->popup_h;
    s->sx = p->sx + geo.x;
    s->sy = p->sy + geo.y;
}

void popup_configure_send(WmwlSurface *s) {
    if (s->xdg_popup == NULL || s->xdg_surface == NULL) return;
    xdg_popup_send_configure(s->xdg_popup, s->popup_x, s->popup_y,
                             (uint32_t)s->sw, (uint32_t)s->sh);
    uint32_t serial = wl_display_next_serial(s->host->display);
    xdg_surface_send_configure(s->xdg_surface, serial);
    s->configure_serial = serial;
    surface_track_configure(s, serial);
    s->popup_configured = 1;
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

#define WM_POPUP_NODES_MAX 128

static uint32_t popup_index_of(WmwlSurface **ptrs, size_t count, WmwlSurface *s) {
    if (s == NULL) return 0u;
    for (size_t i = 0; i < count; i++) {
        if (ptrs[i] == s) return (uint32_t)(i + 1u);
    }
    return 0u;
}

/* Is `s` part of the grab popup's surface tree (popup chain + subsurfaces)? */
int popup_within_grab(WmwlHost *h, WmwlSurface *s) {
    if (h->popup_grab == NULL) return 1;
    if (g_wmwl_popup_member != NULL) {
        WmwlSurface *ptrs[WM_POPUP_NODES_MAX];
        WmwlPopupNode nodes[WM_POPUP_NODES_MAX];
        size_t count = 0;
        WmwlSurface *it;
        wl_list_for_each(it, &h->surfaces, link) {
            if (count >= WM_POPUP_NODES_MAX) { count = 0; break; }
            ptrs[count++] = it;
        }
        if (count > 0) {
            uint32_t grab_idx = popup_index_of(ptrs, count, h->popup_grab);
            uint32_t target_idx = popup_index_of(ptrs, count, s);
            if (grab_idx != 0 && (s == NULL || target_idx != 0)) {
                for (size_t i = 0; i < count; i++) {
                    WmwlSurface *cur = ptrs[i];
                    nodes[i].id = cur->id;
                    nodes[i].role = (uint32_t)cur->role;
                    nodes[i].parent = popup_index_of(ptrs, count, cur->parent);
                    nodes[i].popup_parent = popup_index_of(ptrs, count, cur->popup_parent);
                }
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
    if (s == NULL) return;
    if (dismissed && s->xdg_popup != NULL) xdg_popup_send_popup_done(s->xdg_popup);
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
    keyboard_focus_update(h);
    pointer_focus_update(h, 0);
}

void popup_grab_forget(WmwlHost *h, WmwlSurface *s) {
    if (h->popup_grab != s) return;
    s->popup_grabbed = 0;
    WmwlSurface *parent = s->popup_grab_parent;
    s->popup_grab_parent = NULL;
    if (parent != NULL && parent->popup_grabbed && parent->xdg_popup != NULL) {
        /* Explicit destroy of a nested grabbing popup returns the grab to
         * its grabbing parent popup. */
        h->popup_grab = parent;
    } else {
        h->popup_grab = NULL;
        h->popup_grab_seat = NULL;
    }
    keyboard_focus_update(h);
    pointer_focus_update(h, 0);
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
        if (s->popup_configured) popup_configure_send(s);
    }
}

static void srv_xdg_popup_grab(struct wl_client *client, struct wl_resource *res,
                          struct wl_resource *seat, uint32_t serial) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    WmwlHost *h = s != NULL ? s->host : NULL;
    if (s == NULL || h == NULL) return;
    /* Serial 0 is never a valid user-action serial (before any input event
     * the last_* fields are also 0, which used to accept bogus grabs). */
    int valid_serial = serial != 0u
        && ((h->last_pointer_serial != 0u && serial == h->last_pointer_serial)
            || (h->last_key_serial != 0u && serial == h->last_key_serial));
    WmwlSurface *parent = s->popup_parent;
    int nested_ok = h->popup_grab != NULL && parent != NULL && parent == h->popup_grab
        && parent->popup_grabbed && parent->role == WM_ROLE_POPUP;
    int top_ok = h->popup_grab == NULL && parent != NULL
        && (parent->role != WM_ROLE_POPUP || parent->popup_grabbed);
    if (!valid_serial || (!top_ok && !nested_ok)) {
        wl_resource_post_error(res, XDG_POPUP_ERROR_INVALID_GRAB, "invalid popup grab");
        return;
    }
    if (nested_ok) s->popup_grab_parent = parent;
    h->popup_grab = s;
    h->popup_grab_seat = seat;
    s->popup_grabbed = 1;
    keyboard_focus_update(h);
    pointer_focus_update(h, 0);
}

static void srv_xdg_popup_reposition(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *positioner, uint32_t token) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    WmwlPositioner *pos = positioner != NULL ? wl_resource_get_user_data(positioner) : NULL;
    if (pos != NULL) s->positioner = *pos;
    popup_place(s);
    popup_configure_send(s);
    if (wl_resource_get_version(res) >= 3) xdg_popup_send_repositioned(res, token);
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
    if (s->role == WM_ROLE_POPUP) {
        s->role = WM_ROLE_NONE;
        s->ever_committed = 0;
    }
}

static void xdg_surface_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void srv_xdg_surface_get_toplevel(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if (s->role != WM_ROLE_NONE) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "surface already has a role");
        return;
    }
    s->role = WM_ROLE_TOPLEVEL;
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
    if (s->role != WM_ROLE_NONE) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "surface already has a role");
        return;
    }
    WmwlPositioner *pos = positioner_res != NULL ? wl_resource_get_user_data(positioner_res) : NULL;
    if (pos == NULL || pos->width <= 0 || pos->height <= 0
        || pos->anchor_w <= 0 || pos->anchor_h <= 0) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_POSITIONER, "incomplete positioner");
        return;
    }
    WmwlSurface *parent = parent_res != NULL ? wl_resource_get_user_data(parent_res) : NULL;
    if (parent == NULL || parent->role == WM_ROLE_NONE || parent->role == WM_ROLE_SUBSURFACE) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT, "invalid popup parent");
        return;
    }
    s->role = WM_ROLE_POPUP;
    s->id = g_host.next_win++;
    struct wl_resource *r = wl_resource_create(client, &xdg_popup_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    s->xdg_popup = r;
    s->popup_parent = parent;
    s->positioner = *pos;
    wl_resource_set_implementation(r, &xdg_popup_impl, s, xdg_popup_resource_destroy);
    popup_place(s);
}

static void srv_xdg_surface_set_window_geometry(struct wl_client *client, struct wl_resource *res,
                                           int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_INVALID_SIZE, "invalid window geometry");
        return;
    }
    /* Pending until the next commit (surface state is double-buffered). */
    s->geo_pending_valid = 1;
    s->geo_pending_x = x;
    s->geo_pending_y = y;
    s->geo_pending_w = w;
    s->geo_pending_h = h;
}

static void srv_xdg_surface_ack_configure(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    /* Only a serial we actually sent can be acknowledged, and each configure
     * is consumed once (pending configures may be acked out of order from
     * the bounded ring; arbitrary/duplicate/zero serials are invalid). */
    if (!surface_consume_configure_serial(s, serial)) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_INVALID_SERIAL, "invalid configure serial");
        return;
    }
    s->configured = 1;
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = xdg_surface_destroy_req,
    .get_toplevel = srv_xdg_surface_get_toplevel,
    .get_popup = srv_xdg_surface_get_popup,
    .set_window_geometry = srv_xdg_surface_set_window_geometry,
    .ack_configure = srv_xdg_surface_ack_configure,
};

static void xdg_surface_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->xdg_surface = NULL;
    s->has_geometry = 0;
    s->geo_pending_valid = 0;
    if (s->role == WM_ROLE_TOPLEVEL || s->role == WM_ROLE_POPUP) {
        if (s->role == WM_ROLE_TOPLEVEL) toplevel_drag_surface_unmapped(s);
        surface_emit_destroy(s);
        stack_remove(s);
        popup_remove(s);
        s->wm_mapped = 0;
        s->drawable = 0;
        s->map_requested = 0;
        s->ever_committed = 0;
        s->role = WM_ROLE_NONE;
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

static WmwlRect positioner_geometry(const WmwlPositioner *p) {
    WmwlRect geo;
    geo.x = p->offset_x;
    geo.y = p->offset_y;
    geo.w = p->width;
    geo.h = p->height;

    int32_t ax;
    if (positioner_has_edge(p->anchor, XDG_POSITIONER_ANCHOR_LEFT)) ax = p->anchor_x;
    else if (positioner_has_edge(p->anchor, XDG_POSITIONER_ANCHOR_RIGHT)) ax = p->anchor_x + p->anchor_w;
    else ax = p->anchor_x + p->anchor_w / 2;
    int32_t ay;
    if (positioner_has_edge(p->anchor, XDG_POSITIONER_ANCHOR_TOP)) ay = p->anchor_y;
    else if (positioner_has_edge(p->anchor, XDG_POSITIONER_ANCHOR_BOTTOM)) ay = p->anchor_y + p->anchor_h;
    else ay = p->anchor_y + p->anchor_h / 2;
    geo.x += ax;
    geo.y += ay;

    if (positioner_has_edge(p->gravity, XDG_POSITIONER_GRAVITY_TOP)) geo.y -= geo.h;
    else if (!positioner_has_edge(p->gravity, XDG_POSITIONER_GRAVITY_BOTTOM)) geo.y -= geo.h / 2;
    if (positioner_has_edge(p->gravity, XDG_POSITIONER_GRAVITY_LEFT)) geo.x -= geo.w;
    else if (!positioner_has_edge(p->gravity, XDG_POSITIONER_GRAVITY_RIGHT)) geo.x -= geo.w / 2;
    return geo;
}

/* Positioner geometry constrained to `target` (parent-relative usable area):
 * flip, then slide, then resize, per the protocol's declared precedence. */
static WmwlRect positioner_solve(WmwlPositioner p, WmwlRect target) {
    WmwlPositioner cur = p;
    WmwlRect geo = positioner_geometry(&cur);
    int32_t off_l = target.x - geo.x;
    int32_t off_r = (geo.x + geo.w) - (target.x + target.w);
    int32_t off_t = target.y - geo.y;
    int32_t off_b = (geo.y + geo.h) - (target.y + target.h);

    if ((off_l > 0 || off_r > 0)
        && (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X)) {
        WmwlPositioner flipped = cur;
        flipped.anchor = positioner_invert_x(cur.anchor);
        flipped.gravity = positioner_invert_x(cur.gravity);
        WmwlRect ng = positioner_geometry(&flipped);
        int32_t nl = target.x - ng.x;
        int32_t nr = (ng.x + ng.w) - (target.x + target.w);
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
        WmwlRect ng = positioner_geometry(&flipped);
        int32_t nt = target.y - ng.y;
        int32_t nb = (ng.y + ng.h) - (target.y + target.h);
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
        off_l = target.x - geo.x;
        off_r = (geo.x + geo.w) - (target.x + target.w);
    }

    if ((off_t > 0 || off_b > 0)
        && (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y)) {
        if (off_t > 0) geo.y += off_t;
        else if (off_b > 0) geo.y -= off_b < -off_t ? off_b : -off_t;
        off_t = target.y - geo.y;
        off_b = (geo.y + geo.h) - (target.y + target.h);
    }

    if (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X) {
        if (off_l > 0 && off_l < geo.w) { geo.x += off_l; geo.w -= off_l; }
        if (off_r > 0 && off_r < geo.w) geo.w -= off_r;
    }

    if (cur.constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y) {
        if (off_t > 0 && off_t < geo.h) { geo.y += off_t; geo.h -= off_t; }
        if (off_b > 0 && off_b < geo.h) geo.h -= off_b;
    }

    return geo;
}

static WmwlPositioner *positioner_of(struct wl_resource *res) {
    return wl_resource_get_user_data(res);
}

static void srv_xdg_positioner_set_size(struct wl_client *client, struct wl_resource *res, int32_t w, int32_t h) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid size");
        return;
    }
    pos->width = w;
    pos->height = h;
}
static void srv_xdg_positioner_set_anchor_rect(struct wl_client *client, struct wl_resource *res,
                                          int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    if (w < 0 || h < 0) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "negative anchor rect");
        return;
    }
    pos->anchor_x = x;
    pos->anchor_y = y;
    pos->anchor_w = w;
    pos->anchor_h = h;
}
static void srv_xdg_positioner_set_anchor(struct wl_client *client, struct wl_resource *res, uint32_t anchor) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    if (anchor > XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid anchor");
        return;
    }
    pos->anchor = anchor;
}
static void srv_xdg_positioner_set_gravity(struct wl_client *client, struct wl_resource *res, uint32_t gravity) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    if (gravity > XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid gravity");
        return;
    }
    pos->gravity = gravity;
}
static void srv_xdg_positioner_set_constraint_adjustment(struct wl_client *client, struct wl_resource *res, uint32_t adj) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos == NULL) return;
    if ((adj & ~(uint32_t)(XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X
                          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y
                          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X
                          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y
                          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X
                          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y)) != 0u) {
        wl_resource_post_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid constraint adjustment");
        return;
    }
    pos->constraint = adj;
}
static void srv_xdg_positioner_set_offset(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos != NULL) { pos->offset_x = x; pos->offset_y = y; }
}
static void srv_xdg_positioner_set_reactive(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos != NULL) pos->reactive = 1;
}
static void srv_xdg_positioner_set_parent_size(struct wl_client *client, struct wl_resource *res, int32_t w, int32_t h) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos != NULL) { pos->parent_w = w; pos->parent_h = h; }
}
static void srv_xdg_positioner_set_parent_configure(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client;
    WmwlPositioner *pos = positioner_of(res);
    if (pos != NULL) pos->parent_configure = serial;
}
static void xdg_positioner_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static const struct xdg_positioner_interface xdg_positioner_impl = {
    .destroy = xdg_positioner_destroy_req,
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

static void xdg_wm_base_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    if (s->role != WM_ROLE_NONE || s->xdg_surface != NULL) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_ROLE, "surface already has a role");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &xdg_surface_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    s->xdg_surface = r;
    /* Window geometry and configure serials belong to this xdg_surface: a
     * fresh one starts clean. */
    s->has_geometry = 0;
    s->geo_pending_valid = 0;
    s->geo_x = s->geo_y = s->geo_w = s->geo_h = 0;
    s->configure_serial = 0;
    s->configure_serial_count = 0;
    s->configured = 0;
    wl_resource_set_implementation(r, &xdg_surface_impl, s, xdg_surface_resource_destroy);
}

static void srv_xdg_wm_base_pong(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client; (void)res; (void)serial;
}

static const struct xdg_wm_base_interface xdg_wm_base_impl = {
    .destroy = xdg_wm_base_destroy_req,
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
    wl_resource_set_implementation(res, &xdg_wm_base_impl, NULL, NULL);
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
