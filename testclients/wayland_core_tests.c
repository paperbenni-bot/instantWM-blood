/*
 * wayland_core_tests.c - native regression clients for wayland_core.c policy.
 *
 * Test-only source (not linked into production behaviour): in-process
 * Wayland clients exercise the shared Blood core policy through the host's
 * public hooks. Returns 1 on success, 0 on failure; the Blood integration
 * tests assert rc == 1 without skipping.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include <poll.h>

#define CORE_TEST_MAX_GLOBALS 64
#define CORE_TEST_NAME 64

typedef struct CoreClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *xdg;
    struct wl_proxy *layer_shell;
    struct wl_proxy *activation;
    struct wl_output *output;
    uint32_t want_output_version;
    int alive;
    int seen_count;
    char seen_name[CORE_TEST_MAX_GLOBALS][CORE_TEST_NAME];
    uint32_t seen_id[CORE_TEST_MAX_GLOBALS];
    uint32_t seen_ver[CORE_TEST_MAX_GLOBALS];
    /* wl_output event trace for the output bind/update regression. */
    int out_geometry_count;
    int out_mode_count;
    int out_scale_count;
    int out_done_count;
    int out_name_count;
    int out_desc_count;
    int32_t out_transform;
    int32_t out_mode_w, out_mode_h;
    int32_t out_scale;
    char out_name[32];
    char out_desc[64];
} CoreClient;

static int core_pump(CoreClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(h);
        if (wl_display_dispatch_pending(c->display) < 0) {
            c->alive = 0;
            return 0;
        }
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) {
                    c->alive = 0;
                    return 0;
                }
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return c->alive;
}

static void core_output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                                 int32_t pw, int32_t ph, int32_t subpixel,
                                 const char *make, const char *model, int32_t transform) {
    (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel;
    (void)make; (void)model;
    CoreClient *c = data;
    c->out_geometry_count++;
    c->out_transform = transform;
}

static void core_output_mode(void *data, struct wl_output *o, uint32_t flags,
                             int32_t w, int32_t h, int32_t refresh) {
    (void)o; (void)flags; (void)refresh;
    CoreClient *c = data;
    c->out_mode_count++;
    c->out_mode_w = w;
    c->out_mode_h = h;
}

static void core_output_done(void *data, struct wl_output *o) {
    (void)o;
    ((CoreClient *)data)->out_done_count++;
}

static void core_output_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    CoreClient *c = data;
    c->out_scale_count++;
    c->out_scale = factor;
}

static void core_output_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    CoreClient *c = data;
    c->out_name_count++;
    snprintf(c->out_name, sizeof c->out_name, "%s", name != NULL ? name : "");
}

static void core_output_description(void *data, struct wl_output *o, const char *desc) {
    (void)o;
    CoreClient *c = data;
    c->out_desc_count++;
    snprintf(c->out_desc, sizeof c->out_desc, "%s", desc != NULL ? desc : "");
}

static const struct wl_output_listener core_output_listener = {
    .geometry = core_output_geometry,
    .mode = core_output_mode,
    .done = core_output_done,
    .scale = core_output_scale,
    .name = core_output_name,
    .description = core_output_description,
};

static void core_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                 const char *iface, uint32_t version) {
    CoreClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < CORE_TEST_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], CORE_TEST_NAME, "%s", iface);
        c->seen_id[c->seen_count] = name;
        c->seen_ver[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t v = version < 4u ? version : 4u;
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, v);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        uint32_t v = version < 2u ? version : 2u;
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface, v);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL) {
        uint32_t v = version < 4u ? version : 4u;
        if (c->want_output_version != 0u && v > c->want_output_version)
            v = c->want_output_version;
        c->output = wl_registry_bind(reg, name, &wl_output_interface, v);
        wl_output_add_listener(c->output, &core_output_listener, c);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        c->layer_shell = (struct wl_proxy *)wl_registry_bind(
            reg, name, &zwlr_layer_shell_v1_interface, 1);
    } else if (strcmp(iface, xdg_activation_v1_interface.name) == 0) {
        c->activation = (struct wl_proxy *)wl_registry_bind(
            reg, name, &xdg_activation_v1_interface, 1);
    }
}

static void core_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener core_registry_listener = {
    .global = core_registry_global,
    .global_remove = core_registry_remove,
};

static int core_open_version(WmwlHost *h, CoreClient *c, uint32_t output_version) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->alive = 1;
    c->want_output_version = output_version;
    if (h == NULL || h->socket[0] == 0) return 0;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { c->alive = 0; return 0; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        c->alive = 0;
        return 0;
    }
    wl_registry_add_listener(c->registry, &core_registry_listener, c);
    if (!core_pump(c, 8)) return 0;
    return 1;
}

static int core_open(WmwlHost *h, CoreClient *c) {
    return core_open_version(h, c, 0u);
}

static void core_close(CoreClient *c) {
    if (c == NULL) return;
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

static struct wl_buffer *core_shm_buffer(CoreClient *c, int32_t w, int32_t h,
                                         uint8_t **data_out) {
    if (c->shm == NULL || w <= 0 || h <= 0) return NULL;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("instantwm-core-test", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return NULL; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    memset(data, 0x40, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return NULL; }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, w, h, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (data_out != NULL) *data_out = data;
    else munmap(data, size);
    return buf;
}

static void core_drain_events(WmwlHost *h) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
    }
}

static int core_wait_map_event(WmwlHost *h, uint32_t *win) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == WM_EVENT_MAP_REQUEST) {
            *win = ev.win;
            return 1;
        }
    }
    return 0;
}

/* --- xdg toplevel helper -------------------------------------------------- */

typedef struct CoreTop {
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    struct wl_buffer *buffer;
    uint32_t win;
    int configured;
} CoreTop;

static void core_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    CoreTop *t = data;
    xdg_surface_ack_configure(xs, serial);
    t->configured = 1;
}
static const struct xdg_surface_listener core_xs_listener = {
    .configure = core_xs_configure,
};
static void core_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                              struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void core_tl_close(void *data, struct xdg_toplevel *tl) {
    (void)data; (void)tl;
}
static void core_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void core_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener core_tl_listener = {
    .configure = core_tl_configure,
    .close = core_tl_close,
    .configure_bounds = core_tl_bounds,
    .wm_capabilities = core_tl_caps,
};

static int core_top_create(CoreClient *c, CoreTop *t, uint64_t handle,
                           const char *title, int32_t x, int32_t y,
                           int32_t w, int32_t h) {
    memset(t, 0, sizeof *t);
    if (c->compositor == NULL || c->xdg == NULL || c->shm == NULL) return 0;
    t->surface = wl_compositor_create_surface(c->compositor);
    t->xs = xdg_wm_base_get_xdg_surface(c->xdg, t->surface);
    xdg_surface_add_listener(t->xs, &core_xs_listener, t);
    t->tl = xdg_surface_get_toplevel(t->xs);
    xdg_toplevel_add_listener(t->tl, &core_tl_listener, t);
    if (title != NULL) xdg_toplevel_set_title(t->tl, title);
    wl_surface_commit(t->surface);
    if (!core_pump(c, 6)) return 0;
    if (!core_wait_map_event(c->host, &t->win)) return 0;
    if (!wmwl_configure(handle, t->win, x, y, w, h)) return 0;
    if (!wmwl_map(handle, t->win)) return 0;
    if (!core_pump(c, 4)) return 0;
    t->buffer = core_shm_buffer(c, w, h, NULL);
    if (t->buffer == NULL) return 0;
    wl_surface_attach(t->surface, t->buffer, 0, 0);
    wl_surface_damage(t->surface, 0, 0, w, h);
    wl_surface_commit(t->surface);
    if (!core_pump(c, 4)) return 0;
    return 1;
}

static void core_top_destroy(CoreTop *t) {
    if (t == NULL) return;
    if (t->buffer != NULL) { wl_buffer_destroy(t->buffer); t->buffer = NULL; }
    if (t->tl != NULL) { xdg_toplevel_destroy(t->tl); t->tl = NULL; }
    if (t->xs != NULL) { xdg_surface_destroy(t->xs); t->xs = NULL; }
    if (t->surface != NULL) { wl_surface_destroy(t->surface); t->surface = NULL; }
}

/* --- activation token client ---------------------------------------------- */

typedef struct CoreActDone {
    char token[64];
    int count;
} CoreActDone;

static void core_act_done_cb(void *data, void *proxy, const char *token) {
    (void)proxy;
    CoreActDone *d = data;
    d->count++;
    if (token != NULL) snprintf(d->token, sizeof d->token, "%s", token);
}

static const struct {
    void (*done)(void *, void *, const char *);
} core_act_done_listener = { core_act_done_cb };

static int core_activate_token(CoreClient *c, const char *token,
                               struct wl_surface *surface, uint32_t *msg_win,
                               int *msg_count) {
    *msg_win = 0u;
    *msg_count = 0;
    wl_proxy_marshal_flags(c->activation, 2, NULL,
                           wl_proxy_get_version(c->activation), 0, token, surface);
    if (!core_pump(c, 6)) return 0;
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_CLIENT_MESSAGE && ev.data[0] == 2) {
            (*msg_count)++;
            *msg_win = ev.win;
        }
    }
    return c->alive;
}

static int core_slot_valid(WmwlHost *h, const char *token) {
    for (int i = 0; i < WM_ACTIVATION_TOKENS; i++) {
        if (h->activation_tokens[i].valid &&
            strcmp(h->activation_tokens[i].token, token) == 0) return 1;
    }
    return 0;
}

int32_t wmwl_test_core_activation_ring(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    CoreClient c;
    CoreTop top1, top2;
    memset(&top1, 0, sizeof top1);
    memset(&top2, 0, sizeof top2);
    int32_t rc = 0;
    if (!core_open(h, &c)) return 0;
    if (c.activation == NULL) goto out;
    if (!core_top_create(&c, &top1, handle, "core-activation-1", 10, 10, 80, 60))
        goto out;
    if (!core_top_create(&c, &top2, handle, "core-activation-2", 110, 10, 80, 60))
        goto out;
    core_drain_events(h);

    /* Server-minted token carries launch metadata through activation once. */
    const char *launch1 = "core-launch-one";
    uint8_t tok1[64];
    int32_t n1 = wmwl_activation_token_mint(
        handle, (const uint8_t *)launch1, strlen(launch1), tok1, sizeof tok1);
    if (n1 <= 0 || strncmp((const char *)tok1, "instantwm-", 10) != 0) goto out;
    if (!core_slot_valid(h, (const char *)tok1)) goto out;
    uint32_t msg_win = 0u;
    int msg_count = 0;
    if (!core_activate_token(&c, (const char *)tok1, top1.surface, &msg_win, &msg_count))
        goto out;
    if (msg_count != 1 || msg_win != top1.win) goto out;
    WmwlLaunchMeta meta;
    memset(&meta, 0, sizeof meta);
    if (wmwl_window_launch_meta(handle, top1.win, &meta) != 1) goto out;
    if (strcmp((const char *)meta.startup_id, launch1) != 0) goto out;
    core_drain_events(h);
    if (!core_activate_token(&c, (const char *)tok1, top1.surface, &msg_win, &msg_count))
        goto out;
    if (msg_count != 0) goto out; /* consumed token is single-use */
    if (!core_activate_token(&c, "no-such-token", top1.surface, &msg_win, &msg_count))
        goto out;
    if (msg_count != 0) goto out;

    /* Expired token is dropped by prune and cannot activate. */
    const char *launch_exp = "core-expired";
    uint8_t tok_exp[64];
    if (wmwl_activation_token_mint_ttl(
            handle, (const uint8_t *)launch_exp, strlen(launch_exp), 1,
            tok_exp, sizeof tok_exp) <= 0) goto out;
    struct timespec ts = { 0, 5000000L };
    nanosleep(&ts, NULL);
    wmwl_activation_tokens_prune(h);
    if (core_slot_valid(h, (const char *)tok_exp)) goto out;
    if (!core_activate_token(&c, (const char *)tok_exp, top2.surface, &msg_win, &msg_count))
        goto out;
    if (msg_count != 0) goto out;
    memset(&meta, 0, sizeof meta);
    if (wmwl_window_launch_meta(handle, top2.win, &meta) != 1) goto out;
    if (meta.startup_id[0] != 0u) goto out;

    /* Fill the 64-slot ring so the next client commit wraps onto slot 0,
     * which still holds the consumed launch token. Client commit must reset
     * that slot's launch metadata and token string. */
    uint8_t fill[64];
    for (int i = 0; i < WM_ACTIVATION_TOKENS - 2; i++) {
        if (wmwl_activation_token_mint_ttl(
                handle, (const uint8_t *)"fill", 4u, 60000, fill, sizeof fill) <= 0)
            goto out;
    }
    if (h->activation_next % WM_ACTIVATION_TOKENS != 0u) goto out;

    CoreActDone done;
    memset(&done, 0, sizeof done);
    struct wl_proxy *tok = wl_proxy_marshal_flags(
        c.activation, 1, &xdg_activation_token_v1_interface,
        wl_proxy_get_version(c.activation), 0, NULL);
    if (tok == NULL) goto out;
    wl_proxy_add_listener(tok, (void (**)(void))&core_act_done_listener, &done);
    wl_proxy_marshal_flags(tok, 2, NULL, wl_proxy_get_version(tok), 0, top2.surface);
    wl_proxy_marshal_flags(tok, 3, NULL, wl_proxy_get_version(tok), 0);
    if (!core_pump(&c, 6)) goto out_tok;
    if (done.count != 1 || done.token[0] == 0) goto out_tok;
    if (strcmp(done.token, (const char *)tok1) == 0) goto out_tok;
    core_drain_events(h);
    /* The client token overwrote slot 0, so activation must not copy the
     * consumed external token's stale launch id onto the target surface. */
    if (!core_activate_token(&c, done.token, top2.surface, &msg_win, &msg_count))
        goto out_tok;
    if (msg_count != 1 || msg_win != top2.win) goto out_tok;
    memset(&meta, 0, sizeof meta);
    if (wmwl_window_launch_meta(handle, top2.win, &meta) != 1) goto out_tok;
    if (meta.startup_id[0] != 0u) goto out_tok;
    core_drain_events(h);
    if (!core_activate_token(&c, (const char *)tok1, top2.surface, &msg_win, &msg_count))
        goto out_tok;
    if (msg_count != 0) goto out_tok;
    wl_proxy_marshal_flags(tok, 4, NULL, wl_proxy_get_version(tok),
                           WL_MARSHAL_FLAG_DESTROY);
    tok = NULL;
    if (!core_pump(&c, 4)) goto out;
    rc = 1;
    goto out;
out_tok:
    if (tok != NULL) wl_proxy_destroy(tok);
out:
    core_top_destroy(&top1);
    core_top_destroy(&top2);
    core_pump(&c, 4);
    core_close(&c);
    return rc;
}

/* --- layer-shell scene client --------------------------------------------- */

typedef struct CoreLayer {
    struct wl_proxy *proxy;
    struct wl_surface *surface;
    struct wl_buffer *buffer;
    int configured;
} CoreLayer;

static void core_layer_configure(void *data, struct wl_proxy *p, uint32_t serial,
                                 uint32_t w, uint32_t h) {
    (void)w; (void)h;
    CoreLayer *l = data;
    l->configured = 1;
    wl_proxy_marshal_flags(p, 6, NULL, wl_proxy_get_version(p), 0, serial);
}
static void core_layer_closed(void *data, struct wl_proxy *p) {
    (void)data; (void)p;
}
static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, struct wl_proxy *);
} core_layer_listener = { core_layer_configure, core_layer_closed };

static int core_layer_create(CoreClient *c, CoreLayer *l, uint32_t layer,
                             int32_t height) {
    memset(l, 0, sizeof *l);
    if (c->layer_shell == NULL || c->compositor == NULL || c->shm == NULL) return 0;
    l->surface = wl_compositor_create_surface(c->compositor);
    l->proxy = wl_proxy_marshal_flags(
        c->layer_shell, 0, &zwlr_layer_surface_v1_interface,
        wl_proxy_get_version(c->layer_shell), 0, NULL,
        l->surface, c->output, layer, "core-test");
    if (l->proxy == NULL) return 0;
    wl_proxy_add_listener(l->proxy, (void (**)(void))&core_layer_listener, l);
    wl_proxy_marshal_flags(l->proxy, 1, NULL, wl_proxy_get_version(l->proxy), 0, 1u | 4u);
    wl_proxy_marshal_flags(l->proxy, 2, NULL, wl_proxy_get_version(l->proxy), 0, -1);
    wl_proxy_marshal_flags(l->proxy, 4, NULL, wl_proxy_get_version(l->proxy), 0, 0u);
    wl_proxy_marshal_flags(l->proxy, 0, NULL, wl_proxy_get_version(l->proxy), 0,
                           0u, (uint32_t)height);
    wl_surface_commit(l->surface);
    if (!core_pump(c, 6)) return 0;
    if (!l->configured) return 0;
    int32_t bw = c->host->width > 0 ? c->host->width : 128;
    l->buffer = core_shm_buffer(c, bw, height, NULL);
    if (l->buffer == NULL) return 0;
    wl_surface_attach(l->surface, l->buffer, 0, 0);
    wl_surface_damage(l->surface, 0, 0, bw, height);
    wl_surface_commit(l->surface);
    return core_pump(c, 6);
}

static void core_layer_destroy(CoreLayer *l) {
    if (l == NULL) return;
    if (l->buffer != NULL) { wl_buffer_destroy(l->buffer); l->buffer = NULL; }
    if (l->proxy != NULL) {
        wl_proxy_marshal_flags(l->proxy, 7, NULL,
                               wl_proxy_get_version(l->proxy),
                               WL_MARSHAL_FLAG_DESTROY);
        l->proxy = NULL;
    }
    if (l->surface != NULL) { wl_surface_destroy(l->surface); l->surface = NULL; }
}

int32_t wmwl_test_core_scene_overlap(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    CoreClient c;
    CoreLayer layer_a, layer_b;
    CoreTop top;
    memset(&layer_a, 0, sizeof layer_a);
    memset(&layer_b, 0, sizeof layer_b);
    memset(&top, 0, sizeof top);
    uint32_t bar0 = 0u, bar1 = 0u;
    int32_t rc = 0;
    if (!core_open(h, &c)) return 0;
    if (c.layer_shell == NULL || c.xdg == NULL) goto out;

    /* Two overlapping overlay-layer surfaces: B (mapped later) is the tail
     * of the layer list and wins where both overlap. */
    if (!core_layer_create(&c, &layer_a, 3u, 48)) goto out;
    if (!core_layer_create(&c, &layer_b, 3u, 64)) goto out;
    /* A mapped toplevel below the layers and above the bottom bars. */
    if (!core_top_create(&c, &top, handle, "core-scene-top", 10, 70, 40, 20))
        goto out;
    int32_t bh = 10;
    int32_t by = h->height - bh;
    bar0 = wmwl_create_bar(handle, 0, by, h->width, bh);
    bar1 = wmwl_create_bar(handle, 0, by, 32, bh);
    if (bar0 == 0u || bar1 == 0u || bar0 == bar1) goto out;
    if (!core_pump(&c, 4)) goto out;

    WmwlSceneItem items[32];
    memset(items, 0, sizeof items);
    uint32_t n = wmwl_scene_snapshot(handle, items, 32u);
    if (n == 0u) goto out;
    uint32_t id_a = 0u, id_b = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        if (items[i].kind == WM_SCENE_LAYER && items[i].layer == 3u) {
            if (items[i].order == 0u) id_a = items[i].id;
            else if (items[i].order == 1u) id_b = items[i].id;
        }
    }
    if (id_a == 0u || id_b == 0u || id_a == id_b) goto out;

    /* Upper layers beat the toplevel; tail B beats head A in overlap. */
    if (wmwl_test_scene_surface_at(handle, 5, 5) != id_b) goto out;
    if (wmwl_test_scene_surface_at(handle, 5, 55) != id_a) goto out;
    if (wmwl_test_scene_window_at(handle, 5, 55) != id_a) goto out;
    /* Toplevel is hit where the layers do not cover. */
    if (wmwl_test_scene_window_at(handle, 20, 72) != top.win) goto out;
    if (wmwl_test_scene_surface_at(handle, 20, 72) != top.win) goto out;
    /* Bars occlude content; the later bar wins within its own rect. */
    if (wmwl_test_scene_window_at(handle, 5, by + 5) != bar1) goto out;
    if (wmwl_test_scene_window_at(handle, 40, by + 5) != bar0) goto out;
    if (wmwl_test_scene_surface_at(handle, 5, by + 5) != 0u) goto out;
    if (wmwl_test_scene_window_at(handle, 20, by + 2) != bar1) goto out;
    /* Empty point outside every band. */
    if (wmwl_test_scene_window_at(handle, 100, 70) != 0u) goto out;
    rc = 1;
out:
    core_top_destroy(&top);
    core_layer_destroy(&layer_b);
    core_layer_destroy(&layer_a);
    core_pump(&c, 4);
    core_close(&c);
    return rc;
}

/* --- output bind/update events client ------------------------------------- */

int32_t wmwl_test_core_output_events(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    CoreClient v4, v1;
    int32_t rc = 0;
    if (!core_open_version(h, &v4, 4u)) return 0;
    if (!core_open_version(h, &v1, 1u)) { core_close(&v4); return 0; }
    if (v4.output == NULL || v1.output == NULL) goto out;
    if (v4.out_geometry_count < 1 || v4.out_mode_count < 1 ||
        v4.out_scale_count < 1 || v4.out_done_count < 1 ||
        v4.out_name_count < 1 || v4.out_desc_count < 1) goto out;
    if (v4.out_transform != 0 || v4.out_mode_w != h->width ||
        v4.out_mode_h != h->height || v4.out_scale != 1 ||
        strcmp(v4.out_name, "WL-1") != 0 || v4.out_desc[0] == 0) goto out;
    if (v1.out_geometry_count < 1 || v1.out_mode_count < 1) goto out;
    if (v1.out_scale_count != 0 || v1.out_done_count != 0 ||
        v1.out_name_count != 0 || v1.out_desc_count != 0) goto out;
    int v1_done_before = v1.out_done_count;
    int v1_scale_before = v1.out_scale_count;

    if (!wmwl_apply_output_config(handle, 1, 300, 200, 60000, 0, 0, 1, 1500))
        goto out;
    if (!core_pump(&v4, 6) || !core_pump(&v1, 6)) goto out;
    if (v4.out_transform != 1 || v4.out_mode_w != 300 || v4.out_mode_h != 200 ||
        v4.out_scale != 2 || v4.out_done_count < 2 ||
        strcmp(v4.out_name, "WL-1") != 0 || v4.out_desc[0] == 0) goto out;
    if (v1.out_transform != 1 || v1.out_mode_w != 300 || v1.out_mode_h != 200)
        goto out;
    if (v1.out_scale_count != v1_scale_before ||
        v1.out_done_count != v1_done_before ||
        v1.out_name_count != 0 || v1.out_desc_count != 0) goto out;

    WmwlScreen scr;
    memset(&scr, 0, sizeof scr);
    if (!wmwl_screen(handle, &scr) || scr.width != 134 || scr.height != 200)
        goto out;
    WmwlOutput raw;
    memset(&raw, 0, sizeof raw);
    if (wmwl_outputs(handle, &raw, 1u) != 1u ||
        raw.w != 300 || raw.h != 200 || raw.transform != 1 ||
        raw.scale_milli != 1500u || wmwl_output_scale(handle) != 2)
        goto out;
    (void)wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1);
    rc = 1;
out:
    core_close(&v1);
    core_close(&v4);
    return rc;
}

/* --- event ring policy probe ---------------------------------------------- */

int32_t wmwl_test_core_event_queue(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    WmwlEvent ev;
    /* First push grows 0 -> WM_EVENT_CAP, filling to cap-1 and growing once
     * more to 2*WM_EVENT_CAP without dropping. */
    for (uint32_t i = 0u; i < WM_EVENT_CAP - 1u; i++) {
        push_event(h, event_new(WM_EVENT_MOTION, i));
    }
    if (h->event_capacity != WM_EVENT_CAP || h->dropped_events != 0u) return 0;
    push_event(h, event_new(WM_EVENT_MOTION, WM_EVENT_CAP - 1u));
    if (h->event_capacity != 2u * WM_EVENT_CAP || h->dropped_events != 0u) return 0;
    for (uint32_t i = 0u; i < WM_EVENT_CAP; i++) {
        if (!pop_event(h, &ev) || ev.win != i) return 0;
    }
    if (pop_event(h, &ev)) return 0;

    /* Pointer motion coalesces onto the newest queued motion event. */
    host_pointer_motion(h, 12.0, 8.0);
    host_pointer_motion(h, 20.0, 16.0);
    int motions = 0;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_MOTION) {
            motions++;
            if (ev.x != 20 || ev.y != 16) return 0;
        }
    }
    if (motions != 1) return 0;

    /* Overflow drop branch at cap > UINT32_MAX/2 with a full ring. */
    h->ev_head = 0u;
    h->ev_tail = 0u;
    h->pk_head = 0u;
    h->pk_tail = 0u;
    h->event_capacity = 2147483648u;
    h->ev_tail = 1u;
    uint32_t dropped_before = h->dropped_events;
    push_event(h, event_new(WM_EVENT_BUTTON_RELEASE, 99u));
    if (h->dropped_events != dropped_before + 1u) return 0;
    h->event_capacity = 2u * WM_EVENT_CAP;
    h->ev_head = 0u;
    h->ev_tail = 0u;

    /* Full pending-key ring forces both rings to grow for a deferred key;
     * non-key reserve only needs the event ring. */
    h->ev_head = 10u;
    h->ev_tail = 0u;
    h->pk_head = h->event_capacity - 1u;
    h->pk_tail = 0u;
    if (!reserve_event(h, 0)) return 0;
    if (!reserve_event(h, 1)) return 0;
    if (h->event_capacity != 4u * WM_EVENT_CAP ||
        h->ev_head != 10u || h->pk_head != 2u * WM_EVENT_CAP - 1u ||
        h->ev_tail != 0u || h->pk_tail != 0u) return 0;
    return 1;
}
