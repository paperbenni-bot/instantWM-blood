/*
 * wayland_policy_tests.c - native protocol regression clients moved out of
 * production host translation units so they are tracked with the test suite.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include "../instantwm/wayland_protocols_extra.h"
#include "../instantwm/ext-workspace-v1-server-protocol.h"
#include "../instantwm/ext-workspace-v1-client-protocol.h"
#include "../instantwm/xdg-toplevel-icon-v1-server-protocol.h"
#include "../instantwm/xdg-toplevel-icon-v1-client-protocol.h"
#include <math.h>

#define WORKSPACE_ACTION_MAX 32
#define ICON_NAME_MAX 128
#define ICON_MAX_BUFS 8

/* ------------------------------------------------------------------------- */
/* Native regression hooks for desktop_layers.blood                           */
/* ------------------------------------------------------------------------- */
/*
 * These test hooks open real in-process Wayland clients against this host's
 * socket and drive the layer-shell, session-lock, idle and screencopy
 * protocol paths. Return 1 on success, 0 on failure, -1 when the host has no
 * socket. The Blood integration tests assert rc == 1.
 */

enum {
    DL_LAYER_GET_SURFACE = 0,
    DL_LAYER_SET_SIZE = 0,
    DL_LAYER_SET_ANCHOR = 1,
    DL_LAYER_SET_EXCLUSIVE = 2,
    DL_LAYER_SET_KEYBOARD = 4,
    DL_LAYER_ACK = 6,
    DL_LAYER_DESTROY = 7,
    DL_LAYER_SET_LAYER = 8,
    DL_LOCK_MANAGER_LOCK = 1,
    DL_LOCK_GET_SURFACE = 1,
    DL_LOCK_UNLOCK = 2,
    DL_LOCK_SURFACE_DESTROY = 0,
    DL_LOCK_SURFACE_ACK = 1,
    DL_IDLE_INHIBIT_CREATE = 1,
    DL_IDLE_INHIBIT_DESTROY = 0,
    DL_IDLE_NOTIFIER_GET = 1,
    DL_IDLE_NOTIFICATION_DESTROY = 0,
    DL_SCREENCOPY_CAPTURE_OUTPUT = 0,
    DL_SCREENCOPY_CAPTURE_REGION = 1,
    DL_SCREENCOPY_FRAME_COPY = 0,
    DL_SCREENCOPY_FRAME_DESTROY = 1,
};

typedef struct DlClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_output *output;
    struct wl_proxy *layer_shell;
    struct wl_proxy *idle_inhibit;
    struct wl_proxy *idle_notifier;
    struct wl_proxy *lock_manager;
    struct wl_proxy *screencopy;
    int alive;
} DlClient;

static void dl_registry_global(void *data, struct wl_registry *reg,
                               uint32_t name, const char *iface, uint32_t version) {
    DlClient *c = data;
    if (iface == NULL) return;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                        version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   version < 5u ? version : 5u);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL) {
        c->output = wl_registry_bind(reg, name, &wl_output_interface,
                                     version < 4u ? version : 4u);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        c->layer_shell = (struct wl_proxy *)wl_registry_bind(
            reg, name, &zwlr_layer_shell_v1_interface, version < 4u ? version : 4u);
    } else if (strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
        c->idle_inhibit = (struct wl_proxy *)wl_registry_bind(
            reg, name, &zwp_idle_inhibit_manager_v1_interface, 1u);
    } else if (strcmp(iface, ext_idle_notifier_v1_interface.name) == 0) {
        c->idle_notifier = (struct wl_proxy *)wl_registry_bind(
            reg, name, &ext_idle_notifier_v1_interface, 1u);
    } else if (strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
        c->lock_manager = (struct wl_proxy *)wl_registry_bind(
            reg, name, &ext_session_lock_manager_v1_interface, 1u);
    } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        c->screencopy = (struct wl_proxy *)wl_registry_bind(
            reg, name, &zwlr_screencopy_manager_v1_interface, 3u);
    }
}

static void dl_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener dl_registry_listener = {
    .global = dl_registry_global,
    .global_remove = dl_registry_remove,
};

static int dl_pump(DlClient *c, int rounds) {
    WmwlHost *h = c->host;
    for (int i = 0; i < rounds && c->alive; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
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

static int dl_pump_wait(DlClient *c, int timeout_ms) {
    WmwlHost *h = c->host;
    int chunk = timeout_ms / 4 > 0 ? timeout_ms / 4 : 1;
    for (int i = 0; i < 4 && c->alive; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, chunk);
        wl_display_flush_clients(h->display);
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

static int dl_open(WmwlHost *h, DlClient *c) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->alive = 1;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { c->alive = 0; return 0; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        c->alive = 0;
        return 0;
    }
    wl_registry_add_listener(c->registry, &dl_registry_listener, c);
    dl_pump(c, 6);
    return c->alive;
}

static void dl_close(DlClient *c) {
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    if (c->host != NULL && c->host->display != NULL && c->host->loop != NULL) {
        for (int i = 0; i < 6; i++) {
            wl_event_loop_dispatch(c->host->loop, 0);
            wl_display_flush_clients(c->host->display);
        }
    }
    c->alive = 0;
}

static int dl_expect_error(DlClient *c, const struct wl_interface *iface,
                           uint32_t want_code) {
    for (int i = 0; i < 12; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(c->host->loop, 0);
        wl_display_flush_clients(c->host->display);
        if (wl_display_dispatch_pending(c->display) < 0) break;
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) break;
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t code = wl_display_get_protocol_error(c->display, &got_iface, &got_id);
    return code == want_code && got_iface == iface;
}

static struct wl_buffer *dl_shm_buffer(DlClient *c, int32_t w, int32_t h,
                                       int32_t stride, uint32_t format,
                                       int32_t offset, int32_t pool_bytes) {
    if (c->shm == NULL || w <= 0 || h <= 0 || stride <= 0) return NULL;
    int64_t needed = (int64_t)stride * (int64_t)h + (int64_t)offset;
    if (pool_bytes <= 0 || (int64_t)pool_bytes < needed) {
        if (needed > 2147483647ll) return NULL;
        pool_bytes = (int32_t)needed;
    }
    int fd = memfd_create("instantwm-dl-shm", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)pool_bytes) != 0) { close(fd); return NULL; }
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, pool_bytes);
    if (pool == NULL) { close(fd); return NULL; }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, offset, w, h, stride, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

/* --- layer-shell tests ---------------------------------------------------- */

typedef struct DlLayerCfg {
    int configured, closed;
    uint32_t serial, w, h;
} DlLayerCfg;

static void dl_layer_configure(void *data, struct wl_proxy *p, uint32_t serial,
                               uint32_t w, uint32_t h) {
    DlLayerCfg *cfg = data;
    cfg->serial = serial;
    cfg->w = w;
    cfg->h = h;
    cfg->configured = 1;
    wl_proxy_marshal_flags(p, DL_LAYER_ACK, NULL, wl_proxy_get_version(p),
                           0, serial);
}
static void dl_layer_closed(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlLayerCfg *)data)->closed = 1;
}
static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, struct wl_proxy *);
} dl_layer_listener = { dl_layer_configure, dl_layer_closed };

static WmwlSurface *dl_newest_layer(WmwlHost *h) {
    WmwlSurface *s, *found = NULL;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role == WM_ROLE_LAYER && s->layer_surface != NULL) found = s;
    }
    return found;
}

static int dl_layer_error_case(WmwlHost *h, int mode, uint32_t layer,
                               uint32_t want) {
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    int ok = 0;
    if (c.compositor == NULL || c.layer_shell == NULL || c.output == NULL) goto out;
    struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
    if (surf == NULL) goto out;
    if (mode == 2) {
        struct wl_buffer *prebuf = dl_shm_buffer(
            &c, 8, 8, 32, WL_SHM_FORMAT_ARGB8888, 0, 0);
        if (prebuf == NULL) goto out;
        wl_surface_attach(surf, prebuf, 0, 0);
        if (!dl_pump(&c, 4)) goto out;
        wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                               &zwlr_layer_surface_v1_interface,
                               wl_proxy_get_version(c.layer_shell), 0, NULL,
                               surf, c.output, 0u, "dl-constructed");
    } else {
        wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                               &zwlr_layer_surface_v1_interface,
                               wl_proxy_get_version(c.layer_shell), 0, NULL,
                               surf, c.output, layer, "dl-layer");
        if (mode == 1) {
            /* Surface already has the layer role. */
            wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                                   &zwlr_layer_surface_v1_interface,
                                   wl_proxy_get_version(c.layer_shell), 0, NULL,
                                   surf, c.output, 0u, "dl-layer-role");
        }
    }
    ok = dl_expect_error(&c, &zwlr_layer_shell_v1_interface, want);
out:
    dl_close(&c);
    return ok;
}

int32_t wmwl_test_desktop_layers_shell(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    struct wl_buffer *buf = NULL;
    struct wl_surface *surf = NULL;
    struct wl_proxy *ls = NULL;
    if (c.compositor == NULL || c.shm == NULL || c.output == NULL ||
        c.layer_shell == NULL) goto out;
    surf = wl_compositor_create_surface(c.compositor);
    if (surf == NULL) goto out;
    DlLayerCfg cfg;
    memset(&cfg, 0, sizeof cfg);
    ls = wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                                &zwlr_layer_surface_v1_interface,
                                wl_proxy_get_version(c.layer_shell), 0, NULL,
                                surf, c.output, 1u, "dl-test");
    if (ls == NULL) goto out;
    wl_proxy_add_listener(ls, (void (**)(void))&dl_layer_listener, &cfg);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_SIZE, NULL, wl_proxy_get_version(ls),
                           0, 64u, 32u);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_ANCHOR, NULL, wl_proxy_get_version(ls),
                           0, 1u | 4u);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_EXCLUSIVE, NULL,
                           wl_proxy_get_version(ls), 0, 0);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_KEYBOARD, NULL,
                           wl_proxy_get_version(ls), 0, 0u);
    wl_surface_commit(surf);
    if (!dl_pump(&c, 8) || !cfg.configured) goto out;
    buf = dl_shm_buffer(&c, 64, 32, 256, WL_SHM_FORMAT_ARGB8888, 0, 0);
    if (buf == NULL) goto out;
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage(surf, 0, 0, 64, 32);
    wl_surface_commit(surf);
    if (!dl_pump(&c, 8)) goto out;
    WmwlSurface *s = dl_newest_layer(h);
    if (s == NULL || s->layer != 1 || s->layer_mapped == 0) goto out;
    if (wl_list_empty(&h->layers[1])) goto out;
    /* Invalid layer request is ignored and must not touch pending state. */
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls),
                           0, 9u);
    if (!dl_pump(&c, 4)) goto out;
    wl_surface_commit(surf);
    if (!dl_pump(&c, 6)) goto out;
    if (s->layer != 1 || wl_list_empty(&h->layers[1]) ||
        !wl_list_empty(&h->layers[3])) goto out;
    /* Same-layer set_layer is consumed without moving. */
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls),
                           0, 1u);
    if (!dl_pump(&c, 4)) goto out;
    wl_surface_commit(surf);
    if (!dl_pump(&c, 6)) goto out;
    if (s->layer != 1 || wl_list_empty(&h->layers[1])) goto out;
    /* Valid pending layer applies only on wl_surface.commit. */
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls),
                           0, 3u);
    if (!dl_pump(&c, 4)) goto out;
    if (s->layer != 1 || wl_list_empty(&h->layers[1]) ||
        !wl_list_empty(&h->layers[3])) goto out;
    wl_surface_commit(surf);
    if (!dl_pump(&c, 6)) goto out;
    if (s->layer != 3 || !wl_list_empty(&h->layers[1]) ||
        wl_list_empty(&h->layers[3])) goto out;
    /* Pending layer is cleared when the layer surface is destroyed. */
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls),
                           0, 0u);
    if (!dl_pump(&c, 4)) goto out;
    if (s->layer != 3) goto out;
    wl_proxy_marshal_flags(ls, DL_LAYER_DESTROY, NULL, wl_proxy_get_version(ls),
                           WL_MARSHAL_FLAG_DESTROY);
    ls = NULL;
    if (!dl_pump(&c, 6)) goto out;
    if (s->role != WM_ROLE_NONE || s->layer_surface != NULL ||
        s->layer_mapped != 0 || !wl_list_empty(&h->layers[0]) ||
        !wl_list_empty(&h->layers[1]) || !wl_list_empty(&h->layers[3])) goto out;
    /* Re-creating a layer role on the same wl_surface after destroying the
     * previous one must configure from a clean state on the first commit. */
    wl_surface_attach(surf, NULL, 0, 0);
    wl_surface_commit(surf);
    if (!dl_pump(&c, 4)) goto out;
    DlLayerCfg cfg2;
    memset(&cfg2, 0, sizeof cfg2);
    ls = wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                                &zwlr_layer_surface_v1_interface,
                                wl_proxy_get_version(c.layer_shell), 0, NULL,
                                surf, c.output, 1u, "dl-test-reopen");
    if (ls == NULL) goto out;
    wl_proxy_add_listener(ls, (void (**)(void))&dl_layer_listener, &cfg2);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_SIZE, NULL, wl_proxy_get_version(ls),
                           0, 48u, 24u);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_ANCHOR, NULL, wl_proxy_get_version(ls),
                           0, 1u);
    wl_surface_commit(surf);
    if (!dl_pump(&c, 8) || !cfg2.configured ||
        cfg2.w != 48u || cfg2.h != 24u) goto out;
    wl_proxy_marshal_flags(ls, DL_LAYER_DESTROY, NULL, wl_proxy_get_version(ls),
                           WL_MARSHAL_FLAG_DESTROY);
    ls = NULL;
    if (!dl_pump(&c, 4)) goto out;
    rc = 1;
out:
    if (surf != NULL) wl_surface_destroy(surf);
    if (buf != NULL) wl_buffer_destroy(buf);
    dl_close(&c);
    if (rc != 1) return 0;
    if (!dl_layer_error_case(h, 0, 4u, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER)) return 0;
    if (!dl_layer_error_case(h, 1, 0u, ZWLR_LAYER_SHELL_V1_ERROR_ROLE)) return 0;
    if (!dl_layer_error_case(h, 2, 0u, ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED)) return 0;
    return 1;
}

/* --- session-lock tests --------------------------------------------------- */

typedef struct DlLock {
    int locked, finished;
} DlLock;

static void dl_lock_locked(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlLock *)data)->locked = 1;
}
static void dl_lock_finished(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlLock *)data)->finished = 1;
}
static const struct {
    void (*locked)(void *, struct wl_proxy *);
    void (*finished)(void *, struct wl_proxy *);
} dl_lock_listener = { dl_lock_locked, dl_lock_finished };

typedef struct DlLockSurface {
    int configured;
    uint32_t serial, w, h;
} DlLockSurface;

static void dl_lock_surface_configure(void *data, struct wl_proxy *p,
                                      uint32_t serial, uint32_t w, uint32_t h) {
    DlLockSurface *ls = data;
    ls->serial = serial;
    ls->w = w;
    ls->h = h;
    ls->configured = 1;
    wl_proxy_marshal_flags(p, DL_LOCK_SURFACE_ACK, NULL,
                           wl_proxy_get_version(p), 0, serial);
}
static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
} dl_lock_surface_listener = { dl_lock_surface_configure };

static int dl_lock_error_case(WmwlHost *h, int duplicate,
                              const struct wl_interface *want_iface,
                              uint32_t want_code) {
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    int ok = 0;
    struct wl_surface *s1 = NULL, *s2 = NULL;
    if (c.lock_manager == NULL || c.compositor == NULL || c.output == NULL)
        goto out;
    if (!duplicate) {
        if (c.layer_shell == NULL) goto out;
        s1 = wl_compositor_create_surface(c.compositor);
        if (s1 == NULL) goto out;
        wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                               &zwlr_layer_surface_v1_interface,
                               wl_proxy_get_version(c.layer_shell), 0, NULL,
                               s1, c.output, 1u, "dl-role");
        if (!dl_pump(&c, 4)) goto out;
    }
    struct wl_proxy *lk = wl_proxy_marshal_flags(
        c.lock_manager, DL_LOCK_MANAGER_LOCK, &ext_session_lock_v1_interface,
        wl_proxy_get_version(c.lock_manager), 0, NULL);
    if (lk == NULL) goto out;
    DlLock lock;
    memset(&lock, 0, sizeof lock);
    wl_proxy_add_listener(lk, (void (**)(void))&dl_lock_listener, &lock);
    if (!dl_pump(&c, 6) || !lock.locked) goto out;
    if (duplicate) {
        s1 = wl_compositor_create_surface(c.compositor);
        s2 = wl_compositor_create_surface(c.compositor);
        if (s1 == NULL || s2 == NULL) goto out;
        struct wl_proxy *ls1 = wl_proxy_marshal_flags(
            lk, DL_LOCK_GET_SURFACE, &ext_session_lock_surface_v1_interface,
            wl_proxy_get_version(lk), 0, NULL, s1, c.output);
        if (ls1 == NULL) goto out;
        if (!dl_pump(&c, 6)) goto out;
        wl_proxy_marshal_flags(lk, DL_LOCK_GET_SURFACE,
                               &ext_session_lock_surface_v1_interface,
                               wl_proxy_get_version(lk), 0, NULL, s2, c.output);
    } else {
        wl_proxy_marshal_flags(lk, DL_LOCK_GET_SURFACE,
                               &ext_session_lock_surface_v1_interface,
                               wl_proxy_get_version(lk), 0, NULL, s1, c.output);
    }
    ok = dl_expect_error(&c, want_iface, want_code);
out:
    dl_close(&c);
    return ok;
}

int32_t wmwl_test_desktop_layers_lock(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DlClient a, b;
    memset(&b, 0, sizeof b);
    if (!dl_open(h, &a)) return 0;
    struct wl_surface *s1 = NULL, *s2 = NULL;
    struct wl_proxy *lka = NULL, *lk_b = NULL, *lsa = NULL, *lsb = NULL;
    if (a.lock_manager == NULL || a.compositor == NULL || a.output == NULL)
        goto out_a;
    if (wmwl_session_locked(handle) != 0) goto out_a;
    DlLock locka;
    memset(&locka, 0, sizeof locka);
    lka = wl_proxy_marshal_flags(
        a.lock_manager, DL_LOCK_MANAGER_LOCK, &ext_session_lock_v1_interface,
        wl_proxy_get_version(a.lock_manager), 0, NULL);
    if (lka == NULL) goto out_a;
    wl_proxy_add_listener(lka, (void (**)(void))&dl_lock_listener, &locka);
    if (!dl_pump(&a, 8) || !locka.locked || locka.finished ||
        wmwl_session_locked(handle) != 1 || h->lock_focus != NULL) goto out_a;
    /* A second client's lock is refused with finished and does not disturb A. */
    if (!dl_open(h, &b)) goto out_a;
    if (b.lock_manager == NULL || b.compositor == NULL || b.output == NULL)
        goto out_a;
    DlLock lockb;
    memset(&lockb, 0, sizeof lockb);
    lk_b = wl_proxy_marshal_flags(
        b.lock_manager, DL_LOCK_MANAGER_LOCK, &ext_session_lock_v1_interface,
        wl_proxy_get_version(b.lock_manager), 0, NULL);
    if (lk_b == NULL) goto out_a;
    wl_proxy_add_listener(lk_b, (void (**)(void))&dl_lock_listener, &lockb);
    if (!dl_pump(&b, 8) || !lockb.finished || lockb.locked ||
        wmwl_session_locked(handle) != 1) goto out_a;
    struct wl_surface *bsurf = wl_compositor_create_surface(b.compositor);
    if (bsurf == NULL) goto out_a;
    wl_proxy_marshal_flags(lk_b, DL_LOCK_GET_SURFACE,
                           &ext_session_lock_surface_v1_interface,
                           wl_proxy_get_version(lk_b), 0, NULL, bsurf, b.output);
    if (!dl_expect_error(&b, &ext_session_lock_v1_interface,
                         EXT_SESSION_LOCK_V1_ERROR_INVALID_UNLOCK)) goto out_a;
    dl_close(&b);
    memset(&b, 0, sizeof b);
    if (wmwl_session_locked(handle) != 1) goto out_a;
    /* Add the lock surface, check configure/focus/keyboard target. */
    s1 = wl_compositor_create_surface(a.compositor);
    if (s1 == NULL) goto out_a;
    DlLockSurface lsa_cfg;
    memset(&lsa_cfg, 0, sizeof lsa_cfg);
    lsa = wl_proxy_marshal_flags(lka, DL_LOCK_GET_SURFACE,
                                 &ext_session_lock_surface_v1_interface,
                                 wl_proxy_get_version(lka), 0, NULL, s1, a.output);
    if (lsa == NULL) goto out_a;
    wl_proxy_add_listener(lsa, (void (**)(void))&dl_lock_surface_listener, &lsa_cfg);
    if (!dl_pump(&a, 8) || !lsa_cfg.configured ||
        lsa_cfg.w != (uint32_t)h->width || lsa_cfg.h != (uint32_t)h->height)
        goto out_a;
    if (h->session_lock == NULL || wl_list_empty(&h->session_lock->surfaces))
        goto out_a;
    WmwlLockSurface *hls = wl_container_of(
        h->session_lock->surfaces.next, hls, link);
    if (!hls->configured) goto out_a;
    if (h->lock_focus == NULL || h->lock_focus->role != WM_ROLE_LOCK) goto out_a;
    WmwlSurface *lock_surface1 = hls->surface;
    if (lock_surface1 == NULL) goto out_a;
    if (wmwl_focus(handle, 12345u) != 0) goto out_a;
    /* Removing the lock-surface resource frees the slot and clears focus. */
    wl_proxy_marshal_flags(lsa, DL_LOCK_SURFACE_DESTROY, NULL,
                           wl_proxy_get_version(lsa), WL_MARSHAL_FLAG_DESTROY);
    lsa = NULL;
    if (!dl_pump(&a, 8) || h->lock_focus != NULL ||
        wmwl_session_locked(handle) != 1 ||
        lock_surface1->role != WM_ROLE_NONE) goto out_a;
    /* Reusing the same wl_surface reacquires the lock-surface role. */
    DlLockSurface lsa_cfg2;
    memset(&lsa_cfg2, 0, sizeof lsa_cfg2);
    lsa = wl_proxy_marshal_flags(lka, DL_LOCK_GET_SURFACE,
                                 &ext_session_lock_surface_v1_interface,
                                 wl_proxy_get_version(lka), 0, NULL, s1, a.output);
    if (lsa == NULL) goto out_a;
    wl_proxy_add_listener(lsa, (void (**)(void))&dl_lock_surface_listener, &lsa_cfg2);
    if (!dl_pump(&a, 8) || !lsa_cfg2.configured ||
        h->lock_focus == NULL || h->lock_focus->role != WM_ROLE_LOCK) goto out_a;
    /* Destroying the wl_surface first clears focus but keeps the slot until
     * the stale lock-surface resource is destroyed. */
    wl_surface_destroy(s1);
    s1 = NULL;
    if (!dl_pump(&a, 8) || h->lock_focus != NULL ||
        wmwl_session_locked(handle) != 1) goto out_a;
    wl_proxy_marshal_flags(lsa, DL_LOCK_SURFACE_DESTROY, NULL,
                           wl_proxy_get_version(lsa), WL_MARSHAL_FLAG_DESTROY);
    lsa = NULL;
    if (!dl_pump(&a, 8) || h->lock_focus != NULL ||
        wmwl_session_locked(handle) != 1) goto out_a;
    /* A fresh surface fills the freed slot again. */
    s2 = wl_compositor_create_surface(a.compositor);
    if (s2 == NULL) goto out_a;
    DlLockSurface lsa_cfg3;
    memset(&lsa_cfg3, 0, sizeof lsa_cfg3);
    struct wl_proxy *lsa3 = wl_proxy_marshal_flags(
        lka, DL_LOCK_GET_SURFACE, &ext_session_lock_surface_v1_interface,
        wl_proxy_get_version(lka), 0, NULL, s2, a.output);
    if (lsa3 == NULL) goto out_a;
    wl_proxy_add_listener(lsa3, (void (**)(void))&dl_lock_surface_listener, &lsa_cfg3);
    if (!dl_pump(&a, 8) || !lsa_cfg3.configured ||
        h->lock_focus == NULL || h->lock_focus->role != WM_ROLE_LOCK) goto out_a;
    /* Unlock tears down the lock surface and releases the session. */
    wl_proxy_marshal_flags(lka, DL_LOCK_UNLOCK, NULL, wl_proxy_get_version(lka),
                           WL_MARSHAL_FLAG_DESTROY);
    lka = NULL;
    if (!dl_pump(&a, 8) || wmwl_session_locked(handle) != 0 ||
        h->session_lock != NULL || h->lock_focus != NULL) goto out_a;
    rc = 1;
out_a:
    if (s1 != NULL) wl_surface_destroy(s1);
    if (s2 != NULL) wl_surface_destroy(s2);
    if (b.alive) dl_close(&b);
    dl_close(&a);
    if (rc != 1) return 0;
    /* Duplicate output raises DUPLICATE_OUTPUT and disconnect tears down. */
    if (!dl_lock_error_case(h, 1, &ext_session_lock_v1_interface,
                            EXT_SESSION_LOCK_V1_ERROR_DUPLICATE_OUTPUT))
        return 0;
    if (wmwl_session_locked(handle) != 0 || h->session_lock != NULL ||
        h->lock_focus != NULL) return 0;
    if (!dl_lock_error_case(h, 0, &ext_session_lock_v1_interface,
                            EXT_SESSION_LOCK_V1_ERROR_ROLE))
        return 0;
    if (wmwl_session_locked(handle) != 0 || h->session_lock != NULL ||
        h->lock_focus != NULL) return 0;
    return 1;
}

/* --- idle inhibit/notify tests ------------------------------------------- */

typedef struct DlIdle {
    int idled, resumed;
} DlIdle;

static void dl_idle_idled(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlIdle *)data)->idled++;
}
static void dl_idle_resumed(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlIdle *)data)->resumed++;
}
static const struct {
    void (*idled)(void *, struct wl_proxy *);
    void (*resumed)(void *, struct wl_proxy *);
} dl_idle_listener = { dl_idle_idled, dl_idle_resumed };

int32_t wmwl_test_desktop_layers_idle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    struct wl_surface *s1 = NULL, *s2 = NULL;
    struct wl_proxy *inhibitor = NULL, *notif = NULL;
    if (c.compositor == NULL || c.seat == NULL || c.idle_inhibit == NULL ||
        c.idle_notifier == NULL) goto out;
    s1 = wl_compositor_create_surface(c.compositor);
    if (s1 == NULL) goto out;
    inhibitor = wl_proxy_marshal_flags(
        c.idle_inhibit, DL_IDLE_INHIBIT_CREATE, &zwp_idle_inhibitor_v1_interface,
        wl_proxy_get_version(c.idle_inhibit), 0, NULL, s1);
    if (inhibitor == NULL) goto out;
    DlIdle idle;
    memset(&idle, 0, sizeof idle);
    notif = wl_proxy_marshal_flags(
        c.idle_notifier, DL_IDLE_NOTIFIER_GET, &ext_idle_notification_v1_interface,
        wl_proxy_get_version(c.idle_notifier), 0, NULL, 25u, c.seat);
    if (notif == NULL) goto out;
    wl_proxy_add_listener(notif, (void (**)(void))&dl_idle_listener, &idle);
    if (!dl_pump(&c, 4) || wmwl_idle_inhibited(handle) != 1) goto out;
    /* Inhibited: timeout must not send idled. */
    if (!dl_pump_wait(&c, 70)) goto out;
    if (idle.idled != 0) goto out;
    /* Destroying the inhibitor surface stops counting even though the
     * inhibitor resource is still alive; timeout then delivers idled. */
    wl_surface_destroy(s1);
    s1 = NULL;
    if (!dl_pump(&c, 6) || wmwl_idle_inhibited(handle) != 0) goto out;
    if (!dl_pump_wait(&c, 80) || idle.idled < 1) goto out;
    /* Input activity resumes the idled notification. */
    (void)wmwl_test_inject_key(handle, 30u, 1);
    (void)wmwl_test_inject_key(handle, 30u, 0);
    if (!dl_pump_wait(&c, 50) || idle.resumed < 1) goto out;
    /* A fresh surface inhibitor suppresses notifications; destroying the
     * notifier while suppressed is a clean disable. */
    s2 = wl_compositor_create_surface(c.compositor);
    if (s2 == NULL) goto out;
    struct wl_proxy *inhibitor2 = wl_proxy_marshal_flags(
        c.idle_inhibit, DL_IDLE_INHIBIT_CREATE, &zwp_idle_inhibitor_v1_interface,
        wl_proxy_get_version(c.idle_inhibit), 0, NULL, s2);
    if (inhibitor2 == NULL) goto out;
    if (!dl_pump(&c, 4) || wmwl_idle_inhibited(handle) != 1) goto out;
    int idled_before = idle.idled;
    if (!dl_pump_wait(&c, 70) || idle.idled != idled_before) goto out;
    wl_proxy_marshal_flags(notif, DL_IDLE_NOTIFICATION_DESTROY, NULL,
                           wl_proxy_get_version(notif), WL_MARSHAL_FLAG_DESTROY);
    notif = NULL;
    wl_proxy_marshal_flags(inhibitor2, DL_IDLE_INHIBIT_DESTROY, NULL,
                           wl_proxy_get_version(inhibitor2), WL_MARSHAL_FLAG_DESTROY);
    if (!dl_pump(&c, 6) || wmwl_idle_inhibited(handle) != 0) goto out;
    if (!dl_pump_wait(&c, 40)) goto out;
    rc = 1;
out:
    if (notif != NULL)
        wl_proxy_marshal_flags(notif, DL_IDLE_NOTIFICATION_DESTROY, NULL,
                               wl_proxy_get_version(notif), WL_MARSHAL_FLAG_DESTROY);
    if (inhibitor != NULL)
        wl_proxy_marshal_flags(inhibitor, DL_IDLE_INHIBIT_DESTROY, NULL,
                               wl_proxy_get_version(inhibitor), WL_MARSHAL_FLAG_DESTROY);
    if (s1 != NULL) wl_surface_destroy(s1);
    if (s2 != NULL) wl_surface_destroy(s2);
    dl_close(&c);
    return rc == 1 ? 1 : 0;
}

/* --- screencopy tests ----------------------------------------------------- */

typedef struct DlFrame {
    DlClient *client;
    uint32_t format, w, h, stride, flags;
    int have_buffer, have_flags, buffer_done, ready, failed;
} DlFrame;

static void dl_frame_buffer(void *data, struct wl_proxy *p, uint32_t format,
                            uint32_t w, uint32_t h, uint32_t stride) {
    (void)p;
    DlFrame *f = data;
    f->format = format;
    f->w = w;
    f->h = h;
    f->stride = stride;
    f->have_buffer = 1;
}
static void dl_frame_flags(void *data, struct wl_proxy *p, uint32_t flags) {
    (void)p;
    DlFrame *f = data;
    f->flags = flags;
    f->have_flags = 1;
}
static void dl_frame_ready(void *data, struct wl_proxy *p, uint32_t hi,
                           uint32_t lo, uint32_t nsec) {
    (void)p; (void)hi; (void)lo; (void)nsec;
    ((DlFrame *)data)->ready = 1;
}
static void dl_frame_failed(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlFrame *)data)->failed = 1;
}
static void dl_frame_damage(void *data, struct wl_proxy *p, uint32_t x,
                            uint32_t y, uint32_t w, uint32_t h) {
    (void)data; (void)p; (void)x; (void)y; (void)w; (void)h;
}
static void dl_frame_dmabuf(void *data, struct wl_proxy *p, uint32_t format,
                            uint32_t plane) {
    (void)data; (void)p; (void)format; (void)plane;
}
static void dl_frame_buffer_done(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlFrame *)data)->buffer_done = 1;
}
static const struct {
    void (*buffer)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*flags)(void *, struct wl_proxy *, uint32_t);
    void (*ready)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*failed)(void *, struct wl_proxy *);
    void (*damage)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*linux_dmabuf)(void *, struct wl_proxy *, uint32_t, uint32_t);
    void (*buffer_done)(void *, struct wl_proxy *);
} dl_frame_listener = {
    dl_frame_buffer, dl_frame_flags, dl_frame_ready, dl_frame_failed,
    dl_frame_damage, dl_frame_dmabuf, dl_frame_buffer_done,
};

static struct wl_proxy *dl_screencopy_frame(DlClient *c, int region,
                                            int32_t x, int32_t y, int32_t w,
                                            int32_t h, DlFrame *fr) {
    memset(fr, 0, sizeof *fr);
    fr->client = c;
    struct wl_proxy *frame;
    if (region) {
        frame = wl_proxy_marshal_flags(
            c->screencopy, DL_SCREENCOPY_CAPTURE_REGION,
            &zwlr_screencopy_frame_v1_interface,
            wl_proxy_get_version(c->screencopy), 0, NULL, 0, c->output,
            x, y, w, h);
    } else {
        frame = wl_proxy_marshal_flags(
            c->screencopy, DL_SCREENCOPY_CAPTURE_OUTPUT,
            &zwlr_screencopy_frame_v1_interface,
            wl_proxy_get_version(c->screencopy), 0, NULL, 0, c->output);
    }
    if (frame != NULL)
        wl_proxy_add_listener(frame, (void (**)(void))&dl_frame_listener, fr);
    return frame;
}

int32_t wmwl_test_desktop_layers_screencopy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    struct wl_buffer *buf_mismatch = NULL, *buf_stride = NULL;
    if (c.screencopy == NULL || c.output == NULL || c.shm == NULL ||
        c.compositor == NULL) goto out;
    const int32_t W = h->width, H = h->height;
    DlFrame fr;
    struct wl_proxy *frame = NULL;
    /* capture_output reports the full clamped output and ARGB8888 stride. */
    frame = dl_screencopy_frame(&c, 0, 0, 0, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    if (!fr.have_buffer || !fr.have_flags || !fr.buffer_done ||
        fr.format != 0u || fr.w != (uint32_t)W || fr.h != (uint32_t)H ||
        fr.stride != (uint32_t)(W * 4) || fr.flags != 0u) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* Negative origin and zero size clamp to the whole output. */
    frame = dl_screencopy_frame(&c, 1, -10, -5, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    if (!fr.have_buffer || fr.w != (uint32_t)W || fr.h != (uint32_t)H) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* Region scales/clips to the output edges (scale 1 in headless). */
    frame = dl_screencopy_frame(&c, 1, 10, 20, 100, 50, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    if (!fr.have_buffer || fr.w != 100u || fr.h != 50u || fr.stride != 400u)
        goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    frame = dl_screencopy_frame(&c, 1, W - 20, H - 20, 100, 100, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    if (!fr.have_buffer || fr.w != 20u || fr.h != 20u || fr.stride != 80u)
        goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* A mismatched buffer is rejected with failed, not a protocol error. */
    frame = dl_screencopy_frame(&c, 0, 0, 0, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    buf_mismatch = dl_shm_buffer(&c, 16, 16, 64, WL_SHM_FORMAT_ARGB8888, 0, 0);
    if (buf_mismatch == NULL) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_COPY, NULL,
                           wl_proxy_get_version(frame), 0, buf_mismatch);
    if (!dl_pump(&c, 6) || !fr.failed || fr.ready) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* Wrong stride is also rejected with failed. */
    frame = dl_screencopy_frame(&c, 0, 0, 0, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    buf_stride = dl_shm_buffer(&c, W, H, W * 4 + 4, WL_SHM_FORMAT_ARGB8888, 0, 0);
    if (buf_stride == NULL) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_COPY, NULL,
                           wl_proxy_get_version(frame), 0, buf_stride);
    if (!dl_pump(&c, 6) || !fr.failed || fr.ready) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* A second copy on the same frame raises already_used. */
    frame = dl_screencopy_frame(&c, 0, 0, 0, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_COPY, NULL,
                           wl_proxy_get_version(frame), 0, buf_mismatch);
    if (!dl_pump(&c, 6) || !fr.failed) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_COPY, NULL,
                           wl_proxy_get_version(frame), 0, buf_mismatch);
    if (!dl_expect_error(&c, &zwlr_screencopy_frame_v1_interface,
                         ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED)) goto out;
    frame = NULL;
    rc = 1;
out:
    if (buf_mismatch != NULL) wl_buffer_destroy(buf_mismatch);
    if (buf_stride != NULL) wl_buffer_destroy(buf_stride);
    dl_close(&c);
    if (rc != 1) return 0;
    for (int i = 0; i < 8; i++) {
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
    }
    if (!wl_list_empty(&h->copy_frames)) return 0;
    /* Empty/out-of-range region raises an invalid_object protocol error. */
    DlClient d;
    if (!dl_open(h, &d)) return 0;
    int ok = 0;
    if (d.screencopy != NULL && d.output != NULL) {
        wl_proxy_marshal_flags(
            d.screencopy, DL_SCREENCOPY_CAPTURE_REGION,
            &zwlr_screencopy_frame_v1_interface,
            wl_proxy_get_version(d.screencopy), 0, NULL, 0, d.output,
            W + 50, H + 50, 10, 10);
        ok = dl_expect_error(&d, &zwlr_screencopy_manager_v1_interface,
                             WL_DISPLAY_ERROR_INVALID_OBJECT);
    }
    dl_close(&d);
    return ok ? 1 : 0;
}

/* --- native protocol regression test hooks --- */

#define WPT_MAX_WS 64

typedef struct Wpt Wpt;

typedef struct WptWs {
    Wpt *owner;
    struct ext_workspace_handle_v1 *proxy;
    char id[64];
    char name[64];
    uint32_t state;
    uint32_t caps;
    uint32_t coord;
    int have_coord;
    int entered;
    int leaves;
    int removed;
    int state_events;
} WptWs;

struct Wpt {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    uint32_t manager_name;
    struct ext_workspace_manager_v1 *manager;
    struct ext_workspace_group_handle_v1 *group;
    uint32_t group_caps;
    int groups;
    int workspaces;
    int done;
    int finished;
    int ws_count;
    WptWs ws[WPT_MAX_WS];
};

static WptWs *wpt_find_proxy(Wpt *w, struct ext_workspace_handle_v1 *proxy) {
    for (int i = 0; i < w->ws_count; i++) {
        if (w->ws[i].proxy == proxy) return &w->ws[i];
    }
    return NULL;
}

static WptWs *wpt_find_id(Wpt *w, const char *id) {
    for (int i = 0; i < w->ws_count; i++) {
        if (!w->ws[i].removed && strcmp(w->ws[i].id, id) == 0) return &w->ws[i];
    }
    return NULL;
}

static void wpt_ws_id(void *data, struct ext_workspace_handle_v1 *w, const char *id) {
    (void)w;
    WptWs *ws = data;
    if (id != NULL) snprintf(ws->id, sizeof ws->id, "%s", id);
}
static void wpt_ws_name(void *data, struct ext_workspace_handle_v1 *w, const char *name) {
    (void)w;
    WptWs *ws = data;
    if (name != NULL) snprintf(ws->name, sizeof ws->name, "%s", name);
}
static void wpt_ws_coordinates(void *data, struct ext_workspace_handle_v1 *w,
                               struct wl_array *coords) {
    (void)w;
    WptWs *ws = data;
    if (coords != NULL && coords->size >= sizeof(uint32_t)) {
        uint32_t *v = coords->data;
        ws->coord = v[0];
        ws->have_coord = 1;
    }
}
static void wpt_ws_state(void *data, struct ext_workspace_handle_v1 *w, uint32_t state) {
    (void)w;
    WptWs *ws = data;
    ws->state = state;
    ws->state_events++;
}
static void wpt_ws_caps(void *data, struct ext_workspace_handle_v1 *w, uint32_t caps) {
    (void)w;
    ((WptWs *)data)->caps = caps;
}
static void wpt_ws_removed(void *data, struct ext_workspace_handle_v1 *w) {
    (void)w;
    ((WptWs *)data)->removed = 1;
}

static const struct ext_workspace_handle_v1_listener wpt_ws_listener = {
    .id = wpt_ws_id,
    .name = wpt_ws_name,
    .coordinates = wpt_ws_coordinates,
    .state = wpt_ws_state,
    .capabilities = wpt_ws_caps,
    .removed = wpt_ws_removed,
};

static void wpt_group_caps(void *data, struct ext_workspace_group_handle_v1 *g, uint32_t caps) {
    (void)g;
    ((Wpt *)data)->group_caps = caps;
}
static void wpt_group_output_enter(void *data, struct ext_workspace_group_handle_v1 *g,
                                   struct wl_output *out) {
    (void)data; (void)g; (void)out;
}
static void wpt_group_output_leave(void *data, struct ext_workspace_group_handle_v1 *g,
                                   struct wl_output *out) {
    (void)data; (void)g; (void)out;
}
static void wpt_group_workspace_enter(void *data, struct ext_workspace_group_handle_v1 *g,
                                      struct ext_workspace_handle_v1 *w) {
    (void)g;
    Wpt *t = data;
    WptWs *ws = wpt_find_proxy(t, w);
    if (ws != NULL) ws->entered = 1;
}
static void wpt_group_workspace_leave(void *data, struct ext_workspace_group_handle_v1 *g,
                                      struct ext_workspace_handle_v1 *w) {
    (void)g;
    Wpt *t = data;
    WptWs *ws = wpt_find_proxy(t, w);
    if (ws != NULL) ws->leaves++;
}
static void wpt_group_removed(void *data, struct ext_workspace_group_handle_v1 *g) {
    (void)data; (void)g;
}

static const struct ext_workspace_group_handle_v1_listener wpt_group_listener = {
    .capabilities = wpt_group_caps,
    .output_enter = wpt_group_output_enter,
    .output_leave = wpt_group_output_leave,
    .workspace_enter = wpt_group_workspace_enter,
    .workspace_leave = wpt_group_workspace_leave,
    .removed = wpt_group_removed,
};

static void wpt_manager_group(void *data, struct ext_workspace_manager_v1 *m,
                              struct ext_workspace_group_handle_v1 *g) {
    (void)m;
    Wpt *t = data;
    t->groups++;
    t->group = g;
    ext_workspace_group_handle_v1_add_listener(g, &wpt_group_listener, t);
}
static void wpt_manager_workspace(void *data, struct ext_workspace_manager_v1 *m,
                                  struct ext_workspace_handle_v1 *w) {
    (void)m;
    Wpt *t = data;
    t->workspaces++;
    if (t->ws_count >= WPT_MAX_WS) return;
    WptWs *ws = &t->ws[t->ws_count++];
    memset(ws, 0, sizeof *ws);
    ws->owner = t;
    ws->proxy = w;
    ext_workspace_handle_v1_add_listener(w, &wpt_ws_listener, ws);
}
static void wpt_manager_done(void *data, struct ext_workspace_manager_v1 *m) {
    (void)m;
    ((Wpt *)data)->done++;
}
static void wpt_manager_finished(void *data, struct ext_workspace_manager_v1 *m) {
    (void)m;
    ((Wpt *)data)->finished++;
}

static const struct ext_workspace_manager_v1_listener wpt_manager_listener = {
    .workspace_group = wpt_manager_group,
    .workspace = wpt_manager_workspace,
    .done = wpt_manager_done,
    .finished = wpt_manager_finished,
};

static int wpt_pump(Wpt *w, int rounds) {
    WmwlHost *h = w->host;
    for (int i = 0; i < rounds; i++) {
        if (wl_display_flush(w->display) < 0) return 0;
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(w->display) < 0) return 0;
        if (wl_display_prepare_read(w->display) == 0) {
            struct pollfd p = { wl_display_get_fd(w->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                if (wl_display_read_events(w->display) < 0) return 0;
                if (wl_display_dispatch_pending(w->display) < 0) return 0;
            } else {
                wl_display_cancel_read(w->display);
            }
        }
    }
    return 1;
}

static void wpt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                const char *iface, uint32_t version) {
    (void)reg; (void)version;
    Wpt *w = data;
    if (iface != NULL && strcmp(iface, "ext_workspace_manager_v1") == 0) {
        w->manager_name = name;
    }
}

static void wpt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener wpt_registry_listener = {
    .global = wpt_registry_global,
    .global_remove = wpt_registry_remove,
};

static Wpt *wpt_open(WmwlHost *h) {
    if (h == NULL || h->socket[0] == 0) return NULL;
    Wpt *w = calloc(1, sizeof *w);
    if (w == NULL) return NULL;
    w->host = h;
    w->display = wl_display_connect(h->socket);
    if (w->display == NULL) { free(w); return NULL; }
    w->registry = wl_display_get_registry(w->display);
    if (w->registry == NULL) {
        wl_display_disconnect(w->display);
        free(w);
        return NULL;
    }
    wl_registry_add_listener(w->registry, &wpt_registry_listener, w);
    if (!wpt_pump(w, 8)) {
        wl_display_disconnect(w->display);
        free(w);
        return NULL;
    }
    return w;
}

static int wpt_bind_manager(Wpt *w) {
    if (w->manager_name == 0u) return 0;
    w->manager = wl_registry_bind(w->registry, w->manager_name,
                                  &ext_workspace_manager_v1_interface, 1);
    if (w->manager == NULL) return 0;
    ext_workspace_manager_v1_add_listener(w->manager, &wpt_manager_listener, w);
    return wpt_pump(w, 16);
}

static void wpt_close(Wpt *w) {
    if (w == NULL) return;
    if (w->display != NULL) {
        wl_display_flush(w->display);
        wl_display_disconnect(w->display);
    }
    free(w);
}

static int wpt_drain_activates(WmwlHost *h, uint32_t *out, int cap) {
    int n = 0;
    WmwlEvent ev;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_CLIENT_MESSAGE
            && ev.data[0] == (int64_t)WM_CLIENT_MSG_WORKSPACE_ACTIVATE) {
            if (out != NULL && n < cap) out[n] = (uint32_t)ev.data[1];
            n++;
        }
    }
    return n;
}

static int wpt_commit_pump(Wpt *w, int rounds) {
    ext_workspace_manager_v1_commit(w->manager);
    return wpt_pump(w, rounds);
}

int32_t wmwl_test_workspace_protocol_batch(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || wmwl_workspaces_count(handle) == 0u || h->socket[0] == 0) return 0;
    Wpt *w = wpt_open(h);
    if (w == NULL) return 0;
    int32_t rc = 0;
    if (!wpt_bind_manager(w)) goto out;
    if (w->ws_count != 20 || w->workspaces != 20 || w->done < 1 || w->group == NULL) goto out;
    if ((w->group_caps & EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE) == 0u) goto out;
    WptWs *tag1 = wpt_find_id(w, "tag-1");
    WptWs *tag2 = wpt_find_id(w, "tag-2");
    WptWs *tag3 = wpt_find_id(w, "tag-3");
    if (tag1 == NULL || tag2 == NULL || tag3 == NULL) goto out;
    (void)wpt_drain_activates(h, NULL, 0);

    /* Batch ordering: two queued activates commit in request order. */
    ext_workspace_handle_v1_activate(tag2->proxy);
    ext_workspace_handle_v1_activate(tag3->proxy);
    if (!wpt_commit_pump(w, 16)) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 2)) goto out;
    uint32_t events[64];
    int nevents = wpt_drain_activates(h, events, 64);
    if (nevents != 2 || events[0] != 1u || events[1] != 2u) goto out;
    if ((tag3->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;
    if ((tag2->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0u) goto out;

    /* Deactivating the only active workspace is ignored. */
    ext_workspace_handle_v1_deactivate(tag3->proxy);
    if (!wpt_commit_pump(w, 12)) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 2)) goto out;
    if ((tag3->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;
    if (wpt_drain_activates(h, NULL, 0) != 0) goto out;

    /* Queue capacity: 32 activates fill the batch, the 33rd is dropped. */
    for (int i = 0; i < WORKSPACE_ACTION_MAX; i++) {
        ext_workspace_handle_v1_activate(tag2->proxy);
    }
    ext_workspace_handle_v1_activate(tag3->proxy);
    if (!wpt_commit_pump(w, 16)) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 1)) goto out;
    nevents = wpt_drain_activates(h, events, 64);
    if (nevents != WORKSPACE_ACTION_MAX) goto out;
    for (int i = 0; i < nevents; i++) {
        if (events[i] != 1u) goto out;
    }

    /* Create a dynamic workspace and remove another workspace in one commit. */
    int done_before = w->done;
    ext_workspace_group_handle_v1_create_workspace(w->group, "batch");
    ext_workspace_handle_v1_remove(tag1->proxy);
    if (!wpt_commit_pump(w, 16)) goto out;
    if (w->done <= done_before) goto out;
    if (wmwl_workspaces_count(handle) != 20u) goto out;
    if (!tag1->removed || tag1->leaves < 1) goto out;
    WptWs *batch = wpt_find_id(w, "ws-21");
    if (batch == NULL) goto out;
    if (strcmp(batch->name, "batch") != 0) goto out;
    if (!batch->have_coord || batch->coord != 19u) goto out;
    if (!batch->entered) goto out;
    if ((batch->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0u) goto out;
    tag2 = wpt_find_id(w, "tag-2");
    if (tag2 == NULL || (tag2->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;

    /* Empty create name uses the pre-create workspace count + 1. */
    ext_workspace_group_handle_v1_create_workspace(w->group, "");
    if (!wpt_commit_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 21u) goto out;
    WptWs *unnamed = wpt_find_id(w, "ws-22");
    if (unnamed == NULL || strcmp(unnamed->name, "21") != 0) goto out;
    if (!unnamed->have_coord || unnamed->coord != 20u) goto out;
    if (!unnamed->entered) goto out;

    /* Host rename reaches the client and emits done. */
    done_before = w->done;
    if (wmwl_workspace_set_name(handle, 0u, (const uint8_t *)"dev", 3u) != 1) goto out;
    if (!wpt_pump(w, 12)) goto out;
    tag2 = wpt_find_id(w, "tag-2");
    if (tag2 == NULL || strcmp(tag2->name, "dev") != 0) goto out;
    if (w->done <= done_before) goto out;

    /* Removing the last remaining workspace is rejected. */
    if (wmwl_workspaces_sync(handle, 1u, 1u, 0u) != 1) goto out;
    if (!wpt_pump(w, 20)) goto out;
    if (wmwl_workspaces_count(handle) != 1u || wmwl_workspaces_state(handle) != 1u) goto out;
    WptWs *only = wpt_find_id(w, "tag-1");
    if (only == NULL) goto out;
    int leaves_before = only->leaves;
    ext_workspace_handle_v1_remove(only->proxy);
    if (!wpt_commit_pump(w, 12)) goto out;
    if (only->removed || only->leaves != leaves_before) goto out;
    if (wmwl_workspaces_count(handle) != 1u) goto out;
    rc = 1;
out:
    wpt_close(w);
    return rc;
}

int32_t wmwl_test_workspace_protocol_remove_sync(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || wmwl_workspaces_count(handle) == 0u || h->socket[0] == 0) return 0;
    Wpt *w = wpt_open(h);
    if (w == NULL) return 0;
    int32_t rc = 0;
    if (!wpt_bind_manager(w)) goto out;
    WptWs *tag1 = wpt_find_id(w, "tag-1");
    WptWs *tag2 = wpt_find_id(w, "tag-2");
    WptWs *tag3 = wpt_find_id(w, "tag-3");
    if (tag1 == NULL || tag2 == NULL || tag3 == NULL) goto out;
    (void)wpt_drain_activates(h, NULL, 0);

    /* Removing the active workspace selects the first remaining workspace. */
    ext_workspace_handle_v1_remove(tag1->proxy);
    if (!wpt_commit_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 19u) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 1)) goto out;
    if (!tag1->removed || tag1->leaves < 1) goto out;
    uint32_t events[4];
    if (wpt_drain_activates(h, events, 4) != 1 || events[0] != 1u) goto out;
    tag2 = wpt_find_id(w, "tag-2");
    if (tag2 == NULL || (tag2->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;

    /* A queued action whose target is removed by sync before commit is stale. */
    tag3 = wpt_find_id(w, "tag-3");
    if (tag3 == NULL) goto out;
    ext_workspace_handle_v1_activate(tag3->proxy);
    if (!wpt_pump(w, 6)) goto out;
    if (wmwl_workspaces_sync(handle, 2u, 1u << 1, 0u) != 1) goto out;
    if (!wpt_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 2u || wmwl_workspaces_state(handle) != (1u << 1)) goto out;
    if (!wpt_commit_pump(w, 12)) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 1)) goto out;
    if (wpt_drain_activates(h, NULL, 0) != 0) goto out;

    /* Sync grow clamps urgent masks, falls back active to tag 1, and names
     * the new base workspace with its 1-based tag number. */
    if (wmwl_workspaces_sync(handle, 3u, 0u, 0xFFFFFFFFu) != 1) goto out;
    if (!wpt_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 3u || wmwl_workspaces_state(handle) != 1u) goto out;
    WptWs *new1 = wpt_find_id(w, "tag-1");
    WptWs *new2 = wpt_find_id(w, "tag-2");
    WptWs *new3 = wpt_find_id(w, "tag-3");
    if (new1 == NULL || new2 == NULL || new3 == NULL) goto out;
    if (new1->state != (EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE | EXT_WORKSPACE_HANDLE_V1_STATE_URGENT)) goto out;
    if (new2->state != EXT_WORKSPACE_HANDLE_V1_STATE_URGENT) goto out;
    if (new3->state != EXT_WORKSPACE_HANDLE_V1_STATE_URGENT) goto out;
    if (strcmp(new3->name, "3") != 0) goto out;

    /* Renames survive sync; removing active tag 1 leaves tag 2 active. */
    if (wmwl_workspace_set_name(handle, 1u, (const uint8_t *)"work", 4u) != 1) goto out;
    if (!wpt_pump(w, 12)) goto out;
    new2 = wpt_find_id(w, "tag-2");
    if (new2 == NULL || strcmp(new2->name, "work") != 0) goto out;
    if (wmwl_workspaces_sync(handle, 3u, 0u, 0xFFFFFFFFu) != 1) goto out;
    if (!wpt_pump(w, 12)) goto out;
    new2 = wpt_find_id(w, "tag-2");
    if (new2 == NULL || strcmp(new2->name, "work") != 0) goto out;
    new1 = wpt_find_id(w, "tag-1");
    if (new1 == NULL) goto out;
    ext_workspace_handle_v1_remove(new1->proxy);
    if (!wpt_commit_pump(w, 12)) goto out;
    if (wmwl_workspaces_count(handle) != 2u || wmwl_workspaces_state(handle) != (1u << 1)) goto out;

    /* Shrink past a lone out-of-range workspace: replace it with base tag 1
     * instead of keeping both (regression for the last-item sync skip). */
    if (wmwl_workspaces_sync(handle, 1u, 1u, 0u) != 1) goto out;
    if (!wpt_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 1u || wmwl_workspaces_state(handle) != 1u) goto out;
    WptWs *final1 = wpt_find_id(w, "tag-1");
    if (final1 == NULL) goto out;
    if ((final1->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;
    int leaves_before = final1->leaves;
    ext_workspace_handle_v1_remove(final1->proxy);
    if (!wpt_commit_pump(w, 12)) goto out;
    if (final1->removed || final1->leaves != leaves_before) goto out;
    if (wmwl_workspaces_count(handle) != 1u) goto out;
    rc = 1;
out:
    wpt_close(w);
    return rc;
}

int32_t wmwl_test_workspace_state_bits(uint32_t active_mask,
                                       uint32_t urgent_mask, uint32_t index) {
    uint32_t st = 0;
    if (index < 32u) {
        if (active_mask & (1u << index)) st |= EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE;
        if (urgent_mask & (1u << index)) st |= EXT_WORKSPACE_HANDLE_V1_STATE_URGENT;
    }
    return (int32_t)st;
}

int32_t wmwl_test_icon_is_empty(int32_t has_name, uint32_t buffer_count) {
    return (has_name == 0 && buffer_count == 0u) ? 1 : 0;
}

/* --- native protocol regression hook ------------------------------------- */

#define ICON_TEST_MAX_GLOBALS 32
#define ICON_TEST_NAME 64

typedef struct IconTestBuf {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int32_t w, h, stride;
} IconTestBuf;

typedef struct IconTestClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct xdg_wm_base *xdg;
    struct xdg_toplevel_icon_manager_v1 *mgr;
    struct wl_surface *surf;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    uint32_t win;
    int configured;
    uint32_t serial;
    int globals;
    char iface[ICON_TEST_MAX_GLOBALS][ICON_TEST_NAME];
    uint32_t names[ICON_TEST_MAX_GLOBALS];
    uint32_t versions[ICON_TEST_MAX_GLOBALS];
    int sizes;
    int done;
} IconTestClient;

static void icon_test_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                      const char *iface, uint32_t version) {
    (void)reg;
    IconTestClient *c = data;
    if (iface == NULL || c->globals >= ICON_TEST_MAX_GLOBALS) return;
    snprintf(c->iface[c->globals], ICON_TEST_NAME, "%s", iface);
    c->names[c->globals] = name;
    c->versions[c->globals] = version;
    c->globals++;
}

static void icon_test_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener icon_test_registry_listener = {
    .global = icon_test_registry_global,
    .global_remove = icon_test_registry_remove,
};

static void icon_test_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    IconTestClient *c = data;
    c->configured = 1;
    c->serial = serial;
    xdg_surface_ack_configure(xs, serial);
}

static const struct xdg_surface_listener icon_test_xs_listener = {
    .configure = icon_test_xs_configure,
};

static void icon_test_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                                   struct wl_array *states) {
    (void)data;
    (void)tl;
    (void)w;
    (void)h;
    (void)states;
}

static void icon_test_tl_close(void *data, struct xdg_toplevel *tl) {
    (void)data;
    (void)tl;
}

static const struct xdg_toplevel_listener icon_test_tl_listener = {
    .configure = icon_test_tl_configure,
    .close = icon_test_tl_close,
};

static void icon_test_manager_size(void *data, struct xdg_toplevel_icon_manager_v1 *m,
                                   int32_t size) {
    (void)m;
    (void)size;
    ((IconTestClient *)data)->sizes++;
}

static void icon_test_manager_done(void *data, struct xdg_toplevel_icon_manager_v1 *m) {
    (void)m;
    ((IconTestClient *)data)->done = 1;
}

static const struct xdg_toplevel_icon_manager_v1_listener icon_test_manager_listener = {
    .icon_size = icon_test_manager_size,
    .done = icon_test_manager_done,
};

static void icon_test_pump(IconTestClient *c, int rounds) {
    if (c == NULL || c->display == NULL) return;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(c->host);
        if (wl_display_dispatch_pending(c->display) < 0) return;
        if (wl_display_get_error(c->display) != 0) return;
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) return;
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
}

static void *icon_test_bind(IconTestClient *c, const char *name,
                            const struct wl_interface *iface, uint32_t maxv) {
    for (int i = 0; i < c->globals; i++) {
        if (strcmp(c->iface[i], name) != 0) continue;
        uint32_t version = c->versions[i];
        if (maxv != 0u && version > maxv) version = maxv;
        if (version == 0u) version = 1u;
        return wl_registry_bind(c->registry, c->names[i], iface, version);
    }
    return NULL;
}

static IconTestClient *icon_test_open(WmwlHost *h) {
    if (h == NULL || h->socket[0] == 0) return NULL;
    IconTestClient *c = calloc(1, sizeof *c);
    if (c == NULL) return NULL;
    c->host = h;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { free(c); return NULL; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        free(c);
        return NULL;
    }
    wl_registry_add_listener(c->registry, &icon_test_registry_listener, c);
    icon_test_pump(c, 8);
    c->comp = icon_test_bind(c, "wl_compositor", &wl_compositor_interface, 4u);
    c->shm = icon_test_bind(c, "wl_shm", &wl_shm_interface, 1u);
    c->xdg = icon_test_bind(c, "xdg_wm_base", &xdg_wm_base_interface, 2u);
    c->mgr = icon_test_bind(c, "xdg_toplevel_icon_manager_v1",
                            &xdg_toplevel_icon_manager_v1_interface, 1u);
    if (c->comp == NULL || c->shm == NULL || c->xdg == NULL || c->mgr == NULL) {
        wl_display_disconnect(c->display);
        free(c);
        return NULL;
    }
    xdg_toplevel_icon_manager_v1_add_listener(c->mgr, &icon_test_manager_listener, c);
    icon_test_pump(c, 6);
    if (!c->done) {
        wl_display_disconnect(c->display);
        free(c);
        return NULL;
    }
    return c;
}

static void icon_test_close(IconTestClient *c) {
    if (c == NULL) return;
    WmwlHost *h = c->host;
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
    }
    free(c);
    for (int i = 0; i < 6; i++) {
        host_pump_events(h);
        usleep(1000);
    }
}

static int icon_test_toplevel_new(IconTestClient *c) {
    c->surf = wl_compositor_create_surface(c->comp);
    if (c->surf == NULL) return 0;
    c->xs = xdg_wm_base_get_xdg_surface(c->xdg, c->surf);
    if (c->xs == NULL) return 0;
    xdg_surface_add_listener(c->xs, &icon_test_xs_listener, c);
    c->tl = xdg_surface_get_toplevel(c->xs);
    if (c->tl == NULL) return 0;
    xdg_toplevel_add_listener(c->tl, &icon_test_tl_listener, c);
    xdg_toplevel_set_title(c->tl, "icon-regression");
    xdg_toplevel_set_app_id(c->tl, "test.icon.regression");
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { c->win = ev.win; break; }
    }
    return c->win != 0u;
}

static int icon_test_buf_new(IconTestClient *c, IconTestBuf *b, int32_t dim,
                             uint32_t argb) {
    memset(b, 0, sizeof *b);
    b->w = dim;
    b->h = dim;
    b->stride = dim * 4;
    b->size = (size_t)b->stride * (size_t)dim;
    int fd = memfd_create("instantwm-icon-regression", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)b->size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    uint8_t px[4] = {
        (uint8_t)(argb & 0xffu),
        (uint8_t)((argb >> 8u) & 0xffu),
        (uint8_t)((argb >> 16u) & 0xffu),
        (uint8_t)((argb >> 24u) & 0xffu),
    };
    for (size_t i = 0; i < (size_t)dim * (size_t)dim; i++) memcpy(data + i * 4u, px, 4u);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)b->size);
    if (pool == NULL) { munmap(data, b->size); close(fd); return 0; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, dim, dim, b->stride,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (b->buffer == NULL) { munmap(data, b->size); return 0; }
    b->data = data;
    return 1;
}

static void icon_test_buf_destroy(IconTestBuf *b) {
    if (b->buffer != NULL) {
        wl_buffer_destroy(b->buffer);
        b->buffer = NULL;
    }
    if (b->data != NULL) {
        munmap(b->data, b->size);
        b->data = NULL;
    }
}

static int icon_test_expect_error(IconTestClient *c, const struct wl_interface *iface,
                                  uint32_t code, const char *label) {
    for (int i = 0; i < 24; i++) {
        if (wl_display_get_error(c->display) == EPROTO) break;
        icon_test_pump(c, 1);
    }
    if (wl_display_get_error(c->display) != EPROTO) {
        fprintf(stderr, "instantwm[icon]: %s: expected protocol error %s(%u), none seen (err=%d)\n",
                label, iface != NULL ? iface->name : "?", (unsigned)code,
                wl_display_get_error(c->display));
        return 0;
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t got_code = wl_display_get_protocol_error(c->display, &got_iface, &got_id);
    if (got_iface != iface || got_code != code) {
        fprintf(stderr, "instantwm[icon]: %s: expected %s(%u), got %s(%u)\n",
                label, iface != NULL ? iface->name : "?", (unsigned)code,
                got_iface != NULL ? got_iface->name : "?", (unsigned)got_code);
        return 0;
    }
    return 1;
}

static int icon_test_name_is(uint64_t handle, uint32_t win, const char *want) {
    uint8_t buf[ICON_NAME_MAX];
    memset(buf, 0, sizeof buf);
    int32_t n = wmwl_toplevel_icon_name(handle, win, buf, sizeof buf);
    if (want == NULL) return n < 0;
    return n >= 0 && strcmp((const char *)buf, want) == 0;
}

static int icon_test_lifecycle_main(WmwlHost *h, uint64_t handle) {
    IconTestClient *c = icon_test_open(h);
    if (c == NULL) return 0;
    int ok = 0;
    IconTestBuf old_buf;
    IconTestBuf new_buf;
    IconTestBuf big_buf;
    IconTestBuf pending_buf;
    memset(&old_buf, 0, sizeof old_buf);
    memset(&new_buf, 0, sizeof new_buf);
    memset(&big_buf, 0, sizeof big_buf);
    memset(&pending_buf, 0, sizeof pending_buf);
    if (!icon_test_toplevel_new(c)) goto out;
    if (!icon_test_buf_new(c, &old_buf, 8, 0xFF302010u)) goto out;
    if (!icon_test_buf_new(c, &new_buf, 8, 0xFF506070u)) goto out;
    if (!icon_test_buf_new(c, &big_buf, 16, 0xFF010203u)) goto out;

    /* Duplicate size/scale replaces the slot and detaches the old buffer
     * listener; destroying that old buffer must not raise no_buffer. */
    struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon == NULL) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, old_buf.buffer, 1);
    xdg_toplevel_icon_v1_add_buffer(icon, new_buf.buffer, 1);
    icon_test_pump(c, 4);
    icon_test_buf_destroy(&old_buf);
    icon_test_pump(c, 4);
    if (wl_display_get_error(c->display) != 0) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, big_buf.buffer, 1);
    xdg_toplevel_icon_v1_set_name(icon, "replace.icon");
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon);
    if (!icon_test_name_is(handle, c->win, NULL)) goto out;
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    if (!icon_test_name_is(handle, c->win, "replace.icon")) goto out;
    int32_t sz[3] = { 0, 0, 0 };
    if (wmwl_toplevel_icon_size(handle, c->win, sz, 3) != 1) goto out;
    if (sz[0] != 8 || sz[1] != 8 || sz[2] != 1) goto out;
    uint8_t px[8 * 8 * 4];
    int32_t got = wmwl_toplevel_icon_pixels(handle, c->win, px, sizeof px);
    if (got != (int32_t)sizeof px) goto out;
    if (px[0] != 0x50u || px[1] != 0x60u || px[2] != 0x70u || px[3] != 0xFFu) goto out;

    /* Destroying the icon object keeps the applied icon; its buffers can be
     * destroyed afterwards without no_buffer. */
    xdg_toplevel_icon_v1_destroy(icon);
    icon_test_buf_destroy(&new_buf);
    icon_test_buf_destroy(&big_buf);
    icon_test_pump(c, 4);
    if (wl_display_get_error(c->display) != 0) goto out;
    if (!icon_test_name_is(handle, c->win, "replace.icon")) goto out;

    /* Pending clear applies only on a changed commit generation. */
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, NULL);
    if (!icon_test_name_is(handle, c->win, "replace.icon")) goto out;
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    if (!icon_test_name_is(handle, c->win, NULL)) goto out;
    if (wmwl_toplevel_icon_size(handle, c->win, sz, 3) != 0) goto out;
    if (wmwl_toplevel_icon_pixels(handle, c->win, px, sizeof px) >= 0) goto out;

    /* Multiple set_icon requests before the commit is observed: the second
     * set rebaselines at the new commit generation, so the first pending set
     * is discarded and the second waits for another commit. */
    struct xdg_toplevel_icon_v1 *icon_a = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    struct xdg_toplevel_icon_v1 *icon_b = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon_a == NULL || icon_b == NULL) goto out;
    xdg_toplevel_icon_v1_set_name(icon_a, "first");
    xdg_toplevel_icon_v1_set_name(icon_b, "second");
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon_a);
    wl_surface_commit(c->surf);
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon_b);
    icon_test_pump(c, 8);
    if (!icon_test_name_is(handle, c->win, NULL)) goto out;
    xdg_toplevel_icon_v1_destroy(icon_a);
    xdg_toplevel_icon_v1_destroy(icon_b);
    icon_test_pump(c, 2);
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    if (!icon_test_name_is(handle, c->win, "second")) goto out;

    /* A pending pixel snapshot survives destruction of both its icon object
     * and its wl_buffer before the applying commit. */
    if (!icon_test_buf_new(c, &pending_buf, 8, 0xFF112233u)) goto out;
    struct xdg_toplevel_icon_v1 *icon_p =
        xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon_p == NULL) goto out;
    xdg_toplevel_icon_v1_set_name(icon_p, "survive.pending");
    xdg_toplevel_icon_v1_add_buffer(icon_p, pending_buf.buffer, 1);
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon_p);
    xdg_toplevel_icon_v1_destroy(icon_p);
    icon_test_buf_destroy(&pending_buf);
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    if (wl_display_get_error(c->display) != 0) goto out;
    if (!icon_test_name_is(handle, c->win, "survive.pending")) goto out;
    if (wmwl_toplevel_icon_size(handle, c->win, sz, 3) != 1) goto out;
    if (sz[0] != 8 || sz[1] != 8 || sz[2] != 1) goto out;
    got = wmwl_toplevel_icon_pixels(handle, c->win, px, sizeof px);
    if (got != (int32_t)sizeof px) goto out;
    if (px[0] != 0x11u || px[1] != 0x22u || px[2] != 0x33u || px[3] != 0xFFu) goto out;
    ok = 1;

out:
    icon_test_buf_destroy(&old_buf);
    icon_test_buf_destroy(&new_buf);
    icon_test_buf_destroy(&big_buf);
    icon_test_buf_destroy(&pending_buf);
    icon_test_close(c);
    return ok;
}

static int icon_test_lifecycle_immutable(WmwlHost *h) {
    IconTestClient *c = icon_test_open(h);
    if (c == NULL) return 0;
    int ok = 0;
    IconTestBuf buf;
    memset(&buf, 0, sizeof buf);
    if (!icon_test_toplevel_new(c)) goto out;
    if (!icon_test_buf_new(c, &buf, 8, 0xFF010203u)) goto out;
    struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon == NULL) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, 1);
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon);
    icon_test_pump(c, 4);
    xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, 2);
    ok = icon_test_expect_error(c, &xdg_toplevel_icon_v1_interface,
                                XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                                "icon add_buffer after set_icon");
out:
    icon_test_buf_destroy(&buf);
    icon_test_close(c);
    return ok;
}

static int icon_test_lifecycle_no_buffer(WmwlHost *h) {
    IconTestClient *c = icon_test_open(h);
    if (c == NULL) return 0;
    int ok = 0;
    IconTestBuf buf;
    memset(&buf, 0, sizeof buf);
    if (!icon_test_toplevel_new(c)) goto out;
    if (!icon_test_buf_new(c, &buf, 8, 0xFF010203u)) goto out;
    struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon == NULL) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, 1);
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon);
    icon_test_pump(c, 4);
    wl_buffer_destroy(buf.buffer);
    buf.buffer = NULL;
    ok = icon_test_expect_error(c, &xdg_toplevel_icon_v1_interface,
                                XDG_TOPLEVEL_ICON_V1_ERROR_NO_BUFFER,
                                "icon buffer destroyed after assignment before commit");
out:
    icon_test_buf_destroy(&buf);
    icon_test_close(c);
    return ok;
}

static int icon_test_lifecycle_overflow(WmwlHost *h) {
    IconTestClient *c = icon_test_open(h);
    if (c == NULL) return 0;
    int ok = 0;
    IconTestBuf buf;
    memset(&buf, 0, sizeof buf);
    if (!icon_test_buf_new(c, &buf, 8, 0xFF010203u)) goto out;
    struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon == NULL) goto out;
    for (int scale = 1; scale <= ICON_MAX_BUFS; scale++) {
        xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, scale);
    }
    icon_test_pump(c, 4);
    if (wl_display_get_error(c->display) != 0) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, ICON_MAX_BUFS + 1);
    /* wl_client_post_no_memory posts WL_DISPLAY_ERROR_NO_MEMORY; libwayland
     * surfaces that display error as ENOMEM on the client connection. */
    for (int i = 0; i < 24 && wl_display_get_error(c->display) == 0; i++) {
        icon_test_pump(c, 1);
    }
    int err = wl_display_get_error(c->display);
    if (err != ENOMEM) {
        fprintf(stderr, "instantwm[icon]: icon slot capacity overflow: expected ENOMEM, got %d\n",
                err);
        goto out;
    }
    ok = 1;
out:
    icon_test_buf_destroy(&buf);
    icon_test_close(c);
    return ok;
}

int32_t wmwl_test_toplevel_icon_lifecycle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = icon_test_lifecycle_main(h, handle);
    ok = ok && icon_test_lifecycle_immutable(h);
    ok = ok && icon_test_lifecycle_no_buffer(h);
    ok = ok && icon_test_lifecycle_overflow(h);
    return ok ? 1 : 0;
}
