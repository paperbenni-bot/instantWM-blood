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


static void cursor_shape_device_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void cursor_shape_device_set_shape(struct wl_client *client, struct wl_resource *res,
                                          uint32_t serial, uint32_t shape) {
    (void)client; (void)serial;
    WmwlHost *h = wl_resource_get_user_data(res);
    if (h == NULL) return;
    /* The shape tables are Blood's (cursor_shape_to_host/cursor_kind). */
    h->cursor_shape = g_wmwl_cursor_shape != NULL ? g_wmwl_cursor_shape(shape) : 0u;
    h->cursor_kind = g_wmwl_cursor_kind != NULL ? g_wmwl_cursor_kind(shape) : 0u;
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

/* The protocol's preferred_scale unit is 120 per whole scale factor. The
 * conversion lives in Blood (fractional_scale_value in wayland.blood); the
 * host only reports its raw output scale through the installed hook. With no
 * hook (a host opened outside the backend) no preferred_scale is sent. */
static uint32_t fractional_scale_value(WmwlHost *h) {
    if (g_wmwl_fractional_scale == NULL) return 0u;
    return (uint32_t)g_wmwl_fractional_scale(h->scale);
}

void fractional_scale_update_all(WmwlHost *h) {
    uint32_t value = fractional_scale_value(h);
    if (value == 0u) return;
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->fractional_scale_res != NULL) {
            wp_fractional_scale_v1_send_preferred_scale(s->fractional_scale_res, value);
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
        uint32_t value = fractional_scale_value(s->host);
        if (value != 0u) wp_fractional_scale_v1_send_preferred_scale(r, value);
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

/* The policy mirrors here are Blood's now (cursor_shape_to_host, cursor_kind,
 * cursor_kind_aliases); these hooks only prove the C call sites reach them. */
int32_t wmwl_test_cursor_shape(uint32_t shape) {
    return g_wmwl_cursor_shape != NULL ? (int32_t)g_wmwl_cursor_shape(shape) : 0;
}

uint32_t wmwl_test_cursor_kind(uint32_t shape) {
    return g_wmwl_cursor_kind != NULL ? g_wmwl_cursor_kind(shape) : 0u;
}

uint32_t wmwl_test_cursor_kind_builtin(uint32_t shape) {
    return g_wmwl_cursor_kind_builtin != NULL ? g_wmwl_cursor_kind_builtin(shape) : 0u;
}

/* Primary xcursor name the host would try for `shape`, NUL-terminated. */
int32_t wmwl_test_cursor_name(uint32_t shape, uint8_t *out, size_t cap) {
    if (out == NULL || cap == 0 || g_wmwl_cursor_name == NULL || g_wmwl_cursor_kind == NULL) return 0;
    int32_t n = g_wmwl_cursor_name(g_wmwl_cursor_kind(shape), 0u, out, cap - 1);
    if (n < 0) n = 0;
    out[n] = 0;
    return n;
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

