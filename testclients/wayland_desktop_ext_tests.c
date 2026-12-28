/*
 * wayland_desktop_ext_tests.c - native protocol regression clients for the
 * desktop extension transitions in wayland_desktop_ext.c and
 * backend/wayland/desktop/desktop_ext_lifecycle.blood. Test-only; not linked into the WM.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "wayland-client.h"
#include "../instantwm/protocols/xdg-shell-client-protocol.h"
#include "../instantwm/protocols/xdg-toplevel-drag-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-foreign-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-foreign-unstable-v2-client-protocol.h"
#include "../instantwm/protocols/tearing-control-v1-client-protocol.h"
#include "../instantwm/protocols/fifo-v1-client-protocol.h"
#include "../instantwm/protocols/commit-timing-v1-client-protocol.h"

#define DE_MAX_GLOBALS 128
#define DE_NAME_MAX 80

typedef struct DeClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *xdg;
    int alive;
    int seen_count;
    char seen_name[DE_MAX_GLOBALS][DE_NAME_MAX];
    uint32_t seen_name_id[DE_MAX_GLOBALS];
    uint32_t seen_version[DE_MAX_GLOBALS];
} DeClient;

static int de_pump(DeClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive) return 0;
    for (int i = 0; i < rounds; i++) {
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

static int de_pump_wait(DeClient *c, int timeout_ms) {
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

static void de_registry_global(void *data, struct wl_registry *reg,
                               uint32_t name, const char *iface, uint32_t version) {
    DeClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < DE_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], DE_NAME_MAX, "%s", iface);
        c->seen_name_id[c->seen_count] = name;
        c->seen_version[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   version < 5u ? version : 5u);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
    }
}

static void de_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener de_registry_listener = {
    .global = de_registry_global,
    .global_remove = de_registry_remove,
};

static int de_open(WmwlHost *h, uint64_t handle, DeClient *c) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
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
    wl_registry_add_listener(c->registry, &de_registry_listener, c);
    de_pump(c, 6);
    return c->alive;
}

static void de_close(DeClient *c) {
    if (c == NULL) return;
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

static void *de_bind(DeClient *c, const char *name, const struct wl_interface *iface,
                     uint32_t max_version) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], name) != 0) continue;
        uint32_t v = c->seen_version[i];
        if (max_version != 0u && v > max_version) v = max_version;
        return wl_registry_bind(c->registry, c->seen_name_id[i], iface, v);
    }
    return NULL;
}

static int de_expect_error(DeClient *c, const struct wl_interface *iface,
                           uint32_t want_code) {
    for (int i = 0; i < 14; i++) {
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
    uint32_t code = wl_display_get_protocol_error(
        c->display, &got_iface, &got_id);
    return code == want_code && got_iface == iface;
}

/* --- shared memory + mapped toplevel helper ------------------------------- */

typedef struct DeTop {
    DeClient *c;
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    uint32_t win;
    int configured;
    int mapped;
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int fd;
} DeTop;

static void de_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    DeTop *t = data;
    xdg_surface_ack_configure(xs, serial);
    t->configured = 1;
}

static const struct xdg_surface_listener de_xs_listener = {
    .configure = de_xs_configure,
};

static void de_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                            struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void de_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void de_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void de_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}

static const struct xdg_toplevel_listener de_tl_listener = {
    .configure = de_tl_configure,
    .close = de_tl_close,
    .configure_bounds = de_tl_bounds,
    .wm_capabilities = de_tl_caps,
};

static void de_wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener de_wm_listener = {
    .ping = de_wm_ping,
};

static int de_shm_create(DeClient *c, DeTop *t, int32_t w, int32_t h, uint32_t argb) {
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("instantwm-de-shm", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
        data[i * 4u + 0] = (uint8_t)(argb & 0xFFu);
        data[i * 4u + 1] = (uint8_t)((argb >> 8) & 0xFFu);
        data[i * 4u + 2] = (uint8_t)((argb >> 16) & 0xFFu);
        data[i * 4u + 3] = (uint8_t)((argb >> 24) & 0xFFu);
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return 0; }
    t->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    t->data = data;
    t->size = size;
    t->fd = fd;
    return t->buffer != NULL;
}

static void de_shm_destroy(DeTop *t) {
    if (t->buffer != NULL) wl_buffer_destroy(t->buffer);
    if (t->data != NULL && t->size > 0) munmap(t->data, t->size);
    if (t->fd >= 0) close(t->fd);
    t->buffer = NULL;
    t->data = NULL;
    t->size = 0;
    t->fd = -1;
}

static int de_wait_map(WmwlHost *h, uint32_t *win) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { *win = ev.win; return 1; }
    }
    return 0;
}

static int de_top_create(DeClient *c, DeTop *t, const char *title,
                         int32_t x, int32_t y, int32_t w, int32_t ht, uint32_t argb) {
    memset(t, 0, sizeof *t);
    t->c = c;
    t->fd = -1;
    if (c->compositor == NULL || c->xdg == NULL || c->shm == NULL) return 0;
    xdg_wm_base_add_listener(c->xdg, &de_wm_listener, c);
    t->surface = wl_compositor_create_surface(c->compositor);
    t->xs = xdg_wm_base_get_xdg_surface(c->xdg, t->surface);
    xdg_surface_add_listener(t->xs, &de_xs_listener, t);
    t->tl = xdg_surface_get_toplevel(t->xs);
    xdg_toplevel_add_listener(t->tl, &de_tl_listener, t);
    if (title != NULL) xdg_toplevel_set_title(t->tl, title);
    wl_surface_commit(t->surface);
    de_pump(c, 4);
    if (!de_wait_map(c->host, &t->win)) return 0;
    if (!wmwl_configure(c->handle, t->win, x, y, w, ht)) return 0;
    if (!wmwl_map(c->handle, t->win)) return 0;
    de_pump(c, 4);
    if (!de_shm_create(c, t, w, ht, argb)) return 0;
    wl_surface_attach(t->surface, t->buffer, 0, 0);
    wl_surface_damage(t->surface, 0, 0, w, ht);
    wl_surface_commit(t->surface);
    de_pump(c, 4);
    t->mapped = 1;
    return 1;
}

static void de_top_destroy(DeTop *t) {
    if (t == NULL) return;
    if (t->tl != NULL) xdg_toplevel_destroy(t->tl);
    if (t->xs != NULL) xdg_surface_destroy(t->xs);
    if (t->surface != NULL) wl_surface_destroy(t->surface);
    de_shm_destroy(t);
    t->tl = NULL;
    t->xs = NULL;
    t->surface = NULL;
    t->mapped = 0;
}

/* --- no-op data source/device listeners ----------------------------------- */

static void de_ds_target(void *d, struct wl_data_source *s, const char *mime) {
    (void)d; (void)s; (void)mime;
}
static void de_ds_send(void *d, struct wl_data_source *s, const char *mime, int32_t fd) {
    (void)d; (void)s; (void)mime;
    if (fd >= 0) close(fd);
}
static void de_ds_cancelled(void *d, struct wl_data_source *s) { (void)d; (void)s; }
static void de_ds_drop(void *d, struct wl_data_source *s) { (void)d; (void)s; }
static void de_ds_finished(void *d, struct wl_data_source *s) { (void)d; (void)s; }
static void de_ds_action(void *d, struct wl_data_source *s, uint32_t a) {
    (void)d; (void)s; (void)a;
}
static const struct wl_data_source_listener de_ds_listener = {
    .target = de_ds_target,
    .send = de_ds_send,
    .cancelled = de_ds_cancelled,
    .dnd_drop_performed = de_ds_drop,
    .dnd_finished = de_ds_finished,
    .action = de_ds_action,
};

static void de_dd_offer(void *d, struct wl_data_device *dd, struct wl_data_offer *o) {
    (void)d; (void)dd;
    if (o != NULL) wl_data_offer_destroy(o);
}
static void de_dd_enter(void *d, struct wl_data_device *dd, uint32_t serial,
                        struct wl_surface *s, wl_fixed_t x, wl_fixed_t y,
                        struct wl_data_offer *o) {
    (void)d; (void)dd; (void)serial; (void)s; (void)x; (void)y; (void)o;
}
static void de_dd_leave(void *d, struct wl_data_device *dd) { (void)d; (void)dd; }
static void de_dd_motion(void *d, struct wl_data_device *dd, uint32_t t,
                         wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)dd; (void)t; (void)x; (void)y;
}
static void de_dd_drop(void *d, struct wl_data_device *dd) { (void)d; (void)dd; }
static void de_dd_selection(void *d, struct wl_data_device *dd, struct wl_data_offer *o) {
    (void)d; (void)dd;
    if (o != NULL) wl_data_offer_destroy(o);
}
static const struct wl_data_device_listener de_dd_listener = {
    .data_offer = de_dd_offer,
    .enter = de_dd_enter,
    .leave = de_dd_leave,
    .motion = de_dd_motion,
    .drop = de_dd_drop,
    .selection = de_dd_selection,
};

/* --- WM handshake event helpers ------------------------------------------- */

static int de_count_cancel(WmwlHost *h, uint32_t win) {
    int count = 0;
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind == WM_EVENT_BUTTON_RELEASE && ev.win == win &&
            ev.code == WM_XDG_DRAG_CANCEL_CODE) {
            count++;
        }
    }
    return count;
}

static int de_find_drag_start(WmwlHost *h, uint32_t win, int32_t *ox, int32_t *oy) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == WM_EVENT_CLIENT_MESSAGE && ev.win == win &&
            ev.data[0] == 7 && ev.data[1] == 0x100) {
            if (ox != NULL) *ox = ev.x;
            if (oy != NULL) *oy = ev.y;
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* xdg-toplevel-drag regressions                                             */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_desktop_ext_drag(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int stage = 0;

    /* 1. Selection source cannot be reserved for a toplevel drag. */
    stage = 1;
    {
        DeClient c;
        memset(&c, 0, sizeof c);
        if (!de_open(h, handle, &c)) return 0;
        int ok = 0;
        struct wl_data_device_manager *ddm = de_bind(
            &c, "wl_data_device_manager", &wl_data_device_manager_interface, 3);
        struct xdg_toplevel_drag_manager_v1 *mgr = de_bind(
            &c, "xdg_toplevel_drag_manager_v1",
            &xdg_toplevel_drag_manager_v1_interface, 1);
        if (ddm != NULL && mgr != NULL && c.seat != NULL) {
            struct wl_data_device *dev = wl_data_device_manager_get_data_device(
                ddm, c.seat);
            wl_data_device_add_listener(dev, &de_dd_listener, NULL);
            struct wl_data_source *src =
                wl_data_device_manager_create_data_source(ddm);
            wl_data_device_set_selection(dev, src, 1u);
            de_pump(&c, 3);
            (void)xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
            ok = de_expect_error(&c, &xdg_toplevel_drag_manager_v1_interface,
                                 XDG_TOPLEVEL_DRAG_MANAGER_V1_ERROR_INVALID_SOURCE);
        }
        de_close(&c);
        if (!ok) goto out;
    }

    /* 2. An already active drag source is also rejected. */
    stage = 2;
    {
        DeClient c;
        memset(&c, 0, sizeof c);
        if (!de_open(h, handle, &c)) return 0;
        int ok = 0;
        struct wl_data_device_manager *ddm = de_bind(
            &c, "wl_data_device_manager", &wl_data_device_manager_interface, 3);
        struct xdg_toplevel_drag_manager_v1 *mgr = de_bind(
            &c, "xdg_toplevel_drag_manager_v1",
            &xdg_toplevel_drag_manager_v1_interface, 1);
        if (ddm != NULL && mgr != NULL && c.seat != NULL && c.compositor != NULL) {
            struct wl_surface *s = wl_compositor_create_surface(c.compositor);
            struct wl_data_device *dev = wl_data_device_manager_get_data_device(
                ddm, c.seat);
            wl_data_device_add_listener(dev, &de_dd_listener, NULL);
            struct wl_data_source *src =
                wl_data_device_manager_create_data_source(ddm);
            wl_data_source_add_listener(src, &de_ds_listener, NULL);
            wl_data_source_offer(src, "text/plain");
            wl_data_device_start_drag(dev, src, s, NULL, 1u);
            de_pump(&c, 4);
            (void)xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
            ok = de_expect_error(&c, &xdg_toplevel_drag_manager_v1_interface,
                                 XDG_TOPLEVEL_DRAG_MANAGER_V1_ERROR_INVALID_SOURCE);
            wl_surface_destroy(s);
        }
        de_close(&c);
        if (!ok) goto out;
    }

    /* 3. Unmapping an attached toplevel while WM-owned cancels once. */
    stage = 3;
    {
        if (!wmwl_toplevel_drag_enable(handle, 1)) return 0;
        DeClient a;
        memset(&a, 0, sizeof a);
        DeTop top;
        memset(&top, 0, sizeof top);
        top.fd = -1;
        if (!de_open(h, handle, &a)) return 0;
        int ok = 0;
        if (de_top_create(&a, &top, "de-cancel", 40, 60, 120, 90, 0xFF667788u)) {
            struct wl_data_device_manager *ddm = de_bind(
                &a, "wl_data_device_manager", &wl_data_device_manager_interface, 3);
            struct xdg_toplevel_drag_manager_v1 *mgr = de_bind(
                &a, "xdg_toplevel_drag_manager_v1",
                &xdg_toplevel_drag_manager_v1_interface, 1);
            if (ddm != NULL && mgr != NULL && a.seat != NULL) {
                struct wl_data_device *dev = wl_data_device_manager_get_data_device(
                    ddm, a.seat);
                wl_data_device_add_listener(dev, &de_dd_listener, NULL);
                struct wl_data_source *src =
                    wl_data_device_manager_create_data_source(ddm);
                wl_data_source_add_listener(src, &de_ds_listener, NULL);
                wl_data_source_offer(src, "text/plain");
                struct xdg_toplevel_drag_v1 *drag =
                    xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
                xdg_toplevel_drag_v1_attach(drag, top.tl, 10, 20);
                wl_data_device_start_drag(dev, src, top.surface, NULL, 1u);
                de_pump(&a, 4);
                if (de_find_drag_start(h, top.win, NULL, NULL)) {
                    if (wmwl_unmap(handle, top.win)) {
                        de_pump(&a, 2);
                        int c1 = de_count_cancel(h, top.win);
                        /* Closing the client destroys the source; the
                         * toplevel is already detached and must not cancel
                         * a second time. */
                        de_shm_destroy(&top);
                        de_close(&a);
                        int c2 = de_count_cancel(h, top.win);
                        if (c1 == 1 && c2 == 0) ok = 1;
                        memset(&a, 0, sizeof a);
                        top.tl = NULL; top.xs = NULL; top.surface = NULL;
                    }
                }
            }
        }
        if (a.display != NULL) {
            de_top_destroy(&top);
            de_close(&a);
        }
        (void)wmwl_toplevel_drag_enable(handle, 0);
        if (!ok) goto out;
    }

    /* 4. Source destruction while notified also cancels once. */
    stage = 4;
    {
        if (!wmwl_toplevel_drag_enable(handle, 1)) return 0;
        DeClient a;
        memset(&a, 0, sizeof a);
        DeTop top;
        memset(&top, 0, sizeof top);
        top.fd = -1;
        if (!de_open(h, handle, &a)) return 0;
        int ok = 0;
        if (de_top_create(&a, &top, "de-src-gone", 40, 60, 120, 90, 0xFF667788u)) {
            struct wl_data_device_manager *ddm = de_bind(
                &a, "wl_data_device_manager", &wl_data_device_manager_interface, 3);
            struct xdg_toplevel_drag_manager_v1 *mgr = de_bind(
                &a, "xdg_toplevel_drag_manager_v1",
                &xdg_toplevel_drag_manager_v1_interface, 1);
            if (ddm != NULL && mgr != NULL && a.seat != NULL) {
                struct wl_data_device *dev = wl_data_device_manager_get_data_device(
                    ddm, a.seat);
                wl_data_device_add_listener(dev, &de_dd_listener, NULL);
                struct wl_data_source *src =
                    wl_data_device_manager_create_data_source(ddm);
                wl_data_source_add_listener(src, &de_ds_listener, NULL);
                wl_data_source_offer(src, "text/plain");
                struct xdg_toplevel_drag_v1 *drag =
                    xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
                xdg_toplevel_drag_v1_attach(drag, top.tl, 10, 20);
                wl_data_device_start_drag(dev, src, top.surface, NULL, 1u);
                de_pump(&a, 4);
                if (de_find_drag_start(h, top.win, NULL, NULL)) {
                    wl_data_source_destroy(src);
                    de_pump(&a, 4);
                    int c1 = de_count_cancel(h, top.win);
                    de_pump(&a, 2);
                    int c2 = de_count_cancel(h, top.win);
                    if (c1 == 1 && c2 == 0) ok = 1;
                }
            }
        }
        de_top_destroy(&top);
        de_close(&a);
        (void)wmwl_toplevel_drag_enable(handle, 0);
        if (!ok) goto out;
    }

    /* 5. WM ack mode 0 (host direct) resumes pointer-following geometry. */
    stage = 5;
    {
        if (!wmwl_toplevel_drag_enable(handle, 1)) return 0;
        DeClient a;
        memset(&a, 0, sizeof a);
        DeTop top;
        memset(&top, 0, sizeof top);
        top.fd = -1;
        if (!de_open(h, handle, &a)) return 0;
        int ok = 0;
        if (de_top_create(&a, &top, "de-ack0", 40, 60, 120, 90, 0xFF667788u)) {
            struct wl_data_device_manager *ddm = de_bind(
                &a, "wl_data_device_manager", &wl_data_device_manager_interface, 3);
            struct xdg_toplevel_drag_manager_v1 *mgr = de_bind(
                &a, "xdg_toplevel_drag_manager_v1",
                &xdg_toplevel_drag_manager_v1_interface, 1);
            if (ddm != NULL && mgr != NULL && a.seat != NULL) {
                struct wl_data_device *dev = wl_data_device_manager_get_data_device(
                    ddm, a.seat);
                wl_data_device_add_listener(dev, &de_dd_listener, NULL);
                struct wl_data_source *src =
                    wl_data_device_manager_create_data_source(ddm);
                wl_data_source_add_listener(src, &de_ds_listener, NULL);
                wl_data_source_offer(src, "text/plain");
                struct xdg_toplevel_drag_v1 *drag =
                    xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
                xdg_toplevel_drag_v1_attach(drag, top.tl, 10, 20);
                wl_data_device_start_drag(dev, src, top.surface, NULL, 1u);
                de_pump(&a, 4);
                int32_t ox = -1, oy = -1;
                if (de_find_drag_start(h, top.win, &ox, &oy) &&
                    ox == 10 && oy == 20 &&
                    wmwl_toplevel_drag_ack(handle, 0)) {
                    wmwl_test_inject_pointer(handle, 150, 150, 0u, 0);
                    de_pump(&a, 4);
                    WmwlSurface *s = surface_by_id(h, top.win);
                    if (s != NULL && s->sx == 140 && s->sy == 130) ok = 1;
                }
            }
        }
        de_top_destroy(&top);
        de_close(&a);
        (void)wmwl_toplevel_drag_enable(handle, 0);
        if (!ok) goto out;
    }
    rc = 1;
out:
    if (rc != 1) {
        fprintf(stderr, "instantwm[test]: desktop-ext drag failed at stage %d\n", stage);
    }
    return rc;
}

/* ------------------------------------------------------------------------- */
/* xdg-foreign regressions                                                   */
/* ------------------------------------------------------------------------- */

typedef struct DeForeignExport {
    int got;
    char handle[64];
} DeForeignExport;

static void de_foreign_handle(void *data, struct zxdg_exported_v1 *e, const char *h) {
    (void)e;
    DeForeignExport *f = data;
    snprintf(f->handle, sizeof f->handle, "%s", h != NULL ? h : "");
    f->got = 1;
}
static const struct zxdg_exported_v1_listener de_exported_v1_listener = {
    .handle = de_foreign_handle,
};
static void de_foreign_handle_v2(void *data, struct zxdg_exported_v2 *e, const char *h) {
    (void)e;
    DeForeignExport *f = data;
    snprintf(f->handle, sizeof f->handle, "%s", h != NULL ? h : "");
    f->got = 1;
}
static const struct zxdg_exported_v2_listener de_exported_v2_listener = {
    .handle = de_foreign_handle_v2,
};

typedef struct DeForeignImport {
    int destroyed;
} DeForeignImport;

static void de_imported_destroyed(void *data, struct zxdg_imported_v1 *i) {
    (void)i;
    ((DeForeignImport *)data)->destroyed++;
}
static const struct zxdg_imported_v1_listener de_imported_v1_listener = {
    .destroyed = de_imported_destroyed,
};
static void de_imported_destroyed_v2(void *data, struct zxdg_imported_v2 *i) {
    (void)i;
    ((DeForeignImport *)data)->destroyed++;
}
static const struct zxdg_imported_v2_listener de_imported_v2_listener = {
    .destroyed = de_imported_destroyed_v2,
};

static uint32_t de_props_parent(uint64_t handle, uint32_t win) {
    WmwlProps props;
    if (!wmwl_read_props(handle, win, &props)) return 0u;
    return props.parent;
}

int32_t wmwl_test_desktop_ext_foreign(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int stage = 0;

    /* 1. Destroying an exported v2 handle invalidates existing imports and
     * rejects later imports with invalid_surface. */
    stage = 1;
    {
        DeClient a, b;
        memset(&a, 0, sizeof a);
        memset(&b, 0, sizeof b);
        DeTop ta, tb;
        memset(&ta, 0, sizeof ta); ta.fd = -1;
        memset(&tb, 0, sizeof tb); tb.fd = -1;
        struct zxdg_exported_v2 *exp = NULL;
        struct zxdg_imported_v2 *imp = NULL;
        int ok = 0;
        if (de_open(h, handle, &a) && de_open(h, handle, &b) &&
            de_top_create(&a, &ta, "de-foreign-a", 20, 20, 100, 80, 0xFF112233u) &&
            de_top_create(&b, &tb, "de-foreign-b", 140, 20, 100, 80, 0xFF445566u)) {
            struct zxdg_exporter_v2 *exporter = de_bind(
                &a, "zxdg_exporter_v2", &zxdg_exporter_v2_interface, 1);
            struct zxdg_importer_v2 *importer = de_bind(
                &b, "zxdg_importer_v2", &zxdg_importer_v2_interface, 1);
            DeForeignExport ef;
            memset(&ef, 0, sizeof ef);
            DeForeignImport im;
            memset(&im, 0, sizeof im);
            if (exporter != NULL && importer != NULL) {
                exp = zxdg_exporter_v2_export_toplevel(exporter, ta.surface);
                zxdg_exported_v2_add_listener(exp, &de_exported_v2_listener, &ef);
                de_pump(&a, 6);
                if (ef.got && ef.handle[0] != 0) {
                    imp = zxdg_importer_v2_import_toplevel(importer, ef.handle);
                    zxdg_imported_v2_add_listener(imp, &de_imported_v2_listener, &im);
                    zxdg_imported_v2_set_parent_of(imp, tb.surface);
                    de_pump(&b, 6);
                    if (de_props_parent(handle, tb.win) == ta.win) {
                        zxdg_exported_v2_destroy(exp);
                        exp = NULL;
                        de_pump(&a, 4);
                        de_pump(&b, 10);
                        if (im.destroyed == 1) {
                            zxdg_imported_v2_set_parent_of(imp, tb.surface);
                            de_pump(&b, 4);
                            int clean = wl_display_get_error(b.display) == 0;
                            zxdg_imported_v2_destroy(imp);
                            imp = NULL;
                            de_pump(&b, 2);
                            if (clean && wl_display_get_error(b.display) == 0) {
                                /* A fresh importer sees the revoked handle. */
                                DeClient c;
                                memset(&c, 0, sizeof c);
                                if (de_open(h, handle, &c)) {
                                    struct zxdg_importer_v2 *imp2 = de_bind(
                                        &c, "zxdg_importer_v2",
                                        &zxdg_importer_v2_interface, 1);
                                    if (imp2 != NULL) {
                                        (void)zxdg_importer_v2_import_toplevel(
                                            imp2, ef.handle);
                                        if (de_expect_error(
                                                &c, &zxdg_importer_v2_interface, 0u)) {
                                            ok = 1;
                                        }
                                    }
                                    de_close(&c);
                                }
                            }
                        }
                    }
                }
                if (imp != NULL) zxdg_imported_v2_destroy(imp);
                if (exp != NULL) zxdg_exported_v2_destroy(exp);
                zxdg_importer_v2_destroy(importer);
                zxdg_exporter_v2_destroy(exporter);
            }
        }
        de_top_destroy(&ta);
        de_top_destroy(&tb);
        de_close(&a);
        de_close(&b);
        if (!ok) goto out;
    }

    /* 2. Destroying the exported surface also revokes the handle. */
    stage = 2;
    {
        DeClient a, b;
        memset(&a, 0, sizeof a);
        memset(&b, 0, sizeof b);
        DeTop ta, tb;
        memset(&ta, 0, sizeof ta); ta.fd = -1;
        memset(&tb, 0, sizeof tb); tb.fd = -1;
        struct zxdg_exported_v2 *exp = NULL;
        struct zxdg_imported_v2 *imp = NULL;
        int ok = 0;
        if (de_open(h, handle, &a) && de_open(h, handle, &b) &&
            de_top_create(&a, &ta, "de-foreign-sa", 20, 20, 100, 80, 0xFF112233u) &&
            de_top_create(&b, &tb, "de-foreign-sb", 140, 20, 100, 80, 0xFF445566u)) {
            struct zxdg_exporter_v2 *exporter = de_bind(
                &a, "zxdg_exporter_v2", &zxdg_exporter_v2_interface, 1);
            struct zxdg_importer_v2 *importer = de_bind(
                &b, "zxdg_importer_v2", &zxdg_importer_v2_interface, 1);
            DeForeignExport ef;
            memset(&ef, 0, sizeof ef);
            DeForeignImport im;
            memset(&im, 0, sizeof im);
            if (exporter != NULL && importer != NULL) {
                exp = zxdg_exporter_v2_export_toplevel(exporter, ta.surface);
                zxdg_exported_v2_add_listener(exp, &de_exported_v2_listener, &ef);
                de_pump(&a, 6);
                if (ef.got && ef.handle[0] != 0) {
                    imp = zxdg_importer_v2_import_toplevel(importer, ef.handle);
                    zxdg_imported_v2_add_listener(imp, &de_imported_v2_listener, &im);
                    de_pump(&b, 6);
                    xdg_toplevel_destroy(ta.tl);
                    xdg_surface_destroy(ta.xs);
                    ta.tl = NULL;
                    ta.xs = NULL;
                    wl_surface_destroy(ta.surface);
                    ta.surface = NULL;
                    de_shm_destroy(&ta);
                    de_pump(&a, 4);
                    de_pump(&b, 10);
                    if (im.destroyed == 1) {
                        zxdg_imported_v2_destroy(imp);
                        imp = NULL;
                        de_pump(&b, 2);
                        DeClient c;
                        memset(&c, 0, sizeof c);
                        if (de_open(h, handle, &c)) {
                            struct zxdg_importer_v2 *imp2 = de_bind(
                                &c, "zxdg_importer_v2",
                                &zxdg_importer_v2_interface, 1);
                            if (imp2 != NULL) {
                                (void)zxdg_importer_v2_import_toplevel(
                                    imp2, ef.handle);
                                if (de_expect_error(
                                        &c, &zxdg_importer_v2_interface, 0u)) {
                                    ok = 1;
                                }
                            }
                            de_close(&c);
                        }
                    }
                }
                if (imp != NULL) zxdg_imported_v2_destroy(imp);
                if (exp != NULL) zxdg_exported_v2_destroy(exp);
                zxdg_importer_v2_destroy(importer);
                zxdg_exporter_v2_destroy(exporter);
            }
        }
        de_top_destroy(&ta);
        de_top_destroy(&tb);
        de_close(&a);
        de_close(&b);
        if (!ok) goto out;
    }

    /* 3. v1 unknown/stale handles stay inert without protocol error. */
    stage = 3;
    {
        DeClient e;
        memset(&e, 0, sizeof e);
        DeTop te;
        memset(&te, 0, sizeof te); te.fd = -1;
        struct zxdg_exported_v1 *exp = NULL;
        struct zxdg_imported_v1 *imp = NULL;
        int ok = 0;
        if (de_open(h, handle, &e) &&
            de_top_create(&e, &te, "de-foreign-v1", 20, 20, 100, 80, 0xFF778899u)) {
            struct zxdg_exporter_v1 *exporter = de_bind(
                &e, "zxdg_exporter_v1", &zxdg_exporter_v1_interface, 1);
            struct zxdg_importer_v1 *importer = de_bind(
                &e, "zxdg_importer_v1", &zxdg_importer_v1_interface, 1);
            DeForeignExport ef;
            memset(&ef, 0, sizeof ef);
            DeForeignImport im;
            memset(&im, 0, sizeof im);
            if (exporter != NULL && importer != NULL) {
                exp = zxdg_exporter_v1_export(exporter, te.surface);
                zxdg_exported_v1_add_listener(exp, &de_exported_v1_listener, &ef);
                de_pump(&e, 6);
                if (ef.got && ef.handle[0] != 0) {
                    zxdg_exported_v1_destroy(exp);
                    exp = NULL;
                    de_pump(&e, 4);
                    imp = zxdg_importer_v1_import(importer, ef.handle);
                    zxdg_imported_v1_add_listener(imp, &de_imported_v1_listener, &im);
                    zxdg_imported_v1_set_parent_of(imp, te.surface);
                    de_pump(&e, 6);
                    int clean = wl_display_get_error(e.display) == 0;
                    if (clean && de_props_parent(handle, te.win) == 0u) {
                        zxdg_imported_v1_destroy(imp);
                        imp = NULL;
                        de_pump(&e, 2);
                        imp = zxdg_importer_v1_import(importer, "unknown-handle");
                        zxdg_imported_v1_add_listener(imp, &de_imported_v1_listener, &im);
                        zxdg_imported_v1_set_parent_of(imp, te.surface);
                        de_pump(&e, 6);
                        if (wl_display_get_error(e.display) == 0 &&
                            de_props_parent(handle, te.win) == 0u) {
                            ok = 1;
                        }
                    }
                }
                if (imp != NULL) zxdg_imported_v1_destroy(imp);
                if (exp != NULL) zxdg_exported_v1_destroy(exp);
                zxdg_importer_v1_destroy(importer);
                zxdg_exporter_v1_destroy(exporter);
            }
        }
        de_top_destroy(&te);
        de_close(&e);
        if (!ok) goto out;
    }
    rc = 1;
out:
    if (rc != 1) {
        fprintf(stderr, "instantwm[test]: desktop-ext foreign failed at stage %d\n", stage);
    }
    return rc;
}

/* ------------------------------------------------------------------------- */
/* tearing + fifo/commit-timing surface transitions                          */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_desktop_ext_surface(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int stage = 0;
    DeClient c;
    memset(&c, 0, sizeof c);
    DeTop top;
    memset(&top, 0, sizeof top); top.fd = -1;
    if (!de_open(h, handle, &c)) return 0;
    int ok = 0;
    if (de_top_create(&c, &top, "de-surface", 0, 0, 64, 64, 0xFF204060u)) {
        WmwlSurface *s = surface_by_id(h, top.win);
        if (s != NULL) {
            struct wp_tearing_control_manager_v1 *tcm = de_bind(
                &c, "wp_tearing_control_manager_v1",
                &wp_tearing_control_manager_v1_interface, 1);
            struct wp_fifo_manager_v1 *fm = de_bind(
                &c, "wp_fifo_manager_v1", &wp_fifo_manager_v1_interface, 1);
            struct wp_commit_timing_manager_v1 *ctm = de_bind(
                &c, "wp_commit_timing_manager_v1",
                &wp_commit_timing_manager_v1_interface, 1);
            stage = 1;
            if (tcm != NULL && fm != NULL && ctm != NULL) {
                struct wp_tearing_control_v1 *tc =
                    wp_tearing_control_manager_v1_get_tearing_control(tcm, top.surface);
                wp_tearing_control_v1_set_presentation_hint(
                    tc, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
                de_pump(&c, 3);
                ok = h->tearing_async == 1 && s->tearing_hint == 1u;
                wp_tearing_control_v1_set_presentation_hint(
                    tc, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC);
                de_pump(&c, 3);
                ok = ok && h->tearing_async == 0 && s->tearing_hint == 0u;
                wp_tearing_control_v1_set_presentation_hint(tc, 7u);
                de_pump(&c, 3);
                ok = ok && h->tearing_async == 0 && s->tearing_hint == 7u;
                wp_tearing_control_v1_destroy(tc);
                de_pump(&c, 3);
                ok = ok && s->tearing_res == NULL && s->tearing_hint == 7u &&
                    h->tearing_async == 0;

                stage = 2;
                struct wp_fifo_v1 *fifo = wp_fifo_manager_v1_get_fifo(fm, top.surface);
                struct wp_commit_timer_v1 *timer =
                    wp_commit_timing_manager_v1_get_timer(ctm, top.surface);
                wp_fifo_v1_set_barrier(fifo);
                wp_fifo_v1_wait_barrier(fifo);
                wp_commit_timer_v1_set_timestamp(timer, 0u, 0u, 0u);
                de_pump(&c, 3);
                ok = ok && s->fifo_set_pending == 1 && s->fifo_wait_pending == 1 &&
                    s->fifo_barrier == 0 && s->timestamp_pending == 1 &&
                    s->pending_deadline == 0u;
                wl_surface_commit(top.surface);
                de_pump(&c, 3);
                ok = ok && s->fifo_barrier == 1 && s->fifo_set_pending == 0 &&
                    s->fifo_wait_pending == 0 && s->timestamp_pending == 0 &&
                    s->commit_timed == 0 && s->commit_time_ns == 0u &&
                    s->commit_waits == 1u;
                surface_ext_presented(s);
                de_pump(&c, 2);
                ok = ok && s->fifo_barrier == 0 && s->commit_waits == 0u;

                stage = 3;
                uint64_t when = now_ns() + 20000000ull;
                uint64_t sec = when / 1000000000ull;
                wp_commit_timer_v1_set_timestamp(timer, (uint32_t)(sec >> 32),
                    (uint32_t)sec, (uint32_t)(when % 1000000000ull));
                wl_surface_commit(top.surface);
                de_pump(&c, 3);
                ok = ok && s->commit_timed == 1 && (s->commit_waits & 2u) != 0u &&
                    s->timestamp_pending == 0;
                for (int i = 0; i < 5 && s->commit_timed; i++) {
                    de_pump_wait(&c, 80);
                }
                ok = ok && s->commit_timed == 0 && s->commit_waits == 0u &&
                    s->commit_time_ns == 0u;
                wp_fifo_v1_destroy(fifo);
                wp_commit_timer_v1_destroy(timer);
                wp_fifo_manager_v1_destroy(fm);
                wp_commit_timing_manager_v1_destroy(ctm);
                wp_tearing_control_manager_v1_destroy(tcm);
            }
        }
    }
    de_top_destroy(&top);
    de_close(&c);
    if (!ok) goto out;

    /* Invalid commit-timestamp still posts the protocol error. */
    stage = 4;
    {
        DeClient e;
        memset(&e, 0, sizeof e);
        int eok = 0;
        if (de_open(h, handle, &e) && e.compositor != NULL) {
            struct wl_surface *surf = wl_compositor_create_surface(e.compositor);
            struct wp_commit_timing_manager_v1 *ctm = de_bind(
                &e, "wp_commit_timing_manager_v1",
                &wp_commit_timing_manager_v1_interface, 1);
            if (ctm != NULL) {
                struct wp_commit_timer_v1 *timer =
                    wp_commit_timing_manager_v1_get_timer(ctm, surf);
                wp_commit_timer_v1_set_timestamp(timer, 0u, 0u, 1000000000u);
                eok = de_expect_error(&e, &wp_commit_timer_v1_interface,
                                      WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP);
                wp_commit_timing_manager_v1_destroy(ctm);
            }
            wl_surface_destroy(surf);
        }
        de_close(&e);
        if (!eok) goto out;
    }
    rc = 1;
out:
    if (rc != 1) {
        fprintf(stderr, "instantwm[test]: desktop-ext surface failed at stage %d\n", stage);
    }
    return rc;
}
