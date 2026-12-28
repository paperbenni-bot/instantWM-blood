/*
 * wayland_xdg_tests.c - native xdg-shell protocol regression clients moved
 * out of the production xdg-shell host translation unit.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include "../instantwm/protocols/ext-transient-seat-v1-client-protocol.h"

/* ------------------------------------------------------------------------- */
/* Native xdg-shell protocol regression hooks (Blood integration tests)       */
/* ------------------------------------------------------------------------- */

typedef struct XdgTestClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *xdg;
    struct ext_transient_seat_manager_v1 *transient_seat_manager;
    int alive;
} XdgTestClient;

static int xt_pump(XdgTestClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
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

static void xt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    XdgTestClient *c = data;
    if (iface == NULL) return;
    if (strcmp(iface, wl_compositor_interface.name) == 0)
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4 ? version : 4);
    else if (strcmp(iface, wl_shm_interface.name) == 0)
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (strcmp(iface, wl_seat_interface.name) == 0) {
        if (c->seat == NULL)
            c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                       version < 9 ? version : 9);
    }
    else if (strcmp(iface, ext_transient_seat_manager_v1_interface.name) == 0)
        c->transient_seat_manager = wl_registry_bind(
            reg, name, &ext_transient_seat_manager_v1_interface, 1);
    else if (strcmp(iface, xdg_wm_base_interface.name) == 0)
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 5 ? version : 5);
}

static void xt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener xt_registry_listener = {
    .global = xt_registry_global,
    .global_remove = xt_registry_remove,
};

static int xt_open(WmwlHost *h, uint64_t handle, XdgTestClient *c) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    if (h == NULL || h->socket[0] == 0) return 0;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { c->alive = 0; return 0; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        return 0;
    }
    wl_registry_add_listener(c->registry, &xt_registry_listener, c);
    xt_pump(c, 6);
    return c->alive && c->compositor != NULL && c->shm != NULL
        && c->xdg != NULL && c->seat != NULL;
}

static void xt_close(XdgTestClient *c) {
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

static int xt_expect_error(XdgTestClient *c, const struct wl_interface *iface,
                           uint32_t code, const char *label) {
    if (c == NULL || c->display == NULL) return 0;
    for (int i = 0; i < 24; i++) {
        if (wl_display_get_error(c->display) == EPROTO) break;
        xt_pump(c, 1);
    }
    if (wl_display_get_error(c->display) != EPROTO) {
        fprintf(stderr, "instantwm[xdg-test]: %s: no protocol error (err=%d)\n",
                label, wl_display_get_error(c->display));
        return 0;
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t got_code = wl_display_get_protocol_error(c->display, &got_iface, &got_id);
    if (got_iface != iface || got_code != code) {
        fprintf(stderr, "instantwm[xdg-test]: %s: expected %s(%u), got %s(%u)\n",
                label, iface != NULL ? iface->name : "?", (unsigned)code,
                got_iface != NULL ? got_iface->name : "?", (unsigned)got_code);
        return 0;
    }
    return 1;
}

static void xt_drain_events(WmwlHost *h) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
}

static int xt_wait_map_request_full(WmwlHost *h, uint32_t *win,
                                    int32_t *w, int32_t *h_out) {
    WmwlEvent ev;
    for (int i = 0; i < 2048; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == WM_EVENT_MAP_REQUEST) {
            *win = ev.win;
            if (w != NULL) *w = ev.w;
            if (h_out != NULL) *h_out = ev.h;
            return 1;
        }
    }
    return 0;
}

static int xt_wait_map_request(WmwlHost *h, uint32_t *win) {
    return xt_wait_map_request_full(h, win, NULL, NULL);
}

typedef struct XdgTestBuf {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int32_t w, h;
} XdgTestBuf;

static int xt_buf_new(XdgTestClient *c, XdgTestBuf *b, int32_t w, int32_t h,
                      uint32_t argb) {
    memset(b, 0, sizeof *b);
    if (c->shm == NULL || w <= 0 || h <= 0) return 0;
    size_t size = (size_t)w * (size_t)h * 4u;
    int fd = memfd_create("instantwm-xdg-test", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    for (size_t i = 0; i < size; i += 4) {
        data[i] = (uint8_t)(argb & 0xffu);
        data[i + 1] = (uint8_t)((argb >> 8) & 0xffu);
        data[i + 2] = (uint8_t)((argb >> 16) & 0xffu);
        data[i + 3] = (uint8_t)((argb >> 24) & 0xffu);
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return 0; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (b->buffer == NULL) { munmap(data, size); return 0; }
    b->data = data;
    b->size = size;
    b->w = w;
    b->h = h;
    return 1;
}

static void xt_buf_destroy(XdgTestBuf *b) {
    if (b == NULL) return;
    if (b->buffer != NULL) { wl_buffer_destroy(b->buffer); b->buffer = NULL; }
    if (b->data != NULL) { munmap(b->data, b->size); b->data = NULL; }
}

typedef struct XdgTestTop {
    XdgTestClient *c;
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    uint32_t win;
    int32_t map_w, map_h;
    int auto_ack;
    int configure_count;
    uint32_t serials[16];
    int serial_count;
    int32_t last_w, last_h;
    uint32_t states[16];
    int state_count;
    int bounds_count;
    int32_t bounds_w, bounds_h;
    int caps_count;
    uint32_t caps[8];
    int close_count;
    XdgTestBuf buf;
    int has_buf;
} XdgTestTop;

static void xt_top_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    XdgTestTop *t = data;
    if (t->serial_count < 16) t->serials[t->serial_count++] = serial;
    if (t->auto_ack) xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener xt_top_xs_listener = {
    .configure = xt_top_xs_configure,
};

static void xt_top_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w,
                                int32_t h, struct wl_array *states) {
    (void)tl;
    XdgTestTop *t = data;
    t->configure_count++;
    t->last_w = w;
    t->last_h = h;
    t->state_count = 0;
    if (states != NULL && states->data != NULL) {
        uint32_t *vals = states->data;
        size_t n = states->size / sizeof(uint32_t);
        for (size_t i = 0; i < n && t->state_count < 16; i++)
            t->states[t->state_count++] = vals[i];
    }
}
static void xt_top_tl_close(void *data, struct xdg_toplevel *tl) {
    (void)tl;
    ((XdgTestTop *)data)->close_count++;
}
static void xt_top_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)tl;
    XdgTestTop *t = data;
    t->bounds_count++;
    t->bounds_w = w;
    t->bounds_h = h;
}
static void xt_top_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)tl;
    XdgTestTop *t = data;
    t->caps_count = 0;
    if (caps != NULL && caps->data != NULL) {
        uint32_t *vals = caps->data;
        size_t n = caps->size / sizeof(uint32_t);
        for (size_t i = 0; i < n && t->caps_count < 8; i++)
            t->caps[t->caps_count++] = vals[i];
    }
}
static const struct xdg_toplevel_listener xt_top_tl_listener = {
    .configure = xt_top_tl_configure,
    .close = xt_top_tl_close,
    .configure_bounds = xt_top_tl_bounds,
    .wm_capabilities = xt_top_tl_caps,
};

static int xt_top_create_sized(XdgTestClient *c, XdgTestTop *t, const char *title,
                               int32_t min_w, int32_t min_h,
                               int32_t max_w, int32_t max_h) {
    memset(t, 0, sizeof *t);
    t->c = c;
    t->auto_ack = 1;
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    t->surface = wl_compositor_create_surface(c->compositor);
    if (t->surface == NULL) return 0;
    t->xs = xdg_wm_base_get_xdg_surface(c->xdg, t->surface);
    if (t->xs == NULL) return 0;
    xdg_surface_add_listener(t->xs, &xt_top_xs_listener, t);
    t->tl = xdg_surface_get_toplevel(t->xs);
    if (t->tl == NULL) return 0;
    xdg_toplevel_add_listener(t->tl, &xt_top_tl_listener, t);
    if (title != NULL) xdg_toplevel_set_title(t->tl, title);
    if (min_w > 0 || min_h > 0) xdg_toplevel_set_min_size(t->tl, min_w, min_h);
    if (max_w > 0 || max_h > 0) xdg_toplevel_set_max_size(t->tl, max_w, max_h);
    wl_surface_commit(t->surface);
    xt_pump(c, 6);
    return xt_wait_map_request_full(c->host, &t->win, &t->map_w, &t->map_h);
}

static int xt_top_create(XdgTestClient *c, XdgTestTop *t, const char *title) {
    return xt_top_create_sized(c, t, title, 0, 0, 0, 0);
}

static int xt_top_map(XdgTestClient *c, XdgTestTop *t, int32_t x, int32_t y,
                      int32_t w, int32_t h) {
    if (!wmwl_configure(c->handle, t->win, x, y, w, h)) return 0;
    if (!wmwl_map(c->handle, t->win)) return 0;
    xt_pump(c, 4);
    return 1;
}

static int xt_top_attach(XdgTestClient *c, XdgTestTop *t, int32_t w, int32_t h,
                         uint32_t argb) {
    if (!xt_buf_new(c, &t->buf, w, h, argb)) return 0;
    t->has_buf = 1;
    wl_surface_attach(t->surface, t->buf.buffer, 0, 0);
    wl_surface_damage(t->surface, 0, 0, w, h);
    wl_surface_commit(t->surface);
    xt_pump(c, 4);
    return 1;
}

static void xt_top_destroy(XdgTestTop *t) {
    if (t->tl != NULL) { xdg_toplevel_destroy(t->tl); t->tl = NULL; }
    if (t->xs != NULL) { xdg_surface_destroy(t->xs); t->xs = NULL; }
    if (t->surface != NULL) { wl_surface_destroy(t->surface); t->surface = NULL; }
    if (t->has_buf) { xt_buf_destroy(&t->buf); t->has_buf = 0; }
}

typedef struct XdgTestPopup {
    XdgTestClient *c;
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_popup *pop;
    int auto_ack;
    int configure_count;
    uint32_t serials[8];
    int serial_count;
    int32_t x, y, w, h;
    int repositioned_count;
    uint32_t last_token;
    int done_count;
} XdgTestPopup;

static void xt_popup_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    XdgTestPopup *p = data;
    if (p->serial_count < 8) p->serials[p->serial_count++] = serial;
    if (p->auto_ack) xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener xt_popup_xs_listener = {
    .configure = xt_popup_xs_configure,
};

static void xt_popup_configure(void *data, struct xdg_popup *pop, int32_t x,
                               int32_t y, int32_t w, int32_t h) {
    (void)pop;
    XdgTestPopup *p = data;
    p->configure_count++;
    p->x = x;
    p->y = y;
    p->w = w;
    p->h = h;
}
static void xt_popup_done(void *data, struct xdg_popup *pop) {
    (void)pop;
    ((XdgTestPopup *)data)->done_count++;
}
static void xt_popup_repositioned(void *data, struct xdg_popup *pop, uint32_t token) {
    (void)pop;
    XdgTestPopup *p = data;
    p->repositioned_count++;
    p->last_token = token;
}
static const struct xdg_popup_listener xt_popup_listener = {
    .configure = xt_popup_configure,
    .popup_done = xt_popup_done,
    .repositioned = xt_popup_repositioned,
};

static struct xdg_positioner *xt_positioner(XdgTestClient *c, int32_t w, int32_t h,
                                            int32_t ax, int32_t ay, int32_t aw, int32_t ah,
                                            uint32_t anchor, uint32_t gravity,
                                            uint32_t constraint, int32_t ox, int32_t oy) {
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
    if (pos == NULL) return NULL;
    xdg_positioner_set_size(pos, w, h);
    xdg_positioner_set_anchor_rect(pos, ax, ay, aw, ah);
    xdg_positioner_set_anchor(pos, anchor);
    xdg_positioner_set_gravity(pos, gravity);
    xdg_positioner_set_constraint_adjustment(pos, constraint);
    xdg_positioner_set_offset(pos, ox, oy);
    return pos;
}

static int xt_popup_create(XdgTestClient *c, XdgTestPopup *p, struct xdg_surface *parent,
                           int32_t w, int32_t h, int32_t ax, int32_t ay, int32_t aw, int32_t ah,
                           uint32_t anchor, uint32_t gravity, uint32_t constraint,
                           int32_t ox, int32_t oy, int auto_ack, int commit) {
    memset(p, 0, sizeof *p);
    p->c = c;
    p->auto_ack = auto_ack;
    if (c->compositor == NULL || c->xdg == NULL || parent == NULL) return 0;
    p->surface = wl_compositor_create_surface(c->compositor);
    if (p->surface == NULL) return 0;
    p->xs = xdg_wm_base_get_xdg_surface(c->xdg, p->surface);
    if (p->xs == NULL) return 0;
    xdg_surface_add_listener(p->xs, &xt_popup_xs_listener, p);
    struct xdg_positioner *pos = xt_positioner(c, w, h, ax, ay, aw, ah,
                                               anchor, gravity, constraint, ox, oy);
    if (pos == NULL) return 0;
    p->pop = xdg_surface_get_popup(p->xs, parent, pos);
    xdg_positioner_destroy(pos);
    if (p->pop == NULL) return 0;
    xdg_popup_add_listener(p->pop, &xt_popup_listener, p);
    if (commit) {
        wl_surface_commit(p->surface);
        xt_pump(c, 6);
    }
    return 1;
}

static void xt_popup_destroy(XdgTestPopup *p) {
    if (p->pop != NULL) { xdg_popup_destroy(p->pop); p->pop = NULL; }
    if (p->xs != NULL) { xdg_surface_destroy(p->xs); p->xs = NULL; }
    if (p->surface != NULL) { wl_surface_destroy(p->surface); p->surface = NULL; }
}

static int xt_state_has(XdgTestTop *t, uint32_t state) {
    for (int i = 0; i < t->state_count; i++) {
        if (t->states[i] == state) return 1;
    }
    return 0;
}

static int xt_count_configure_events(WmwlHost *h, uint32_t win, uint32_t *modes,
                                     int64_t *values, int cap) {
    WmwlEvent ev;
    int n = 0;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind != WM_EVENT_CONFIGURE_REQUEST || ev.win != win) continue;
        if (n < cap) {
            modes[n] = ev.mode;
            values[n] = ev.data[0];
        }
        n++;
    }
    return n;
}

static int xt_count_property_events(WmwlHost *h, uint32_t win, uint32_t *modes, int cap) {
    WmwlEvent ev;
    int n = 0;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind != WM_EVENT_PROPERTY_NOTIFY || ev.win != win) continue;
        if (n < cap) modes[n] = ev.mode;
        n++;
    }
    return n;
}

static int xt_count_expose_events(WmwlHost *h, uint32_t win) {
    WmwlEvent ev;
    int n = 0;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind == WM_EVENT_EXPOSE && ev.win == win) n++;
    }
    return n;
}

int32_t wmwl_test_xdg_shell_surface(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;

    /* Role conflicts: a second get_toplevel/get_popup errors on the existing
     * role surface; binding xdg_surface for a surface that already has one
     * errors with wm_base.role. */
    {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        (void)xdg_surface_get_toplevel(xs);
        (void)xdg_surface_get_toplevel(xs);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "second get_toplevel")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "role-parent")) { xt_close(&c); return 0; }
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        struct xdg_positioner *pos = xt_positioner(&c, 40, 30, 0, 0, 10, 10,
            XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0);
        (void)xdg_surface_get_popup(xs, t.xs, pos);
        (void)xdg_surface_get_toplevel(xs);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "toplevel after popup role")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        (void)xdg_wm_base_get_xdg_surface(c.xdg, surf);
        (void)xdg_wm_base_get_xdg_surface(c.xdg, surf);
        if (!xt_expect_error(&c, &xdg_wm_base_interface, XDG_WM_BASE_ERROR_ROLE,
                             "second get_xdg_surface")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        (void)xdg_surface_get_toplevel(xs);
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c.xdg);
        (void)xdg_surface_get_popup(xs, NULL, pos);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "get_popup on toplevel role")) ok = 0;
        xt_close(&c);
    }

    /* Window geometry: pending state is not visible until commit; commit
     * latches it; zero/negative sizes raise invalid_size. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "geometry-test")) {
            xt_close(&c); return 0;
        }
        if (!xt_top_map(&c, &t, 10, 20, 120, 80)) { xt_close(&c); return 0; }
        WmwlProps props;
        memset(&props, 0, sizeof props);
        if (!wmwl_read_props(handle, t.win, &props) || props.w != 120 || props.h != 80) {
            fprintf(stderr, "instantwm[xdg-test]: initial geometry %dx%d\n",
                    (int)props.w, (int)props.h);
            ok = 0;
        }
        if (ok) {
            xdg_surface_set_window_geometry(t.xs, 10, 20, 60, 40);
            xt_pump(&c, 4);
            memset(&props, 0, sizeof props);
            if (!wmwl_read_props(handle, t.win, &props) || props.w != 120 || props.h != 80) {
                fprintf(stderr, "instantwm[xdg-test]: pending geometry latched early %dx%d\n",
                        (int)props.w, (int)props.h);
                ok = 0;
            }
        }
        if (ok) {
            wl_surface_commit(t.surface);
            xt_pump(&c, 4);
            memset(&props, 0, sizeof props);
            if (!wmwl_read_props(handle, t.win, &props) || props.w != 60 || props.h != 40) {
                fprintf(stderr, "instantwm[xdg-test]: committed geometry %dx%d\n",
                        (int)props.w, (int)props.h);
                ok = 0;
            }
        }
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        xdg_surface_set_window_geometry(xs, 0, 0, 0, 20);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_INVALID_SIZE, "zero geometry width")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        xdg_surface_set_window_geometry(xs, 0, 0, 20, -1);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_INVALID_SIZE, "negative geometry height")) ok = 0;
        xt_close(&c);
    }

    /* ack_configure: out-of-order pending acks are accepted; duplicate,
     * unknown/stale and zero serials are invalid. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "ack-test")) { xt_close(&c); return 0; }
        t.auto_ack = 0;
        if (!xt_top_map(&c, &t, 0, 0, 120, 90)) { xt_close(&c); return 0; }
        (void)wmwl_configure(handle, t.win, 0, 0, 150, 110);
        xt_pump(&c, 5);
        if (t.serial_count < 2) {
            fprintf(stderr, "instantwm[xdg-test]: expected two configure serials, got %d\n",
                    t.serial_count);
            ok = 0;
        }
        if (ok) {
            xdg_surface_ack_configure(t.xs, t.serials[1]);
            xdg_surface_ack_configure(t.xs, t.serials[0]);
            xt_pump(&c, 4);
            WmwlProps props;
            memset(&props, 0, sizeof props);
            if (!c.alive || wl_display_get_error(c.display) != 0
                || !wmwl_read_props(handle, t.win, &props)
                || (props.flags & WM_PROP_CONFIGURED) == 0u) {
                fprintf(stderr, "instantwm[xdg-test]: out-of-order acks failed\n");
                ok = 0;
            }
        }
        if (ok) {
            xdg_surface_ack_configure(t.xs, t.serials[0]);
            if (!xt_expect_error(&c, &xdg_surface_interface,
                                 XDG_SURFACE_ERROR_INVALID_SERIAL, "duplicate ack")) ok = 0;
        }
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "stale-ack")) { xt_close(&c); return 0; }
        t.auto_ack = 0;
        if (!xt_top_map(&c, &t, 0, 0, 120, 90)) { xt_close(&c); return 0; }
        xt_pump(&c, 4);
        if (t.serial_count < 1) ok = 0;
        if (ok) {
            xdg_surface_ack_configure(t.xs, t.serials[0] + 424242u);
            if (!xt_expect_error(&c, &xdg_surface_interface,
                                 XDG_SURFACE_ERROR_INVALID_SERIAL, "stale ack")) ok = 0;
        }
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        xdg_surface_ack_configure(xs, 0);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_SURFACE_ERROR_INVALID_SERIAL, "zero ack")) ok = 0;
        xt_close(&c);
    }
    return ok ? 1 : 0;
}

int32_t wmwl_test_xdg_shell_toplevel(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "top-props")) { xt_close(&c); return 0; }
        if (!xt_top_map(&c, &t, 20, 30, 200, 150)) { xt_close(&c); return 0; }
        if (!xt_top_attach(&c, &t, 200, 150, 0xFF224466u)) { xt_close(&c); return 0; }
        xt_drain_events(h);
        xdg_toplevel_set_title(t.tl, "new-title");
        xdg_toplevel_set_app_id(t.tl, "new.app");
        xdg_toplevel_set_max_size(t.tl, 640, 480);
        xdg_toplevel_set_min_size(t.tl, 200, 150);
        xt_pump(&c, 5);
        uint32_t modes[8];
        int n = xt_count_property_events(h, t.win, modes, 8);
        if (n != 4 || modes[0] != WM_PROP_ID_TITLE || modes[1] != WM_PROP_ID_APP_ID
            || modes[2] != WM_PROP_ID_SIZE || modes[3] != WM_PROP_ID_SIZE) {
            fprintf(stderr, "instantwm[xdg-test]: property event order n=%d\n", n);
            ok = 0;
        }
        WmwlProps props;
        memset(&props, 0, sizeof props);
        if (ok && (!wmwl_read_props(handle, t.win, &props)
                   || strcmp((const char *)props.title, "new-title") != 0
                   || strcmp((const char *)props.app_id, "new.app") != 0
                   || props.min_w != 200 || props.min_h != 150
                   || props.max_w != 640 || props.max_h != 480)) {
            fprintf(stderr, "instantwm[xdg-test]: toplevel props mismatch\n");
            ok = 0;
        }
        if (ok) {
            /* Re-sending identical size hints is a client no-op and must not
             * wake the WM with another property event. */
            xt_drain_events(h);
            xdg_toplevel_set_max_size(t.tl, 640, 480);
            xdg_toplevel_set_min_size(t.tl, 200, 150);
            xt_pump(&c, 4);
            n = xt_count_property_events(h, t.win, modes, 8);
            if (n != 0) {
                fprintf(stderr, "instantwm[xdg-test]: duplicate hints n=%d\n", n);
                ok = 0;
            }
        }
        if (ok) {
            /* Replacing the attached buffer on a mapped toplevel must keep
             * drawable state: no redundant expose (and wl_surface.enter). */
            xt_drain_events(h);
            XdgTestBuf b2;
            if (!xt_buf_new(&c, &b2, 200, 150, 0xFF335577u)) {
                ok = 0;
            } else {
                wl_surface_attach(t.surface, b2.buffer, 0, 0);
                wl_surface_damage(t.surface, 0, 0, 200, 150);
                wl_surface_commit(t.surface);
                xt_pump(&c, 4);
                if (xt_count_expose_events(h, t.win) != 0) {
                    fprintf(stderr, "instantwm[xdg-test]: redundant expose on buffer replace\n");
                    ok = 0;
                }
                xt_buf_destroy(&b2);
            }
        }
        if (ok) {
            /* Configure requests preserve order and set/unset flags. */
            xt_drain_events(h);
            xdg_toplevel_set_maximized(t.tl);
            xdg_toplevel_unset_maximized(t.tl);
            xdg_toplevel_set_fullscreen(t.tl, NULL);
            xdg_toplevel_unset_fullscreen(t.tl);
            xdg_toplevel_set_minimized(t.tl);
            xt_pump(&c, 4);
            uint32_t req_modes[8] = { 0 };
            int64_t req_vals[8] = { 0 };
            n = xt_count_configure_events(h, t.win, req_modes, req_vals, 8);
            if (n != 5
                || req_modes[0] != WM_CONFIGURE_MAXIMIZE || req_vals[0] != 1
                || req_modes[1] != WM_CONFIGURE_MAXIMIZE || req_vals[1] != 0
                || req_modes[2] != WM_CONFIGURE_FULLSCREEN || req_vals[2] != 1
                || req_modes[3] != WM_CONFIGURE_FULLSCREEN || req_vals[3] != 0
                || req_modes[4] != WM_CONFIGURE_MINIMIZE || req_vals[4] != 1) {
                fprintf(stderr, "instantwm[xdg-test]: configure request events n=%d\n", n);
                ok = 0;
            }
        }
        if (ok) {
            /* Parent property transition points at the parent window id. */
            xt_drain_events(h);
            XdgTestTop child;
            if (!xt_top_create(&c, &child, "top-child")) { xt_close(&c); return 0; }
            xt_drain_events(h);
            xdg_toplevel_set_parent(child.tl, t.tl);
            xt_pump(&c, 4);
            n = xt_count_property_events(h, child.win, modes, 8);
            memset(&props, 0, sizeof props);
            if (n != 1 || modes[0] != WM_PROP_ID_PARENT
                || !wmwl_read_props(handle, child.win, &props)
                || props.parent != t.win) {
                fprintf(stderr, "instantwm[xdg-test]: set_parent event/state failed n=%d parent=%u\n",
                        n, props.parent);
                ok = 0;
            }
            if (ok) {
                xt_drain_events(h);
                xdg_toplevel_set_parent(child.tl, NULL);
                xt_pump(&c, 4);
                n = xt_count_property_events(h, child.win, modes, 8);
                memset(&props, 0, sizeof props);
                if (n != 1 || modes[0] != WM_PROP_ID_PARENT
                    || !wmwl_read_props(handle, child.win, &props)
                    || props.parent != 0u) {
                    fprintf(stderr, "instantwm[xdg-test]: clear_parent failed\n");
                    ok = 0;
                }
            }
            if (ok) xt_top_destroy(&child);
        }
        if (ok) {
            /* v5 configure_bounds / wm_capabilities and state flags. */
            if (t.bounds_count < 1 || t.bounds_w != 640 || t.bounds_h != 480
                || t.caps_count != 3 || t.caps[0] != 2u
                || t.caps[1] != 3u || t.caps[2] != 4u) {
                fprintf(stderr, "instantwm[xdg-test]: bounds %d (%d x %d) caps %d\n",
                        t.bounds_count, (int)t.bounds_w, (int)t.bounds_h, t.caps_count);
                ok = 0;
            }
        }
        if (ok) {
            int before = t.configure_count;
            (void)wmwl_set_fullscreen(handle, t.win, 1);
            xt_pump(&c, 4);
            if (t.configure_count <= before || t.state_count != 1
                || !xt_state_has(&t, XDG_TOPLEVEL_STATE_FULLSCREEN)
                || t.last_w != 200 || t.last_h != 150) {
                fprintf(stderr, "instantwm[xdg-test]: fullscreen configure failed\n");
                ok = 0;
            }
            if (ok) {
                (void)wmwl_set_fullscreen(handle, t.win, 0);
                xt_pump(&c, 4);
                if (xt_state_has(&t, XDG_TOPLEVEL_STATE_FULLSCREEN)) {
                    fprintf(stderr, "instantwm[xdg-test]: fullscreen state stuck\n");
                    ok = 0;
                }
            }
            if (ok) {
                (void)wmwl_set_maximized(handle, t.win, 1, 1);
                xt_pump(&c, 4);
                if (t.state_count != 1 || !xt_state_has(&t, XDG_TOPLEVEL_STATE_MAXIMIZED)) {
                    fprintf(stderr, "instantwm[xdg-test]: maximized configure failed\n");
                    ok = 0;
                }
                (void)wmwl_set_maximized(handle, t.win, 1, 0);
                xt_pump(&c, 4);
                if (xt_state_has(&t, XDG_TOPLEVEL_STATE_MAXIMIZED)) {
                    fprintf(stderr, "instantwm[xdg-test]: half-maximized advertised\n");
                    ok = 0;
                }
                (void)wmwl_set_maximized(handle, t.win, 0, 0);
                xt_pump(&c, 2);
            }
            if (ok) {
                (void)wmwl_set_tiled(handle, t.win, 1);
                xt_pump(&c, 4);
                if (!xt_state_has(&t, XDG_TOPLEVEL_STATE_TILED_LEFT)
                    || !xt_state_has(&t, XDG_TOPLEVEL_STATE_TILED_RIGHT)
                    || !xt_state_has(&t, XDG_TOPLEVEL_STATE_TILED_TOP)
                    || !xt_state_has(&t, XDG_TOPLEVEL_STATE_TILED_BOTTOM)) {
                    fprintf(stderr, "instantwm[xdg-test]: tiled states missing\n");
                    ok = 0;
                }
                (void)wmwl_set_tiled(handle, t.win, 0);
                xt_pump(&c, 2);
            }
            if (ok) {
                (void)wmwl_focus(handle, t.win);
                xt_pump(&c, 4);
                if (!xt_state_has(&t, XDG_TOPLEVEL_STATE_ACTIVATED)) {
                    fprintf(stderr, "instantwm[xdg-test]: activated state missing\n");
                    ok = 0;
                }
                (void)wmwl_focus(handle, 0);
                xt_pump(&c, 2);
            }
        }
        xt_close(&c);
    }
    /* Compositor states are omitted when the configure size is unusable
     * (an unassigned toplevel maps with 0x0), and appear once a size is set. */
    if (ok) {
        /* Fresh client whose toplevel is mapped without layout_assigned. */
        XdgTestClient z;
        if (!xt_open(h, handle, &z)) return 0;
        xt_drain_events(h);
        XdgTestTop zt;
        if (!xt_top_create(&z, &zt, "zero-two")) { xt_close(&z); return 0; }
        if (!wmwl_map(handle, zt.win)) { xt_close(&z); return 0; }
        xt_pump(&z, 4);
        if (zt.last_w != 0 || zt.last_h != 0
            || zt.state_count != 0) {
            fprintf(stderr, "instantwm[xdg-test]: unassigned configure %dx%d states=%d\n",
                    (int)zt.last_w, (int)zt.last_h, zt.state_count);
            ok = 0;
        }
        if (ok) {
            (void)wmwl_set_fullscreen(handle, zt.win, 1);
            xt_pump(&z, 4);
            if (zt.last_w != 0 || zt.last_h != 0
                || xt_state_has(&zt, XDG_TOPLEVEL_STATE_FULLSCREEN)) {
                fprintf(stderr, "instantwm[xdg-test]: fullscreen advertised at 0x0\n");
                ok = 0;
            }
        }
        if (ok) {
            (void)wmwl_configure(handle, zt.win, 0, 0, 180, 120);
            xt_pump(&z, 4);
            if (zt.last_w != 180 || zt.last_h != 120
                || !xt_state_has(&zt, XDG_TOPLEVEL_STATE_FULLSCREEN)) {
                fprintf(stderr, "instantwm[xdg-test]: fullscreen missing after size %dx%d\n",
                        (int)zt.last_w, (int)zt.last_h);
                ok = 0;
            }
        }
        (void)wmwl_set_fullscreen(handle, zt.win, 0);
        xt_close(&z);
    }
    /* Fixed-size first commit (Qt-style min==max before any buffer): the
     * map request must advertise the requested size, never the 1x1
     * placeholder. */
    if (ok) {
        XdgTestClient fixed;
        if (!xt_open(h, handle, &fixed)) return 0;
        xt_drain_events(h);
        XdgTestTop ft;
        if (!xt_top_create_sized(&fixed, &ft, "fixed-hints", 700, 480, 700, 480)) {
            xt_close(&fixed);
            return 0;
        }
        if (ft.map_w != 700 || ft.map_h != 480) {
            fprintf(stderr, "instantwm[xdg-test]: fixed-size map request %dx%d\n",
                    (int)ft.map_w, (int)ft.map_h);
            ok = 0;
        }
        xt_top_destroy(&ft);
        xt_close(&fixed);
    }
    /* Recreating a toplevel role on the same wl_surface/xdg_surface must not
     * inherit old size hints, maximized/fullscreen or layout state. */
    if (ok) {
        XdgTestClient r;
        if (!xt_open(h, handle, &r)) return 0;
        xt_drain_events(h);
        XdgTestTop rt;
        if (!xt_top_create_sized(&r, &rt, "reopen-first", 300, 200, 400, 300)) {
            xt_close(&r);
            return 0;
        }
        xdg_toplevel_destroy(rt.tl);
        rt.tl = NULL;
        xt_pump(&r, 4);
        rt.tl = xdg_surface_get_toplevel(rt.xs);
        if (rt.tl == NULL) { ok = 0; }
        if (ok) {
            xdg_toplevel_add_listener(rt.tl, &xt_top_tl_listener, &rt);
            wl_surface_commit(rt.surface);
            xt_pump(&r, 6);
            uint32_t reopen_win = 0;
            WmwlProps props;
            memset(&props, 0, sizeof props);
            if (!xt_wait_map_request_full(h, &reopen_win, NULL, NULL)
                || !wmwl_read_props(handle, reopen_win, &props)
                || props.min_w != 0 || props.min_h != 0
                || props.max_w != 0 || props.max_h != 0
                || props.w != 1 || props.h != 1) {
                fprintf(stderr,
                        "instantwm[xdg-test]: reopen inherited role state min=%dx%d max=%dx%d geo=%dx%d\n",
                        (int)props.min_w, (int)props.min_h, (int)props.max_w,
                        (int)props.max_h, (int)props.w, (int)props.h);
                ok = 0;
            }
        }
        if (rt.tl != NULL) { xdg_toplevel_destroy(rt.tl); rt.tl = NULL; }
        if (rt.xs != NULL) { xdg_surface_destroy(rt.xs); rt.xs = NULL; }
        if (rt.surface != NULL) { wl_surface_destroy(rt.surface); rt.surface = NULL; }
        xt_close(&r);
    }
    return ok ? 1 : 0;
}

int32_t wmwl_test_xdg_shell_popup(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    /* Incomplete positioner at get_popup. */
    {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "pop-pos")) { xt_close(&c); return 0; }
        struct wl_surface *psurf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c.xdg, psurf);
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c.xdg);
        (void)xdg_surface_get_popup(pxs, t.xs, pos);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_WM_BASE_ERROR_INVALID_POSITIONER, "incomplete positioner")) ok = 0;
        xt_close(&c);
    }
    /* Roleless parent. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct wl_surface *plain = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *plain_xs = xdg_wm_base_get_xdg_surface(c.xdg, plain);
        struct wl_surface *psurf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c.xdg, psurf);
        struct xdg_positioner *pos = xt_positioner(&c, 40, 30, 0, 0, 10, 10,
            XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0);
        (void)xdg_surface_get_popup(pxs, plain_xs, pos);
        if (!xt_expect_error(&c, &xdg_surface_interface,
                             XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT, "roleless parent")) ok = 0;
        xt_close(&c);
    }
    /* Positioner setter validation errors. */
    struct {
        int kind;
        const char *label;
    } perr[] = {
        { 0, "positioner zero size" },
        { 1, "positioner negative anchor rect" },
        { 2, "positioner invalid anchor" },
        { 3, "positioner invalid gravity" },
        { 4, "positioner invalid constraint mask" },
    };
    for (size_t i = 0; ok && i < sizeof perr / sizeof perr[0]; i++) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c.xdg);
        if (perr[i].kind == 0) xdg_positioner_set_size(pos, 0, 10);
        else if (perr[i].kind == 1) xdg_positioner_set_anchor_rect(pos, 0, 0, -1, 10);
        else if (perr[i].kind == 2) xdg_positioner_set_anchor(pos, 99u);
        else if (perr[i].kind == 3) xdg_positioner_set_gravity(pos, 99u);
        else xdg_positioner_set_constraint_adjustment(pos, 0x40u);
        if (!xt_expect_error(&c, &xdg_positioner_interface,
                             XDG_POSITIONER_ERROR_INVALID_INPUT, perr[i].label)) ok = 0;
        xt_close(&c);
    }
    /* Reposition errors: incomplete positioner before unmapped state, then
     * unmapped popup error. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "repos-err")) { xt_close(&c); return 0; }
        XdgTestPopup p;
        if (!xt_popup_create(&c, &p, t.xs, 40, 30, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 0)) {
            xt_close(&c); return 0;
        }
        struct xdg_positioner *bad = xdg_wm_base_create_positioner(c.xdg);
        xdg_popup_reposition(p.pop, bad, 7u);
        if (!xt_expect_error(&c, &xdg_popup_interface,
                             XDG_WM_BASE_ERROR_INVALID_POSITIONER, "reposition bad positioner")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "repos-unmapped")) { xt_close(&c); return 0; }
        XdgTestPopup p;
        if (!xt_popup_create(&c, &p, t.xs, 40, 30, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 0)) {
            xt_close(&c); return 0;
        }
        struct xdg_positioner *good = xt_positioner(&c, 40, 30, 5, 5, 10, 10,
            XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0);
        xdg_popup_reposition(p.pop, good, 7u);
        if (!xt_expect_error(&c, &xdg_popup_interface,
                             XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE, "reposition unmapped popup")) ok = 0;
        xt_close(&c);
    }
    /* Successful reposition emits repositioned(token), configure and a new
     * xdg_surface configure for the new positioner geometry. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "repos-ok")) { xt_close(&c); return 0; }
        XdgTestPopup p;
        if (!xt_popup_create(&c, &p, t.xs, 40, 30, 0, 0, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        if (!p.configure_count || p.w != 40 || p.h != 30) {
            fprintf(stderr, "instantwm[xdg-test]: initial popup configure %dx%d count=%d\n",
                    (int)p.w, (int)p.h, p.configure_count);
            ok = 0;
        }
        if (ok) {
            struct xdg_positioner *pos = xt_positioner(&c, 50, 20, 10, 10, 5, 5,
                XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
                0, 20, 30);
            xdg_popup_reposition(p.pop, pos, 0x1234u);
            xdg_positioner_destroy(pos);
            xt_pump(&c, 6);
            if (p.repositioned_count != 1 || p.last_token != 0x1234u
                || p.x != 30 || p.y != 40 || p.w != 50 || p.h != 20
                || p.serial_count < 2) {
                fprintf(stderr, "instantwm[xdg-test]: reposition result rep=%d tok=%u at %d,%d %dx%d serials=%d\n",
                        p.repositioned_count, (unsigned)p.last_token,
                        (int)p.x, (int)p.y, (int)p.w, (int)p.h, p.serial_count);
                ok = 0;
            }
        }
        xt_close(&c);
    }
    /* Constraint adjustment: unconstrained bottom-right placement versus
     * flip-x/flip-y after the parent sits at the output edge. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "place-parent")) { xt_close(&c); return 0; }
        if (!xt_top_map(&c, &t, 400, 300, 200, 100)) { xt_close(&c); return 0; }
        XdgTestPopup p1;
        if (!xt_popup_create(&c, &p1, t.xs, 100, 80, 180, 92, 20, 10,
                             XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        if (p1.x != 200 || p1.y != 102 || p1.w != 100 || p1.h != 80) {
            fprintf(stderr, "instantwm[xdg-test]: unconstrained popup at %d,%d %dx%d\n",
                    (int)p1.x, (int)p1.y, (int)p1.w, (int)p1.h);
            ok = 0;
        }
        if (ok) {
            XdgTestPopup p2;
            if (!xt_popup_create(&c, &p2, t.xs, 100, 80, 180, 92, 20, 10,
                                 XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
                                 XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
                                 XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X
                                 | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
                                 0, 0, 1, 1)) {
                xt_close(&c); return 0;
            }
            if (p2.x != 80 || p2.y != 12 || p2.w != 100 || p2.h != 80) {
                fprintf(stderr, "instantwm[xdg-test]: flipped popup at %d,%d %dx%d\n",
                        (int)p2.x, (int)p2.y, (int)p2.w, (int)p2.h);
                ok = 0;
            }
            xt_popup_destroy(&p2);
        }
        xt_close(&c);
    }
    return ok ? 1 : 0;
}

typedef struct XdgInputProbe {
    uint32_t press_serial, release_serial;
    uint32_t key_press_serial, key_release_serial;
    uint32_t press_serials[64];
    int press_count, release_count;
    int key_press_count, key_release_count;
} XdgInputProbe;

static void xt_probe_ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                               struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)p; (void)serial; (void)surface; (void)x; (void)y;
}
static void xt_probe_ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                               struct wl_surface *surface) {
    (void)data; (void)p; (void)serial; (void)surface;
}
static void xt_probe_ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                                wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)p; (void)time; (void)x; (void)y;
}
static void xt_probe_ptr_button(void *data, struct wl_pointer *p, uint32_t serial,
                                uint32_t time, uint32_t button, uint32_t state) {
    (void)p; (void)time; (void)button;
    XdgInputProbe *probe = data;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        probe->press_serial = serial;
        if (probe->press_count < 64)
            probe->press_serials[probe->press_count] = serial;
        probe->press_count++;
    } else {
        probe->release_serial = serial;
        probe->release_count++;
    }
}
static void xt_probe_ptr_axis(void *data, struct wl_pointer *p, uint32_t time,
                              uint32_t axis, wl_fixed_t value) {
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}
static void xt_probe_ptr_frame(void *data, struct wl_pointer *p) {
    (void)data; (void)p;
}
static void xt_probe_ptr_axis_source(void *data, struct wl_pointer *p, uint32_t source) {
    (void)data; (void)p; (void)source;
}
static void xt_probe_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time,
                                   uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void xt_probe_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis,
                                       int32_t discrete) {
    (void)data; (void)p; (void)axis; (void)discrete;
}
static void xt_probe_ptr_axis_value120(void *data, struct wl_pointer *p, uint32_t axis,
                                       int32_t value120) {
    (void)data; (void)p; (void)axis; (void)value120;
}
static void xt_probe_ptr_axis_relative(void *data, struct wl_pointer *p, uint32_t axis,
                                       uint32_t direction) {
    (void)data; (void)p; (void)axis; (void)direction;
}
static const struct wl_pointer_listener xt_probe_ptr_listener = {
    .enter = xt_probe_ptr_enter,
    .leave = xt_probe_ptr_leave,
    .motion = xt_probe_ptr_motion,
    .button = xt_probe_ptr_button,
    .axis = xt_probe_ptr_axis,
    .frame = xt_probe_ptr_frame,
    .axis_source = xt_probe_ptr_axis_source,
    .axis_stop = xt_probe_ptr_axis_stop,
    .axis_discrete = xt_probe_ptr_axis_discrete,
    .axis_value120 = xt_probe_ptr_axis_value120,
    .axis_relative_direction = xt_probe_ptr_axis_relative,
};

static void xt_probe_kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
                               int32_t fd, uint32_t size) {
    (void)data; (void)kb; (void)format; (void)size;
    if (fd >= 0) close(fd);
}
static void xt_probe_kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                              struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}
static void xt_probe_kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                              struct wl_surface *surface) {
    (void)data; (void)kb; (void)serial; (void)surface;
}
static void xt_probe_kb_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                            uint32_t time, uint32_t key, uint32_t state) {
    (void)kb; (void)time; (void)key;
    XdgInputProbe *probe = data;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        probe->key_press_serial = serial;
        probe->key_press_count++;
    } else {
        probe->key_release_serial = serial;
        probe->key_release_count++;
    }
}
static void xt_probe_kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                                  uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
    (void)data; (void)kb; (void)serial; (void)dep; (void)lat; (void)lock; (void)group;
}
static void xt_probe_kb_repeat_info(void *data, struct wl_keyboard *kb,
                                    int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}
static const struct wl_keyboard_listener xt_probe_kb_listener = {
    .keymap = xt_probe_kb_keymap,
    .enter = xt_probe_kb_enter,
    .leave = xt_probe_kb_leave,
    .key = xt_probe_kb_key,
    .modifiers = xt_probe_kb_modifiers,
    .repeat_info = xt_probe_kb_repeat_info,
};

static int xt_probe_top(XdgTestClient *c, XdgTestTop *t, const char *title) {
    if (!xt_top_create(c, t, title)) return 0;
    if (!xt_top_map(c, t, 10, 10, 200, 150)) return 0;
    if (!xt_top_attach(c, t, 200, 150, 0xFF224466u)) return 0;
    (void)wmwl_focus(c->handle, t->win);
    xt_pump(c, 4);
    return 1;
}

static struct wl_pointer *xt_probe_pointer(XdgTestClient *c, XdgInputProbe *probe) {
    if (c->seat == NULL) return NULL;
    struct wl_pointer *pointer = wl_seat_get_pointer(c->seat);
    if (pointer != NULL)
        wl_pointer_add_listener(pointer, &xt_probe_ptr_listener, probe);
    xt_pump(c, 4);
    return pointer;
}

static struct wl_keyboard *xt_probe_keyboard(XdgTestClient *c, XdgInputProbe *probe) {
    if (c->seat == NULL) return NULL;
    struct wl_keyboard *keyboard = wl_seat_get_keyboard(c->seat);
    if (keyboard != NULL)
        wl_keyboard_add_listener(keyboard, &xt_probe_kb_listener, probe);
    xt_pump(c, 4);
    return keyboard;
}

static int xt_probe_click(XdgTestClient *c, XdgInputProbe *probe) {
    (void)wmwl_test_inject_pointer(c->handle, 50, 50, 0u, 0);
    xt_pump(c, 2);
    (void)wmwl_test_inject_pointer(c->handle, 50, 50, 0x110u, 1);
    (void)wmwl_test_inject_pointer(c->handle, 50, 50, 0x110u, 0);
    xt_pump(c, 6);
    return probe->press_count >= 1 && probe->release_count >= 1
        && probe->press_serial != 0u && probe->release_serial != 0u
        && probe->press_serial != probe->release_serial;
}

static int xt_probe_grab_popup(XdgTestClient *c, XdgTestTop *t, XdgTestPopup *p,
                               const char *title) {
    (void)title;
    if (!xt_popup_create(c, p, t->xs, 60, 40, 5, 5, 10, 10,
                         XDG_POSITIONER_ANCHOR_TOP_LEFT,
                         XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1))
        return 0;
    return 1;
}

static void xt_probe_tseat_ready(void *data, struct ext_transient_seat_v1 *seat,
                                 uint32_t global_name) {
    (void)seat;
    *(uint32_t *)data = global_name;
}
static void xt_probe_tseat_denied(void *data, struct ext_transient_seat_v1 *seat) {
    (void)data; (void)seat;
}
static const struct ext_transient_seat_v1_listener xt_probe_tseat_listener = {
    .ready = xt_probe_tseat_ready,
    .denied = xt_probe_tseat_denied,
};

/* Regression for issue #25: the release event reaches the compositor before
 * the client submits xdg_popup.grab with the press serial. Also covers key
 * presses, serial ownership, seat validation and bounded history eviction. */
int32_t wmwl_test_xdg_shell_grab_serial_history(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;

    /* 1. Pointer press+release complete before the client creates its popup
     * and requests the grab with the press serial. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_probe_top(&c, &t, "grab-release-race")) { xt_close(&c); return 0; }
        XdgInputProbe probe = { 0 };
        struct wl_pointer *pointer = xt_probe_pointer(&c, &probe);
        if (pointer == NULL || !xt_probe_click(&c, &probe)) {
            fprintf(stderr, "instantwm[xdg-test]: probe press/release missing p=%u r=%u\n",
                    (unsigned)probe.press_serial, (unsigned)probe.release_serial);
            ok = 0;
        }
        if (ok && h->last_pointer_serial != probe.press_serial) {
            fprintf(stderr, "instantwm[xdg-test]: last pointer serial overwritten (%u vs %u)\n",
                    (unsigned)h->last_pointer_serial, (unsigned)probe.press_serial);
            ok = 0;
        }
        XdgTestPopup p;
        memset(&p, 0, sizeof p);
        if (ok && !xt_probe_grab_popup(&c, &t, &p, "grab-release-race")) ok = 0;
        if (ok) {
            xdg_popup_grab(p.pop, c.seat, probe.press_serial);
            xt_pump(&c, 5);
            WmwlSurface *grabbed = h->popup_grab;
            if (!c.alive || wl_display_get_error(c.display) != 0
                || grabbed == NULL || grabbed->popup_grabbed != 1
                || h->popup_grab_seat == NULL) {
                fprintf(stderr, "instantwm[xdg-test]: press serial grab after release failed alive=%d err=%d grab=%p\n",
                        c.alive, wl_display_get_error(c.display), (void *)grabbed);
                ok = 0;
            }
        }
        if (ok) {
            xdg_popup_destroy(p.pop);
            p.pop = NULL;
            xt_pump(&c, 4);
            if (h->popup_grab != NULL) {
                fprintf(stderr, "instantwm[xdg-test]: grab not cleared after destroy\n");
                ok = 0;
            }
        }
        if (pointer != NULL) wl_pointer_destroy(pointer);
        if (ok) xt_popup_destroy(&p);
        xt_top_destroy(&t);
        xt_close(&c);
    }

    /* 2. A key press remains valid after its release. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_probe_top(&c, &t, "grab-key-release")) { xt_close(&c); return 0; }
        XdgInputProbe probe = { 0 };
        struct wl_keyboard *keyboard = xt_probe_keyboard(&c, &probe);
        (void)wmwl_test_inject_key(handle, 30u, 1);
        (void)wmwl_test_inject_key(handle, 30u, 0);
        xt_pump(&c, 6);
        if (keyboard == NULL || probe.key_press_count < 1
            || probe.key_release_count < 1 || probe.key_press_serial == 0u
            || probe.key_press_serial == probe.key_release_serial) {
            fprintf(stderr, "instantwm[xdg-test]: key probe missing p=%u r=%u\n",
                    (unsigned)probe.key_press_serial,
                    (unsigned)probe.key_release_serial);
            ok = 0;
        }
        XdgTestPopup p;
        memset(&p, 0, sizeof p);
        if (ok && !xt_probe_grab_popup(&c, &t, &p, "grab-key-release")) ok = 0;
        if (ok) {
            xdg_popup_grab(p.pop, c.seat, probe.key_press_serial);
            xt_pump(&c, 5);
            if (!c.alive || wl_display_get_error(c.display) != 0
                || h->popup_grab == NULL || h->popup_grab->popup_grabbed != 1) {
                fprintf(stderr, "instantwm[xdg-test]: key press grab after release failed alive=%d err=%d\n",
                        c.alive, wl_display_get_error(c.display));
                ok = 0;
            }
        }
        if (keyboard != NULL) wl_keyboard_destroy(keyboard);
        if (ok) xt_popup_destroy(&p);
        xt_top_destroy(&t);
        xt_close(&c);
    }

    /* 3. The release serial itself is not a valid popup-grab serial. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_probe_top(&c, &t, "grab-release-serial")) { xt_close(&c); return 0; }
        XdgInputProbe probe = { 0 };
        struct wl_pointer *pointer = xt_probe_pointer(&c, &probe);
        if (pointer == NULL || !xt_probe_click(&c, &probe)) ok = 0;
        XdgTestPopup p;
        memset(&p, 0, sizeof p);
        if (ok && !xt_probe_grab_popup(&c, &t, &p, "grab-release-serial")) ok = 0;
        if (ok) {
            xdg_popup_grab(p.pop, c.seat, probe.release_serial);
            if (!xt_expect_error(&c, &xdg_popup_interface,
                                 XDG_POPUP_ERROR_INVALID_GRAB,
                                 "grab with release serial")) ok = 0;
        }
        if (pointer != NULL) wl_pointer_destroy(pointer);
        xt_close(&c);
    }

    /* 4. Unknown serial is rejected. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_probe_top(&c, &t, "grab-unknown-serial")) { xt_close(&c); return 0; }
        XdgInputProbe probe = { 0 };
        struct wl_pointer *pointer = xt_probe_pointer(&c, &probe);
        if (pointer == NULL || !xt_probe_click(&c, &probe)) ok = 0;
        XdgTestPopup p;
        memset(&p, 0, sizeof p);
        if (ok && !xt_probe_grab_popup(&c, &t, &p, "grab-unknown-serial")) ok = 0;
        if (ok) {
            uint32_t bad = probe.press_serial ^ 0x5A5A5A5Au;
            if (bad == 0u || bad == probe.press_serial) bad = probe.press_serial + 7777u;
            xdg_popup_grab(p.pop, c.seat, bad);
            if (!xt_expect_error(&c, &xdg_popup_interface,
                                 XDG_POPUP_ERROR_INVALID_GRAB,
                                 "grab with unknown serial")) ok = 0;
        }
        if (pointer != NULL) wl_pointer_destroy(pointer);
        xt_close(&c);
    }

    /* 5. A serial delivered to another client cannot be used by this client. */
    if (ok) {
        XdgTestClient a;
        if (!xt_open(h, handle, &a)) return 0;
        xt_drain_events(h);
        XdgTestTop ta;
        if (!xt_probe_top(&a, &ta, "grab-owner-a")) { xt_close(&a); return 0; }
        XdgInputProbe probe = { 0 };
        struct wl_pointer *pointer_a = xt_probe_pointer(&a, &probe);
        if (pointer_a == NULL || !xt_probe_click(&a, &probe)) ok = 0;
        XdgTestClient b;
        if (ok && !xt_open(h, handle, &b)) ok = 0;
        XdgTestTop tb;
        XdgTestPopup p;
        memset(&tb, 0, sizeof tb);
        memset(&p, 0, sizeof p);
        if (ok) {
            xt_drain_events(h);
            if (!xt_top_create(&b, &tb, "grab-owner-b")
                || !xt_probe_grab_popup(&b, &tb, &p, "grab-owner-b")) ok = 0;
        }
        if (ok) {
            xdg_popup_grab(p.pop, b.seat, probe.press_serial);
            if (!xt_expect_error(&b, &xdg_popup_interface,
                                 XDG_POPUP_ERROR_INVALID_GRAB,
                                 "grab with other client's serial")) ok = 0;
        }
        if (pointer_a != NULL) wl_pointer_destroy(pointer_a);
        if (ok) xt_close(&b);
        xt_top_destroy(&ta);
        xt_close(&a);
    }

    /* 6. A transient seat is not the seat that issued the pointer serial. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_probe_top(&c, &t, "grab-transient-seat")) { xt_close(&c); return 0; }
        XdgInputProbe probe = { 0 };
        struct wl_pointer *pointer = xt_probe_pointer(&c, &probe);
        if (pointer == NULL || !xt_probe_click(&c, &probe)) ok = 0;
        struct ext_transient_seat_v1 *tseat_handle = NULL;
        struct wl_seat *tseat = NULL;
        if (ok && c.transient_seat_manager == NULL) ok = 0;
        if (ok) {
            tseat_handle = ext_transient_seat_manager_v1_create(
                c.transient_seat_manager);
            if (tseat_handle == NULL) ok = 0;
        }
        uint32_t tseat_global = 0u;
        if (ok) {
            ext_transient_seat_v1_add_listener(
                tseat_handle, &xt_probe_tseat_listener, &tseat_global);
            for (int i = 0; ok && i < 8 && tseat_global == 0u; i++)
                xt_pump(&c, 2);
            if (tseat_global == 0u) ok = 0;
        }
        if (ok) {
            tseat = wl_registry_bind(c.registry, tseat_global,
                                     &wl_seat_interface, 5);
            if (tseat == NULL) ok = 0;
            else xt_pump(&c, 2);
        }
        XdgTestPopup p;
        memset(&p, 0, sizeof p);
        if (ok && !xt_probe_grab_popup(&c, &t, &p, "grab-transient-seat")) ok = 0;
        if (ok) {
            xdg_popup_grab(p.pop, tseat, probe.press_serial);
            if (!xt_expect_error(&c, &xdg_popup_interface,
                                 XDG_POPUP_ERROR_INVALID_GRAB,
                                 "grab with transient seat")) ok = 0;
        }
        if (pointer != NULL) wl_pointer_destroy(pointer);
        if (tseat != NULL) wl_seat_destroy(tseat);
        if (tseat_handle != NULL) ext_transient_seat_v1_destroy(tseat_handle);
        xt_close(&c);
    }

    /* 7. Bounded history eviction: after CAP+1 presses, the oldest serial is
     * rejected while the history stays bounded. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_probe_top(&c, &t, "grab-evicted-serial")) { xt_close(&c); return 0; }
        XdgInputProbe probe = { 0 };
        struct wl_pointer *pointer = xt_probe_pointer(&c, &probe);
        if (pointer == NULL || !xt_probe_click(&c, &probe)) ok = 0;
        if (ok) {
            for (uint32_t i = 0; i < WM_INPUT_SERIAL_HISTORY_CAP; i++) {
                (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 1);
                (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 0);
                xt_pump(&c, 2);
            }
            if (probe.press_count != (int)(WM_INPUT_SERIAL_HISTORY_CAP + 1)) {
                fprintf(stderr, "instantwm[xdg-test]: eviction probe count=%d\n",
                        probe.press_count);
                ok = 0;
            }
            if (ok && h->input_serial_history.count
                != (uint32_t)WM_INPUT_SERIAL_HISTORY_CAP) {
                fprintf(stderr, "instantwm[xdg-test]: history count=%u\n",
                        (unsigned)h->input_serial_history.count);
                ok = 0;
            }
            if (ok && (h->input_serial_history.entries[0].serial
                       != probe.press_serials[1]
                       || h->input_serial_history.entries[
                           WM_INPUT_SERIAL_HISTORY_CAP - 1].serial
                       != probe.press_serials[WM_INPUT_SERIAL_HISTORY_CAP])) {
                fprintf(stderr, "instantwm[xdg-test]: history eviction order mismatch\n");
                ok = 0;
            }
        }
        XdgTestPopup p;
        memset(&p, 0, sizeof p);
        if (ok && !xt_probe_grab_popup(&c, &t, &p, "grab-evicted-serial")) ok = 0;
        if (ok) {
            xdg_popup_grab(p.pop, c.seat, probe.press_serials[0]);
            if (!xt_expect_error(&c, &xdg_popup_interface,
                                 XDG_POPUP_ERROR_INVALID_GRAB,
                                 "grab with evicted serial")) ok = 0;
        }
        if (pointer != NULL) wl_pointer_destroy(pointer);
        xt_close(&c);
    }

    return ok ? 1 : 0;
}

int32_t wmwl_test_xdg_shell_grab(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    /* Serial 0 grab error. */
    {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "grab-zero")) { xt_close(&c); return 0; }
        XdgTestPopup p;
        if (!xt_popup_create(&c, &p, t.xs, 50, 40, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        xdg_popup_grab(p.pop, c.seat, 0u);
        if (!xt_expect_error(&c, &xdg_popup_interface,
                             XDG_POPUP_ERROR_INVALID_GRAB, "popup grab serial 0")) ok = 0;
        xt_close(&c);
    }
    /* Valid top grab, nested child grab, destroy child restores parent, then
     * destroy parent clears the grab. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "grab-tree")) { xt_close(&c); return 0; }
        if (!xt_top_map(&c, &t, 10, 10, 200, 150)) { xt_close(&c); return 0; }
        if (!xt_top_attach(&c, &t, 200, 150, 0xFF224466u)) { xt_close(&c); return 0; }
        xt_pump(&c, 5);
        (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 1);
        (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 0);
        xt_pump(&c, 6);
        uint32_t serial = h->last_pointer_serial;
        if (serial == 0u) {
            fprintf(stderr, "instantwm[xdg-test]: no pointer serial\n");
            ok = 0;
        }
        XdgTestPopup p1, p2;
        memset(&p1, 0, sizeof p1);
        memset(&p2, 0, sizeof p2);
        if (ok && !xt_popup_create(&c, &p1, t.xs, 60, 40, 5, 5, 10, 10,
                                   XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                   XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            ok = 0;
        }
        if (ok && !xt_popup_create(&c, &p2, p1.xs, 40, 30, 0, 0, 10, 10,
                                   XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                   XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            ok = 0;
        }
        WmwlSurface *top_s = surface_by_id(h, t.win);
        XdgTestBuf b1 = { 0 }, b2 = { 0 };
        if (ok && (!xt_buf_new(&c, &b1, 60, 40, 0xFF00AA00u)
                   || !xt_buf_new(&c, &b2, 40, 30, 0xFF0000AAu))) ok = 0;
        if (ok) {
            wl_surface_attach(p1.surface, b1.buffer, 0, 0);
            wl_surface_damage(p1.surface, 0, 0, 60, 40);
            wl_surface_commit(p1.surface);
            wl_surface_attach(p2.surface, b2.buffer, 0, 0);
            wl_surface_damage(p2.surface, 0, 0, 40, 30);
            wl_surface_commit(p2.surface);
            xt_pump(&c, 5);
            xdg_popup_grab(p1.pop, c.seat, serial);
            xt_pump(&c, 4);
            WmwlSurface *p1_s = h->popup_grab;
            if (p1_s == NULL || p1_s->popup_parent != top_s
                || p1_s->popup_grabbed != 1 || !c.alive) {
                fprintf(stderr, "instantwm[xdg-test]: top grab failed\n");
                ok = 0;
            }
            if (ok) {
                xdg_popup_grab(p2.pop, c.seat, serial);
                xt_pump(&c, 4);
                WmwlSurface *p2_s = h->popup_grab;
                if (p2_s == NULL || p2_s == p1_s
                    || p2_s->popup_parent != p1_s
                    || p2_s->popup_grab_parent != p1_s
                    || p2_s->popup_grabbed != 1
                    || h->popup_grab_seat == NULL) {
                    fprintf(stderr, "instantwm[xdg-test]: nested grab failed\n");
                    ok = 0;
                }
                if (ok) {
                    xdg_popup_destroy(p2.pop);
                    p2.pop = NULL;
                    xt_pump(&c, 4);
                    if (h->popup_grab != p1_s || p1_s->popup_grabbed != 1) {
                        fprintf(stderr, "instantwm[xdg-test]: grab not restored to parent\n");
                        ok = 0;
                    }
                    xdg_popup_destroy(p1.pop);
                    p1.pop = NULL;
                    xt_pump(&c, 4);
                    if (h->popup_grab != NULL || h->popup_grab_seat != NULL) {
                        fprintf(stderr, "instantwm[xdg-test]: grab not cleared\n");
                        ok = 0;
                    }
                }
            }
        }
        xt_buf_destroy(&b1);
        xt_buf_destroy(&b2);
        if (p2.xs != NULL) { xdg_surface_destroy(p2.xs); p2.xs = NULL; }
        if (p2.surface != NULL) { wl_surface_destroy(p2.surface); p2.surface = NULL; }
        if (p1.xs != NULL) { xdg_surface_destroy(p1.xs); p1.xs = NULL; }
        if (p1.surface != NULL) { wl_surface_destroy(p1.surface); p1.surface = NULL; }
        xt_close(&c);
    }
    /* Non-topmost destroy raises not_the_topmost_popup; parent/child
     * destruction then works child-first. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "destroy-top")) { xt_close(&c); return 0; }
        XdgTestPopup p1, p2;
        if (!xt_popup_create(&c, &p1, t.xs, 50, 40, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)
            || !xt_popup_create(&c, &p2, p1.xs, 40, 30, 0, 0, 10, 10,
                                XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        xdg_popup_destroy(p1.pop);
        if (!xt_expect_error(&c, &xdg_wm_base_interface,
                             XDG_WM_BASE_ERROR_NOT_THE_TOPMOST_POPUP, "non-topmost destroy")) ok = 0;
        xt_close(&c);
    }
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "destroy-ok")) { xt_close(&c); return 0; }
        XdgTestPopup p1, p2;
        if (!xt_popup_create(&c, &p1, t.xs, 50, 40, 5, 5, 10, 10,
                             XDG_POSITIONER_ANCHOR_TOP_LEFT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)
            || !xt_popup_create(&c, &p2, p1.xs, 40, 30, 0, 0, 10, 10,
                                XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        xdg_popup_destroy(p2.pop);
        p2.pop = NULL;
        xdg_popup_destroy(p1.pop);
        p1.pop = NULL;
        xt_pump(&c, 4);
        if (!c.alive || wl_display_get_error(c.display) != 0) ok = 0;
        xt_close(&c);
    }
    /* Destroying the parent toplevel dismisses the whole nested popup tree
     * with popup_done for each child. */
    if (ok) {
        XdgTestClient c;
        if (!xt_open(h, handle, &c)) return 0;
        xt_drain_events(h);
        XdgTestTop t;
        if (!xt_top_create(&c, &t, "dismiss-tree")) { xt_close(&c); return 0; }
        if (!xt_top_map(&c, &t, 40, 40, 200, 120)) { xt_close(&c); return 0; }
        if (!xt_top_attach(&c, &t, 200, 120, 0xFF101010u)) { xt_close(&c); return 0; }
        XdgTestPopup p1, p2;
        if (!xt_popup_create(&c, &p1, t.xs, 80, 60, 10, 10, 20, 10,
                             XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
                             XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)
            || !xt_popup_create(&c, &p2, p1.xs, 40, 30, 0, 0, 20, 10,
                                XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1, 1)) {
            xt_close(&c); return 0;
        }
        XdgTestBuf b1 = { 0 }, b2 = { 0 };
        if (!xt_buf_new(&c, &b1, 80, 60, 0xFF00FF00u)
            || !xt_buf_new(&c, &b2, 40, 30, 0xFF0000FFu)) {
            xt_close(&c); return 0;
        }
        wl_surface_attach(p1.surface, b1.buffer, 0, 0);
        wl_surface_damage(p1.surface, 0, 0, 80, 60);
        wl_surface_commit(p1.surface);
        wl_surface_attach(p2.surface, b2.buffer, 0, 0);
        wl_surface_damage(p2.surface, 0, 0, 40, 30);
        wl_surface_commit(p2.surface);
        xt_pump(&c, 6);
        wl_surface_destroy(t.surface);
        t.surface = NULL;
        t.xs = NULL;
        t.tl = NULL;
        xt_pump(&c, 8);
        if (p1.done_count < 1 || p2.done_count < 1 || !c.alive
            || wl_display_get_error(c.display) != 0) {
            fprintf(stderr, "instantwm[xdg-test]: tree dismiss done=%d/%d alive=%d\n",
                    p1.done_count, p2.done_count, c.alive);
            ok = 0;
        }
        xt_buf_destroy(&b1);
        xt_buf_destroy(&b2);
        xt_close(&c);
    }
    return ok ? 1 : 0;
}

int32_t wmwl_test_xdg_surface_reuse_destroy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    XdgTestClient c;
    if (!xt_open(h, handle, &c)) return 0;
    int ok = 1;
    xt_drain_events(h);
    XdgTestTop t;
    if (!xt_top_create(&c, &t, "reuse-first")) { xt_close(&c); return 0; }
    if (!xt_top_map(&c, &t, 0, 0, 120, 80)
        || !xt_top_attach(&c, &t, 120, 80, 0xFF112233u)) {
        xt_top_destroy(&t);
        xt_close(&c);
        return 0;
    }
    uint32_t first_win = t.win;
    struct wl_surface *surf = t.surface;
    xt_drain_events(h);

    /* Hide-to-tray teardown: destroy the xdg role objects while leaving the
     * wl_surface alive with a null-buffer commit. */
    xdg_toplevel_destroy(t.tl);
    t.tl = NULL;
    xdg_surface_destroy(t.xs);
    t.xs = NULL;
    wl_surface_attach(surf, NULL, 0, 0);
    wl_surface_commit(surf);
    xt_pump(&c, 5);
    int first_destroy = 0;
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind == WM_EVENT_DESTROY_NOTIFY && ev.win == first_win)
            first_destroy++;
    }
    if (first_destroy != 1) {
        fprintf(stderr, "instantwm[xdg-test]: first role destroy emitted %d events\n",
                first_destroy);
        ok = 0;
    }
    xt_buf_destroy(&t.buf);
    t.has_buf = 0;

    /* Reopen by assigning a new xdg_surface/toplevel to the same wl_surface. */
    if (ok) {
        t.xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        if (t.xs == NULL) ok = 0;
        else xdg_surface_add_listener(t.xs, &xt_top_xs_listener, &t);
    }
    if (ok) {
        t.tl = xdg_surface_get_toplevel(t.xs);
        if (t.tl == NULL) ok = 0;
        else xdg_toplevel_add_listener(t.tl, &xt_top_tl_listener, &t);
    }
    if (ok) {
        xdg_toplevel_set_title(t.tl, "reuse-second");
        wl_surface_commit(surf);
        xt_pump(&c, 6);
        if (!xt_wait_map_request(h, &t.win) || t.win == first_win) {
            fprintf(stderr, "instantwm[xdg-test]: reused surface did not map a new window\n");
            ok = 0;
        }
    }
    if (ok && !xt_top_map(&c, &t, 0, 0, 120, 80)) ok = 0;
    if (ok && !xt_top_attach(&c, &t, 120, 80, 0xFF445566u)) ok = 0;
    if (ok) {
        uint32_t second_win = t.win;
        xt_drain_events(h);
        xdg_toplevel_destroy(t.tl);
        t.tl = NULL;
        xdg_surface_destroy(t.xs);
        t.xs = NULL;
        wl_surface_attach(surf, NULL, 0, 0);
        wl_surface_commit(surf);
        xt_pump(&c, 5);
        int second_destroy = 0;
        for (int i = 0; i < 4096; i++) {
            if (!pop_event(h, &ev)) break;
            if (ev.kind == WM_EVENT_DESTROY_NOTIFY && ev.win == second_win)
                second_destroy++;
        }
        if (second_destroy != 1) {
            fprintf(stderr, "instantwm[xdg-test]: remapped role destroy emitted %d events\n",
                    second_destroy);
            ok = 0;
        }
    }

    if (t.tl != NULL) { xdg_toplevel_destroy(t.tl); t.tl = NULL; }
    if (t.xs != NULL) { xdg_surface_destroy(t.xs); t.xs = NULL; }
    xt_buf_destroy(&t.buf);
    t.has_buf = 0;
    if (surf != NULL) wl_surface_destroy(surf);
    xt_close(&c);
    return ok ? 1 : 0;
}
