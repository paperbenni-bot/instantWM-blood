/*
 * wayland_security_context.c - wp_security_context_manager_v1.
 *
 * Implements the full listener handshake: create_listener validates the
 * listening socket and hangup fd, metadata setters are single-shot,
 * commit moves the fds into a listener event source that accepts connections
 * directly into this compositor's wl_display via wl_client_create(). Accepted
 * clients are tagged with the committed sandbox metadata and see a global
 * filter that hides the security-context manager (nested contexts are
 * forbidden) and other privileged/control globals. The listener keeps
 * running after the creating client disconnects until close_fd hangs up.
 * Sandbox metadata is kept host-side for WM policy and exposed through
 * wmwl_security_context_window_meta / wmwl_security_context_client_meta
 * (bitmask of present fields + NUL-terminated strings); the WM rule/manage
 * call sites still need to consume it.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include <sys/socket.h>

#include "security-context-v1-server-protocol.h"

#define SEC_META_MAX 256

/* State bits and actions shared with backend/security_context.blood. */
#define SEC_META_ENGINE 0u
#define SEC_META_APP 1u
#define SEC_META_INSTANCE 2u
#define SEC_STATE_FIELDS 7u
#define SEC_STATE_COMMITTED 8u
#define SEC_ACT_STORE 1u
#define SEC_ACT_COMMIT 2u
#define SEC_ACT_ALREADY_USED 3u
#define SEC_ACT_ALREADY_SET 4u
#define SEC_PROTO 8u /* EXT_PROTO_SECURITY_CONTEXT in backend/extension_host_policy.blood */
#define SEC_HOST_ACT_CLOSE_FDS 1u

/* Mirrors SecurityHostState in backend/extension_host_policy.blood. */
typedef struct SecurityHostState {
    uint32_t contexts;
    uint32_t listeners;
    uint32_t clients;
    uint32_t accepted;
} SecurityHostState;

_Static_assert(sizeof(SecurityHostState) == 16, "SecurityHostState layout");

extern uint64_t wmwl_security_context_meta_step(uint32_t state, uint32_t field,
                                                uint32_t len, uint32_t cap);
extern uint64_t wmwl_security_context_commit_step(uint32_t state);
extern uint32_t wmwl_protocol_supported_version(uint32_t protocol);
extern uint32_t wmwl_protocol_bind_version(uint32_t protocol, uint32_t requested);
extern uint32_t wmwl_security_context_global_allowed(uint32_t sandboxed,
                                                     const uint8_t *name, size_t name_len);
extern uint32_t wmwl_security_context_listener_valid(uint32_t listen_present,
                                                     uint32_t is_socket,
                                                     uint32_t accepting,
                                                     uint32_t close_present,
                                                     uint32_t close_valid);
extern void wmwl_security_host_reset(SecurityHostState *state);
extern void wmwl_security_host_context_created(SecurityHostState *state);
extern uint32_t wmwl_security_host_context_destroyed(SecurityHostState *state,
                                                     uint32_t committed);
extern void wmwl_security_host_listener_created(SecurityHostState *state);
extern void wmwl_security_host_listener_destroyed(SecurityHostState *state);
extern void wmwl_security_host_client_accepted(SecurityHostState *state);
extern void wmwl_security_host_client_destroyed(SecurityHostState *state);
extern void wmwl_security_host_teardown(SecurityHostState *state);

typedef struct SecListener {
    struct wl_list link;
    WmwlHost *host;
    int listen_fd;
    int close_fd;
    struct wl_event_source *listen_src;
    struct wl_event_source *close_src;
    uint32_t meta_mask;
    char sandbox_engine[SEC_META_MAX];
    char app_id[SEC_META_MAX];
    char instance_id[SEC_META_MAX];
} SecListener;

typedef struct SecClient {
    struct wl_list link;
    struct wl_client *client;
    struct wl_listener destroy_listener;
    uint32_t meta_mask;
    char sandbox_engine[SEC_META_MAX];
    char app_id[SEC_META_MAX];
    char instance_id[SEC_META_MAX];
} SecClient;

typedef struct SecContext {
    struct wl_resource *resource;
    WmwlHost *host;
    uint32_t meta_mask;
    char sandbox_engine[SEC_META_MAX];
    char app_id[SEC_META_MAX];
    char instance_id[SEC_META_MAX];
    int listen_fd;
    int close_fd;
} SecContext;

typedef struct SecState {
    WmwlHost *host;
    int ready;
    struct wl_list listeners;
    struct wl_list clients;
    SecurityHostState host_state;
} SecState;

static SecState g_sec;

static const struct wp_security_context_v1_interface context_impl;
static const struct wp_security_context_manager_v1_interface manager_impl;

/* --- global filter --------------------------------------------------------- */

static SecClient *sec_client_find(const struct wl_client *client) {
    SecClient *sc;
    wl_list_for_each(sc, &g_sec.clients, link) {
        if (sc->client == client) return sc;
    }
    return NULL;
}

static bool sec_global_filter(const struct wl_client *client, const struct wl_global *global, void *data) {
    (void)data;
    if (!g_sec.ready || client == NULL || global == NULL) return true;
    if (sec_client_find(client) == NULL) return true;
    const struct wl_interface *iface = wl_global_get_interface(global);
    if (iface == NULL || iface->name == NULL) return true;
    uint32_t allowed = wmwl_security_context_global_allowed(
        1u, (const uint8_t *)iface->name, strlen(iface->name));
    return allowed != 0u;
}

/* --- listener -------------------------------------------------------------- */

static void sec_listener_free(SecListener *l) {
    if (l == NULL) return;
    if (l->listen_src != NULL) {
        wl_event_source_remove(l->listen_src);
        l->listen_src = NULL;
    }
    if (l->close_src != NULL) {
        wl_event_source_remove(l->close_src);
        l->close_src = NULL;
    }
    if (l->listen_fd >= 0) { close(l->listen_fd); l->listen_fd = -1; }
    if (l->close_fd >= 0) { close(l->close_fd); l->close_fd = -1; }
    wl_list_remove(&l->link);
    wmwl_security_host_listener_destroyed(&g_sec.host_state);
    free(l);
}

static void sec_client_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    SecClient *sc = wl_container_of(listener, sc, destroy_listener);
    wl_list_remove(&sc->link);
    sc->client = NULL;
    wmwl_security_host_client_destroyed(&g_sec.host_state);
    free(sc);
}

static void sec_accept_client(SecListener *l, int fd) {
    WmwlHost *h = l->host;
    if (h == NULL || h->display == NULL) { close(fd); return; }
    struct wl_client *client = wl_client_create(h->display, fd);
    if (client == NULL) return;
    SecClient *sc = calloc(1, sizeof *sc);
    if (sc == NULL) {
        wl_client_destroy(client);
        return;
    }
    sc->client = client;
    sc->meta_mask = l->meta_mask;
    snprintf(sc->sandbox_engine, sizeof sc->sandbox_engine, "%s", l->sandbox_engine);
    snprintf(sc->app_id, sizeof sc->app_id, "%s", l->app_id);
    snprintf(sc->instance_id, sizeof sc->instance_id, "%s", l->instance_id);
    sc->destroy_listener.notify = sec_client_destroyed;
    wl_client_add_destroy_listener(client, &sc->destroy_listener);
    wl_list_insert(&g_sec.clients, &sc->link);
    wmwl_security_host_client_accepted(&g_sec.host_state);
}

static int sec_listen_dispatch(int fd, uint32_t mask, void *data) {
    (void)fd;
    (void)mask;
    SecListener *l = data;
    if (l == NULL) return 0;
    for (;;) {
        int cfd = accept4(l->listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        sec_accept_client(l, cfd);
    }
    return 0;
}

static int sec_close_dispatch(int fd, uint32_t mask, void *data) {
    (void)fd;
    (void)mask;
    SecListener *l = data;
    if (l != NULL) sec_listener_free(l);
    return 0;
}

/* --- context --------------------------------------------------------------- */

static void sec_context_resource_destroy(struct wl_resource *res) {
    SecContext *ctx = wl_resource_get_user_data(res);
    if (ctx == NULL) return;
    uint32_t committed = (ctx->meta_mask & SEC_STATE_COMMITTED) != 0u ? 1u : 0u;
    uint32_t action = wmwl_security_host_context_destroyed(
        &g_sec.host_state, committed);
    if ((action & SEC_HOST_ACT_CLOSE_FDS) != 0u) {
        if (ctx->listen_fd >= 0) close(ctx->listen_fd);
        if (ctx->close_fd >= 0) close(ctx->close_fd);
    }
    free(ctx);
}

static void sec_set_meta(SecContext *ctx, struct wl_resource *res, uint32_t field,
                         char *dst, size_t cap, const char *value) {
    if (value == NULL) value = "";
    uint64_t step = wmwl_security_context_meta_step(
        ctx->meta_mask, field, (uint32_t)strlen(value), (uint32_t)cap);
    uint32_t next = (uint32_t)step;
    uint32_t action = (uint32_t)(step >> 32u);
    if (action == SEC_ACT_ALREADY_USED) {
        wl_resource_post_error(res, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED,
                               "security context already committed");
        return;
    }
    if (action == SEC_ACT_ALREADY_SET) {
        wl_resource_post_error(res, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_SET,
                               "metadata already set");
        return;
    }
    if (action != SEC_ACT_STORE) {
        wl_resource_post_error(res, WP_SECURITY_CONTEXT_V1_ERROR_INVALID_METADATA,
                               "metadata too long");
        return;
    }
    ctx->meta_mask = next;
    snprintf(dst, cap, "%s", value);
}

static void sec_set_sandbox_engine(struct wl_client *client, struct wl_resource *res, const char *name) {
    (void)client;
    SecContext *ctx = wl_resource_get_user_data(res);
    if (ctx == NULL) return;
    sec_set_meta(ctx, res, SEC_META_ENGINE, ctx->sandbox_engine,
                 sizeof ctx->sandbox_engine, name);
}

static void sec_set_app_id(struct wl_client *client, struct wl_resource *res, const char *app_id) {
    (void)client;
    SecContext *ctx = wl_resource_get_user_data(res);
    if (ctx == NULL) return;
    sec_set_meta(ctx, res, SEC_META_APP, ctx->app_id, sizeof ctx->app_id, app_id);
}

static void sec_set_instance_id(struct wl_client *client, struct wl_resource *res, const char *instance_id) {
    (void)client;
    SecContext *ctx = wl_resource_get_user_data(res);
    if (ctx == NULL) return;
    sec_set_meta(ctx, res, SEC_META_INSTANCE, ctx->instance_id,
                 sizeof ctx->instance_id, instance_id);
}

static void sec_commit(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    SecContext *ctx = wl_resource_get_user_data(res);
    if (ctx == NULL) return;
    uint64_t step = wmwl_security_context_commit_step(ctx->meta_mask);
    uint32_t next = (uint32_t)step;
    uint32_t action = (uint32_t)(step >> 32u);
    if (action == SEC_ACT_ALREADY_USED) {
        wl_resource_post_error(res, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED,
                               "security context already committed");
        return;
    }
    if (action != SEC_ACT_COMMIT) return;
    ctx->meta_mask = next;
    WmwlHost *h = ctx->host;
    SecListener *l = calloc(1, sizeof *l);
    if (l == NULL) {
        if (ctx->listen_fd >= 0) close(ctx->listen_fd);
        if (ctx->close_fd >= 0) close(ctx->close_fd);
        ctx->listen_fd = -1;
        ctx->close_fd = -1;
        wl_client_post_no_memory(client);
        return;
    }
    l->host = h;
    l->listen_fd = ctx->listen_fd;
    l->close_fd = ctx->close_fd;
    ctx->listen_fd = -1;
    ctx->close_fd = -1;
    l->meta_mask = ctx->meta_mask & SEC_STATE_FIELDS;
    snprintf(l->sandbox_engine, sizeof l->sandbox_engine, "%s", ctx->sandbox_engine);
    snprintf(l->app_id, sizeof l->app_id, "%s", ctx->app_id);
    snprintf(l->instance_id, sizeof l->instance_id, "%s", ctx->instance_id);
    wl_list_insert(&g_sec.listeners, &l->link);
    wmwl_security_host_listener_created(&g_sec.host_state);
    l->listen_src = wl_event_loop_add_fd(h->loop, l->listen_fd, WL_EVENT_READABLE,
                                         sec_listen_dispatch, l);
    l->close_src = wl_event_loop_add_fd(h->loop, l->close_fd,
                                        WL_EVENT_READABLE | WL_EVENT_HANGUP,
                                        sec_close_dispatch, l);
    if (l->listen_src == NULL || l->close_src == NULL) {
        sec_listener_free(l);
    }
}

static const struct wp_security_context_v1_interface context_impl = {
    .destroy = wmwl_resource_release,
    .set_sandbox_engine = sec_set_sandbox_engine,
    .set_app_id = sec_set_app_id,
    .set_instance_id = sec_set_instance_id,
    .commit = sec_commit,
};

/* --- manager --------------------------------------------------------------- */

static void sec_manager_create_listener(struct wl_client *client, struct wl_resource *res,
                                        uint32_t id, int32_t listen_fd, int32_t close_fd) {
    uint32_t listen_present = listen_fd >= 0 ? 1u : 0u;
    uint32_t is_socket = 0u;
    uint32_t accepting_ok = 0u;
    if (listen_present != 0u) {
        int accepting = 0;
        socklen_t len = sizeof accepting;
        struct stat st;
        if (fstat(listen_fd, &st) == 0 && S_ISSOCK(st.st_mode)) {
            is_socket = 1u;
            if (getsockopt(listen_fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &len) == 0
                && accepting != 0) {
                accepting_ok = 1u;
            }
        }
    }
    uint32_t close_present = close_fd >= 0 ? 1u : 0u;
    uint32_t close_valid = 0u;
    if (close_present != 0u && fcntl(close_fd, F_GETFD) >= 0) close_valid = 1u;
    int ok = wmwl_security_context_listener_valid(
        listen_present, is_socket, accepting_ok, close_present, close_valid) != 0u;
    if (!ok) {
        if (listen_fd >= 0) close(listen_fd);
        if (close_fd >= 0) close(close_fd);
        wl_resource_post_error(res, WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_INVALID_LISTEN_FD,
                               "listen_fd must be a listening socket and close_fd valid");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &wp_security_context_v1_interface,
                                               wl_resource_get_version(res), id);
    if (r == NULL) {
        close(listen_fd);
        close(close_fd);
        wl_client_post_no_memory(client);
        return;
    }
    SecContext *ctx = calloc(1, sizeof *ctx);
    if (ctx == NULL) {
        close(listen_fd);
        close(close_fd);
        wl_resource_destroy(r);
        wl_client_post_no_memory(client);
        return;
    }
    int fl = fcntl(listen_fd, F_GETFL, 0);
    if (fl >= 0) fcntl(listen_fd, F_SETFL, fl | O_NONBLOCK);
    ctx->resource = r;
    ctx->host = g_sec.host != NULL ? g_sec.host : &g_host;
    ctx->meta_mask = 0u;
    ctx->listen_fd = listen_fd;
    ctx->close_fd = close_fd;
    wmwl_security_host_context_created(&g_sec.host_state);
    wl_resource_set_implementation(r, &context_impl, ctx, sec_context_resource_destroy);
}

static const struct wp_security_context_manager_v1_interface manager_impl = {
    .destroy = wmwl_resource_release,
    .create_listener = sec_manager_create_listener,
};

static void sec_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    uint32_t bind_version = wmwl_protocol_bind_version(SEC_PROTO, version);
    if (bind_version == 0u) return;
    struct wl_resource *res = wl_resource_create(client, &wp_security_context_manager_v1_interface,
                                                bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

/* --- host integration / test queries --------------------------------------- */

void security_context_register(WmwlHost *h) {
    memset(&g_sec, 0, sizeof g_sec);
    wl_list_init(&g_sec.listeners);
    wl_list_init(&g_sec.clients);
    wmwl_security_host_reset(&g_sec.host_state);
    g_sec.host = h;
    g_sec.ready = 1;
    wl_display_set_global_filter(h->display, sec_global_filter, &g_sec);
    uint32_t version = wmwl_protocol_supported_version(SEC_PROTO);
    if (version == 0u) version = 1u;
    wl_global_create(h->display, &wp_security_context_manager_v1_interface,
                     (int)version, h, sec_manager_bind);
}

void security_context_teardown(WmwlHost *h) {
    (void)h;
    if (!g_sec.ready) return;
    SecListener *l, *ltmp;
    wl_list_for_each_safe(l, ltmp, &g_sec.listeners, link) sec_listener_free(l);
    SecClient *sc, *sctmp;
    wl_list_for_each_safe(sc, sctmp, &g_sec.clients, link) {
        wl_list_remove(&sc->link);
        wmwl_security_host_client_destroyed(&g_sec.host_state);
        free(sc);
    }
    wl_list_init(&g_sec.clients);
    wmwl_security_host_teardown(&g_sec.host_state);
    g_sec.ready = 0;
    g_sec.host = NULL;
}

uint32_t wmwl_security_context_accepted(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_sec.ready || g_sec.host != h) return 0u;
    return g_sec.host_state.accepted;
}

uint32_t wmwl_security_context_clients(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_sec.ready || g_sec.host != h) return 0u;
    return g_sec.host_state.clients;
}

static void sec_copy_field(uint8_t *out, size_t cap, const char *value, int has) {
    if (out == NULL || cap == 0) return;
    const char *src = (has && value != NULL) ? value : "";
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(out, src, n);
    out[n] = 0;
}

static uint32_t sec_copy_meta(const SecClient *sc,
                              uint8_t *sandbox_engine, size_t engine_cap,
                              uint8_t *app_id, size_t app_id_cap,
                              uint8_t *instance_id, size_t instance_cap) {
    if (sc == NULL) {
        sec_copy_field(sandbox_engine, engine_cap, "", 0);
        sec_copy_field(app_id, app_id_cap, "", 0);
        sec_copy_field(instance_id, instance_cap, "", 0);
        return 0u;
    }
    uint32_t bits = sc->meta_mask & SEC_STATE_FIELDS;
    sec_copy_field(sandbox_engine, engine_cap, sc->sandbox_engine,
                   (bits & 1u) != 0u);
    sec_copy_field(app_id, app_id_cap, sc->app_id, (bits & 2u) != 0u);
    sec_copy_field(instance_id, instance_cap, sc->instance_id, (bits & 4u) != 0u);
    return bits;
}

uint32_t wmwl_security_context_window_meta(uint64_t handle, uint32_t win,
                                           uint8_t *sandbox_engine, size_t engine_cap,
                                           uint8_t *app_id, size_t app_id_cap,
                                           uint8_t *instance_id, size_t instance_cap) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_sec.ready || g_sec.host != h) {
        sec_copy_field(sandbox_engine, engine_cap, "", 0);
        sec_copy_field(app_id, app_id_cap, "", 0);
        sec_copy_field(instance_id, instance_cap, "", 0);
        return 0u;
    }
    WmwlSurface *s = surface_by_id(h, win);
    struct wl_client *client = s != NULL ? surface_client(s) : NULL;
    SecClient *sc = client != NULL ? sec_client_find(client) : NULL;
    return sec_copy_meta(sc, sandbox_engine, engine_cap, app_id, app_id_cap,
                         instance_id, instance_cap);
}

uint32_t wmwl_security_context_client_meta(uint64_t handle, uint32_t index,
                                           uint8_t *sandbox_engine, size_t engine_cap,
                                           uint8_t *app_id, size_t app_id_cap,
                                           uint8_t *instance_id, size_t instance_cap) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_sec.ready || g_sec.host != h) {
        sec_copy_field(sandbox_engine, engine_cap, "", 0);
        sec_copy_field(app_id, app_id_cap, "", 0);
        sec_copy_field(instance_id, instance_cap, "", 0);
        return 0u;
    }
    uint32_t i = 0;
    SecClient *sc;
    wl_list_for_each(sc, &g_sec.clients, link) {
        if (i == index)
            return sec_copy_meta(sc, sandbox_engine, engine_cap, app_id, app_id_cap,
                                 instance_id, instance_cap);
        i++;
    }
    return sec_copy_meta(NULL, sandbox_engine, engine_cap, app_id, app_id_cap,
                         instance_id, instance_cap);
}
