/*
 * wayland_subsurface_tests.c - native semantic tests for subsurface
 * synchronized commits, stacking, recursive input hit testing, cursor
 * subsurface trees, and session-lock destruction lifetimes.
 *
 * Each hook opens real libwayland clients over the headless host socket and
 * verifies pixels through capture_scene_rgba (pixel hooks return -1 when no
 * GL driver is available). Pointer/touch traces use real wl_pointer/wl_touch
 * listeners; the lock test uses raw client proxies because no generated
 * client header is vendored for ext-session-lock.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#define SUB_MAX_GLOBALS 64
#define SUB_NAME_MAX 64
#define SUB_MAX_SHMS 32

typedef struct SubShm {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int32_t w, h;
} SubShm;

typedef struct SubClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_output *output;
    struct xdg_wm_base *xdg;
    struct wl_proxy *lock_manager;
    struct wl_pointer *pointer;
    struct wl_touch *touch;
    char seen_name[SUB_MAX_GLOBALS][SUB_NAME_MAX];
    uint32_t seen_id[SUB_MAX_GLOBALS];
    uint32_t seen_ver[SUB_MAX_GLOBALS];
    int seen_count;
    int alive;
    /* pointer trace */
    struct wl_surface *ptr_focus;
    struct wl_surface *last_enter_surface;
    wl_fixed_t enter_x, enter_y;
    wl_fixed_t motion_x, motion_y;
    int ptr_enters, ptr_leaves, ptr_motions, ptr_buttons;
    uint32_t last_button_serial;
    /* touch trace */
    struct wl_surface *last_touch_surface;
    wl_fixed_t touch_x, touch_y;
    wl_fixed_t touch_motion_x, touch_motion_y;
    int touch_downs, touch_motions, touch_ups, touch_frames, touch_cancels;
    SubShm shms[SUB_MAX_SHMS];
    int shm_count;
} SubClient;

typedef struct SubTop {
    SubClient *client;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    uint32_t win;
    int configured;
} SubTop;

static int sub_pump(SubClient *c, int rounds) {
    if (c == NULL || c->display == NULL) return 0;
    WmwlHost *h = c->host;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(h);
        if (wl_display_dispatch_pending(c->display) < 0) { c->alive = 0; return 0; }
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) { c->alive = 0; return 0; }
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return c->alive;
}

static void sub_pump_host(WmwlHost *h, int rounds) {
    if (h == NULL || h->loop == NULL) return;
    for (int i = 0; i < rounds; i++) {
        host_pump_events(h);
    }
}

static void sub_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                const char *iface, uint32_t version) {
    SubClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < SUB_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], SUB_NAME_MAX, "%s", iface);
        c->seen_id[c->seen_count] = name;
        c->seen_ver[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        /* Keep v4 so attach x/y is legal (v5+ replaces it with offset). */
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4 ? version : 4);
    } else if (strcmp(iface, wl_subcompositor_interface.name) == 0) {
        c->subcompositor = wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && c->seat == NULL) {
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 9 ? version : 9);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL) {
        c->output = wl_registry_bind(reg, name, &wl_output_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 2 ? version : 2);
    } else if (strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
        c->lock_manager = (struct wl_proxy *)wl_registry_bind(reg, name,
            &ext_session_lock_manager_v1_interface, 1);
    }
}

static void sub_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener sub_registry_listener = {
    .global = sub_registry_global,
    .global_remove = sub_registry_remove,
};

static SubClient *sub_open(WmwlHost *h, uint64_t handle) {
    if (h == NULL || h->socket[0] == 0) return NULL;
    SubClient *c = calloc(1, sizeof *c);
    if (c == NULL) return NULL;
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { free(c); return NULL; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) { wl_display_disconnect(c->display); free(c); return NULL; }
    wl_registry_add_listener(c->registry, &sub_registry_listener, c);
    sub_pump(c, 8);
    if (c->seen_name[0][0] == 0) {
        /* keep struct zeroed but failed */
    }
    return c;
}

static void sub_close(SubClient *c) {
    if (c == NULL) return;
    WmwlHost *h = c->host;
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    for (int i = 0; i < c->shm_count; i++) {
        if (c->shms[i].data != NULL) munmap(c->shms[i].data, c->shms[i].size);
    }
    c->shm_count = 0;
    sub_pump_host(h, 6);
    free(c);
}

static SubShm *sub_shm_create(SubClient *c, int32_t w, int32_t h) {
    if (c == NULL || c->shm == NULL || c->shm_count >= SUB_MAX_SHMS || w <= 0 || h <= 0)
        return NULL;
    SubShm *b = &c->shms[c->shm_count];
    memset(b, 0, sizeof *b);
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("instantwm-sub-test", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return NULL; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    memset(data, 0, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return NULL; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (b->buffer == NULL) { munmap(data, size); return NULL; }
    b->data = data;
    b->size = size;
    b->w = w;
    b->h = h;
    c->shm_count++;
    return b;
}

static void sub_shm_fill(SubShm *b, uint8_t r, uint8_t g, uint8_t bl, uint8_t a) {
    if (b == NULL || b->data == NULL) return;
    for (int32_t y = 0; y < b->h; y++) {
        for (int32_t x = 0; x < b->w; x++) {
            uint8_t *p = b->data + ((size_t)y * (size_t)b->w + (size_t)x) * 4u;
            p[0] = bl; p[1] = g; p[2] = r; p[3] = a;
        }
    }
}

static int sub_expect_event(WmwlHost *h, uint32_t kind, WmwlEvent *out) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == kind) {
            if (out != NULL) *out = ev;
            return 1;
        }
    }
    return 0;
}

static uint32_t sub_expect_button_win(WmwlHost *h, uint32_t kind) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == kind) return ev.win;
    }
    return 0;
}

static void sub_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    SubTop *t = data;
    t->configured = 1;
    xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener sub_xs_listener = { .configure = sub_xs_configure };

static void sub_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                             struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void sub_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void sub_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void sub_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener sub_tl_listener = {
    .configure = sub_tl_configure, .close = sub_tl_close,
    .configure_bounds = sub_tl_bounds, .wm_capabilities = sub_tl_caps,
};

static int sub_map_toplevel(SubClient *c, int32_t x, int32_t y,
                            int32_t w, int32_t h, SubTop *out) {
    memset(out, 0, sizeof *out);
    out->client = c;
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    out->surface = wl_compositor_create_surface(c->compositor);
    out->xdg_surface = xdg_wm_base_get_xdg_surface(c->xdg, out->surface);
    xdg_surface_add_listener(out->xdg_surface, &sub_xs_listener, out);
    out->toplevel = xdg_surface_get_toplevel(out->xdg_surface);
    xdg_toplevel_add_listener(out->toplevel, &sub_tl_listener, out);
    xdg_toplevel_set_title(out->toplevel, "subsurface-test");
    wl_surface_commit(out->surface);
    sub_pump(c, 6);
    WmwlEvent ev;
    if (!sub_expect_event(c->host, WM_EVENT_MAP_REQUEST, &ev)) return 0;
    out->win = ev.win;
    if (!wmwl_configure(c->handle, out->win, x, y, w, h)) return 0;
    if (!wmwl_map(c->handle, out->win)) return 0;
    for (int i = 0; i < 16 && !out->configured; i++) sub_pump(c, 2);
    return out->configured;
}

static int sub_attach_commit(SubClient *c, struct wl_surface *s, SubShm *b,
                             int32_t x, int32_t y) {
    if (s == NULL || b == NULL) return 0;
    wl_surface_attach(s, b->buffer, x, y);
    wl_surface_damage(s, 0, 0, b->w, b->h);
    wl_surface_commit(s);
    sub_pump(c, 4);
    return c->alive;
}

static void sub_surface_commit(SubClient *c, struct wl_surface *s) {
    wl_surface_commit(s);
    sub_pump(c, 4);
}

static void sub_pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                              struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y);
static void sub_pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
                              struct wl_surface *surface);
static void sub_pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
                               wl_fixed_t x, wl_fixed_t y);
static void sub_pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                               uint32_t time, uint32_t button, uint32_t state);
static void sub_pointer_axis(void *data, struct wl_pointer *p, uint32_t time,
                             uint32_t axis, wl_fixed_t v) {
    (void)data; (void)p; (void)time; (void)axis; (void)v;
}
static void sub_pointer_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void sub_pointer_axis_source(void *data, struct wl_pointer *p, uint32_t src) {
    (void)data; (void)p; (void)src;
}
static void sub_pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void sub_pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {
    (void)data; (void)p; (void)axis; (void)d;
}
static void sub_pointer_axis_v120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v) {
    (void)data; (void)p; (void)axis; (void)v;
}
static void sub_pointer_axis_rel(void *data, struct wl_pointer *p, uint32_t axis, uint32_t d) {
    (void)data; (void)p; (void)axis; (void)d;
}
static const struct wl_pointer_listener sub_pointer_listener = {
    .enter = sub_pointer_enter, .leave = sub_pointer_leave,
    .motion = sub_pointer_motion, .button = sub_pointer_button,
    .axis = sub_pointer_axis, .frame = sub_pointer_frame,
    .axis_source = sub_pointer_axis_source, .axis_stop = sub_pointer_axis_stop,
    .axis_discrete = sub_pointer_axis_discrete, .axis_value120 = sub_pointer_axis_v120,
    .axis_relative_direction = sub_pointer_axis_rel,
};

static void sub_pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                              struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)serial;
    SubClient *c = data;
    c->ptr_enters++;
    c->ptr_focus = surface;
    c->last_enter_surface = surface;
    c->enter_x = x;
    c->enter_y = y;
}
static void sub_pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
                              struct wl_surface *surface) {
    (void)p; (void)serial;
    SubClient *c = data;
    c->ptr_leaves++;
    if (c->ptr_focus == surface) c->ptr_focus = NULL;
}
static void sub_pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
                               wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)time;
    SubClient *c = data;
    c->ptr_motions++;
    c->motion_x = x;
    c->motion_y = y;
}
static void sub_pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                               uint32_t time, uint32_t button, uint32_t state) {
    (void)p; (void)time; (void)button; (void)state;
    SubClient *c = data;
    c->ptr_buttons++;
    c->last_button_serial = serial;
}

static struct wl_pointer *sub_get_pointer(SubClient *c) {
    if (c->seat == NULL) return NULL;
    if (c->pointer == NULL) {
        c->pointer = wl_seat_get_pointer(c->seat);
        if (c->pointer == NULL) return NULL;
        wl_pointer_add_listener(c->pointer, &sub_pointer_listener, c);
    }
    sub_pump(c, 6);
    return c->pointer;
}

static void sub_touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                           struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)serial; (void)time; (void)id;
    SubClient *c = data;
    c->touch_downs++;
    c->last_touch_surface = surface;
    c->touch_x = x;
    c->touch_y = y;
}
static void sub_touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id) {
    (void)t; (void)serial; (void)time; (void)id;
    ((SubClient *)data)->touch_ups++;
}
static void sub_touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id,
                             wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)time; (void)id;
    SubClient *c = data;
    c->touch_motions++;
    c->touch_motion_x = x;
    c->touch_motion_y = y;
}
static void sub_touch_frame(void *data, struct wl_touch *t) { (void)t; ((SubClient *)data)->touch_frames++; }
static void sub_touch_cancel(void *data, struct wl_touch *t) { (void)t; ((SubClient *)data)->touch_cancels++; }
static void sub_touch_shape(void *data, struct wl_touch *t, int32_t id, wl_fixed_t a, wl_fixed_t b) {
    (void)data; (void)t; (void)id; (void)a; (void)b;
}
static void sub_touch_orientation(void *data, struct wl_touch *t, int32_t id, wl_fixed_t o) {
    (void)data; (void)t; (void)id; (void)o;
}
static const struct wl_touch_listener sub_touch_listener = {
    .down = sub_touch_down, .up = sub_touch_up, .motion = sub_touch_motion,
    .frame = sub_touch_frame, .cancel = sub_touch_cancel,
    .shape = sub_touch_shape, .orientation = sub_touch_orientation,
};

static struct wl_touch *sub_get_touch(SubClient *c) {
    if (c->seat == NULL) return NULL;
    if (c->touch == NULL) {
        c->touch = wl_seat_get_touch(c->seat);
        if (c->touch == NULL) return NULL;
        wl_touch_add_listener(c->touch, &sub_touch_listener, c);
    }
    sub_pump(c, 6);
    return c->touch;
}

static int sub_capture(WmwlHost *h, uint8_t *px, int32_t w, int32_t ht) {
    return capture_scene_rgba(h, 0, 0, w, ht, px) ? 1 : 0;
}

static int sub_px_is(const uint8_t *px, int32_t w, int32_t x, int32_t y,
                     int r, int g, int b, int tol) {
    const uint8_t *p = px + ((size_t)y * (size_t)w + (size_t)x) * 4u;
    return abs((int)p[0] - r) <= tol && abs((int)p[1] - g) <= tol
        && abs((int)p[2] - b) <= tol;
}

static int sub_setup_output(uint64_t handle, WmwlHost *h, int32_t w, int32_t ht) {
    if (!wmwl_apply_output_config(handle, 1, w, ht, 60000, 0, 0, 0, 1)) return 0;
    uint8_t probe[4];
    if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) return -1;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 1. Synchronized commits, desync, nested sync, unmap/destroy                 */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_subsurface_sync(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int probe = sub_setup_output(handle, h, 200, 140);
    if (probe < 0) return -1;
    if (!probe) return 0;
    SubClient *c = sub_open(h, handle);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    uint8_t *px = calloc(1, 200u * 140u * 4u);
    if (px == NULL) goto out;
    SubShm *root_shm = NULL, *red = NULL, *green = NULL, *yellow = NULL, *clear = NULL,
           *red2 = NULL;
    SubTop top;
    if (!sub_map_toplevel(c, 0, 0, 200, 140, &top)) goto out;
    root_shm = sub_shm_create(c, 200, 140);
    if (root_shm == NULL) goto out;
    sub_shm_fill(root_shm, 0, 0, 255, 255); /* opaque blue */
    if (!sub_attach_commit(c, top.surface, root_shm, 0, 0)) goto out;
    sub_pump(c, 4);
    stage = 1;
    if (!sub_capture(h, px, 200, 140) || !sub_px_is(px, 200, 15, 15, 0, 0, 255, 14))
        goto out;

    struct wl_surface *child = wl_compositor_create_surface(c->compositor);
    struct wl_subsurface *sub = wl_subcompositor_get_subsurface(c->subcompositor,
                                                               child, top.surface);
    if (child == NULL || sub == NULL) goto out;
    wl_subsurface_set_position(sub, 10, 10);
    red = sub_shm_create(c, 20, 20);
    if (red == NULL) goto out;
    sub_shm_fill(red, 255, 0, 0, 255);
    stage = 2;
    /* Synchronized (initial mode): child commit is cached, invisible. */
    if (!sub_attach_commit(c, child, red, 0, 0)) goto out;
    WmwlSurface *child_host = NULL;
    WmwlSurface *it;
    wl_list_for_each(it, &h->surfaces, link) {
        if (it->role == WM_ROLE_SUBSURFACE && it->parent != NULL
            && it->parent->id == top.win) {
            child_host = it;
            break;
        }
    }
    if (child_host == NULL || !child_host->sub_cached_valid
        || child_host->buffer != NULL || child_host->sub_x != 0
        || child_host->sub_y != 0)
        goto out;
    if (!sub_capture(h, px, 200, 140) || !sub_px_is(px, 200, 15, 15, 0, 0, 255, 14))
        goto out;
    /* Pending position is also parent-state: it stays at (10,10) until the
     * root surface commits, then applies atomically with the cached buffer. */
    wl_subsurface_set_position(sub, 20, 15);
    /* A synchronized child ignores FIFO waits. A timestamp staged for
     * the following commit must survive application of this cached one. */
    child_host->fifo_barrier = 1;
    child_host->fifo_wait_pending = 1;
    wl_surface_commit(child);
    sub_pump(c, 4);
    if (child_host->sub_x != 0 || child_host->sub_y != 0) goto out;
    child_host->timestamp_pending = 1;
    child_host->pending_deadline = UINT64_MAX;
    sub_surface_commit(c, top.surface);
    stage = 3;
    if (!child_host->timestamp_pending || child_host->commit_waits ||
        child_host->pending_deadline != UINT64_MAX || child_host->fifo_wait_pending) goto out;
    child_host->timestamp_pending = 0;
    if (!sub_capture(h, px, 200, 140)
        || !sub_px_is(px, 200, 25, 25, 255, 0, 0, 14)
        || !sub_px_is(px, 200, 15, 15, 0, 0, 255, 14))
        goto out;
    if (child_host->sub_cached_valid || child_host->buffer == NULL
        || child_host->sub_x != 20 || child_host->sub_y != 15)
        goto out;

    /* Desynchronized: child commit applies immediately, no parent commit. */
    wl_subsurface_set_desync(sub);
    green = sub_shm_create(c, 20, 20);
    if (green == NULL) goto out;
    sub_shm_fill(green, 0, 255, 0, 255);
    stage = 4;
    if (!sub_attach_commit(c, child, green, 0, 0)) goto out;
    if (!sub_capture(h, px, 200, 140) || !sub_px_is(px, 200, 25, 25, 0, 255, 0, 14))
        goto out;

    /* Synchronized NULL attach hides only when the parent applies it. */
    wl_subsurface_set_sync(sub);
    wl_surface_attach(child, NULL, 0, 0);
    wl_surface_commit(child);
    sub_pump(c, 4);
    stage = 5;
    if (!sub_capture(h, px, 200, 140) || !sub_px_is(px, 200, 25, 25, 0, 255, 0, 14))
        goto out;
    sub_surface_commit(c, top.surface);
    stage = 6;
    if (!sub_capture(h, px, 200, 140) || !sub_px_is(px, 200, 25, 25, 0, 0, 255, 14))
        goto out;

    /* Nested synchronized subtree: grandchild commit + child commit remain
     * cached until the root parent applies. */
    wl_subsurface_set_desync(sub);
    wl_surface_attach(child, green->buffer, 0, 0);
    wl_surface_damage(child, 0, 0, 20, 20);
    wl_surface_commit(child);
    sub_pump(c, 4);
    struct wl_surface *mid = wl_compositor_create_surface(c->compositor);
    struct wl_subsurface *mid_sub = wl_subcompositor_get_subsurface(c->subcompositor,
                                                                   mid, top.surface);
    if (mid == NULL || mid_sub == NULL) goto out;
    wl_subsurface_set_position(mid_sub, 50, 10);
    clear = sub_shm_create(c, 30, 30);
    if (clear == NULL) goto out;
    sub_shm_fill(clear, 0, 0, 0, 0); /* transparent buffer still maps mid */
    if (!sub_attach_commit(c, mid, clear, 0, 0)) goto out; /* sync cached */
    struct wl_surface *grand = wl_compositor_create_surface(c->compositor);
    struct wl_subsurface *grand_sub = wl_subcompositor_get_subsurface(c->subcompositor,
                                                                     grand, mid);
    if (grand == NULL || grand_sub == NULL) goto out;
    wl_subsurface_set_position(grand_sub, 5, 5);
    yellow = sub_shm_create(c, 10, 10);
    if (yellow == NULL) goto out;
    sub_shm_fill(yellow, 255, 255, 0, 255);
    stage = 7;
    if (!sub_attach_commit(c, grand, yellow, 0, 0)) goto out; /* cached */
    sub_surface_commit(c, mid); /* mid itself synchronized -> cached */
    if (!sub_capture(h, px, 200, 140) || !sub_px_is(px, 200, 58, 18, 0, 0, 255, 14))
        goto out;
    sub_surface_commit(c, top.surface);
    stage = 8;
    if (!sub_capture(h, px, 200, 140) || !sub_px_is(px, 200, 58, 18, 255, 255, 0, 14))
        goto out;

    /* Unmap parent: whole tree hidden. */
    if (!wmwl_unmap(handle, top.win)) goto out;
    sub_pump_host(h, 4);
    stage = 9;
    if (!sub_capture(h, px, 200, 140) || !sub_px_is(px, 200, 58, 18, 23, 26, 33, 14))
        goto out;
    if (!wmwl_map(handle, top.win)) goto out;
    sub_surface_commit(c, top.surface);
    stage = 10;
    if (!sub_capture(h, px, 200, 140) || !sub_px_is(px, 200, 58, 18, 255, 255, 0, 14))
        goto out;

    /* Destroy parent while a synchronized child has cached state: child is
     * unparented, cached buffer dropped, host remains alive. */
    struct wl_surface *pending = wl_compositor_create_surface(c->compositor);
    struct wl_subsurface *pending_sub = wl_subcompositor_get_subsurface(c->subcompositor,
                                                                       pending, top.surface);
    if (pending == NULL || pending_sub == NULL) goto out;
    red2 = sub_shm_create(c, 12, 12);
    if (red2 == NULL) goto out;
    sub_shm_fill(red2, 255, 0, 0, 255);
    wl_subsurface_set_position(pending_sub, 120, 10);
    if (!sub_attach_commit(c, pending, red2, 0, 0)) goto out;
    wl_subsurface_destroy(mid_sub);
    wl_subsurface_destroy(grand_sub);
    wl_subsurface_destroy(sub);
    wl_surface_destroy(mid);
    wl_surface_destroy(grand);
    wl_surface_destroy(child);
    sub_pump(c, 4);
    /* Destroy the parent surface directly (role object kept alive client-side
     * is inert server-side once the wl_surface disappears). */
    wl_surface_destroy(top.surface);
    top.surface = NULL;
    sub_pump(c, 8);
    stage = 11;
    if (!c->alive) goto out;
    if (!sub_capture(h, px, 200, 140)) goto out;
    if (pending_sub != NULL) wl_subsurface_destroy(pending_sub);
    if (pending != NULL) wl_surface_destroy(pending);
    sub_pump(c, 4);
    if (!c->alive) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[sub-test]: sync failed at stage %d\n", stage);
    free(px);
    sub_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* 2. Subsurface stacking: above/below siblings and below parent              */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_subsurface_stack(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int probe = sub_setup_output(handle, h, 120, 100);
    if (probe < 0) return -1;
    if (!probe) return 0;
    SubClient *c = sub_open(h, handle);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    uint8_t *px = calloc(1, 120u * 100u * 4u);
    if (px == NULL) goto out;
    SubTop top;
    /* Both the assigned frame and the buffer are smaller than the child tree. */
    if (!sub_map_toplevel(c, 0, 0, 40, 40, &top)) goto out;
    SubShm *root_shm = sub_shm_create(c, 40, 40);
    SubShm *red = sub_shm_create(c, 30, 30);
    SubShm *green = sub_shm_create(c, 30, 30);
    if (root_shm == NULL || red == NULL || green == NULL) goto out;
    sub_shm_fill(root_shm, 0, 0, 255, 255);
    sub_shm_fill(red, 255, 0, 0, 255);
    sub_shm_fill(green, 0, 255, 0, 255);
    if (!sub_attach_commit(c, top.surface, root_shm, 0, 0)) goto out;
    sub_pump(c, 4);

    struct wl_surface *a = wl_compositor_create_surface(c->compositor);
    struct wl_subsurface *sa = wl_subcompositor_get_subsurface(c->subcompositor,
                                                              a, top.surface);
    struct wl_surface *b = wl_compositor_create_surface(c->compositor);
    struct wl_subsurface *sb = wl_subcompositor_get_subsurface(c->subcompositor,
                                                              b, top.surface);
    if (a == NULL || b == NULL || sa == NULL || sb == NULL) goto out;
    wl_subsurface_set_position(sa, 5, 5);
    wl_subsurface_set_position(sb, 20, 20);
    if (!sub_attach_commit(c, a, red, 0, 0)) goto out;
    if (!sub_attach_commit(c, b, green, 0, 0)) goto out;
    sub_surface_commit(c, top.surface);
    sub_pump(c, 4);
    stage = 1;
    /* Default: later sibling B is top-most above parent and A. */
    if (!sub_capture(h, px, 120, 100)
        || !sub_px_is(px, 120, 25, 25, 0, 255, 0, 14)
        || !sub_px_is(px, 120, 10, 10, 255, 0, 0, 14)
        || !sub_px_is(px, 120, 45, 45, 0, 255, 0, 14))
        goto out;

    /* Half-red premultiplied over opaque blue. */
    SubShm *half = sub_shm_create(c, 30, 30);
    if (!half) goto out;
    sub_shm_fill(half, 128, 0, 0, 128);
    if (!sub_attach_commit(c, a, half, 0, 0)) goto out;
    sub_surface_commit(c, top.surface);
    if (!sub_capture(h, px, 120, 100) || !sub_px_is(px, 120, 10, 10, 128, 0, 127, 10))
        goto out;
    if (!sub_attach_commit(c, a, red, 0, 0)) goto out;
    sub_surface_commit(c, top.surface);

    /* place_below(B, A): B moves under A, remains visible outside A. */
    wl_subsurface_place_below(sb, a);
    sub_surface_commit(c, top.surface);
    stage = 2;
    if (!sub_capture(h, px, 120, 100)
        || !sub_px_is(px, 120, 25, 25, 255, 0, 0, 14)
        || !sub_px_is(px, 120, 45, 45, 0, 255, 0, 14)
        || !sub_px_is(px, 120, 10, 10, 255, 0, 0, 14))
        goto out;

    /* place_above(B, A) restores B on top. */
    wl_subsurface_place_above(sb, a);
    sub_surface_commit(c, top.surface);
    stage = 3;
    if (!sub_capture(h, px, 120, 100)
        || !sub_px_is(px, 120, 25, 25, 0, 255, 0, 14))
        goto out;

    /* Place A below the parent surface: parent content covers A where it is
     * opaque, while A still renders outside the parent buffer. Move B out of
     * the way so it cannot cover the checked parent pixel. */
    wl_subsurface_place_below(sa, top.surface);
    wl_subsurface_set_position(sa, 30, 30); /* now covers 30..60 */
    wl_subsurface_set_position(sb, 70, 10);
    sub_surface_commit(c, top.surface);
    stage = 4;
    if (!sub_capture(h, px, 120, 100)
        || !sub_px_is(px, 120, 35, 35, 0, 0, 255, 14)  /* parent covers A */
        || !sub_px_is(px, 120, 45, 45, 255, 0, 0, 14))  /* A outside parent */
        goto out;

    /* Place B below parent too, then A above parent: above parent is on top. */
    wl_subsurface_place_below(sb, top.surface);
    wl_subsurface_place_above(sa, top.surface);
    wl_subsurface_set_position(sa, 5, 5);
    sub_surface_commit(c, top.surface);
    stage = 5;
    if (!sub_capture(h, px, 120, 100)
        || !sub_px_is(px, 120, 10, 10, 255, 0, 0, 14))
        goto out;

    wl_subsurface_destroy(sa);
    wl_subsurface_destroy(sb);
    wl_surface_destroy(a);
    wl_surface_destroy(b);
    sub_pump(c, 4);
    if (!c->alive) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[sub-test]: stack failed at stage %d\n", stage);
    free(px);
    sub_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* 3. Recursive subsurface input hit testing and coordinate mapping           */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_subsurface_hit(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int probe = sub_setup_output(handle, h, 160, 120);
    if (probe < 0) return -1;
    if (!probe) return 0;
    SubClient *c = sub_open(h, handle);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    SubTop top;
    if (!sub_map_toplevel(c, 20, 20, 80, 60, &top)) goto out;
    SubShm *root_shm = sub_shm_create(c, 80, 60);
    SubShm *green = sub_shm_create(c, 30, 20);
    SubShm *yellow = sub_shm_create(c, 20, 20);
    SubShm *cyan = sub_shm_create(c, 6, 6);
    if (root_shm == NULL || green == NULL || yellow == NULL || cyan == NULL) goto out;
    sub_shm_fill(root_shm, 0, 0, 255, 255);
    sub_shm_fill(green, 0, 255, 0, 255);
    sub_shm_fill(yellow, 255, 255, 0, 255);
    sub_shm_fill(cyan, 0, 255, 255, 255);
    if (!sub_attach_commit(c, top.surface, root_shm, 0, 0)) goto out;
    if (sub_get_pointer(c) == NULL) goto out;
    wmwl_test_inject_pointer(handle, 150, 110, 0, 0);
    sub_pump(c, 6);

    struct wl_surface *child1 = wl_compositor_create_surface(c->compositor);
    struct wl_subsurface *sub1 = wl_subcompositor_get_subsurface(c->subcompositor,
                                                                 child1, top.surface);
    if (child1 == NULL || sub1 == NULL) goto out;
    wl_subsurface_set_position(sub1, 10, 5); /* screen origin (30,25) */
    if (!sub_attach_commit(c, child1, green, 0, 0)) goto out;
    sub_surface_commit(c, top.surface); /* sync child commit applied */
    sub_pump(c, 4);

    wl_subsurface_set_position(sub1, 75, 5);
    sub_surface_commit(c, top.surface);
    sub_pump(c, 4);
    wmwl_test_inject_pointer(handle, 110, 30, 0, 0);
    sub_pump(c, 6);
    if (c->ptr_focus != child1 || wl_fixed_to_int(c->enter_x) != 15) goto out;
    wmwl_test_inject_pointer(handle, 150, 110, 0, 0);
    wl_subsurface_set_position(sub1, 10, 5);
    sub_surface_commit(c, top.surface);
    sub_pump(c, 4);

    /* Pointer enters the actual child surface with child-local coordinates. */
    stage = 1;
    wmwl_test_inject_pointer(handle, 35, 30, 0, 0); /* child-local (5,5) */
    sub_pump(c, 6);
    if (c->ptr_focus != child1 || c->last_enter_surface != child1
        || wl_fixed_to_int(c->enter_x) != 5 || wl_fixed_to_int(c->enter_y) != 5)
        goto out;
    int moves_before = c->ptr_motions;
    int enters_before = c->ptr_enters;
    wmwl_test_inject_pointer(handle, 40, 35, 0, 0); /* child-local (10,10) */
    sub_pump(c, 6);
    if (c->ptr_motions <= moves_before || c->ptr_enters != enters_before
        || wl_fixed_to_int(c->motion_x) != 10 || wl_fixed_to_int(c->motion_y) != 10)
        goto out;
    if (wmwl_test_scene_window_at(handle, 40, 35) != top.win) goto out;

    /* WM/button event keeps the root window id while the client receives the
     * button on the child pointer focus. */
    int buttons_before = c->ptr_buttons;
    wmwl_test_inject_pointer(handle, 40, 35, 0x110u, 1);
    sub_pump(c, 4);
    stage = 2;
    if (c->ptr_buttons <= buttons_before) goto out;
    if (sub_expect_button_win(h, WM_EVENT_BUTTON_PRESS) != top.win) goto out;
    wmwl_test_inject_pointer(handle, 40, 35, 0x110u, 0);
    sub_pump(c, 4);

    /* Partial input region on the subsurface: a point outside it falls
     * through to the root; a point inside still hits the child. */
    struct wl_region *part = wl_compositor_create_region(c->compositor);
    if (part == NULL) goto out;
    wl_region_add(part, 0, 0, 10, 10);
    wl_surface_set_input_region(child1, part);
    wl_region_destroy(part);
    wl_surface_commit(child1);
    wl_surface_commit(top.surface);
    sub_pump(c, 6);
    stage = 3;
    wmwl_test_inject_pointer(handle, 45, 35, 0, 0); /* child area, outside region */
    sub_pump(c, 6);
    if (c->ptr_focus != top.surface
        || wl_fixed_to_int(c->motion_x) != 25 || wl_fixed_to_int(c->motion_y) != 15)
        goto out;
    wmwl_test_inject_pointer(handle, 33, 28, 0, 0); /* child-local (3,3) inside */
    sub_pump(c, 6);
    if (c->ptr_focus != child1
        || wl_fixed_to_int(c->enter_x) != 3 || wl_fixed_to_int(c->enter_y) != 3)
        goto out;

    /* Empty input region rejects the whole child. */
    struct wl_region *empty = wl_compositor_create_region(c->compositor);
    if (empty == NULL) goto out;
    wl_surface_set_input_region(child1, empty);
    wl_region_destroy(empty);
    wl_surface_commit(child1);
    wl_surface_commit(top.surface);
    sub_pump(c, 6);
    stage = 4;
    wmwl_test_inject_pointer(handle, 33, 28, 0, 0);
    sub_pump(c, 6);
    if (c->ptr_focus != top.surface) goto out;
    wl_surface_set_input_region(child1, NULL);
    wl_surface_commit(child1);
    wl_surface_commit(top.surface);
    sub_pump(c, 6);
    wmwl_test_inject_pointer(handle, 33, 28, 0, 0);
    sub_pump(c, 6);
    if (c->ptr_focus != child1) goto out;

    /* Sibling ordering: later-added child2 is on top in overlap, then
     * place_above(child1, child2) brings child1 to the top. */
    struct wl_surface *child2 = wl_compositor_create_surface(c->compositor);
    struct wl_subsurface *sub2 = wl_subcompositor_get_subsurface(c->subcompositor,
                                                                 child2, top.surface);
    if (child2 == NULL || sub2 == NULL) goto out;
    wl_subsurface_set_position(sub2, 25, 10); /* screen origin (45,30) */
    if (!sub_attach_commit(c, child2, yellow, 0, 0)) goto out;
    sub_surface_commit(c, top.surface);
    sub_pump(c, 6);
    stage = 5;
    wmwl_test_inject_pointer(handle, 50, 35, 0, 0); /* child2-local (5,5) */
    sub_pump(c, 6);
    if (c->ptr_focus != child2
        || wl_fixed_to_int(c->enter_x) != 5 || wl_fixed_to_int(c->enter_y) != 5)
        goto out;
    wl_subsurface_place_above(sub1, child2);
    sub_surface_commit(c, top.surface);
    sub_pump(c, 6);
    wmwl_test_inject_pointer(handle, 50, 35, 0, 0); /* child1-local (20,10) */
    sub_pump(c, 6);
    stage = 6;
    if (c->ptr_focus != child1
        || wl_fixed_to_int(c->enter_x) != 20 || wl_fixed_to_int(c->enter_y) != 10)
        goto out;
    wl_subsurface_place_below(sub1, child2);
    sub_surface_commit(c, top.surface);
    sub_pump(c, 6);
    wmwl_test_inject_pointer(handle, 50, 35, 0, 0);
    sub_pump(c, 6);
    if (c->ptr_focus != child2) goto out;

    /* Nested grandchild: deep hit with recursive relative coordinates. */
    struct wl_surface *grand = wl_compositor_create_surface(c->compositor);
    struct wl_subsurface *grand_sub = wl_subcompositor_get_subsurface(c->subcompositor,
                                                                     grand, child1);
    if (grand == NULL || grand_sub == NULL) goto out;
    wl_subsurface_set_position(grand_sub, 2, 3); /* screen origin (32,28) */
    if (!sub_attach_commit(c, grand, cyan, 0, 0)) goto out;
    sub_surface_commit(c, child1);
    sub_surface_commit(c, top.surface);
    sub_pump(c, 6);
    stage = 7;
    wmwl_test_inject_pointer(handle, 34, 30, 0, 0); /* grand-local (2,2) */
    sub_pump(c, 6);
    if (c->ptr_focus != grand
        || wl_fixed_to_int(c->enter_x) != 2 || wl_fixed_to_int(c->enter_y) != 2)
        goto out;

    /* Touch focus also routes to the actual hit subsurface with its local
     * coordinates. */
    stage = 8;
    if (!wmwl_test_set_touch_capable(handle, 1)) goto out;
    sub_pump(c, 4);
    if (sub_get_touch(c) == NULL) goto out;
    host_touch_down(h, 7, 1000u, 34.0, 30.0);
    sub_pump(c, 6);
    if (c->touch_downs < 1 || c->last_touch_surface != grand
        || wl_fixed_to_int(c->touch_x) != 2 || wl_fixed_to_int(c->touch_y) != 2)
        goto out;
    host_touch_motion(h, 7, 1010u, 36.0, 31.0); /* grand-local (4,3) */
    host_touch_frame(h);
    sub_pump(c, 4);
    if (c->touch_motions < 1
        || wl_fixed_to_int(c->touch_motion_x) != 4
        || wl_fixed_to_int(c->touch_motion_y) != 3)
        goto out;
    host_touch_up(h, 7, 1020u);
    sub_pump(c, 4);
    if (c->touch_ups < 1) goto out;
    wmwl_test_set_touch_capable(handle, 0);

    wl_subsurface_destroy(grand_sub);
    wl_subsurface_destroy(sub2);
    wl_subsurface_destroy(sub1);
    wl_surface_destroy(grand);
    wl_surface_destroy(child2);
    wl_surface_destroy(child1);
    sub_pump(c, 4);
    if (!c->alive) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[sub-test]: hit failed at stage %d\n", stage);
    sub_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* 4. Session-lock surface/resource destruction regression (raw proxies)      */
/* ------------------------------------------------------------------------- */

#define SUB_LOCK_MANAGER_LOCK 1
#define SUB_LOCK_GET_SURFACE 1
#define SUB_LOCK_UNLOCK 2
#define SUB_LOCK_SURFACE_DESTROY 0
#define SUB_LOCK_SURFACE_ACK 1

static int sub_lock_destroy_raw(uint64_t handle, int mode);

int32_t wmwl_test_lock_destroy_uaf(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 160, 120, 60000, 0, 0, 0, 1)) return 0;
    for (int mode = 0; mode < 4; mode++) {
        if (!sub_lock_destroy_raw(handle, mode)) {
            fprintf(stderr, "instantwm[sub-test]: lock destroy mode %d failed\n", mode);
            return 0;
        }
        if ((h->session_lock != NULL) != (mode == 3) || h->lock_focus != NULL) {
            fprintf(stderr, "instantwm[sub-test]: lock state leaked after mode %d\n", mode);
            return 0;
        }
    }
    return 1;
}

static int sub_lock_destroy_raw(uint64_t handle, int mode) {
    WmwlHost *h = host_of(handle);
    SubClient *c = sub_open(h, handle);
    if (c == NULL) return 0;
    int ok = 0;
    if (c->lock_manager == NULL || c->compositor == NULL || c->output == NULL) {
        sub_close(c);
        return 0;
    }
    struct wl_proxy *lock = wl_proxy_marshal_flags(c->lock_manager, SUB_LOCK_MANAGER_LOCK,
        &ext_session_lock_v1_interface, wl_proxy_get_version(c->lock_manager), 0, NULL);
    if (lock == NULL) { sub_close(c); return 0; }
    sub_pump(c, 8);
    if (wmwl_session_locked(handle) != 1 || h->session_lock == NULL) goto out;
    struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
    if (surf == NULL) goto out;
    struct wl_proxy *lsurf = wl_proxy_marshal_flags(lock, SUB_LOCK_GET_SURFACE,
        &ext_session_lock_surface_v1_interface, wl_proxy_get_version(lock), 0,
        NULL, surf, c->output);
    if (lsurf == NULL) goto out_surf;
    sub_pump(c, 8);
    WmwlSurface *lock_focus = h->lock_focus;
    if (lock_focus == NULL || lock_focus->role != WM_ROLE_LOCK) goto out_lsurf;

    if (mode == 0) {
        /* Destroy the lock-surface role resource while its wl_surface lives:
         * lock focus clears, lock stays active with no surfaced output. */
        wl_proxy_marshal_flags(lsurf, SUB_LOCK_SURFACE_DESTROY, NULL,
                               wl_proxy_get_version(lsurf), WL_MARSHAL_FLAG_DESTROY);
        lsurf = NULL;
        sub_pump(c, 8);
        if (!c->alive || h->lock_focus != NULL || h->session_lock == NULL
            || wmwl_session_locked(handle) != 1)
            goto out_surf;
        /* Destroy the wl_surface now that the role resource is gone: no
         * freed-lock-surface backpointer remains. */
        wl_surface_destroy(surf);
        surf = NULL;
        sub_pump(c, 8);
        if (!c->alive || h->lock_focus != NULL) goto out;
        wl_proxy_marshal_flags(lock, SUB_LOCK_UNLOCK, NULL,
                               wl_proxy_get_version(lock), WL_MARSHAL_FLAG_DESTROY);
        lock = NULL;
        sub_pump(c, 8);
        ok = c->alive && wmwl_session_locked(handle) == 0
             && h->session_lock == NULL && h->lock_focus == NULL;
        goto out;
    } else if (mode == 1) {
        /* Destroy the wl_surface first while the lock surface resource
         * outlives it; then destroy the stale resource. */
        wl_surface_destroy(surf);
        surf = NULL;
        sub_pump(c, 8);
        if (!c->alive || h->lock_focus != NULL || wmwl_session_locked(handle) != 1)
            goto out_lsurf;
        wl_proxy_marshal_flags(lsurf, SUB_LOCK_SURFACE_DESTROY, NULL,
                               wl_proxy_get_version(lsurf), WL_MARSHAL_FLAG_DESTROY);
        lsurf = NULL;
        sub_pump(c, 8);
        if (!c->alive || h->lock_focus != NULL) goto out;
        wl_proxy_marshal_flags(lock, SUB_LOCK_UNLOCK, NULL,
                               wl_proxy_get_version(lock), WL_MARSHAL_FLAG_DESTROY);
        lock = NULL;
        sub_pump(c, 8);
        ok = c->alive && wmwl_session_locked(handle) == 0
             && h->session_lock == NULL && h->lock_focus == NULL;
        goto out;
    } else if (mode == 2) {
        /* Explicitly unlock while lock surface + wl_surface are alive:
         * leaves the session, destroys the lock surface resource, clears all
         * focus/state without leaving stale pointers. */
        wl_proxy_marshal_flags(lock, SUB_LOCK_UNLOCK, NULL,
                               wl_proxy_get_version(lock), WL_MARSHAL_FLAG_DESTROY);
        lock = NULL;
        sub_pump(c, 8);
        if (!c->alive || h->session_lock != NULL || h->lock_focus != NULL
            || wmwl_session_locked(handle) != 0)
            goto out_lsurf;
        /* Client-side proxies for the server-destroyed role/surface are
         * already inert; disconnect cleans them. */
        lsurf = NULL;
        surf = NULL;
        ok = 1;
        goto out;
    } else {
        /* Abrupt disconnect while a lock surface is active: resource teardown
         * must clear focus but leave the session locked. */
        sub_close(c);
        c = NULL;
        sub_pump_host(h, 10);
        ok = h->session_lock != NULL && h->lock_focus == NULL
             && wmwl_session_locked(handle) == 1;
        return ok;
    }

out_lsurf:
    if (lsurf != NULL)
        wl_proxy_marshal_flags(lsurf, SUB_LOCK_SURFACE_DESTROY, NULL,
                               wl_proxy_get_version(lsurf), WL_MARSHAL_FLAG_DESTROY);
    lsurf = NULL;
out_surf:
    if (surf != NULL) wl_surface_destroy(surf);
    surf = NULL;
out:
    if (lock != NULL)
        wl_proxy_marshal_flags(lock, SUB_LOCK_UNLOCK, NULL,
                               wl_proxy_get_version(lock), WL_MARSHAL_FLAG_DESTROY);
    sub_pump(c, 8);
    if (c != NULL) sub_close(c);
    return ok;
}
