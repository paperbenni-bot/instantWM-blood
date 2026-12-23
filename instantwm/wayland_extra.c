/*
 * wayland_extra.c - compatibility globals: xdg-decoration, xdg-activation, cursor-shape, fractional-scale, text-input-v3, toplevel-icon.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

/* --- xdg-decoration-unstable-v1 --- */

typedef struct WmwlDecoration {
    WmwlSurface *surface;
} WmwlDecoration;

static void decoration_send_configure(struct wl_resource *res) {
    zxdg_toplevel_decoration_v1_send_configure(res, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static void decoration_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void decoration_set_mode(struct wl_client *client, struct wl_resource *res, uint32_t mode) {
    (void)client;
    (void)mode;
    /* No server-side decorations: always negotiate client-side. */
    decoration_send_configure(res);
}

static void decoration_unset_mode(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    decoration_send_configure(res);
}

static const struct zxdg_toplevel_decoration_v1_interface decoration_impl = {
    .destroy = decoration_destroy_req,
    .set_mode = decoration_set_mode,
    .unset_mode = decoration_unset_mode,
};

static void decoration_resource_destroy(struct wl_resource *res) {
    WmwlDecoration *d = wl_resource_get_user_data(res);
    if (d == NULL) return;
    if (d->surface != NULL && d->surface->decoration_res == res) d->surface->decoration_res = NULL;
    free(d);
}

static void decoration_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void decoration_manager_get_toplevel(struct wl_client *client, struct wl_resource *res,
                                           uint32_t id, struct wl_resource *toplevel) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(toplevel);
    struct wl_resource *r = wl_resource_create(client, &zxdg_toplevel_decoration_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlDecoration *d = calloc(1, sizeof *d);
    if (d == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    d->surface = s;
    if (s != NULL) s->decoration_res = r;
    wl_resource_set_implementation(r, &decoration_impl, d, decoration_resource_destroy);
    decoration_send_configure(r);
}

static const struct zxdg_decoration_manager_v1_interface decoration_manager_impl = {
    .destroy = decoration_manager_destroy_req,
    .get_toplevel_decoration = decoration_manager_get_toplevel,
};

void decoration_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zxdg_decoration_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &decoration_manager_impl, NULL, NULL);
}

/* --- xdg-activation-v1 --- */

typedef struct WmwlActivationTokenRes {
    WmwlHost *host;
    uint32_t surface_id;
    int committed;
} WmwlActivationTokenRes;

static void activation_token_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void activation_token_resource_destroy(struct wl_resource *res) {
    free(wl_resource_get_user_data(res));
}

static void activation_token_set_serial(struct wl_client *client, struct wl_resource *res,
                                        uint32_t serial, struct wl_resource *seat) {
    (void)client; (void)res; (void)serial; (void)seat;
}

static void activation_token_set_app_id(struct wl_client *client, struct wl_resource *res,
                                        const char *app_id) {
    (void)client; (void)res; (void)app_id;
}

static void activation_token_set_surface(struct wl_client *client, struct wl_resource *res,
                                         struct wl_resource *surface) {
    (void)client;
    WmwlActivationTokenRes *t = wl_resource_get_user_data(res);
    WmwlSurface *s = surface != NULL ? wl_resource_get_user_data(surface) : NULL;
    if (t != NULL && s != NULL) t->surface_id = s->id;
}

static void activation_token_commit(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlActivationTokenRes *t = wl_resource_get_user_data(res);
    if (t == NULL || t->committed) return;
    WmwlHost *h = t->host;
    h->activation_counter += 1u;
    WmwlActivationToken *slot = &h->activation_tokens[h->activation_next % WM_ACTIVATION_TOKENS];
    h->activation_next += 1u;
    snprintf(slot->token, sizeof slot->token, "instantwm-%llu",
             (unsigned long long)h->activation_counter);
    slot->surface_id = t->surface_id;
    slot->valid = 1;
    t->committed = 1;
    xdg_activation_token_v1_send_done(res, slot->token);
}

static const struct xdg_activation_token_v1_interface activation_token_impl = {
    .destroy = activation_token_destroy_req,
    .set_serial = activation_token_set_serial,
    .set_app_id = activation_token_set_app_id,
    .set_surface = activation_token_set_surface,
    .commit = activation_token_commit,
};

static void activation_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void activation_get_token(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)res;
    struct wl_resource *r = wl_resource_create(client, &xdg_activation_token_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlActivationTokenRes *t = calloc(1, sizeof *t);
    if (t == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    t->host = &g_host;
    wl_resource_set_implementation(r, &activation_token_impl, t, activation_token_resource_destroy);
}

/* Resolve a token string to its ring slot (NULL when unknown/used). */
static WmwlActivationToken *activation_lookup(WmwlHost *h, const char *token) {
    if (token == NULL) return NULL;
    for (int i = 0; i < WM_ACTIVATION_TOKENS; i++) {
        if (h->activation_tokens[i].valid && strcmp(h->activation_tokens[i].token, token) == 0)
            return &h->activation_tokens[i];
    }
    return NULL;
}

static void activation_activate(struct wl_client *client, struct wl_resource *res,
                                const char *token, struct wl_resource *surface) {
    (void)client; (void)res;
    WmwlHost *h = &g_host;
    WmwlActivationToken *t = activation_lookup(h, token);
    if (t == NULL) return;
    uint32_t win = t->surface_id;
    if (surface != NULL) {
        WmwlSurface *s = wl_resource_get_user_data(surface);
        if (s != NULL) win = s->id;
    }
    t->valid = 0;
    if (win == 0) return;
    WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, win);
    ev.data[0] = 2; /* WM_CLIENT_MSG_NET_ACTIVE_WINDOW */
    ev.data[1] = (int64_t)win;
    push_event(h, ev);
}

static const struct xdg_activation_v1_interface activation_impl = {
    .destroy = activation_destroy_req,
    .get_activation_token = activation_get_token,
    .activate = activation_activate,
};

void activation_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &xdg_activation_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &activation_impl, NULL, NULL);
}

/* --- cursor-shape-v1 --- */

/* The generated cursor-shape type table references the tablet-tool interface
 * even though this host has no tablet support (and links no tablet protocol).
 * A weak placeholder satisfies the symbol; a future tablet-v2 protocol would
 * provide the strong definition. */
__attribute__((weak)) const struct wl_interface zwp_tablet_tool_v2_interface = {
    "zwp_tablet_tool_v2", 1, 0, NULL, 0, NULL,
};

/* Map a wp_cursor_shape_device_v1 shape onto this host's cursor set
 * (0 arrow, 1 crosshair, 2 move, 3 hand, 4 vertical arrows, 5 horizontal
 * arrows). Mirrored by cursor_shape_to_host in wayland.blood. */
static uint32_t cursor_shape_host(uint32_t shape) {
    switch (shape) {
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CELL:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR:
        return 1;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE:
        return 2;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER:
        return 3;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE:
        return 4;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE:
        return 5;
    default:
        return 0;
    }
}

/* Semantic cursor kinds: one per distinct icon a client can ask for. The
 * xcursor name table below is used for both wp_cursor_shape_v1 requests and
 * the WM's own wmwl_set_cursor calls, so text over a terminal really is the
 * theme's text cursor instead of a crosshair. Mirrored (kind + primary name)
 * in wayland.blood; native tests compare both over the whole enum range. */
enum {
    WCUR_DEFAULT = 0, WCUR_TEXT, WCUR_CROSSHAIR, WCUR_MOVE, WCUR_GRAB,
    WCUR_GRABBING, WCUR_POINTER, WCUR_NS, WCUR_EW, WCUR_NWSE, WCUR_NESW,
    WCUR_N, WCUR_S, WCUR_E, WCUR_W, WCUR_NE, WCUR_NW, WCUR_SE, WCUR_SW,
    WCUR_WAIT, WCUR_PROGRESS, WCUR_HELP, WCUR_CONTEXT, WCUR_NOT_ALLOWED,
    WCUR_ZOOM_IN, WCUR_ZOOM_OUT, WCUR_COPY, WCUR_ALIAS, WCUR_DND_ASK,
    WCUR_COUNT,
};

/* xcursor names per kind, best first: themes disagree (Adwaita uses CSS-ish
 * names, older themes the X11 arrow names). */
const char *const wcursor_names[WCUR_COUNT][4] = {
    [WCUR_DEFAULT] = { "left_ptr", "default", "arrow", NULL },
    [WCUR_TEXT] = { "text", "xterm", "left_ptr", NULL },
    [WCUR_CROSSHAIR] = { "crosshair", "cross", "left_ptr", NULL },
    [WCUR_MOVE] = { "move", "fleur", "all-scroll", NULL },
    [WCUR_GRAB] = { "grab", "openhand", "hand1", NULL },
    [WCUR_GRABBING] = { "grabbing", "closedhand", "hand2", NULL },
    [WCUR_POINTER] = { "pointer", "hand2", "hand1", NULL },
    [WCUR_NS] = { "ns-resize", "sb_v_double_arrow", "row-resize", NULL },
    [WCUR_EW] = { "ew-resize", "sb_h_double_arrow", "col-resize", NULL },
    [WCUR_NWSE] = { "nwse-resize", "fd_double_arrow", "size_fdiag", NULL },
    [WCUR_NESW] = { "nesw-resize", "bd_double_arrow", "size_bdiag", NULL },
    [WCUR_N] = { "n-resize", "top_side", NULL },
    [WCUR_S] = { "s-resize", "bottom_side", NULL },
    [WCUR_E] = { "e-resize", "right_side", NULL },
    [WCUR_W] = { "w-resize", "left_side", NULL },
    [WCUR_NE] = { "ne-resize", "top_right_corner", NULL },
    [WCUR_NW] = { "nw-resize", "top_left_corner", NULL },
    [WCUR_SE] = { "se-resize", "bottom_right_corner", NULL },
    [WCUR_SW] = { "sw-resize", "bottom_left_corner", NULL },
    [WCUR_WAIT] = { "wait", "watch", NULL },
    [WCUR_PROGRESS] = { "progress", "left_ptr_watch", NULL },
    [WCUR_HELP] = { "help", "question_arrow", NULL },
    [WCUR_CONTEXT] = { "context-menu", "left_ptr", NULL },
    [WCUR_NOT_ALLOWED] = { "not-allowed", "crossed_circle", NULL },
    [WCUR_ZOOM_IN] = { "zoom-in", "left_ptr", NULL },
    [WCUR_ZOOM_OUT] = { "zoom-out", "left_ptr", NULL },
    [WCUR_COPY] = { "copy", "left_ptr", NULL },
    [WCUR_ALIAS] = { "alias", "left_ptr", NULL },
    [WCUR_DND_ASK] = { "dnd-ask", "copy", "left_ptr", NULL },
};

uint32_t cursor_kind_clamp(uint32_t kind) {
    return kind < WCUR_COUNT ? kind : WCUR_DEFAULT;
}

static const char *cursor_kind_name(uint32_t kind) {
    return wcursor_names[cursor_kind_clamp(kind)][0];
}

/* wp_cursor_shape_device_v1 shape -> semantic kind. */
static uint32_t cursor_kind_host(uint32_t shape) {
    switch (shape) {
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT:
        return WCUR_TEXT;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT:
        return WCUR_TEXT;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CELL:
        return WCUR_CROSSHAIR;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL:
        return WCUR_MOVE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB:
        return WCUR_GRAB;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING:
        return WCUR_GRABBING;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER:
        return WCUR_POINTER;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE:
        return WCUR_N;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE:
        return WCUR_S;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE:
        return WCUR_E;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE:
        return WCUR_W;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE:
        return WCUR_NE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE:
        return WCUR_NW;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE:
        return WCUR_SE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE:
        return WCUR_SW;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE:
        return WCUR_NS;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE:
        return WCUR_EW;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE:
        return WCUR_NWSE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE:
        return WCUR_NESW;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE:
        return WCUR_NWSE;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT:
        return WCUR_WAIT;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS:
        return WCUR_PROGRESS;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP:
        return WCUR_HELP;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CONTEXT_MENU:
        return WCUR_CONTEXT;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED:
        return WCUR_NOT_ALLOWED;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_IN:
        return WCUR_ZOOM_IN;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT:
        return WCUR_ZOOM_OUT;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY:
        return WCUR_COPY;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALIAS:
        return WCUR_ALIAS;
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK:
        return WCUR_DND_ASK;
    default:
        return WCUR_DEFAULT;
    }
}

/* The WM's own cursor constants (CURSOR_* in backend.blood) -> semantic kind. */
uint32_t cursor_kind_builtin(uint32_t shape) {
    switch (shape) {
    case 1: return WCUR_CROSSHAIR;
    case 2: return WCUR_MOVE;
    case 3: return WCUR_POINTER;
    case 4: return WCUR_NS;
    case 5: return WCUR_EW;
    default: return WCUR_DEFAULT;
    }
}

static void cursor_shape_device_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void cursor_shape_device_set_shape(struct wl_client *client, struct wl_resource *res,
                                          uint32_t serial, uint32_t shape) {
    (void)client; (void)serial;
    WmwlHost *h = wl_resource_get_user_data(res);
    if (h == NULL) return;
    h->cursor_shape = cursor_shape_host(shape);
    h->cursor_kind = cursor_kind_host(shape);
    host_ensure_cursor(h);
}

static const struct wp_cursor_shape_device_v1_interface cursor_shape_device_impl = {
    .destroy = cursor_shape_device_destroy_req,
    .set_shape = cursor_shape_device_set_shape,
};

static void cursor_shape_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void cursor_shape_get_device(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *pointer) {
    (void)pointer;
    struct wl_resource *r = wl_resource_create(client, &wp_cursor_shape_device_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &cursor_shape_device_impl, &g_host, NULL);
}

static const struct wp_cursor_shape_manager_v1_interface cursor_shape_manager_impl = {
    .destroy = cursor_shape_manager_destroy_req,
    .get_pointer = cursor_shape_get_device,
    .get_tablet_tool_v2 = cursor_shape_get_device,
};

void cursor_shape_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_cursor_shape_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &cursor_shape_manager_impl, NULL, NULL);
}

/* --- fractional-scale-v1 --- */

static void fractional_scale_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wp_fractional_scale_v1_interface fractional_scale_impl = {
    .destroy = fractional_scale_destroy_req,
};

static void fractional_scale_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL && s->fractional_scale_res == res) s->fractional_scale_res = NULL;
}

/* The protocol's preferred_scale unit is 120 per whole scale factor. */
static uint32_t fractional_scale_value(WmwlHost *h) {
    int32_t scale = h->scale > 0 ? h->scale : 1;
    return (uint32_t)(scale * 120);
}

void fractional_scale_update_all(WmwlHost *h) {
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->fractional_scale_res != NULL) {
            wp_fractional_scale_v1_send_preferred_scale(s->fractional_scale_res, fractional_scale_value(h));
        }
    }
}

static void fractional_scale_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void fractional_scale_get(struct wl_client *client, struct wl_resource *res,
                                 uint32_t id, struct wl_resource *surface) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    struct wl_resource *r = wl_resource_create(client, &wp_fractional_scale_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    if (s != NULL) {
        s->fractional_scale_res = r;
        wp_fractional_scale_v1_send_preferred_scale(r, fractional_scale_value(s->host));
    }
    wl_resource_set_implementation(r, &fractional_scale_impl, s, fractional_scale_resource_destroy);
}

static const struct wp_fractional_scale_manager_v1_interface fractional_scale_manager_impl = {
    .destroy = fractional_scale_manager_destroy_req,
    .get_fractional_scale = fractional_scale_get,
};

void fractional_scale_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_fractional_scale_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &fractional_scale_manager_impl, NULL, NULL);
}

/* --- text-input-v3 (stub) --- */

typedef struct WmwlTextInput {
    uint32_t entered_id; /* surface id: never a dangling pointer */
    int enabled;
} WmwlTextInput;

static void text_input_resource_destroy(struct wl_resource *res) {
    free(wl_resource_get_user_data(res));
}

static void text_input_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void text_input_enable(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlTextInput *ti = wl_resource_get_user_data(res);
    if (ti != NULL) ti->enabled = 1;
}

static void text_input_disable(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlTextInput *ti = wl_resource_get_user_data(res);
    if (ti == NULL || !ti->enabled) return;
    ti->enabled = 0;
    if (ti->entered_id != 0) {
        WmwlSurface *old = surface_by_id(&g_host, ti->entered_id);
        if (old != NULL && old->resource != NULL) zwp_text_input_v3_send_leave(res, old->resource);
        ti->entered_id = 0;
    }
    zwp_text_input_v3_send_done(res, wl_display_next_serial(g_host.display));
}

static void text_input_set_surrounding(struct wl_client *client, struct wl_resource *res,
                                      const char *text, int32_t cursor, int32_t anchor) {
    (void)client; (void)res; (void)text; (void)cursor; (void)anchor;
}

static void text_input_set_change_cause(struct wl_client *client, struct wl_resource *res, uint32_t cause) {
    (void)client; (void)res; (void)cause;
}

static void text_input_set_content_type(struct wl_client *client, struct wl_resource *res,
                                       uint32_t hint, uint32_t purpose) {
    (void)client; (void)res; (void)hint; (void)purpose;
}

static void text_input_set_cursor_rect(struct wl_client *client, struct wl_resource *res,
                                      int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)res; (void)x; (void)y; (void)w; (void)h;
}

/* Minimal IME stub: announce the focused surface on commit and answer with
 * done. Preedit/commit strings are not produced (TODO: real IME support). */
static void text_input_commit(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlTextInput *ti = wl_resource_get_user_data(res);
    WmwlHost *h = &g_host;
    if (ti == NULL || !ti->enabled) return;
    WmwlSurface *s = h->focused;
    if (s != NULL && ti->entered_id != s->id) {
        if (ti->entered_id != 0) {
            WmwlSurface *old = surface_by_id(h, ti->entered_id);
            if (old != NULL && old->resource != NULL) zwp_text_input_v3_send_leave(res, old->resource);
        }
        zwp_text_input_v3_send_enter(res, s->resource);
        ti->entered_id = s->id;
    }
    zwp_text_input_v3_send_done(res, wl_display_next_serial(h->display));
}

static const struct zwp_text_input_v3_interface text_input_impl = {
    .destroy = text_input_destroy_req,
    .enable = text_input_enable,
    .disable = text_input_disable,
    .set_surrounding_text = text_input_set_surrounding,
    .set_text_change_cause = text_input_set_change_cause,
    .set_content_type = text_input_set_content_type,
    .set_cursor_rectangle = text_input_set_cursor_rect,
    .commit = text_input_commit,
};

static void text_input_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void text_input_manager_get(struct wl_client *client, struct wl_resource *res,
                                   uint32_t id, struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &zwp_text_input_v3_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlTextInput *ti = calloc(1, sizeof *ti);
    if (ti == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &text_input_impl, ti, text_input_resource_destroy);
}

static const struct zwp_text_input_manager_v3_interface text_input_manager_impl = {
    .destroy = text_input_manager_destroy_req,
    .get_text_input = text_input_manager_get,
};

void text_input_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwp_text_input_manager_v3_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &text_input_manager_impl, NULL, NULL);
}

/* --- xdg-toplevel-icon-v1 --- */

typedef struct WmwlToplevelIcon {
    char name[128];
} WmwlToplevelIcon;

static void toplevel_icon_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void toplevel_icon_set_name(struct wl_client *client, struct wl_resource *res, const char *name) {
    (void)client;
    WmwlToplevelIcon *ic = wl_resource_get_user_data(res);
    if (ic != NULL && name != NULL) snprintf(ic->name, sizeof ic->name, "%s", name);
}

static void toplevel_icon_add_buffer(struct wl_client *client, struct wl_resource *res,
                                    struct wl_resource *buffer, int32_t scale) {
    (void)client; (void)res; (void)buffer; (void)scale;
}

static const struct xdg_toplevel_icon_v1_interface toplevel_icon_impl = {
    .destroy = toplevel_icon_destroy_req,
    .set_name = toplevel_icon_set_name,
    .add_buffer = toplevel_icon_add_buffer,
};

static void toplevel_icon_resource_destroy(struct wl_resource *res) {
    WmwlToplevelIcon *ic = wl_resource_get_user_data(res);
    free(ic);
}

static void toplevel_icon_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void toplevel_icon_manager_create_icon(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)res;
    struct wl_resource *r = wl_resource_create(client, &xdg_toplevel_icon_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlToplevelIcon *ic = calloc(1, sizeof *ic);
    if (ic == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &toplevel_icon_impl, ic, toplevel_icon_resource_destroy);
}

static void toplevel_icon_manager_set_icon(struct wl_client *client, struct wl_resource *res,
                                          struct wl_resource *toplevel, struct wl_resource *icon) {
    (void)client; (void)res; (void)toplevel; (void)icon;
    /* Accepted and ignored: icons are not displayed yet. */
}

static const struct xdg_toplevel_icon_manager_v1_interface toplevel_icon_manager_impl = {
    .destroy = toplevel_icon_manager_destroy_req,
    .create_icon = toplevel_icon_manager_create_icon,
    .set_icon = toplevel_icon_manager_set_icon,
};

void toplevel_icon_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &xdg_toplevel_icon_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &toplevel_icon_manager_impl, NULL, NULL);
    xdg_toplevel_icon_manager_v1_send_icon_size(res, 16);
    xdg_toplevel_icon_manager_v1_send_icon_size(res, 32);
}

/* Pure mirrors of the protocol policy the Blood side also implements, so a
 * native test can cross-check both tables over the whole enum range. */
int32_t wmwl_test_cursor_shape(uint32_t shape) {
    return (int32_t)cursor_shape_host(shape);
}

/* Semantic cursor kind for a wp_cursor_shape_v1 shape; compared with
 * cursor_kind in wayland.blood over the whole enum range. */
uint32_t wmwl_test_cursor_kind(uint32_t shape) {
    return cursor_kind_host(shape);
}

/* Primary xcursor name the host would try for `shape`, NUL-terminated. */
int32_t wmwl_test_cursor_name(uint32_t shape, uint8_t *out, size_t cap) {
    if (out == NULL || cap == 0) return 0;
    const char *name = cursor_kind_name(cursor_kind_host(shape));
    size_t n = strlen(name);
    if (n >= cap) n = cap - 1;
    memcpy(out, name, n);
    out[n] = 0;
    return (int32_t)n;
}

/* Load the user's cursor theme exactly like host_ensure_cursor and check the
 * two icons a terminal needs resolve to real images. -1 when there is no
 * parent compositor (headless) or no theme is installed. */
int32_t wmwl_test_cursor_theme(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->host_shm == NULL) return -1;
    const char *name = getenv("XCURSOR_THEME");
    if (name == NULL || name[0] == 0) name = "Adwaita";
    int32_t size = 24;
    const char *sz = getenv("XCURSOR_SIZE");
    if (sz != NULL && atoi(sz) > 0) size = atoi(sz);
    struct wl_cursor_theme *theme = wl_cursor_theme_load(name, (int)size, h->host_shm);
    if (theme == NULL) return -1;
    struct wl_cursor *left = wl_cursor_theme_get_cursor(theme, "left_ptr");
    struct wl_cursor *text = wl_cursor_theme_get_cursor(theme, "text");
    int32_t ok = left != NULL && left->image_count > 0
              && text != NULL && text->image_count > 0
              && wl_cursor_image_get_buffer(left->images[0]) != NULL
              && wl_cursor_image_get_buffer(text->images[0]) != NULL;
    wl_cursor_theme_destroy(theme);
    return ok;
}

int32_t wmwl_test_fractional_scale(int32_t scale) {
    return scale > 0 ? scale * 120 : 120;
}
