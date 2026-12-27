/*
 * wayland_extra.c - compatibility globals: xdg-decoration, xdg-activation, cursor-shape, fractional-scale, toplevel-icon.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

/* Compatibility protocol policy is shared with backend/ext_compat.blood and
 * activation ring helpers with backend/activation.blood. */
#define COMPAT_ACT_FRACTIONAL_ERROR_EXISTS 1u
#define FRACTIONAL_SRC_NONE 0u
#define FRACTIONAL_SRC_MILLI 1u
#define FRACTIONAL_SRC_HOOK 2u

typedef struct ActivationRingPlan {
    uint32_t index;
    uint32_t next;
    uint64_t counter;
} ActivationRingPlan;
_Static_assert(sizeof(ActivationRingPlan) == 16, "ActivationRingPlan layout");

extern uint32_t wmwl_compat_version(uint32_t requested, uint32_t max_version);
extern uint32_t wmwl_decoration_mode(uint32_t requested);
extern uint64_t wmwl_cursor_shape_defaults(uint32_t shape);
extern uint32_t wmwl_cursor_shape_device_version(uint32_t manager_version);
extern uint32_t wmwl_fractional_scale_get_check(uint32_t has_surface, uint32_t has_existing);
extern uint64_t wmwl_fractional_scale_preferred(int32_t scale_milli, int32_t scale_int,
                                                 uint32_t hook_available);
extern uint32_t wmwl_activation_ring_reserve(uint32_t next, uint64_t counter,
                                             uint32_t cap, ActivationRingPlan *out);
extern uint32_t wmwl_activation_target_surface_id(uint32_t surface_present,
                                                  uint32_t token_surface_id);

/* --- xdg-decoration-unstable-v1 --- */

typedef struct WmwlDecoration {
    WmwlSurface *surface;
} WmwlDecoration;

static void decoration_send_configure(struct wl_resource *res, uint32_t requested) {
    uint32_t mode = wmwl_decoration_mode(requested);
    zxdg_toplevel_decoration_v1_send_configure(res, mode);
}

static void decoration_set_mode(struct wl_client *client, struct wl_resource *res, uint32_t mode) {
    (void)client;
    /* No server-side decorations: Blood always negotiates client-side. */
    decoration_send_configure(res, mode);
}

static void decoration_unset_mode(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    decoration_send_configure(res, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static const struct zxdg_toplevel_decoration_v1_interface decoration_impl = {
    .destroy = wmwl_resource_release,
    .set_mode = decoration_set_mode,
    .unset_mode = decoration_unset_mode,
};

static void decoration_resource_destroy(struct wl_resource *res) {
    WmwlDecoration *d = wl_resource_get_user_data(res);
    if (d == NULL) return;
    if (d->surface != NULL && d->surface->decoration_res == res) d->surface->decoration_res = NULL;
    free(d);
}

static void decoration_manager_get_toplevel(struct wl_client *client, struct wl_resource *res,
                                           uint32_t id, struct wl_resource *toplevel) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(toplevel);
    uint32_t rv = wmwl_compat_version(wl_resource_get_version(res), 1u);
    struct wl_resource *r = wl_resource_create(client, &zxdg_toplevel_decoration_v1_interface, rv, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlDecoration *d = calloc(1, sizeof *d);
    if (d == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    d->surface = s;
    if (s != NULL) s->decoration_res = r;
    wl_resource_set_implementation(r, &decoration_impl, d, decoration_resource_destroy);
    decoration_send_configure(r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static const struct zxdg_decoration_manager_v1_interface decoration_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_toplevel_decoration = decoration_manager_get_toplevel,
};

void decoration_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    uint32_t bind_version = wmwl_compat_version(version,
        (uint32_t)zxdg_decoration_manager_v1_interface.version);
    struct wl_resource *res = wl_resource_create(client, &zxdg_decoration_manager_v1_interface,
                                               (int)bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &decoration_manager_impl, NULL, NULL);
}

/* --- xdg-activation-v1 --- */

/* Token resource state/actions shared with backend/activation.blood. */
#define ACTIVATION_TOKEN_OPEN 0u
#define ACTIVATION_TOKEN_COMMITTED 1u
#define ACTIVATION_TOKEN_EVENT_SET 0u
#define ACTIVATION_TOKEN_EVENT_COMMIT 1u
#define ACTIVATION_TOKEN_ACT_ERROR 2u
#define ACTIVATION_TOKEN_ACT_SEND_TOKEN 4u

extern uint64_t wmwl_activation_token_step(uint32_t state, uint32_t event);

/* Activation ring slot/head policy is shared with
 * backend/wayland_core_policy.blood. */
typedef struct CoreActivationHeadC {
    uint32_t next;
    uint32_t pad;
    uint64_t counter;
    uint64_t valid_mask;
} CoreActivationHeadC;

_Static_assert(sizeof(CoreActivationHeadC) == 24, "CoreActivationHeadC layout");
_Static_assert(sizeof(WmwlActivationToken) == 200, "WmwlActivationToken layout");
extern int32_t wmwl_core_activation_client_commit(WmwlActivationToken *slots, size_t slots_len,
                                                  CoreActivationHeadC *head,
                                                  uint64_t now_ms, uint64_t ttl_ms,
                                                  uint32_t surface_id);
extern int32_t wmwl_core_activation_lookup(const WmwlActivationToken *slots, size_t slots_len,
                                           const uint8_t *token, size_t token_len);
extern uint32_t wmwl_core_activation_consume(WmwlActivationToken *slots, size_t slots_len,
                                             int32_t index);

static CoreActivationHeadC activation_head_load(const WmwlHost *h) {
    CoreActivationHeadC head;
    head.next = h->activation_next;
    head.pad = 0u;
    head.counter = h->activation_counter;
    head.valid_mask = h->activation_valid_mask;
    return head;
}

static void activation_head_store(WmwlHost *h, const CoreActivationHeadC *head) {
    h->activation_next = head->next;
    h->activation_counter = head->counter;
    h->activation_valid_mask = head->valid_mask;
}

typedef struct WmwlActivationTokenRes {
    WmwlHost *host;
    uint32_t surface_id;
    uint32_t state;
} WmwlActivationTokenRes;

static void activation_token_resource_destroy(struct wl_resource *res) {
    free(wl_resource_get_user_data(res));
}

static int activation_token_allowed(struct wl_resource *res, uint32_t event) {
    WmwlActivationTokenRes *t = wl_resource_get_user_data(res);
    if (t == NULL) return 0;
    uint64_t step = wmwl_activation_token_step(t->state, event);
    t->state = (uint32_t)step;
    uint32_t actions = (uint32_t)(step >> 32u);
    if ((actions & ACTIVATION_TOKEN_ACT_ERROR) != 0u) {
        wl_resource_post_error(res, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
                               "activation token was already committed");
        return 0;
    }
    return 1;
}

static void activation_token_set_serial(struct wl_client *client, struct wl_resource *res,
                                        uint32_t serial, struct wl_resource *seat) {
    (void)client; (void)serial; (void)seat;
    (void)activation_token_allowed(res, ACTIVATION_TOKEN_EVENT_SET);
}

static void activation_token_set_app_id(struct wl_client *client, struct wl_resource *res,
                                        const char *app_id) {
    (void)client; (void)app_id;
    (void)activation_token_allowed(res, ACTIVATION_TOKEN_EVENT_SET);
}

static void activation_token_set_surface(struct wl_client *client, struct wl_resource *res,
                                         struct wl_resource *surface) {
    (void)client;
    if (!activation_token_allowed(res, ACTIVATION_TOKEN_EVENT_SET)) return;
    WmwlActivationTokenRes *t = wl_resource_get_user_data(res);
    WmwlSurface *s = surface != NULL ? wl_resource_get_user_data(surface) : NULL;
    if (t != NULL && s != NULL) t->surface_id = s->id;
}

static void activation_token_commit(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlActivationTokenRes *t = wl_resource_get_user_data(res);
    if (t == NULL) return;
    if (!activation_token_allowed(res, ACTIVATION_TOKEN_EVENT_COMMIT)) return;
    WmwlHost *h = t->host;
    CoreActivationHeadC head = activation_head_load(h);
    /* A client-created token may reuse a ring slot that held an externally
     * minted launch token: clear its launch startup id / expiry first so the
     * new token cannot inherit stale launch metadata or lifetime. */
    int32_t idx = wmwl_core_activation_client_commit(
        h->activation_tokens, WM_ACTIVATION_TOKENS, &head,
        now_ns() / 1000000ull, (uint64_t)WM_ACTIVATION_TOKEN_TTL_MS, t->surface_id);
    activation_head_store(h, &head);
    if (idx < 0) return;
    xdg_activation_token_v1_send_done(res, h->activation_tokens[idx].token);
}

static const struct xdg_activation_token_v1_interface activation_token_impl = {
    .destroy = wmwl_resource_release,
    .set_serial = activation_token_set_serial,
    .set_app_id = activation_token_set_app_id,
    .set_surface = activation_token_set_surface,
    .commit = activation_token_commit,
};

static void activation_get_token(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)res;
    uint32_t rv = wmwl_compat_version(wl_resource_get_version(res), 1u);
    struct wl_resource *r = wl_resource_create(client, &xdg_activation_token_v1_interface,
                                              (int)rv, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlActivationTokenRes *t = calloc(1, sizeof *t);
    if (t == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    t->host = &g_host;
    t->state = ACTIVATION_TOKEN_OPEN;
    wl_resource_set_implementation(r, &activation_token_impl, t, activation_token_resource_destroy);
}

/* Resolve a token string to its ring slot index (-1 when unknown/used). */
static int32_t activation_lookup_index(WmwlHost *h, const char *token) {
    if (token == NULL) return -1;
    return wmwl_core_activation_lookup(
        h->activation_tokens, WM_ACTIVATION_TOKENS,
        (const uint8_t *)token, strlen(token));
}

static void activation_activate(struct wl_client *client, struct wl_resource *res,
                                const char *token, struct wl_resource *surface) {
    (void)client; (void)res;
    WmwlHost *h = &g_host;
    int32_t idx = activation_lookup_index(h, token);
    if (idx < 0) return;
    WmwlActivationToken *t = &h->activation_tokens[idx];
    WmwlSurface *s = NULL;
    if (surface != NULL) {
        s = wl_resource_get_user_data(surface);
    } else {
        /* Fall back to the requesting surface recorded on the token only
         * while it is still alive. */
        uint32_t fallback = wmwl_activation_target_surface_id(0u, t->surface_id);
        if (fallback != 0u) s = surface_by_id(h, fallback);
    }
    (void)wmwl_core_activation_consume(h->activation_tokens, WM_ACTIVATION_TOKENS, idx);
    if (s == NULL) return;
    uint32_t win = s->id;
    WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, win);
    ev.data[0] = 2; /* WM_CLIENT_MSG_NET_ACTIVE_WINDOW */
    ev.data[1] = (int64_t)win;
    push_event(h, ev);
}

static const struct xdg_activation_v1_interface activation_impl = {
    .destroy = wmwl_resource_release,
    .get_activation_token = activation_get_token,
    .activate = activation_activate,
};

void activation_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    uint32_t bind_version = wmwl_compat_version(version,
        (uint32_t)xdg_activation_v1_interface.version);
    struct wl_resource *res = wl_resource_create(client, &xdg_activation_v1_interface,
                                               (int)bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &activation_impl, NULL, NULL);
}

/* --- cursor-shape-v1 --- */

static void cursor_shape_device_set_shape(struct wl_client *client, struct wl_resource *res,
                                          uint32_t serial, uint32_t shape) {
    (void)client; (void)serial;
    WmwlHost *h = wl_resource_get_user_data(res);
    if (h == NULL) return;
    /* Blood owns the default shape/kind tables; installed compatibility hooks
     * keep their override role. */
    uint64_t defaults = wmwl_cursor_shape_defaults(shape);
    uint32_t fallback = g_wmwl_cursor_shape != NULL
        ? g_wmwl_cursor_shape(shape) : (uint32_t)defaults;
    uint32_t kind = g_wmwl_cursor_kind != NULL
        ? g_wmwl_cursor_kind(shape) : (uint32_t)(defaults >> 32u);
    cursor_apply_app_shape(h, fallback, kind);
}

static const struct wp_cursor_shape_device_v1_interface cursor_shape_device_impl = {
    .destroy = wmwl_resource_release,
    .set_shape = cursor_shape_device_set_shape,
};

static void cursor_shape_get_device(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *pointer) {
    (void)pointer;
    uint32_t rv = wmwl_cursor_shape_device_version(wl_resource_get_version(res));
    struct wl_resource *r = wl_resource_create(client, &wp_cursor_shape_device_v1_interface,
                                              (int)rv, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &cursor_shape_device_impl, &g_host, NULL);
}

static const struct wp_cursor_shape_manager_v1_interface cursor_shape_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_pointer = cursor_shape_get_device,
    .get_tablet_tool_v2 = cursor_shape_get_device,
};

void cursor_shape_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    uint32_t bind_version = wmwl_compat_version(version,
        (uint32_t)wp_cursor_shape_manager_v1_interface.version);
    struct wl_resource *res = wl_resource_create(client, &wp_cursor_shape_manager_v1_interface,
                                               (int)bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &cursor_shape_manager_impl, NULL, NULL);
}

/* --- fractional-scale-v1 --- */

static const struct wp_fractional_scale_v1_interface fractional_scale_impl = {
    .destroy = wmwl_resource_release,
};

static void fractional_scale_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL && s->fractional_scale_res == res) s->fractional_scale_res = NULL;
}

/* The protocol's preferred_scale unit is 120 per whole scale factor. Blood
 * selects the source: canonical milli-scale first (so 1.25x reports 150),
 * then an installed compatibility hook, else 0 (no preferred_scale sent). */
static uint32_t fractional_scale_value(WmwlHost *h) {
    int32_t scale_milli = h != NULL ? h->scale_milli : 0;
    int32_t scale_int = h != NULL ? h->scale : 0;
    uint32_t hook_available = g_wmwl_fractional_scale != NULL ? 1u : 0u;
    uint64_t plan = wmwl_fractional_scale_preferred(scale_milli, scale_int, hook_available);
    uint32_t value = (uint32_t)plan;
    uint32_t source = (uint32_t)(plan >> 32u);
    if (source == FRACTIONAL_SRC_HOOK && g_wmwl_fractional_scale != NULL) {
        value = (uint32_t)g_wmwl_fractional_scale(scale_int);
    }
    return value;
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

static void fractional_scale_get(struct wl_client *client, struct wl_resource *res,
                                 uint32_t id, struct wl_resource *surface) {
    WmwlSurface *s = wl_resource_get_user_data(surface);
    uint32_t check = wmwl_fractional_scale_get_check(
        s != NULL ? 1u : 0u,
        (s != NULL && s->fractional_scale_res != NULL) ? 1u : 0u);
    if (check == COMPAT_ACT_FRACTIONAL_ERROR_EXISTS) {
        wl_resource_post_error(res, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
                               "surface already has a fractional scale object");
        return;
    }
    uint32_t rv = wmwl_compat_version(wl_resource_get_version(res), 1u);
    struct wl_resource *r = wl_resource_create(client, &wp_fractional_scale_v1_interface,
                                              (int)rv, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    if (s != NULL) {
        s->fractional_scale_res = r;
        uint32_t value = fractional_scale_value(s->host);
        if (value != 0u) wp_fractional_scale_v1_send_preferred_scale(r, value);
    }
    wl_resource_set_implementation(r, &fractional_scale_impl, s, fractional_scale_resource_destroy);
}

static const struct wp_fractional_scale_manager_v1_interface fractional_scale_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_fractional_scale = fractional_scale_get,
};

void fractional_scale_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    uint32_t bind_version = wmwl_compat_version(version,
        (uint32_t)wp_fractional_scale_manager_v1_interface.version);
    struct wl_resource *res = wl_resource_create(client, &wp_fractional_scale_manager_v1_interface,
                                               (int)bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &fractional_scale_manager_impl, NULL, NULL);
}
