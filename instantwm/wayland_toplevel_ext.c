/*
 * wayland_toplevel_ext.c - taskbar-facing toplevel protocols:
 * ext-foreign-toplevel-list-v1 and zwlr-foreign-toplevel-management-v1.
 *
 * Every mapped toplevel is announced to each bound manager, with title,
 * app_id and state updates forwarded as they change. The wlr protocol's
 * control requests are applied for real: activate raises a NetActiveWindow
 * style client message for the WM, close asks the client to close, and
 * maximize/fullscreen map onto the same configure state the WM uses.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "ext-foreign-toplevel-list-v1-server-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-server-protocol.h"

/* Handle phases, events and actions shared with backend/toplevel_ext.blood. */
#define FOREIGN_PHASE_ABSENT 0u
#define FOREIGN_EV_ANNOUNCE 1u
#define FOREIGN_EV_PROPS 2u
#define FOREIGN_EV_STATE 3u
#define FOREIGN_EV_UNMAP 4u
#define FOREIGN_EV_MANAGER_GONE 5u
#define FOREIGN_EV_DESTROYED 6u
#define FOREIGN_ACT_CREATE 1u
#define FOREIGN_ACT_PROPS 2u
#define FOREIGN_ACT_STATE 4u
#define FOREIGN_ACT_CLOSED 8u
#define FOREIGN_ACT_DESTROY 16u
#define FOREIGN_ACT_OUTPUT 32u

#define FOREIGN_PLAN_ACT_TITLE 1u
#define FOREIGN_PLAN_ACT_APP_ID 2u
#define FOREIGN_PLAN_ACT_STATE 4u
#define FOREIGN_PLAN_ACT_IDENTIFIER 8u
#define FOREIGN_PLAN_ACT_DONE 16u

extern uint32_t wmwl_foreign_state_bits(uint32_t minimized, uint32_t activated,
                                        uint32_t maximized_v, uint32_t maximized_h,
                                        uint32_t fullscreen);

typedef struct WmwlForeignManager {
    struct wl_list link;
    struct wl_resource *resource;
    int wlr;    /* 1 = zwlr manager, 0 = ext list */
} WmwlForeignManager;

typedef struct WmwlForeignHandle {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_resource *manager_res;
    uint32_t surface_id;
    uint32_t identifier;
    int wlr;
    uint32_t phase;
} WmwlForeignHandle;

static uint32_t foreign_identifier_counter;

static uint32_t foreign_step(WmwlForeignHandle *hd, uint32_t event) {
    uint64_t step = wmwl_foreign_handle_step_kind(
        hd->phase, hd->wlr ? 1u : 0u, event);
    hd->phase = (uint32_t)step;
    return (uint32_t)(step >> 32u);
}

/* First handle for (manager, surface), or NULL. */
static WmwlForeignHandle *handle_for(struct wl_resource *manager_res, uint32_t surface_id) {
    WmwlForeignHandle *hd;
    wl_list_for_each(hd, &g_host.foreign_handles, link) {
        if (hd->manager_res == manager_res && hd->surface_id == surface_id) return hd;
    }
    return NULL;
}

static void handle_resource_destroy(struct wl_resource *res) {
    WmwlForeignHandle *hd = wl_resource_get_user_data(res);
    if (hd == NULL) return;
    (void)foreign_step(hd, FOREIGN_EV_DESTROYED);
    wl_list_remove(&hd->link);
    free(hd);
}

/* --- ext-foreign-toplevel-list-v1 --- */

static const struct ext_foreign_toplevel_handle_v1_interface ext_handle_impl = {
    .destroy = wmwl_resource_release,
};

static void ext_list_stop(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
}

static const struct ext_foreign_toplevel_list_v1_interface ext_list_impl = {
    .stop = ext_list_stop,
    .destroy = wmwl_resource_release,
};

/* --- zwlr-foreign-toplevel-management-v1 --- */

static void wlr_handle_activate(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *seat) {
    (void)client; (void)seat;
    WmwlForeignHandle *hd = wl_resource_get_user_data(res);
    if (hd == NULL) return;
    WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, hd->surface_id);
    ev.data[0] = 2; /* WM_CLIENT_MSG_NET_ACTIVE_WINDOW */
    ev.data[1] = (int64_t)hd->surface_id;
    push_event(&g_host, ev);
}

static void wlr_handle_close(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlForeignHandle *hd = wl_resource_get_user_data(res);
    if (hd == NULL) return;
    wmwl_close_win(host_handle(), hd->surface_id);
}

static void wlr_handle_set_maximized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlForeignHandle *hd = wl_resource_get_user_data(res);
    if (hd != NULL) wmwl_set_maximized(host_handle(), hd->surface_id, 1, 1);
}

static void wlr_handle_unset_maximized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlForeignHandle *hd = wl_resource_get_user_data(res);
    if (hd != NULL) wmwl_set_maximized(host_handle(), hd->surface_id, 0, 0);
}

static void wlr_request_minimize(struct wl_resource *res, int minimized) {
    WmwlForeignHandle *handle = wl_resource_get_user_data(res);
    if (!handle) return;
    WmwlEvent event = event_new(WM_EVENT_CONFIGURE_REQUEST, handle->surface_id);
    event.mode = WM_CONFIGURE_MINIMIZE;
    event.data[0] = minimized;
    push_event(&g_host, event);
}

static void wlr_handle_set_minimized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wlr_request_minimize(res, 1);
}

static void wlr_handle_unset_minimized(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wlr_request_minimize(res, 0);
}

static void wlr_handle_set_fullscreen(struct wl_client *client, struct wl_resource *res,
                                      struct wl_resource *output) {
    (void)client; (void)output;
    WmwlForeignHandle *hd = wl_resource_get_user_data(res);
    if (hd != NULL) wmwl_set_fullscreen(host_handle(), hd->surface_id, 1);
}

static void wlr_handle_unset_fullscreen(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlForeignHandle *hd = wl_resource_get_user_data(res);
    if (hd != NULL) wmwl_set_fullscreen(host_handle(), hd->surface_id, 0);
}

static void wlr_handle_set_rectangle(struct wl_client *client, struct wl_resource *res,
                                     struct wl_resource *surface, int32_t x, int32_t y,
                                     int32_t width, int32_t height) {
    (void)client; (void)res; (void)surface; (void)x; (void)y; (void)width; (void)height;
}

static const struct zwlr_foreign_toplevel_handle_v1_interface wlr_handle_impl = {
    .set_maximized = wlr_handle_set_maximized,
    .unset_maximized = wlr_handle_unset_maximized,
    .set_minimized = wlr_handle_set_minimized,
    .unset_minimized = wlr_handle_unset_minimized,
    .activate = wlr_handle_activate,
    .close = wlr_handle_close,
    .set_rectangle = wlr_handle_set_rectangle,
    .destroy = wmwl_resource_release,
    .set_fullscreen = wlr_handle_set_fullscreen,
    .unset_fullscreen = wlr_handle_unset_fullscreen,
};

static void wlr_manager_stop(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
}

static const struct zwlr_foreign_toplevel_manager_v1_interface wlr_manager_impl = {
    .stop = wlr_manager_stop,
};

/* ------------------------------------------------------------------------- */
/* Announce / update / remove                                                 */
/* ------------------------------------------------------------------------- */

static void handle_send_props(WmwlForeignHandle *hd, WmwlSurface *s, int initial) {
    uint32_t plan = wmwl_foreign_props_plan(
        hd->wlr ? 1u : 0u, initial != 0 ? 1u : 0u);
    if ((plan & FOREIGN_PLAN_ACT_TITLE) != 0u) {
        if (hd->wlr)
            zwlr_foreign_toplevel_handle_v1_send_title(hd->resource, s->title != NULL ? s->title : "");
        else
            ext_foreign_toplevel_handle_v1_send_title(hd->resource, s->title != NULL ? s->title : "");
    }
    if ((plan & FOREIGN_PLAN_ACT_APP_ID) != 0u) {
        if (hd->wlr)
            zwlr_foreign_toplevel_handle_v1_send_app_id(hd->resource, s->app_id != NULL ? s->app_id : "");
        else
            ext_foreign_toplevel_handle_v1_send_app_id(hd->resource, s->app_id != NULL ? s->app_id : "");
    }
    if ((plan & FOREIGN_PLAN_ACT_STATE) != 0u) {
        struct wl_array states;
        wl_array_init(&states);
        uint32_t bits = wmwl_foreign_state_bits(
            s->wm_minimized ? 1u : 0u, s->state_activated ? 1u : 0u,
            s->state_maximized_v ? 1u : 0u, s->state_maximized_h ? 1u : 0u,
            s->state_fullscreen ? 1u : 0u);
        if ((bits & 1u) != 0u) {
            uint32_t *v = wl_array_add(&states, sizeof *v);
            if (v != NULL) *v = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED;
        }
        if ((bits & 2u) != 0u) {
            uint32_t *v = wl_array_add(&states, sizeof *v);
            if (v != NULL) *v = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED;
        }
        if ((bits & 4u) != 0u) {
            uint32_t *v = wl_array_add(&states, sizeof *v);
            if (v != NULL) *v = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED;
        }
        if ((bits & 8u) != 0u) {
            uint32_t *v = wl_array_add(&states, sizeof *v);
            if (v != NULL) *v = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN;
        }
        zwlr_foreign_toplevel_handle_v1_send_state(hd->resource, &states);
        wl_array_release(&states);
    }
    if ((plan & FOREIGN_PLAN_ACT_IDENTIFIER) != 0u) {
        char ident[32];
        snprintf(ident, sizeof ident, "instantwm-%u", hd->identifier);
        ext_foreign_toplevel_handle_v1_send_identifier(hd->resource, ident);
    }
    if ((plan & FOREIGN_PLAN_ACT_DONE) != 0u) {
        if (hd->wlr)
            zwlr_foreign_toplevel_handle_v1_send_done(hd->resource);
        else
            ext_foreign_toplevel_handle_v1_send_done(hd->resource);
    }
}

static void handle_create(WmwlForeignManager *m, WmwlSurface *s) {
    if (wmwl_foreign_announce_allowed(
            handle_for(m->resource, s->id) != NULL ? 1u : 0u) == 0u) return;
    struct wl_client *cl = wl_resource_get_client(m->resource);
    struct wl_resource *r = wl_resource_create(cl,
        m->wlr ? &zwlr_foreign_toplevel_handle_v1_interface : &ext_foreign_toplevel_handle_v1_interface,
        wl_resource_get_version(m->resource), 0);
    if (r == NULL) { wl_client_post_no_memory(cl); return; }
    WmwlForeignHandle *hd = calloc(1, sizeof *hd);
    if (hd == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(cl); return; }
    hd->resource = r;
    hd->manager_res = m->resource;
    hd->surface_id = s->id;
    foreign_identifier_counter = wmwl_foreign_identifier_next(
        foreign_identifier_counter);
    hd->identifier = foreign_identifier_counter;
    hd->wlr = m->wlr;
    hd->phase = FOREIGN_PHASE_ABSENT;
    wl_list_insert(&g_host.foreign_handles, &hd->link);
    wl_resource_set_implementation(r,
        m->wlr ? (const void *)&wlr_handle_impl : (const void *)&ext_handle_impl,
        hd, handle_resource_destroy);
    uint32_t actions = foreign_step(hd, FOREIGN_EV_ANNOUNCE);
    if ((actions & FOREIGN_ACT_CREATE) == 0u) {
        wl_resource_destroy(r);
        return;
    }
    if (m->wlr) {
        zwlr_foreign_toplevel_manager_v1_send_toplevel(m->resource, r);
    } else {
        ext_foreign_toplevel_list_v1_send_toplevel(m->resource, r);
    }
    if ((actions & FOREIGN_ACT_PROPS) != 0u) handle_send_props(hd, s, 1);
    if (wmwl_foreign_announce_output(
            m->wlr ? 1u : 0u, actions) != 0u) {
        struct wl_resource *out = output_res_for_client(&g_host, cl);
        if (out != NULL) zwlr_foreign_toplevel_handle_v1_send_output_enter(r, out);
    }
    /* ext list: the identifier event is followed by done (sent above) */
}

/* A toplevel became visible (first map). */
void toplevel_ext_map(WmwlSurface *s) {
    if (s == NULL || wmwl_foreign_map_announces((uint32_t)s->role) == 0u)
        return;
    WmwlForeignManager *m;
    wl_list_for_each(m, &g_host.foreign_managers, link) handle_create(m, s);
}

uint32_t toplevel_ext_surface_for_handle(struct wl_resource *handle_res) {
    if (handle_res == NULL) return 0u;
    if (!wl_resource_instance_of(handle_res, &ext_foreign_toplevel_handle_v1_interface,
                                 &ext_handle_impl))
        return 0u;
    WmwlForeignHandle *hd = wl_resource_get_user_data(handle_res);
    return hd != NULL ? hd->surface_id : 0u;
}

/* A toplevel is gone (unmap or destroy): close all its handles. */
void toplevel_ext_unmap(WmwlSurface *s) {
    if (s == NULL) return;
    s->wm_minimized = 0;
    toplevel_drag_surface_unmapped(s);
    image_capture_toplevel_gone(&g_host, s->id);
    WmwlForeignHandle *hd, *tmp;
    wl_list_for_each_safe(hd, tmp, &g_host.foreign_handles, link) {
        if (hd->surface_id != s->id) continue;
        uint32_t actions = foreign_step(hd, FOREIGN_EV_UNMAP);
        if ((actions & FOREIGN_ACT_CLOSED) != 0u) {
            if (hd->wlr) zwlr_foreign_toplevel_handle_v1_send_closed(hd->resource);
            else ext_foreign_toplevel_handle_v1_send_closed(hd->resource);
        }
        if ((actions & FOREIGN_ACT_DESTROY) != 0u) wl_resource_destroy(hd->resource);
    }
}

/* Title/app-id changed. */
void toplevel_ext_props(WmwlSurface *s) {
    if (s == NULL) return;
    WmwlForeignHandle *hd;
    wl_list_for_each(hd, &g_host.foreign_handles, link) {
        if (hd->surface_id != s->id) continue;
        uint32_t actions = foreign_step(hd, FOREIGN_EV_PROPS);
        if ((actions & FOREIGN_ACT_PROPS) != 0u) handle_send_props(hd, s, 0);
    }
}

/* wlr state (activated/maximized/fullscreen) changed. */
void toplevel_ext_state(WmwlSurface *s) {
    if (s == NULL) return;
    WmwlForeignHandle *hd;
    wl_list_for_each(hd, &g_host.foreign_handles, link) {
        if (hd->surface_id != s->id) continue;
        uint32_t actions = foreign_step(hd, FOREIGN_EV_STATE);
        if ((actions & FOREIGN_ACT_STATE) != 0u) handle_send_props(hd, s, 0);
    }
}

/* ------------------------------------------------------------------------- */
/* Globals                                                                    */
/* ------------------------------------------------------------------------- */

static void foreign_manager_resource_destroy(struct wl_resource *res) {
    WmwlForeignManager *m = wl_resource_get_user_data(res);
    if (m == NULL) return;
    /* Handles created through this manager become inert and are destroyed. */
    WmwlForeignHandle *hd, *tmp;
    wl_list_for_each_safe(hd, tmp, &g_host.foreign_handles, link) {
        if (hd->manager_res != res) continue;
        uint32_t actions = foreign_step(hd, FOREIGN_EV_MANAGER_GONE);
        if ((actions & FOREIGN_ACT_DESTROY) != 0u) wl_resource_destroy(hd->resource);
    }
    wl_list_remove(&m->link);
    free(m);
}

static void ext_list_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    struct wl_resource *res = wl_resource_create(client, &ext_foreign_toplevel_list_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    WmwlForeignManager *m = calloc(1, sizeof *m);
    if (m == NULL) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    m->resource = res;
    m->wlr = 0;
    wl_list_insert(&h->foreign_managers, &m->link);
    wl_resource_set_implementation(res, &ext_list_impl, m, foreign_manager_resource_destroy);
    WmwlSurface *s;
    wl_list_for_each(s, &h->stack, link_stack)
        if (wmwl_foreign_bind_announces(1u, s->wm_minimized ? 1u : 0u,
                                        (uint32_t)s->role) != 0u)
            handle_create(m, s);
    wl_list_for_each(s, &h->surfaces, link)
        if (wmwl_foreign_bind_announces(0u, s->wm_minimized ? 1u : 0u,
                                        (uint32_t)s->role) != 0u)
            handle_create(m, s);
}

static void wlr_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    struct wl_resource *res = wl_resource_create(client, &zwlr_foreign_toplevel_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    WmwlForeignManager *m = calloc(1, sizeof *m);
    if (m == NULL) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    m->resource = res;
    m->wlr = 1;
    wl_list_insert(&h->foreign_managers, &m->link);
    wl_resource_set_implementation(res, &wlr_manager_impl, m, foreign_manager_resource_destroy);
    WmwlSurface *s;
    wl_list_for_each(s, &h->stack, link_stack)
        if (wmwl_foreign_bind_announces(1u, s->wm_minimized ? 1u : 0u,
                                        (uint32_t)s->role) != 0u)
            handle_create(m, s);
    wl_list_for_each(s, &h->surfaces, link)
        if (wmwl_foreign_bind_announces(0u, s->wm_minimized ? 1u : 0u,
                                        (uint32_t)s->role) != 0u)
            handle_create(m, s);
}

void toplevel_ext_register(WmwlHost *h) {
    wl_global_create(h->display, &ext_foreign_toplevel_list_v1_interface, 1, h, ext_list_bind);
    wl_global_create(h->display, &zwlr_foreign_toplevel_manager_v1_interface, 3, h, wlr_manager_bind);
}
