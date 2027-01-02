/*
 * wayland_touch_tests.c - native protocol regression clients for
 * backend/wayland/touch/touch_delivery.blood.
 *
 * These test-only clients open real in-process libwayland connections against
 * the headless host socket and exercise focus locking, native vs pointer
 * emulation fallback, shape/orientation version gating, WM pending delivery,
 * pseudo release codes, surface/lock cancellation and pending ring
 * backpressure. They return 1 on success and 0 on failure; the Blood
 * integration tests assert rc == 1 and never skip on a missing socket.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include <poll.h>

#define TT_MAX_GLOBALS 128
#define TT_NAME 80

typedef struct TtTop {
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    uint32_t win;
    int configured;
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int fd;
    int32_t w, h;
    int shm_active;
} TtTop;

typedef struct TtClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    int seen_count;
    int alive;
    char seen_name[TT_MAX_GLOBALS][TT_NAME];
    uint32_t seen_id[TT_MAX_GLOBALS];
    uint32_t seen_ver[TT_MAX_GLOBALS];
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *xdg;
    uint32_t want_seat_version;
    uint32_t seat_version;
    uint32_t seat_caps;
    int caps_events;
    struct wl_pointer *pointer;
    struct wl_touch *touch;
    TtTop top;
    int touch_down, touch_up, touch_motion, touch_frame, touch_cancel;
    int touch_shape, touch_orientation;
    int32_t touch_id;
    struct wl_surface *touch_surface;
    uint32_t down_time, up_time, motion_time;
    wl_fixed_t down_x, down_y, motion_x, motion_y;
    wl_fixed_t shape_major, shape_minor, orientation_value;
    int ptr_enter, ptr_leave, ptr_motion, ptr_press, ptr_release;
    struct wl_surface *ptr_surface;
} TtClient;

static int tt_pump(TtClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive || c->display == NULL) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(h);
        if (wl_display_dispatch_pending(c->display) < 0) { c->alive = 0; return 0; }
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

static void tt_pump_pair(TtClient *a, TtClient *b) {
    if (a != NULL) (void)tt_pump(a, 6);
    if (b != NULL) (void)tt_pump(b, 6);
}

static void tt_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)seat;
    TtClient *c = data;
    c->seat_caps = caps;
    c->caps_events++;
}
static void tt_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}
static const struct wl_seat_listener tt_seat_listener = {
    .capabilities = tt_seat_caps, .name = tt_seat_name,
};

static void tt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    TtClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < TT_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], TT_NAME, "%s", iface);
        c->seen_id[c->seen_count] = name;
        c->seen_ver[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        uint32_t v = version;
        if (c->want_seat_version != 0u && v > c->want_seat_version)
            v = c->want_seat_version;
        if (v > 9u) v = 9u;
        c->seat_version = v;
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
        wl_seat_add_listener(c->seat, &tt_seat_listener, c);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
    }
}
static void tt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener tt_registry_listener = {
    .global = tt_registry_global, .global_remove = tt_registry_remove,
};

static int tt_open(WmwlHost *h, uint64_t handle, TtClient *c, uint32_t seat_version) {
    memset(c, 0, sizeof *c);
    c->top.fd = -1;
    if (h == NULL || h->socket[0] == 0) return 0;
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->want_seat_version = seat_version;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { c->alive = 0; return 0; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        c->alive = 0;
        return 0;
    }
    wl_registry_add_listener(c->registry, &tt_registry_listener, c);
    (void)tt_pump(c, 6);
    return 1;
}

static void tt_top_destroy(TtTop *t) {
    if (t == NULL) return;
    if (t->tl != NULL) xdg_toplevel_destroy(t->tl);
    if (t->xs != NULL) xdg_surface_destroy(t->xs);
    if (t->surface != NULL) wl_surface_destroy(t->surface);
    if (t->buffer != NULL) wl_buffer_destroy(t->buffer);
    if (t->data != NULL && t->size > 0u) munmap(t->data, t->size);
    if (t->fd >= 0) close(t->fd);
    t->tl = NULL; t->xs = NULL; t->surface = NULL; t->buffer = NULL;
    t->data = NULL; t->size = 0u; t->fd = -1; t->shm_active = 0;
}

static void tt_close(TtClient *c) {
    if (c == NULL) return;
    tt_top_destroy(&c->top);
    if (c->touch != NULL) { wl_touch_destroy(c->touch); c->touch = NULL; }
    if (c->pointer != NULL) { wl_pointer_destroy(c->pointer); c->pointer = NULL; }
    if (c->seat != NULL) { wl_seat_destroy(c->seat); c->seat = NULL; }
    if (c->registry != NULL) { wl_registry_destroy(c->registry); c->registry = NULL; }
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    if (c->host != NULL && c->host->display != NULL && c->host->loop != NULL)
        host_pump_events(c->host);
    c->alive = 0;
}

static void tt_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    TtTop *t = data;
    xdg_surface_ack_configure(xs, serial);
    t->configured = 1;
}
static const struct xdg_surface_listener tt_xs_listener = { .configure = tt_xs_configure };
static void tt_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                            struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void tt_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void tt_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void tt_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener tt_tl_listener = {
    .configure = tt_tl_configure, .close = tt_tl_close,
    .configure_bounds = tt_tl_bounds, .wm_capabilities = tt_tl_caps,
};

static int tt_shm_create(TtClient *c, TtTop *t, int32_t w, int32_t h) {
    if (c->shm == NULL || w <= 0 || h <= 0) return 0;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("instantwm-touch-test", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    memset(data, 0x80, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return 0; }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride,
                                                      WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (buf == NULL) { munmap(data, size); close(fd); return 0; }
    t->buffer = buf;
    t->data = data;
    t->size = size;
    t->fd = fd;
    t->w = w;
    t->h = h;
    t->shm_active = 1;
    return 1;
}

static int tt_pop_kind(WmwlHost *h, uint32_t kind, WmwlEvent *out) {
    WmwlEvent ev;
    for (int i = 0; i < 8192; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == kind) {
            if (out != NULL) *out = ev;
            return 1;
        }
    }
    return 0;
}

static void tt_drain_events(WmwlHost *h) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
}

static int tt_top_map(TtClient *c, int32_t x, int32_t y, int32_t w, int32_t h) {
    TtTop *t = &c->top;
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    t->surface = wl_compositor_create_surface(c->compositor);
    t->xs = xdg_wm_base_get_xdg_surface(c->xdg, t->surface);
    xdg_surface_add_listener(t->xs, &tt_xs_listener, t);
    t->tl = xdg_surface_get_toplevel(t->xs);
    xdg_toplevel_add_listener(t->tl, &tt_tl_listener, t);
    wl_surface_commit(t->surface);
    (void)tt_pump(c, 4);
    WmwlEvent ev;
    if (!tt_pop_kind(c->host, WM_EVENT_MAP_REQUEST, &ev)) return 0;
    t->win = ev.win;
    if (t->win == 0u) return 0;
    if (!wmwl_configure(c->handle, t->win, x, y, w, h)) return 0;
    if (!wmwl_map(c->handle, t->win)) return 0;
    (void)tt_pump(c, 4);
    if (!tt_shm_create(c, t, w, h)) return 0;
    wl_surface_attach(t->surface, t->buffer, 0, 0);
    wl_surface_damage(t->surface, 0, 0, w, h);
    wl_surface_commit(t->surface);
    (void)tt_pump(c, 4);
    return 1;
}

static void tt_touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                          struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)serial;
    TtClient *c = data;
    c->touch_down++;
    c->touch_id = id;
    c->touch_surface = s;
    c->down_time = time;
    c->down_x = x;
    c->down_y = y;
}
static void tt_touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                        int32_t id) {
    (void)t; (void)serial; (void)id;
    TtClient *c = data;
    c->touch_up++;
    c->up_time = time;
}
static void tt_touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id,
                            wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)id;
    TtClient *c = data;
    c->touch_motion++;
    c->motion_time = time;
    c->motion_x = x;
    c->motion_y = y;
}
static void tt_touch_frame(void *data, struct wl_touch *t) {
    (void)t; ((TtClient *)data)->touch_frame++;
}
static void tt_touch_cancel(void *data, struct wl_touch *t) {
    (void)t; ((TtClient *)data)->touch_cancel++;
}
static void tt_touch_shape(void *data, struct wl_touch *t, int32_t id,
                           wl_fixed_t major, wl_fixed_t minor) {
    (void)t; (void)id;
    TtClient *c = data;
    c->touch_shape++;
    c->shape_major = major;
    c->shape_minor = minor;
}
static void tt_touch_orientation(void *data, struct wl_touch *t, int32_t id,
                                 wl_fixed_t orientation) {
    (void)t; (void)id;
    TtClient *c = data;
    c->touch_orientation++;
    c->orientation_value = orientation;
}
static const struct wl_touch_listener tt_touch_listener = {
    .down = tt_touch_down, .up = tt_touch_up, .motion = tt_touch_motion,
    .frame = tt_touch_frame, .cancel = tt_touch_cancel,
    .shape = tt_touch_shape, .orientation = tt_touch_orientation,
};

static void tt_ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)serial; (void)x; (void)y;
    TtClient *c = data;
    c->ptr_enter++;
    c->ptr_surface = s;
}
static void tt_ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *s) {
    (void)data; (void)p; (void)serial; (void)s;
}
static void tt_ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                          wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)time; (void)x; (void)y;
    ((TtClient *)data)->ptr_motion++;
}
static void tt_ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                          uint32_t button, uint32_t state) {
    (void)p; (void)serial; (void)time; (void)button;
    TtClient *c = data;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) c->ptr_press++;
    else c->ptr_release++;
}
static void tt_ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
                        wl_fixed_t value) {
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}
static void tt_ptr_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void tt_ptr_axis_source(void *data, struct wl_pointer *p, uint32_t source) {
    (void)data; (void)p; (void)source;
}
static void tt_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void tt_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {
    (void)data; (void)p; (void)axis; (void)d;
}
static void tt_ptr_axis_value120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v) {
    (void)data; (void)p; (void)axis; (void)v;
}
static void tt_ptr_axis_dir(void *data, struct wl_pointer *p, uint32_t axis, uint32_t dir) {
    (void)data; (void)p; (void)axis; (void)dir;
}
static const struct wl_pointer_listener tt_pointer_listener = {
    .enter = tt_ptr_enter, .leave = tt_ptr_leave, .motion = tt_ptr_motion,
    .button = tt_ptr_button, .axis = tt_ptr_axis, .frame = tt_ptr_frame,
    .axis_source = tt_ptr_axis_source, .axis_stop = tt_ptr_axis_stop,
    .axis_discrete = tt_ptr_axis_discrete, .axis_value120 = tt_ptr_axis_value120,
    .axis_relative_direction = tt_ptr_axis_dir,
};

static void tt_get_touch_listener(TtClient *c) {
    if (c->touch == NULL && c->seat != NULL) {
        c->touch = wl_seat_get_touch(c->seat);
        wl_touch_add_listener(c->touch, &tt_touch_listener, c);
    }
}

static void tt_get_pointer(TtClient *c) {
    if (c->pointer == NULL && c->seat != NULL) {
        c->pointer = wl_seat_get_pointer(c->seat);
        wl_pointer_add_listener(c->pointer, &tt_pointer_listener, c);
    }
}

static int tt_local_x(WmwlHost *h, uint32_t win, int32_t gx) {
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return gx;
    return gx - (s->sx - surface_geo_x(s));
}

static int tt_local_y(WmwlHost *h, uint32_t win, int32_t gy) {
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return gy;
    return gy - (s->sy - surface_geo_y(s));
}

/* Focus lock, slot reuse/release, shape/orientation version gating and the
 * native-vs-pointer-emulation fallback. */
int32_t wmwl_test_touch_focus_lock(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    if (!wmwl_test_set_touch_capable(handle, 1)) return 0;
    TtClient a, b, c;
    memset(&a, 0, sizeof a); memset(&b, 0, sizeof b); memset(&c, 0, sizeof c);
    a.top.fd = -1; b.top.fd = -1; c.top.fd = -1;
    int32_t rc = 0;
    int stage = 0;
    if (!tt_open(h, handle, &a, 9u)) goto out;
    if (!tt_open(h, handle, &b, 5u)) goto out;
    if (!tt_open(h, handle, &c, 5u)) goto out;
    stage = 1;
    if (!tt_top_map(&a, 20, 20, 100, 90)) goto out;
    if (!tt_top_map(&b, 150, 20, 100, 90)) goto out;
    if (!tt_top_map(&c, 20, 140, 100, 80)) goto out;
    tt_get_touch_listener(&a);
    tt_get_touch_listener(&b);
    tt_get_pointer(&c);
    (void)tt_pump(&a, 4);
    (void)tt_pump(&b, 4);
    (void)tt_pump(&c, 4);
    stage = 2;
    if (a.touch == NULL || b.touch == NULL || c.pointer == NULL) goto out;
    if ((a.seat_caps & WL_SEAT_CAPABILITY_TOUCH) == 0u ||
        (b.seat_caps & WL_SEAT_CAPABILITY_TOUCH) == 0u ||
        (c.seat_caps & WL_SEAT_CAPABILITY_POINTER) == 0u) goto out;
    tt_drain_events(h);

    /* Down focuses A; motion across B stays locked to A. */
    stage = 3;
    host_touch_down(h, 11, 1000u, 40.0, 40.0);
    tt_pump_pair(&a, &b);
    (void)tt_pump(&c, 4);
    if (a.touch_down != 1 || a.touch_id != 11 || a.touch_surface != a.top.surface ||
        a.down_time != 1000u ||
        wl_fixed_to_int(a.down_x) != tt_local_x(h, a.top.win, 40) ||
        wl_fixed_to_int(a.down_y) != tt_local_y(h, a.top.win, 40) ||
        b.touch_down != 0 || c.touch_down != 0) goto out;
    /* v9 receives shape/orientation; B is v5 and must never get them. */
    host_touch_shape(h, 11, wl_fixed_from_int(12), wl_fixed_from_int(6));
    host_touch_orientation(h, 11, wl_fixed_from_int(45));
    tt_pump_pair(&a, &b);
    if (a.touch_shape != 1 || a.touch_orientation != 1 ||
        wl_fixed_to_int(a.shape_major) != 12 ||
        wl_fixed_to_int(a.shape_minor) != 6 ||
        wl_fixed_to_int(a.orientation_value) != 45) goto out;

    stage = 4;
    host_touch_motion(h, 11, 1010u, 160.0, 40.0);
    host_touch_frame(h);
    tt_pump_pair(&a, &b);
    if (a.touch_motion != 1 || a.motion_time != 1010u ||
        a.touch_surface != a.top.surface ||
        wl_fixed_to_int(a.motion_x) != tt_local_x(h, a.top.win, 160) ||
        wl_fixed_to_int(a.motion_y) != tt_local_y(h, a.top.win, 40) ||
        b.touch_motion != 0 || c.touch_motion != 0 || b.touch_down != 0)
        goto out;
    int frames_before_up = a.touch_frame;
    host_touch_up(h, 11, 1020u);
    host_touch_frame(h);
    host_touch_frame(h);
    tt_pump_pair(&a, &b);
    if (a.touch_frame != frames_before_up + 1 || b.touch_frame != 0) goto out;
    if (a.touch_up != 1 || a.up_time != 1020u || b.touch_up != 0) goto out;

    /* Stale motion/up after release do not reach the client again. */
    stage = 5;
    tt_drain_events(h);
    host_touch_motion(h, 11, 1030u, 170.0, 40.0);
    host_touch_frame(h);
    tt_pump_pair(&a, &b);
    if (a.touch_motion != 1 || a.touch_up != 1) goto out;
    host_touch_up(h, 11, 1040u);
    WmwlEvent ev;
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_END, &ev) ||
        ev.code != 11u || ev.x != 0 || ev.y != 0) goto out;
    tt_pump_pair(&a, &b);
    if (a.touch_up != 1 || a.touch_motion != 1) goto out;

    /* Slot allocation/reuse: a new contact on B gets its own focus. */
    stage = 6;
    host_touch_down(h, 12, 1100u, 160.0, 40.0);
    tt_pump_pair(&a, &b);
    if (b.touch_down != 1 || b.touch_id != 12 ||
        b.touch_surface != b.top.surface || a.touch_down != 1) goto out;
    host_touch_shape(h, 12, wl_fixed_from_int(9), wl_fixed_from_int(4));
    host_touch_orientation(h, 12, wl_fixed_from_int(30));
    tt_pump_pair(&a, &b);
    if (b.touch_shape != 0 || b.touch_orientation != 0) goto out;
    host_touch_up(h, 12, 1120u);
    tt_pump_pair(&a, &b);
    if (b.touch_up != 1) goto out;

    /* A client that never bound wl_touch gets pointer emulation. */
    stage = 7;
    host_touch_down(h, 13, 2000u, 40.0, 160.0);
    (void)tt_pump(&c, 6);
    if (c.touch_down != 0 || c.ptr_enter < 1 || c.ptr_press < 1 ||
        c.ptr_surface != c.top.surface) goto out;
    host_touch_motion(h, 13, 2010u, 60.0, 160.0);
    host_touch_frame(h);
    (void)tt_pump(&c, 6);
    if (c.ptr_motion < 1) goto out;
    host_touch_up(h, 13, 2020u);
    (void)tt_pump(&c, 6);
    if (c.ptr_release < 1) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: touch focus_lock failed at stage %d\n", stage);
    tt_close(&a);
    tt_close(&b);
    tt_close(&c);
    (void)wmwl_test_set_touch_capable(handle, 0);
    return rc;
}

/* WM pending delivery: motion/up before verdict, consume/capture verdicts,
 * 251/252 pseudo releases, surface-gone and lock-reset cancellation. */
int32_t wmwl_test_touch_wm_delivery(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    if (!wmwl_test_set_touch_capable(handle, 1)) return 0;
    if (!wmwl_touch_enable(handle, 1)) {
        (void)wmwl_test_set_touch_capable(handle, 0);
        return 0;
    }
    TtClient a, b;
    memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
    a.top.fd = -1; b.top.fd = -1;
    int32_t rc = 0;
    int stage = 0;
    WmwlTouchPending tp;
    WmwlEvent ev;
    if (!tt_open(h, handle, &a, 9u)) goto out;
    stage = 1;
    if (!tt_top_map(&a, 50, 40, 120, 100)) goto out;
    tt_get_touch_listener(&a);
    (void)tt_pump(&a, 4);
    if (a.touch == NULL) goto out;
    tt_drain_events(h);

    /* Pending motion + up before verdict: deliver down, latest motion, up. */
    stage = 2;
    host_touch_down(h, 20, 1000u, 80.0, 70.0);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev) || ev.win != a.top.win) goto out;
    if (!wmwl_touch_pending_take(handle, a.top.win, &tp) || tp.slot != 20 ||
        tp.x != 80 || tp.y != 70 || tp.win != a.top.win || tp.flags != 0u)
        goto out;
    host_touch_motion(h, 20, 1010u, 90.0, 75.0);
    host_touch_up(h, 20, 1020u);
    host_touch_frame(h);
    (void)tt_pump(&a, 4);
    if (a.touch_down != 0 || a.touch_motion != 0 || a.touch_up != 0) goto out;
    stage = 3;
    if (!wmwl_touch_verdict(handle, 20, 0)) goto out;

    (void)tt_pump(&a, 6);
    if (a.touch_frame != 1 || a.touch_down != 1 || a.touch_motion != 1 || a.touch_up != 1 ||
        a.touch_id != 20 || a.touch_surface != a.top.surface ||
        a.down_time != 1000u || a.motion_time != 1010u || a.up_time != 1020u ||
        wl_fixed_to_int(a.down_x) != tt_local_x(h, a.top.win, 80) ||
        wl_fixed_to_int(a.down_y) != tt_local_y(h, a.top.win, 70) ||
        wl_fixed_to_int(a.motion_x) != tt_local_x(h, a.top.win, 90) ||
        wl_fixed_to_int(a.motion_y) != tt_local_y(h, a.top.win, 75))
        goto out;
    tt_drain_events(h);

    /* Consumed verdict: no client touch and no pseudo motion/release. */
    stage = 4;
    host_touch_down(h, 21, 2000u, 80.0, 70.0);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    if (!wmwl_touch_pending_take(handle, a.top.win, &tp) || tp.slot != 21) goto out;
    if (!wmwl_touch_verdict(handle, 21, 1)) goto out;
    tt_drain_events(h);
    host_touch_motion(h, 21, 2010u, 90.0, 75.0);
    host_touch_up(h, 21, 2020u);
    (void)tt_pump(&a, 4);
    if (a.touch_down != 1 || a.touch_motion != 1 || a.touch_up != 1) goto out;
    {
        WmwlEvent extra;
        int pseudo = 0;
        while (pop_event(h, &extra)) {
            if (extra.kind == WM_EVENT_MOTION ||
                extra.kind == WM_EVENT_BUTTON_RELEASE) pseudo = 1;
        }
        if (pseudo) goto out;
    }

    /* Captured verdict: pseudo motion + release 251, no client wl_touch. */
    stage = 5;
    host_touch_down(h, 22, 3000u, 80.0, 70.0);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    if (!wmwl_touch_pending_take(handle, a.top.win, &tp) || tp.slot != 22) goto out;
    if (!wmwl_touch_verdict(handle, 22, 2)) goto out;
    tt_drain_events(h);
    host_touch_motion(h, 22, 3010u, 85.0, 72.0);
    if (!tt_pop_kind(h, WM_EVENT_MOTION, &ev) || ev.x != 85 || ev.y != 72) goto out;
    host_touch_up(h, 22, 3020u);
    if (!tt_pop_kind(h, WM_EVENT_BUTTON_RELEASE, &ev) ||
        ev.code != WM_TOUCH_RELEASE_UP_CODE || ev.win != a.top.win ||
        ev.x != 85 || ev.y != 72) goto out;
    tt_drain_events(h);
    (void)tt_pump(&a, 4);
    if (a.touch_down != 1 || a.touch_motion != 1 || a.touch_up != 1) goto out;

    /* Destroying the focus surface while captured emits release 252. */
    stage = 6;
    host_touch_down(h, 23, 4000u, 80.0, 70.0);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    if (!wmwl_touch_pending_take(handle, a.top.win, &tp) || tp.slot != 23) goto out;
    if (!wmwl_touch_verdict(handle, 23, 2)) goto out;
    tt_drain_events(h);
    uint32_t a_win = a.top.win;
    tt_top_destroy(&a.top);
    (void)tt_pump(&a, 4);
    if (!tt_pop_kind(h, WM_EVENT_BUTTON_RELEASE, &ev) ||
        ev.code != WM_TOUCH_RELEASE_CANCEL_CODE || ev.win != a_win) goto out;

    /* Lock reset cancels captured/pending points with 252. */
    stage = 7;
    if (!tt_open(h, handle, &b, 9u)) goto out;
    if (!tt_top_map(&b, 50, 40, 120, 100)) goto out;
    tt_get_touch_listener(&b);
    (void)tt_pump(&b, 4);
    if (b.touch == NULL) goto out;
    tt_drain_events(h);
    host_touch_down(h, 24, 5000u, 80.0, 70.0);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    if (!wmwl_touch_pending_take(handle, b.top.win, &tp) || tp.slot != 24) goto out;
    if (!wmwl_touch_verdict(handle, 24, 2)) goto out;
    tt_drain_events(h);
    touch_lock_reset(h);
    if (!tt_pop_kind(h, WM_EVENT_BUTTON_RELEASE, &ev) ||
        ev.code != WM_TOUCH_RELEASE_CANCEL_CODE || ev.win != b.top.win) goto out;
    tt_drain_events(h);

    stage = 8;
    host_touch_down(h, 25, 5100u, 80.0, 70.0);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    if (!wmwl_touch_pending_take(handle, b.top.win, &tp) || tp.slot != 25) goto out;
    touch_lock_reset(h);
    tt_drain_events(h);
    if (!wmwl_touch_verdict(handle, 25, 2)) goto out;
    if (!tt_pop_kind(h, WM_EVENT_BUTTON_RELEASE, &ev) ||
        ev.code != WM_TOUCH_RELEASE_CANCEL_CODE || ev.win != b.top.win) goto out;
    tt_drain_events(h);

    stage = 9;
    host_touch_down(h, 26, 5200u, 80.0, 70.0);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    if (!wmwl_touch_pending_take(handle, b.top.win, &tp) || tp.slot != 26) goto out;
    tt_top_destroy(&b.top);
    (void)tt_pump(&b, 4);
    if (!wmwl_touch_verdict(handle, 26, 0)) goto out;
    (void)tt_pump(&b, 4);
    if (b.touch_down != 0 || b.touch_up != 0 || b.touch_motion != 0) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: touch wm_delivery failed at stage %d\n", stage);
    tt_close(&a);
    tt_close(&b);
    (void)wmwl_touch_enable(handle, 0);
    (void)wmwl_test_set_touch_capable(handle, 0);
    return rc;
}

/* Fill the 64-slot pending ring (63 usable entries); the next non-auto down
 * is dropped instead of leaking a pending point with no queue entry. */
int32_t wmwl_test_touch_ring_full(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    if (!wmwl_test_set_touch_capable(handle, 1)) return 0;
    if (!wmwl_touch_enable(handle, 1)) {
        (void)wmwl_test_set_touch_capable(handle, 0);
        return 0;
    }
    TtClient a;
    memset(&a, 0, sizeof a);
    a.top.fd = -1;
    int32_t rc = 0;
    int stage = 0;
    WmwlTouchPending tp;
    WmwlEvent ev;
    if (!tt_open(h, handle, &a, 9u)) goto out;
    stage = 1;
    if (!tt_top_map(&a, 50, 40, 120, 100)) goto out;
    tt_get_touch_listener(&a);
    (void)tt_pump(&a, 4);
    if (a.touch == NULL) goto out;
    tt_drain_events(h);

    stage = 2;
    for (int i = 0; i < WM_TOUCH_PENDING_CAP - 1; i++) {
        int32_t id = 1000 + i;
        host_touch_down(h, id, 1000u + (uint32_t)i, 80.0, 70.0);
        if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
        host_touch_up(h, id, 2000u + (uint32_t)i);
        if (!tt_pop_kind(h, WM_EVENT_TOUCH_END, &ev)) goto out;
        if (!wmwl_touch_verdict(handle, id, 1)) goto out;
    }
    stage = 3;
    host_touch_down(h, 7777, 9000u, 80.0, 70.0);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    /* New fix: the ring-full contact was dropped, so there is no pending
     * point to verdict. (The old host left a pending point stuck active.) */
    if (wmwl_touch_verdict(handle, 7777, 1)) goto out;
    host_touch_up(h, 7777, 9010u);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_END, &ev)) goto out;
    (void)tt_pump(&a, 4);
    if (a.touch_down != 0 || a.touch_up != 0) goto out;

    /* Pop two entries to recover one usable slot; FIFO order is preserved
     * and a fresh pending contact delivers again. */
    stage = 4;
    if (!wmwl_touch_pending_take(handle, a.top.win, &tp) || tp.slot != 1000) goto out;
    host_touch_down(h, 7778, 9100u, 80.0, 70.0);
    if (!tt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    if (!wmwl_touch_pending_take(handle, a.top.win, &tp) || tp.slot != 1001) goto out;
    stage = 5;
    if (!wmwl_touch_verdict(handle, 7778, 0)) goto out;
    host_touch_frame(h);
    (void)tt_pump(&a, 6);
    if (a.touch_down != 1 || a.touch_id != 7778 ||
        a.touch_surface != a.top.surface) goto out;
    host_touch_up(h, 7778, 9110u);
    (void)tt_pump(&a, 6);
    if (a.touch_up != 1) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: touch ring_full failed at stage %d\n", stage);
    tt_close(&a);
    (void)wmwl_touch_enable(handle, 0);
    (void)wmwl_test_set_touch_capable(handle, 0);
    return rc;
}
