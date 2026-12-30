/*
 * wayland_desktop_host_tests.c - native protocol regressions and moved
 * test-only references for the remaining desktop host policy
 * (backend/wayland/desktop/desktop_host_policy.blood).
 *
 * Hooks open real in-process libwayland clients against the headless host.
 * They return 1 on success, 0 on failure, -1 without a host socket; the Blood
 * integration tests assert rc == 1 and never skip.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include "../instantwm/wayland_protocols_extra.h"
#include "../instantwm/protocols/ext-foreign-toplevel-list-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/ext-transient-seat-v1-client-protocol.h"

/* --- moved test-only references ------------------------------------------ */

uint32_t wmwl_test_lock_focus_fallback(uint32_t locked, uint32_t lock_surface,
                                       uint32_t requested) {
    return locked != 0u ? lock_surface : requested;
}

uint32_t wmwl_test_lock_focus(uint32_t locked, uint32_t lock_surface,
                              uint32_t requested) {
    if (g_wmwl_lock_focus != NULL)
        return g_wmwl_lock_focus(locked, lock_surface, requested);
    return wmwl_test_lock_focus_fallback(locked, lock_surface, requested);
}

int32_t wmwl_test_layer_set_layer_request(uint64_t handle, uint32_t layer) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    WmwlSurface *found = NULL;
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role == WM_ROLE_LAYER && s->layer_surface != NULL) found = s;
    }
    if (found == NULL) return 0;
    return layer_surface_request_layer(found, layer);
}

/* --- minimal headless protocol client ------------------------------------ */

enum {
    DH_LAYER_GET_SURFACE = 0,
    DH_LAYER_SET_SIZE = 0,
    DH_LAYER_SET_ANCHOR = 1,
    DH_LAYER_SET_EXCLUSIVE = 2,
    DH_LAYER_SET_MARGIN = 3,
    DH_LAYER_SET_KEYBOARD = 4,
    DH_LAYER_ACK = 6,
    DH_LAYER_DESTROY = 7,
    DH_LOCK_MANAGER_LOCK = 1,
    DH_LOCK_GET_SURFACE = 1,
    DH_LOCK_UNLOCK = 2,
    DH_LOCK_SURFACE_DESTROY = 0,
    DH_LOCK_SURFACE_ACK = 1,
    DH_IDLE_INHIBIT_CREATE = 1,
    DH_IDLE_INHIBIT_DESTROY = 0,
    DH_IDLE_NOTIFIER_GET = 1,
    DH_IDLE_NOTIFICATION_DESTROY = 0,
    DH_SCREENCOPY_CAPTURE_OUTPUT = 0,
    DH_SCREENCOPY_CAPTURE_REGION = 1,
    DH_SCREENCOPY_FRAME_COPY = 0,
    DH_SCREENCOPY_FRAME_COPY_DAMAGE = 2,
    DH_SCREENCOPY_FRAME_DESTROY = 1,
};

#define DH_MAX_REMOVED 32

typedef struct DhClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    int alive;
    uint32_t compositor_name;
    uint32_t shm_name;
    uint32_t seat_name;
    uint32_t output_name;
    uint32_t xdg_name;
    uint32_t layer_shell_name;
    uint32_t lock_manager_name;
    uint32_t idle_inhibit_name;
    uint32_t idle_notifier_name;
    uint32_t screencopy_name;
    uint32_t foreign_list_name;
    uint32_t wlr_manager_name;
    uint32_t transient_manager_name;
    uint32_t removed[DH_MAX_REMOVED];
    int removed_count;
} DhClient;

static void dh_registry_global(void *data, struct wl_registry *reg,
                               uint32_t name, const char *iface, uint32_t version) {
    (void)version;
    DhClient *c = data;
    if (iface == NULL) return;
    if (strcmp(iface, wl_compositor_interface.name) == 0 && c->compositor_name == 0)
        c->compositor_name = name;
    else if (strcmp(iface, wl_shm_interface.name) == 0 && c->shm_name == 0)
        c->shm_name = name;
    else if (strcmp(iface, wl_seat_interface.name) == 0 && c->seat_name == 0)
        c->seat_name = name;
    else if (strcmp(iface, wl_output_interface.name) == 0 && c->output_name == 0)
        c->output_name = name;
    else if (strcmp(iface, xdg_wm_base_interface.name) == 0 && c->xdg_name == 0)
        c->xdg_name = name;
    else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0 &&
             c->layer_shell_name == 0)
        c->layer_shell_name = name;
    else if (strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0 &&
             c->lock_manager_name == 0)
        c->lock_manager_name = name;
    else if (strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0 &&
             c->idle_inhibit_name == 0)
        c->idle_inhibit_name = name;
    else if (strcmp(iface, ext_idle_notifier_v1_interface.name) == 0 &&
             c->idle_notifier_name == 0)
        c->idle_notifier_name = name;
    else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0 &&
             c->screencopy_name == 0)
        c->screencopy_name = name;
    else if (strcmp(iface, ext_foreign_toplevel_list_v1_interface.name) == 0 &&
             c->foreign_list_name == 0)
        c->foreign_list_name = name;
    else if (strcmp(iface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0 &&
             c->wlr_manager_name == 0)
        c->wlr_manager_name = name;
    else if (strcmp(iface, ext_transient_seat_manager_v1_interface.name) == 0 &&
             c->transient_manager_name == 0)
        c->transient_manager_name = name;
    (void)reg;
}

static void dh_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)reg;
    DhClient *c = data;
    if (c->removed_count < DH_MAX_REMOVED)
        c->removed[c->removed_count++] = name;
}

static const struct wl_registry_listener dh_registry_listener = {
    .global = dh_registry_global,
    .global_remove = dh_registry_remove,
};

static int dh_pump(DhClient *c, int rounds) {
    WmwlHost *h = c->host;
    for (int i = 0; i < rounds && c->alive; i++) {
        wl_display_flush(c->display);
        if (h != NULL) host_pump_events(h);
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

static int dh_pump_wait(DhClient *c, int timeout_ms) {
    WmwlHost *h = c->host;
    int chunk = timeout_ms / 4 > 0 ? timeout_ms / 4 : 1;
    for (int i = 0; i < 4 && c->alive; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, chunk);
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

static int dh_open(WmwlHost *h, DhClient *c) {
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
    wl_registry_add_listener(c->registry, &dh_registry_listener, c);
    dh_pump(c, 6);
    return c->alive;
}

static void dh_close(DhClient *c) {
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    if (c->host != NULL) {
        for (int i = 0; i < 6; i++) host_pump_events(c->host);
    }
    c->alive = 0;
}

static void *dh_bind(DhClient *c, uint32_t name, const struct wl_interface *iface,
                     uint32_t version) {
    if (name == 0u) return NULL;
    return wl_registry_bind(c->registry, name, iface, version);
}

static int dh_expect_error(DhClient *c, const struct wl_interface *iface,
                           uint32_t want_code) {
    for (int i = 0; i < 16; i++) {
        wl_display_flush(c->display);
        host_pump_events(c->host);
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

static uint32_t dh_expect_event(WmwlHost *h, uint32_t kind) {
    for (int i = 0; i < 64; i++) {
        WmwlEvent ev;
        if (!pop_event(h, &ev)) return 0u;
        if (ev.kind == kind) return ev.win;
    }
    return 0u;
}

static struct wl_buffer *dh_shm_buffer(DhClient *c, int32_t w, int32_t h,
                                       int32_t stride, uint32_t format) {
    if (c->shm_name == 0u || w <= 0 || h <= 0 || stride <= 0) return NULL;
    struct wl_shm *shm = dh_bind(c, c->shm_name, &wl_shm_interface, 1u);
    if (shm == NULL) return NULL;
    int32_t bytes = stride * h;
    int fd = memfd_create("instantwm-dh-shm", MFD_CLOEXEC);
    if (fd < 0) { wl_shm_destroy(shm); return NULL; }
    if (ftruncate(fd, (off_t)bytes) != 0) {
        close(fd);
        wl_shm_destroy(shm);
        return NULL;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, bytes);
    if (pool == NULL) {
        close(fd);
        wl_shm_destroy(shm);
        return NULL;
    }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, w, h, stride, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_shm_destroy(shm);
    return buf;
}

static WmwlSurface *dh_newest_layer(WmwlHost *h) {
    WmwlSurface *s, *found = NULL;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role == WM_ROLE_LAYER && s->layer_surface != NULL) found = s;
    }
    return found;
}

/* --- layer configure/ack/placement/request regression --------------------- */

typedef struct DhLayerCfg {
    int configured;
    uint32_t serial, w, h;
} DhLayerCfg;

static void dh_layer_configure(void *data, void *proxy, uint32_t serial,
                               uint32_t w, uint32_t h) {
    DhLayerCfg *cfg = data;
    cfg->serial = serial;
    cfg->w = w;
    cfg->h = h;
    cfg->configured++;
    wl_proxy_marshal_flags(proxy, DH_LAYER_ACK, NULL,
                           wl_proxy_get_version((struct wl_proxy *)proxy),
                           0, serial);
}

static void dh_layer_closed(void *data, void *proxy) {
    (void)data; (void)proxy;
}

static const struct {
    void (*configure)(void *, void *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, void *);
} dh_layer_listener = { dh_layer_configure, dh_layer_closed };

int32_t wmwl_test_desktop_host_layer(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DhClient c;
    struct wl_buffer *buf = NULL;
    struct wl_surface *surf = NULL;
    struct wl_proxy *ls = NULL;
    if (!dh_open(h, &c)) return 0;
    struct wl_compositor *comp = dh_bind(
        &c, c.compositor_name, &wl_compositor_interface, 4u);
    struct wl_output *output = dh_bind(
        &c, c.output_name, &wl_output_interface, 4u);
    struct wl_proxy *mgr = dh_bind(
        &c, c.layer_shell_name, &zwlr_layer_shell_v1_interface, 1u);
    if (comp == NULL || output == NULL || mgr == NULL) goto out;
    uint32_t bar = wmwl_create_bar(handle, 0, 0, h->width, 10);
    if (bar == 0u) goto out;
    surf = wl_compositor_create_surface(comp);
    if (surf == NULL) goto out;
    DhLayerCfg cfg;
    memset(&cfg, 0, sizeof cfg);
    ls = wl_proxy_marshal_flags(mgr, DH_LAYER_GET_SURFACE,
                                &zwlr_layer_surface_v1_interface,
                                wl_proxy_get_version(mgr), 0, NULL,
                                surf, output, 3u, "dh-layer");
    if (ls == NULL) goto out;
    wl_proxy_add_listener(ls, (void (**)(void))&dh_layer_listener, &cfg);
    wl_proxy_marshal_flags(ls, DH_LAYER_SET_SIZE, NULL,
                           wl_proxy_get_version(ls), 0, 64u, 32u);
    wl_proxy_marshal_flags(ls, DH_LAYER_SET_ANCHOR, NULL,
                           wl_proxy_get_version(ls), 0, 1u | 4u);
    wl_proxy_marshal_flags(ls, DH_LAYER_SET_MARGIN, NULL,
                           wl_proxy_get_version(ls), 0, 4, 0, 0, 0);
    wl_proxy_marshal_flags(ls, DH_LAYER_SET_EXCLUSIVE, NULL,
                           wl_proxy_get_version(ls), 0, 0);
    wl_proxy_marshal_flags(ls, DH_LAYER_SET_KEYBOARD, NULL,
                           wl_proxy_get_version(ls), 0, 0u);
    wl_surface_commit(surf);
    if (!dh_pump(&c, 8) || cfg.configured < 1) goto out;
    WmwlSurface *s = dh_newest_layer(h);
    if (s == NULL || s->layer_configured != 1) goto out;
    buf = dh_shm_buffer(&c, 64, 32, 256, WL_SHM_FORMAT_ARGB8888);
    if (buf == NULL) goto out;
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage(surf, 0, 0, 64, 32);
    wl_surface_commit(surf);
    if (!dh_pump(&c, 10)) goto out;
    /* Top-anchored overlay layer sits below the top bar; ack marks configured. */
    if (s->layer_mapped != 1 || s->configured != 1 || s->sw != 64 ||
        s->sh != 32 || s->sx != 0 || s->sy != 10) goto out;
    /* Reuse bar geometry only within a single arrangement. */
    uint32_t serial = cfg.serial;
    if (h->bar_count != 1) goto out;
    h->bars[0].h = 8;
    layer_arrange(h);
    if (s->sy != 8) goto out;
    h->bars[0].h = 10;
    layer_arrange(h);
    layer_arrange(h);
    if (!dh_pump(&c, 4) || s->sy != 10 || cfg.serial != serial) goto out;
    /* Margin setter updates the mirrored layer state and re-places. */
    wl_proxy_marshal_flags(ls, DH_LAYER_SET_MARGIN, NULL,
                           wl_proxy_get_version(ls), 0, 12, 0, 0, 3);
    if (!dh_pump(&c, 8)) goto out;
    if (s->margin_top != 12 || s->margin_left != 3 || s->sx != 3 ||
        s->sy != 12) goto out;
    /* Large uint32 sizes clamp to int32 max instead of going negative. */
    wl_proxy_marshal_flags(ls, DH_LAYER_SET_SIZE, NULL,
                           wl_proxy_get_version(ls), 0, 0xFFFFFFFFu, 16u);
    if (!dh_pump(&c, 8)) goto out;
    if (s->sw != 2147483647 || s->sh != 16) goto out;
    rc = 1;
out:
    if (ls != NULL) {
        wl_proxy_marshal_flags(ls, DH_LAYER_DESTROY, NULL,
                               wl_proxy_get_version(ls), WL_MARSHAL_FLAG_DESTROY);
    }
    if (surf != NULL) wl_surface_destroy(surf);
    if (buf != NULL) wl_buffer_destroy(buf);
    dh_close(&c);
    return rc == 1 ? 1 : 0;
}

/* --- session lock configure serial/ack regression ------------------------- */

typedef struct DhLock {
    int locked, finished;
} DhLock;

static void dh_lock_locked(void *data, void *proxy) {
    (void)proxy;
    ((DhLock *)data)->locked = 1;
}
static void dh_lock_finished(void *data, void *proxy) {
    (void)proxy;
    ((DhLock *)data)->finished = 1;
}
static const struct {
    void (*locked)(void *, void *);
    void (*finished)(void *, void *);
} dh_lock_listener = { dh_lock_locked, dh_lock_finished };

typedef struct DhLockSurface {
    int auto_ack;
    int configured;
    uint32_t serial;
} DhLockSurface;

static void dh_lock_surface_configure(void *data, void *proxy, uint32_t serial,
                                      uint32_t w, uint32_t h) {
    (void)w; (void)h;
    DhLockSurface *ls = data;
    ls->serial = serial;
    ls->configured++;
    if (ls->auto_ack) {
        wl_proxy_marshal_flags(proxy, DH_LOCK_SURFACE_ACK, NULL,
                               wl_proxy_get_version((struct wl_proxy *)proxy),
                               0, serial);
    }
}

static const struct {
    void (*configure)(void *, void *, uint32_t, uint32_t, uint32_t);
} dh_lock_surface_listener = { dh_lock_surface_configure };

int32_t wmwl_test_desktop_host_lock(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    /* Valid ack sets configured; destroying the surface clears focus; unlock
     * tears down the lock. */
    {
        DhClient c;
        if (!dh_open(h, &c)) return 0;
        struct wl_compositor *comp = dh_bind(
            &c, c.compositor_name, &wl_compositor_interface, 4u);
        struct wl_output *output = dh_bind(
            &c, c.output_name, &wl_output_interface, 4u);
        struct wl_proxy *mgr = dh_bind(
            &c, c.lock_manager_name, &ext_session_lock_manager_v1_interface, 1u);
        if (comp == NULL || output == NULL || mgr == NULL) {
            dh_close(&c);
            return 0;
        }
        struct wl_proxy *lk = wl_proxy_marshal_flags(
            mgr, DH_LOCK_MANAGER_LOCK, &ext_session_lock_v1_interface,
            wl_proxy_get_version(mgr), 0, NULL);
        if (lk == NULL) { dh_close(&c); return 0; }
        DhLock lock;
        memset(&lock, 0, sizeof lock);
        wl_proxy_add_listener(lk, (void (**)(void))&dh_lock_listener, &lock);
        if (!dh_pump(&c, 8) || !lock.locked) { dh_close(&c); return 0; }
        struct wl_surface *surf = wl_compositor_create_surface(comp);
        DhLockSurface lsa;
        memset(&lsa, 0, sizeof lsa);
        lsa.auto_ack = 1;
        struct wl_proxy *lsurf = wl_proxy_marshal_flags(
            lk, DH_LOCK_GET_SURFACE, &ext_session_lock_surface_v1_interface,
            wl_proxy_get_version(lk), 0, NULL, surf, output);
        if (surf == NULL || lsurf == NULL) { dh_close(&c); return 0; }
        wl_proxy_add_listener(lsurf, (void (**)(void))&dh_lock_surface_listener,
                              &lsa);
        if (!dh_pump(&c, 8) || lsa.configured < 1 ||
            h->session_lock == NULL || wl_list_empty(&h->session_lock->surfaces)) {
            dh_close(&c);
            return 0;
        }
        WmwlLockSurface *ls = wl_container_of(
            h->session_lock->surfaces.next, ls, link);
        if (ls->configured != 1 || h->lock_focus == NULL ||
            h->lock_focus != ls->surface) {
            dh_close(&c);
            return 0;
        }
        wl_proxy_marshal_flags(lsurf, DH_LOCK_SURFACE_DESTROY, NULL,
                               wl_proxy_get_version(lsurf),
                               WL_MARSHAL_FLAG_DESTROY);
        lsurf = NULL;
        if (!dh_pump(&c, 8) || h->lock_focus != NULL ||
            wmwl_session_locked(handle) != 1) {
            dh_close(&c);
            return 0;
        }
        wl_proxy_marshal_flags(lk, DH_LOCK_UNLOCK, NULL,
                               wl_proxy_get_version(lk), WL_MARSHAL_FLAG_DESTROY);
        lk = NULL;
        if (dh_pump(&c, 8) && wmwl_session_locked(handle) == 0 &&
            h->session_lock == NULL && h->lock_focus == NULL)
            rc = 1;
        if (surf != NULL) wl_surface_destroy(surf);
        dh_close(&c);
    }
    if (!rc) return 0;
    /* Invalid configure serial raises INVALID_SERIAL and disconnects cleanly. */
    {
        DhClient c;
        if (!dh_open(h, &c)) return 0;
        struct wl_compositor *comp = dh_bind(
            &c, c.compositor_name, &wl_compositor_interface, 4u);
        struct wl_output *output = dh_bind(
            &c, c.output_name, &wl_output_interface, 4u);
        struct wl_proxy *mgr = dh_bind(
            &c, c.lock_manager_name, &ext_session_lock_manager_v1_interface, 1u);
        int ok = 0;
        struct wl_surface *surf = NULL;
        struct wl_proxy *lk = NULL, *lsurf = NULL;
        if (comp == NULL || output == NULL || mgr == NULL) goto bad_out;
        lk = wl_proxy_marshal_flags(mgr, DH_LOCK_MANAGER_LOCK,
                                    &ext_session_lock_v1_interface,
                                    wl_proxy_get_version(mgr), 0, NULL);
        if (lk == NULL) goto bad_out;
        DhLock lock;
        memset(&lock, 0, sizeof lock);
        wl_proxy_add_listener(lk, (void (**)(void))&dh_lock_listener, &lock);
        if (!dh_pump(&c, 8) || !lock.locked) goto bad_out;
        surf = wl_compositor_create_surface(comp);
        if (surf == NULL) goto bad_out;
        DhLockSurface lsa;
        memset(&lsa, 0, sizeof lsa);
        lsurf = wl_proxy_marshal_flags(lk, DH_LOCK_GET_SURFACE,
                                       &ext_session_lock_surface_v1_interface,
                                       wl_proxy_get_version(lk), 0, NULL,
                                       surf, output);
        if (lsurf == NULL) goto bad_out;
        wl_proxy_add_listener(lsurf, (void (**)(void))&dh_lock_surface_listener,
                              &lsa);
        if (!dh_pump(&c, 8) || lsa.configured < 1) goto bad_out;
        wl_proxy_marshal_flags(lsurf, DH_LOCK_SURFACE_ACK, NULL,
                               wl_proxy_get_version(lsurf), 0,
                               lsa.serial + 1000u);
        ok = dh_expect_error(&c, &ext_session_lock_surface_v1_interface,
                             EXT_SESSION_LOCK_SURFACE_V1_ERROR_INVALID_SERIAL);
bad_out:
        if (surf != NULL) wl_surface_destroy(surf);
        dh_close(&c);
        if (!ok || wmwl_session_locked(handle) != 1 || h->session_lock == NULL || h->lock_focus != NULL)
            return 0;
    }
    return rc == 1 ? 1 : 0;
}

/* --- idle inhibitor surface binding and timer policy regression ----------- */

typedef struct DhIdle {
    int idled, resumed;
} DhIdle;

static void dh_idle_idled(void *data, void *proxy) {
    (void)proxy;
    ((DhIdle *)data)->idled++;
}
static void dh_idle_resumed(void *data, void *proxy) {
    (void)proxy;
    ((DhIdle *)data)->resumed++;
}
static const struct {
    void (*idled)(void *, void *);
    void (*resumed)(void *, void *);
} dh_idle_listener = { dh_idle_idled, dh_idle_resumed };

int32_t wmwl_test_desktop_host_idle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DhClient c;
    if (!dh_open(h, &c)) return 0;
    struct wl_compositor *comp = dh_bind(
        &c, c.compositor_name, &wl_compositor_interface, 4u);
    struct wl_seat *seat = dh_bind(&c, c.seat_name, &wl_seat_interface, 5u);
    struct wl_proxy *inhibit_mgr = dh_bind(
        &c, c.idle_inhibit_name, &zwp_idle_inhibit_manager_v1_interface, 1u);
    struct wl_proxy *notifier = dh_bind(
        &c, c.idle_notifier_name, &ext_idle_notifier_v1_interface, 1u);
    struct wl_surface *s1 = NULL, *s2 = NULL;
    struct wl_proxy *in1 = NULL, *in2 = NULL, *notif = NULL;
    if (comp == NULL || seat == NULL || inhibit_mgr == NULL ||
        notifier == NULL) goto out;
    s1 = wl_compositor_create_surface(comp);
    if (s1 == NULL) goto out;
    in1 = wl_proxy_marshal_flags(
        inhibit_mgr, DH_IDLE_INHIBIT_CREATE, &zwp_idle_inhibitor_v1_interface,
        wl_proxy_get_version(inhibit_mgr), 0, NULL, s1);
    if (in1 == NULL) goto out;
    DhIdle idle;
    memset(&idle, 0, sizeof idle);
    notif = wl_proxy_marshal_flags(
        notifier, DH_IDLE_NOTIFIER_GET, &ext_idle_notification_v1_interface,
        wl_proxy_get_version(notifier), 0, NULL, 25u, seat);
    if (notif == NULL) goto out;
    wl_proxy_add_listener(notif, (void (**)(void))&dh_idle_listener, &idle);
    if (!dh_pump(&c, 4) || wmwl_idle_inhibited(handle) != 0) goto out;
    /* Neither surface is mapped. Their inhibitors must remain inactive
     * even when both resources exist. */
    s2 = wl_compositor_create_surface(comp);
    if (s2 == NULL) goto out;
    in2 = wl_proxy_marshal_flags(
        inhibit_mgr, DH_IDLE_INHIBIT_CREATE, &zwp_idle_inhibitor_v1_interface,
        wl_proxy_get_version(inhibit_mgr), 0, NULL, s2);
    if (in2 == NULL) goto out;
    if (!dh_pump(&c, 4) || wmwl_idle_inhibited(handle) != 0) goto out;
    wl_surface_destroy(s1);
    s1 = NULL;
    if (!dh_pump(&c, 6) || wmwl_idle_inhibited(handle) != 0) goto out;
    wl_surface_destroy(s2);
    s2 = NULL;
    if (!dh_pump(&c, 6) || wmwl_idle_inhibited(handle) != 0) goto out;
    if (!dh_pump_wait(&c, 80) || idle.idled < 1) goto out;
    wl_proxy_marshal_flags(in2, DH_IDLE_INHIBIT_DESTROY, NULL,
                           wl_proxy_get_version(in2), WL_MARSHAL_FLAG_DESTROY);
    in2 = NULL;
    if (!dh_pump(&c, 4) || wmwl_idle_inhibited(handle) != 0) goto out;
    (void)wmwl_test_inject_key(handle, 30u, 1);
    (void)wmwl_test_inject_key(handle, 30u, 0);
    if (!dh_pump_wait(&c, 50) || idle.resumed < 1) goto out;
    rc = 1;
out:
    if (notif != NULL)
        wl_proxy_marshal_flags(notif, DH_IDLE_NOTIFICATION_DESTROY, NULL,
                               wl_proxy_get_version(notif), WL_MARSHAL_FLAG_DESTROY);
    if (in1 != NULL)
        wl_proxy_marshal_flags(in1, DH_IDLE_INHIBIT_DESTROY, NULL,
                               wl_proxy_get_version(in1), WL_MARSHAL_FLAG_DESTROY);
    if (in2 != NULL)
        wl_proxy_marshal_flags(in2, DH_IDLE_INHIBIT_DESTROY, NULL,
                               wl_proxy_get_version(in2), WL_MARSHAL_FLAG_DESTROY);
    if (s1 != NULL) wl_surface_destroy(s1);
    if (s2 != NULL) wl_surface_destroy(s2);
    dh_close(&c);
    return rc == 1 ? 1 : 0;
}

/* --- screencopy request version/copy regression --------------------------- */

typedef struct DhFrame {
    int have_buffer, have_flags, buffer_done, ready, failed, have_dma;
    uint32_t format, w, h, stride, flags;
    int damage_count;
} DhFrame;

static void dh_frame_buffer(void *data, void *proxy, uint32_t format,
                            uint32_t w, uint32_t h, uint32_t stride) {
    (void)proxy;
    DhFrame *f = data;
    f->format = format; f->w = w; f->h = h; f->stride = stride;
    f->have_buffer = 1;
}
static void dh_frame_flags(void *data, void *proxy, uint32_t flags) {
    (void)proxy;
    DhFrame *f = data;
    f->flags = flags; f->have_flags = 1;
}
static void dh_frame_ready(void *data, void *proxy, uint32_t hi,
                           uint32_t lo, uint32_t nsec) {
    (void)proxy; (void)hi; (void)lo; (void)nsec;
    ((DhFrame *)data)->ready = 1;
}
static void dh_frame_failed(void *data, void *proxy) {
    (void)proxy;
    ((DhFrame *)data)->failed = 1;
}
static void dh_frame_damage(void *data, void *proxy, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h) {
    (void)proxy; (void)x; (void)y; (void)w; (void)h;
    ((DhFrame *)data)->damage_count++;
}
static void dh_frame_dmabuf(void *data, void *proxy, uint32_t format,
                            uint32_t w, uint32_t h) {
    (void)proxy;
    DhFrame *fr = data;
    fr->have_dma = !fr->buffer_done && format == 0x34325258u &&
                   w == fr->w && h == fr->h;
}
static void dh_frame_buffer_done(void *data, void *proxy) {
    (void)proxy;
    ((DhFrame *)data)->buffer_done = 1;
}
static const struct {
    void (*buffer)(void *, void *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*flags)(void *, void *, uint32_t);
    void (*ready)(void *, void *, uint32_t, uint32_t, uint32_t);
    void (*failed)(void *, void *);
    void (*damage)(void *, void *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*linux_dmabuf)(void *, void *, uint32_t, uint32_t, uint32_t);
    void (*buffer_done)(void *, void *);
} dh_frame_listener = {
    dh_frame_buffer, dh_frame_flags, dh_frame_ready, dh_frame_failed,
    dh_frame_damage, dh_frame_dmabuf, dh_frame_buffer_done,
};

int32_t wmwl_test_desktop_host_screencopy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    /* v2 manager omits buffer_done and reports the clamped output header. */
    {
        DhClient c;
        if (!dh_open(h, &c)) return 0;
        struct wl_output *output = dh_bind(
            &c, c.output_name, &wl_output_interface, 4u);
        struct wl_proxy *mgr = dh_bind(
            &c, c.screencopy_name, &zwlr_screencopy_manager_v1_interface, 2u);
        struct wl_proxy *frame = NULL;
        if (output == NULL || mgr == NULL) goto v2_out;
        DhFrame fr;
        memset(&fr, 0, sizeof fr);
        frame = wl_proxy_marshal_flags(
            mgr, DH_SCREENCOPY_CAPTURE_OUTPUT, &zwlr_screencopy_frame_v1_interface,
            wl_proxy_get_version(mgr), 0, NULL, 0, output);
        if (frame == NULL) goto v2_out;
        wl_proxy_add_listener(frame, (void (**)(void))&dh_frame_listener, &fr);
        if (!dh_pump(&c, 6) || !fr.have_buffer || !fr.have_flags ||
            fr.have_dma || fr.buffer_done || fr.format != 0u || fr.w != (uint32_t)h->width ||
            fr.h != (uint32_t)h->height || fr.stride != (uint32_t)(h->width * 4) ||
            fr.flags != 0u) goto v2_out;
        rc = 1;
v2_out:
        if (frame != NULL)
            wl_proxy_marshal_flags(frame, DH_SCREENCOPY_FRAME_DESTROY, NULL,
                                   wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
        dh_close(&c);
    }
    if (rc != 1) return 0;
    rc = 0;
    /* v3 manager sends buffer_done; a mismatched buffer consumes the frame and
     * a second copy raises already_used. */
    {
        DhClient c;
        if (!dh_open(h, &c)) return 0;
        struct wl_output *output = dh_bind(
            &c, c.output_name, &wl_output_interface, 4u);
        struct wl_proxy *mgr = dh_bind(
            &c, c.screencopy_name, &zwlr_screencopy_manager_v1_interface, 3u);
        struct wl_buffer *bad = NULL;
        struct wl_proxy *frame = NULL;
        if (output == NULL || mgr == NULL) goto v3_out;
        DhFrame fr;
        memset(&fr, 0, sizeof fr);
        frame = wl_proxy_marshal_flags(
            mgr, DH_SCREENCOPY_CAPTURE_REGION, &zwlr_screencopy_frame_v1_interface,
            wl_proxy_get_version(mgr), 0, NULL, 0, output, 10, 20, 100, 50);
        if (frame == NULL) goto v3_out;
        wl_proxy_add_listener(frame, (void (**)(void))&dh_frame_listener, &fr);
        if (!dh_pump(&c, 6) || !fr.have_buffer || !fr.have_dma || !fr.buffer_done ||
            fr.w != 100u || fr.h != 50u || fr.stride != 400u) goto v3_out;
        bad = dh_shm_buffer(&c, 16, 16, 64, WL_SHM_FORMAT_ARGB8888);
        if (bad == NULL) goto v3_out;
        wl_proxy_marshal_flags(frame, DH_SCREENCOPY_FRAME_COPY, NULL,
                               wl_proxy_get_version(frame), 0, bad);
        if (!dh_pump(&c, 6) || !fr.failed || fr.ready) goto v3_out;
        wl_proxy_marshal_flags(frame, DH_SCREENCOPY_FRAME_COPY_DAMAGE, NULL,
                               wl_proxy_get_version(frame), 0, bad);
        if (!dh_expect_error(&c, &zwlr_screencopy_frame_v1_interface,
                             ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED))
            goto v3_out;
        frame = NULL;
        rc = 1;
v3_out:
        if (bad != NULL) wl_buffer_destroy(bad);
        dh_close(&c);
    }
    return rc == 1 ? 1 : 0;
}

/* --- foreign-toplevel announcement/state/close regression ----------------- */

typedef struct DhWlrOwner DhWlrOwner;
typedef struct DhExtOwner DhExtOwner;

typedef struct DhWlrHandle {
    DhWlrOwner *owner;
    struct zwlr_foreign_toplevel_handle_v1 *handle;
    char title[128], app_id[128];
    int title_count, app_id_count, output_enter, output_leave;
    int state_count, done_count, closed_count;
    uint32_t last_states[8];
    int last_state_count;
} DhWlrHandle;

struct DhWlrOwner {
    DhWlrHandle handles[4];
    int handle_count;
};

typedef struct DhExtHandle {
    DhExtOwner *owner;
    struct ext_foreign_toplevel_handle_v1 *handle;
    char title[128], app_id[128], identifier[128];
    int title_count, app_id_count, identifier_count, done_count, closed_count;
} DhExtHandle;

struct DhExtOwner {
    DhExtHandle handles[4];
    int handle_count;
};

static void dh_wlr_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                         const char *title) {
    (void)h;
    DhWlrHandle *wh = data;
    snprintf(wh->title, sizeof wh->title, "%s", title != NULL ? title : "");
    wh->title_count++;
}
static void dh_wlr_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                          const char *app_id) {
    (void)h;
    DhWlrHandle *wh = data;
    snprintf(wh->app_id, sizeof wh->app_id, "%s", app_id != NULL ? app_id : "");
    wh->app_id_count++;
}
static void dh_wlr_output_enter(void *data,
                                struct zwlr_foreign_toplevel_handle_v1 *h,
                                struct wl_output *out) {
    (void)h; (void)out;
    ((DhWlrHandle *)data)->output_enter++;
}
static void dh_wlr_output_leave(void *data,
                                struct zwlr_foreign_toplevel_handle_v1 *h,
                                struct wl_output *out) {
    (void)h; (void)out;
    ((DhWlrHandle *)data)->output_leave++;
}
static void dh_wlr_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                         struct wl_array *states) {
    (void)h;
    DhWlrHandle *wh = data;
    wh->state_count++;
    wh->last_state_count = 0;
    if (states != NULL) {
        uint32_t *v;
        wl_array_for_each(v, states) {
            if (wh->last_state_count < 8)
                wh->last_states[wh->last_state_count++] = *v;
        }
    }
}
static void dh_wlr_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h) {
    (void)h;
    ((DhWlrHandle *)data)->done_count++;
}
static void dh_wlr_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h) {
    (void)h;
    ((DhWlrHandle *)data)->closed_count++;
}
static void dh_wlr_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                          struct zwlr_foreign_toplevel_handle_v1 *p) {
    (void)data; (void)h; (void)p;
}
static const struct zwlr_foreign_toplevel_handle_v1_listener dh_wlr_handle_listener = {
    .title = dh_wlr_title,
    .app_id = dh_wlr_app_id,
    .output_enter = dh_wlr_output_enter,
    .output_leave = dh_wlr_output_leave,
    .state = dh_wlr_state,
    .done = dh_wlr_done,
    .closed = dh_wlr_closed,
    .parent = dh_wlr_parent,
};

static void dh_wlr_toplevel(void *data,
                            struct zwlr_foreign_toplevel_manager_v1 *mgr,
                            struct zwlr_foreign_toplevel_handle_v1 *handle) {
    (void)mgr;
    DhWlrOwner *owner = data;
    if (owner->handle_count >= 4) return;
    DhWlrHandle *wh = &owner->handles[owner->handle_count++];
    memset(wh, 0, sizeof *wh);
    wh->owner = owner;
    wh->handle = handle;
    zwlr_foreign_toplevel_handle_v1_add_listener(handle, &dh_wlr_handle_listener, wh);
}
static void dh_wlr_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *mgr) {
    (void)data; (void)mgr;
}
static const struct zwlr_foreign_toplevel_manager_v1_listener dh_wlr_manager_listener = {
    .toplevel = dh_wlr_toplevel,
    .finished = dh_wlr_finished,
};

static void dh_ext_title(void *data, struct ext_foreign_toplevel_handle_v1 *h,
                         const char *title) {
    (void)h;
    DhExtHandle *eh = data;
    snprintf(eh->title, sizeof eh->title, "%s", title != NULL ? title : "");
    eh->title_count++;
}
static void dh_ext_app_id(void *data, struct ext_foreign_toplevel_handle_v1 *h,
                          const char *app_id) {
    (void)h;
    DhExtHandle *eh = data;
    snprintf(eh->app_id, sizeof eh->app_id, "%s", app_id != NULL ? app_id : "");
    eh->app_id_count++;
}
static void dh_ext_identifier(void *data, struct ext_foreign_toplevel_handle_v1 *h,
                              const char *identifier) {
    (void)h;
    DhExtHandle *eh = data;
    snprintf(eh->identifier, sizeof eh->identifier, "%s",
             identifier != NULL ? identifier : "");
    eh->identifier_count++;
}
static void dh_ext_done(void *data, struct ext_foreign_toplevel_handle_v1 *h) {
    (void)h;
    ((DhExtHandle *)data)->done_count++;
}
static void dh_ext_closed(void *data, struct ext_foreign_toplevel_handle_v1 *h) {
    (void)h;
    ((DhExtHandle *)data)->closed_count++;
}
static const struct ext_foreign_toplevel_handle_v1_listener dh_ext_handle_listener = {
    .closed = dh_ext_closed,
    .done = dh_ext_done,
    .title = dh_ext_title,
    .app_id = dh_ext_app_id,
    .identifier = dh_ext_identifier,
};

static void dh_ext_toplevel(void *data,
                            struct ext_foreign_toplevel_list_v1 *list,
                            struct ext_foreign_toplevel_handle_v1 *handle) {
    (void)list;
    DhExtOwner *owner = data;
    if (owner->handle_count >= 4) return;
    DhExtHandle *eh = &owner->handles[owner->handle_count++];
    memset(eh, 0, sizeof *eh);
    eh->owner = owner;
    eh->handle = handle;
    ext_foreign_toplevel_handle_v1_add_listener(handle, &dh_ext_handle_listener, eh);
}
static void dh_ext_finished(void *data, struct ext_foreign_toplevel_list_v1 *list) {
    (void)data; (void)list;
}
static const struct ext_foreign_toplevel_list_v1_listener dh_ext_list_listener = {
    .toplevel = dh_ext_toplevel,
    .finished = dh_ext_finished,
};

static int dh_state_has(const DhWlrHandle *wh, uint32_t state) {
    for (int i = 0; i < wh->last_state_count; i++)
        if (wh->last_states[i] == state) return 1;
    return 0;
}

static void dh_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener dh_xs_listener = {
    .configure = dh_xs_configure,
};
static void dh_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w,
                            int32_t h, struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void dh_tl_close(void *data, struct xdg_toplevel *tl) {
    (void)data; (void)tl;
}
static void dh_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void dh_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener dh_tl_listener = {
    .configure = dh_tl_configure,
    .close = dh_tl_close,
    .configure_bounds = dh_tl_bounds,
    .wm_capabilities = dh_tl_caps,
};

int32_t wmwl_test_desktop_host_foreign(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DhClient c;
    if (!dh_open(h, &c)) return 0;
    struct wl_compositor *comp = dh_bind(
        &c, c.compositor_name, &wl_compositor_interface, 4u);
    struct xdg_wm_base *xdg = dh_bind(
        &c, c.xdg_name, &xdg_wm_base_interface, 4u);
    struct wl_output *output = dh_bind(
        &c, c.output_name, &wl_output_interface, 4u);
    struct zwlr_foreign_toplevel_manager_v1 *mgr =
        dh_bind(&c, c.wlr_manager_name,
                &zwlr_foreign_toplevel_manager_v1_interface, 3u);
    struct ext_foreign_toplevel_list_v1 *list =
        dh_bind(&c, c.foreign_list_name,
                &ext_foreign_toplevel_list_v1_interface, 1u);
    struct wl_surface *surf = NULL;
    struct xdg_surface *xs = NULL;
    struct xdg_toplevel *tl = NULL;
    if (comp == NULL || xdg == NULL || output == NULL || mgr == NULL ||
        list == NULL) goto out;
    DhWlrOwner wlr_owner;
    DhExtOwner ext_owner;
    memset(&wlr_owner, 0, sizeof wlr_owner);
    memset(&ext_owner, 0, sizeof ext_owner);
    zwlr_foreign_toplevel_manager_v1_add_listener(
        mgr, &dh_wlr_manager_listener, &wlr_owner);
    ext_foreign_toplevel_list_v1_add_listener(
        list, &dh_ext_list_listener, &ext_owner);
    if (!dh_pump(&c, 4)) goto out;
    surf = wl_compositor_create_surface(comp);
    if (surf == NULL) goto out;
    xs = xdg_wm_base_get_xdg_surface(xdg, surf);
    if (xs == NULL) goto out;
    xdg_surface_add_listener(xs, &dh_xs_listener, NULL);
    tl = xdg_surface_get_toplevel(xs);
    if (tl == NULL) goto out;
    xdg_toplevel_add_listener(tl, &dh_tl_listener, NULL);
    xdg_toplevel_set_title(tl, "foreign-test");
    xdg_toplevel_set_app_id(tl, "test.foreign");
    wl_surface_commit(surf);
    if (!dh_pump(&c, 6)) goto out;
    uint32_t win = dh_expect_event(h, WM_EVENT_MAP_REQUEST);
    if (win == 0u) goto out;
    if (!wmwl_configure(handle, win, 0, 0, 120, 90) ||
        !wmwl_map(handle, win)) goto out;
    if (!dh_pump(&c, 8)) goto out;
    if (wlr_owner.handle_count != 1 || ext_owner.handle_count != 1) goto out;
    DhWlrHandle *wh = &wlr_owner.handles[0];
    DhExtHandle *eh = &ext_owner.handles[0];
    if (strcmp(wh->title, "foreign-test") != 0 ||
        strcmp(wh->app_id, "test.foreign") != 0 || wh->done_count < 1 ||
        wh->output_enter < 1 || wh->state_count < 1) goto out;
    if (strcmp(eh->title, "foreign-test") != 0 ||
        strcmp(eh->app_id, "test.foreign") != 0 || eh->done_count < 1 ||
        eh->identifier_count != 1 || strncmp(eh->identifier, "instantwm-", 10) != 0)
        goto out;
    /* Property updates hit both handles; ext identifier is announce-only. */
    xdg_toplevel_set_title(tl, "foreign-renamed");
    xdg_toplevel_set_app_id(tl, "test.renamed");
    if (!dh_pump(&c, 6)) goto out;
    if (strcmp(wh->title, "foreign-renamed") != 0 ||
        strcmp(wh->app_id, "test.renamed") != 0 ||
        strcmp(eh->title, "foreign-renamed") != 0 ||
        strcmp(eh->app_id, "test.renamed") != 0 ||
        eh->identifier_count != 1) goto out;
    /* State updates only reach wlr handles: ext done count stays put. */
    int ext_done_before = eh->done_count;
    int wlr_state_before = wh->state_count;
    if (!wmwl_set_maximized(handle, win, 1, 1)) goto out;
    if (!dh_pump(&c, 6)) goto out;
    if (wh->state_count <= wlr_state_before ||
        !dh_state_has(wh, ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED) ||
        eh->done_count != ext_done_before) goto out;
    if (!wmwl_unmap(handle, win) || !dh_pump(&c, 6)) goto out;
    if (wlr_owner.handle_count != 1 || ext_owner.handle_count != 1 ||
        !dh_state_has(wh, ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) ||
        eh->done_count != ext_done_before) goto out;
    /* Closing the toplevel leaves inert handles for the client to destroy. */
    wl_surface_destroy(surf);
    surf = NULL; xs = NULL; tl = NULL;
    if (!dh_pump(&c, 8)) goto out;
    if (wh->closed_count != 1 || eh->closed_count != 1) goto out;
    if (wl_list_empty(&h->foreign_handles)) goto out;
    zwlr_foreign_toplevel_handle_v1_destroy(wh->handle);
    ext_foreign_toplevel_handle_v1_destroy(eh->handle);
    if (!dh_pump(&c, 6) || !wl_list_empty(&h->foreign_handles)) goto out;
    rc = 1;
out:
    if (tl != NULL) xdg_toplevel_destroy(tl);
    if (xs != NULL) xdg_surface_destroy(xs);
    if (surf != NULL) wl_surface_destroy(surf);
    if (mgr != NULL) zwlr_foreign_toplevel_manager_v1_destroy(mgr);
    if (list != NULL) ext_foreign_toplevel_list_v1_destroy(list);
    dh_close(&c);
    return rc == 1 ? 1 : 0;
}

/* --- transient-seat capability/version regression ------------------------- */

typedef struct DhTseat {
    int ready, denied, have_name, have_caps;
    uint32_t global_name, caps;
    char name[64];
} DhTseat;

static void dh_tseat_ready(void *data, struct ext_transient_seat_v1 *ts,
                           uint32_t global_name) {
    (void)ts;
    DhTseat *t = data;
    t->global_name = global_name;
    t->ready = 1;
}
static void dh_tseat_denied(void *data, struct ext_transient_seat_v1 *ts) {
    (void)ts;
    ((DhTseat *)data)->denied = 1;
}
static const struct ext_transient_seat_v1_listener dh_tseat_listener = {
    .ready = dh_tseat_ready,
    .denied = dh_tseat_denied,
};

typedef struct DhSeatInfo {
    int have_caps, have_name;
    uint32_t caps;
    char name[64];
} DhSeatInfo;

static void dh_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)seat;
    DhSeatInfo *s = data;
    s->caps = caps;
    s->have_caps = 1;
}
static void dh_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)seat;
    DhSeatInfo *s = data;
    snprintf(s->name, sizeof s->name, "%s", name != NULL ? name : "");
    s->have_name = 1;
}
static const struct wl_seat_listener dh_seat_listener = {
    .capabilities = dh_seat_caps,
    .name = dh_seat_name,
};

static int dh_transient_error_case(WmwlHost *h, int keyboard) {
    DhClient c;
    if (!dh_open(h, &c)) return 0;
    int ok = 0;
    struct ext_transient_seat_manager_v1 *mgr = dh_bind(
        &c, c.transient_manager_name, &ext_transient_seat_manager_v1_interface,
        1u);
    struct ext_transient_seat_v1 *ts = NULL;
    struct wl_seat *seat = NULL;
    if (mgr == NULL) goto out;
    ts = ext_transient_seat_manager_v1_create(mgr);
    if (ts == NULL) goto out;
    DhTseat t;
    memset(&t, 0, sizeof t);
    ext_transient_seat_v1_add_listener(ts, &dh_tseat_listener, &t);
    if (!dh_pump(&c, 8) || !t.ready || t.global_name == 0u) goto out;
    seat = wl_registry_bind(c.registry, t.global_name, &wl_seat_interface, 5u);
    if (seat == NULL) goto out;
    DhSeatInfo info;
    memset(&info, 0, sizeof info);
    wl_seat_add_listener(seat, &dh_seat_listener, &info);
    if (!dh_pump(&c, 6) || !info.have_caps || info.caps != 0u) goto out;
    if (keyboard) (void)wl_seat_get_keyboard(seat);
    else (void)wl_seat_get_touch(seat);
    ok = dh_expect_error(&c, &wl_seat_interface,
                         WL_SEAT_ERROR_MISSING_CAPABILITY);
out:
    (void)seat;
    (void)ts;
    (void)mgr;
    dh_close(&c);
    return ok;
}

int32_t wmwl_test_desktop_host_transient(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DhClient c;
    if (!dh_open(h, &c)) return 0;
    struct ext_transient_seat_manager_v1 *mgr = dh_bind(
        &c, c.transient_manager_name, &ext_transient_seat_manager_v1_interface,
        1u);
    struct ext_transient_seat_v1 *ts1 = NULL, *ts2 = NULL;
    struct wl_seat *s1 = NULL, *s2 = NULL;
    if (mgr == NULL) goto out;
    /* First handle at wl_seat v1: capabilities announced, no name event. */
    DhTseat t1;
    memset(&t1, 0, sizeof t1);
    ts1 = ext_transient_seat_manager_v1_create(mgr);
    if (ts1 == NULL) goto out;
    ext_transient_seat_v1_add_listener(ts1, &dh_tseat_listener, &t1);
    if (!dh_pump(&c, 8) || !t1.ready || t1.denied || t1.global_name == 0u)
        goto out;
    s1 = wl_registry_bind(c.registry, t1.global_name, &wl_seat_interface, 1u);
    if (s1 == NULL) goto out;
    DhSeatInfo i1;
    memset(&i1, 0, sizeof i1);
    wl_seat_add_listener(s1, &dh_seat_listener, &i1);
    if (!dh_pump(&c, 6) || !i1.have_caps || i1.caps != 0u || i1.have_name)
        goto out;
    /* Second handle at wl_seat v2 receives the cookie-formatted name. */
    DhTseat t2;
    memset(&t2, 0, sizeof t2);
    ts2 = ext_transient_seat_manager_v1_create(mgr);
    if (ts2 == NULL) goto out;
    ext_transient_seat_v1_add_listener(ts2, &dh_tseat_listener, &t2);
    if (!dh_pump(&c, 8) || !t2.ready || t2.denied || t2.global_name == 0u)
        goto out;
    s2 = wl_registry_bind(c.registry, t2.global_name, &wl_seat_interface, 2u);
    if (s2 == NULL) goto out;
    DhSeatInfo i2;
    memset(&i2, 0, sizeof i2);
    wl_seat_add_listener(s2, &dh_seat_listener, &i2);
    if (!dh_pump(&c, 6) || !i2.have_caps || i2.caps != 0u ||
        !i2.have_name || strcmp(i2.name, "transient-seat-2") != 0) goto out;
    /* Destroying the first handle removes its global. */
    ext_transient_seat_v1_destroy(ts1);
    ts1 = NULL;
    if (!dh_pump(&c, 8)) goto out;
    int removed = 0;
    for (int i = 0; i < c.removed_count; i++)
        if (c.removed[i] == t1.global_name) removed = 1;
    if (!removed) goto out;
    wl_seat_destroy(s1);
    s1 = NULL;
    if (!dh_pump(&c, 4)) goto out;
    rc = 1;
out:
    if (s1 != NULL) wl_seat_release(s1);
    if (s2 != NULL) wl_seat_release(s2);
    if (ts1 != NULL) ext_transient_seat_v1_destroy(ts1);
    if (ts2 != NULL) ext_transient_seat_v1_destroy(ts2);
    if (mgr != NULL) ext_transient_seat_manager_v1_destroy(mgr);
    dh_close(&c);
    if (rc != 1) return 0;
    /* Inert seat get_keyboard/get_touch raise missing_capability. */
    if (!dh_transient_error_case(h, 1)) return 0;
    if (!dh_transient_error_case(h, 0)) return 0;
    return 1;
}
