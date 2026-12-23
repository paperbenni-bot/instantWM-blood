/*
 * wayland_tests.c - selftest and per-feature protocol tests (in-process clients).
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"
int32_t wmwl_test_capture(uint64_t handle, uint8_t *out, size_t len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL) return 0;
    if (len < (size_t)h->width * 4u * (size_t)h->height) return 0;
    return capture_scene_rgba(h, 0, 0, h->width, h->height, out) ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Selftest: a client of our own display, driven without blocking.            */
/* ------------------------------------------------------------------------- */

typedef struct SelftestState {
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *xdg;
    uint32_t configure_serial;
    int configured;
} SelftestState;

static void st_registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version) {
    SelftestState *st = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) st->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (strcmp(iface, wl_shm_interface.name) == 0) st->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (strcmp(iface, xdg_wm_base_interface.name) == 0) st->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 2 ? version : 2);
}
static void st_registry_remove(void *data, struct wl_registry *reg, uint32_t name) { (void)data; (void)reg; (void)name; }
static const struct wl_registry_listener st_registry_listener = {
    .global = st_registry_global,
    .global_remove = st_registry_remove,
};
static void st_xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    SelftestState *st = data;
    st->configure_serial = serial;
    st->configured = 1;
    xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener st_xdg_surface_listener = { .configure = st_xdg_surface_configure };
static void st_xdg_toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h, struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void st_xdg_toplevel_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static const struct xdg_toplevel_listener st_xdg_toplevel_listener = {
    .configure = st_xdg_toplevel_configure,
    .close = st_xdg_toplevel_close,
};

static int st_pump(WmwlHost *h, struct wl_display *c, int rounds) {
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c);
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(c) < 0) return 0;
        if (wl_display_prepare_read(c) == 0) {
            struct pollfd p = { wl_display_get_fd(c), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c);
                wl_display_dispatch_pending(c);
            } else {
                wl_display_cancel_read(c);
            }
        }
    }
    return 1;
}

/* Pop events until one of `kind` shows up; other events are discarded. */
static int st_expect_event(WmwlHost *h, uint32_t kind, WmwlEvent *found, int limit) {
    WmwlEvent ev;
    for (int i = 0; i < limit; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == kind) {
            if (found) *found = ev;
            return 1;
        }
    }
    return 0;
}

int32_t wmwl_selftest(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    struct wl_display *c = wl_display_connect(h->socket);
    if (c == NULL) return -2;
    int32_t rc = 1;
    SelftestState st;
    memset(&st, 0, sizeof st);
    struct wl_registry *reg = wl_display_get_registry(c);
    wl_registry_add_listener(reg, &st_registry_listener, &st);
    if (!st_pump(h, c, 8)) { rc = -3; goto out; }
    if (st.compositor == NULL || st.shm == NULL || st.xdg == NULL) { rc = -4; goto out; }

    struct wl_surface *surf = wl_compositor_create_surface(st.compositor);
    struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(st.xdg, surf);
    struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
    xdg_surface_add_listener(xs, &st_xdg_surface_listener, &st);
    xdg_toplevel_add_listener(tl, &st_xdg_toplevel_listener, &st);
    xdg_toplevel_set_title(tl, "selftest");
    xdg_toplevel_set_app_id(tl, "test.app");
    wl_surface_commit(surf);

    WmwlEvent found;
    memset(&found, 0, sizeof found);
    if (!st_pump(h, c, 8) || !st_expect_event(h, WM_EVENT_MAP_REQUEST, &found, 4096)) { rc = -5; goto out_win; }
    uint32_t win = found.win;
    if (win == 0) { rc = -5; goto out_win; }

    /* WM side: place and map, then the client must receive a configure. */
    if (!wmwl_configure(handle, win, 10, 20, 200, 100)) { rc = -6; goto out_win; }
    if (!wmwl_map(handle, win)) { rc = -6; goto out_win; }
    if (!st_pump(h, c, 8) || !st.configured) { rc = -7; goto out_win; }

    /* Attach a shm buffer and commit: the server must queue Expose. */
    int32_t w = 200, ht = 100;
    int32_t stride = w * 4;
    size_t size = (size_t)stride * (size_t)ht;
    int fd = memfd_create("instantwm-selftest", MFD_CLOEXEC);
    if (fd < 0) { rc = -8; goto out_win; }
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); rc = -8; goto out_win; }
    uint8_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) { close(fd); rc = -8; goto out_win; }
    for (size_t i = 0; i < size; i += 4) { px[i] = 0x40; px[i + 1] = 0x30; px[i + 2] = 0x20; px[i + 3] = 0xFF; }
    struct wl_shm_pool *pool = wl_shm_create_pool(st.shm, fd, (int32_t)size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, ht, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    munmap(px, size);
    close(fd);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage(surf, 0, 0, w, ht);
    wl_surface_commit(surf);
    if (!st_pump(h, c, 8) || !st_expect_event(h, WM_EVENT_EXPOSE, &found, 4096)) { rc = -9; goto out_buf; }

    /* Properties round-trip through the C window state. */
    WmwlProps props;
    if (!wmwl_read_props(handle, win, &props)) { rc = -10; goto out_buf; }
    if (strcmp((const char *)props.title, "selftest") != 0) { rc = -10; goto out_buf; }
    if (strcmp((const char *)props.app_id, "test.app") != 0) { rc = -10; goto out_buf; }
    if (props.w != 200 || props.h != 100) { rc = -10; goto out_buf; }

out_buf:
    wl_buffer_destroy(buf);
out_win:
    xdg_toplevel_destroy(tl);
    xdg_surface_destroy(xs);
    wl_surface_destroy(surf);
    wl_display_flush(c);
    /* drain the destroy notification so it does not leak into later tests */
    st_pump(h, c, 4);
out:
    wl_registry_destroy(reg);
    if (st.xdg != NULL) xdg_wm_base_destroy(st.xdg);
    if (st.shm != NULL) wl_shm_destroy(st.shm);
    if (st.compositor != NULL) wl_compositor_destroy(st.compositor);
    wl_display_flush(c);
    wl_display_disconnect(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Per-feature protocol tests: real in-process clients over our socket        */
/* ------------------------------------------------------------------------- */
/*
 * Each hook opens one or more libwayland clients against this host's own
 * socket (like wmwl_selftest), drives the protocol, and checks the result.
 * Headless-safe: no parent compositor involved. Hooks return 1 on success,
 * 0 on failure and -1 when the host has no socket (no XDG_RUNTIME_DIR): the
 * Blood tests skip -1.
 */

#define TC_MAX_MIMES 8

typedef struct TClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct wl_output *output;
    struct wl_data_device_manager *ddm;
    struct wl_data_device *data_device;
    struct xdg_wm_base *xdg;
    struct wl_proxy *inhibit_manager;
    struct wl_proxy *idle_notifier;
    struct wl_proxy *lock_manager;
    struct wl_proxy *screencopy;
    struct wl_proxy *layer_shell;
    /* data offer state */
    struct wl_data_offer *offer;
    char offer_mimes[TC_MAX_MIMES][64];
    int offer_mime_count;
    int selection_count;
    uint32_t last_button_serial;
    /* Input bookkeeping for the leave-once regression test. */
    int kb_enter_count, kb_leave_count, kb_leave_null;
    int ptr_enter_count, ptr_leave_count, ptr_leave_null;
    wl_fixed_t last_ptr_x, last_ptr_y;
    /* Every global the registry announced (name list for capability tests). */
    char seen[64][64];
    int seen_count;
} TClient;

static void tc_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    TClient *tc = data;
    if (tc->seen_count < 64) {
        snprintf(tc->seen[tc->seen_count], sizeof tc->seen[0], "%s", iface);
        tc->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        tc->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        tc->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        tc->seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        if (tc->output == NULL) tc->output = wl_registry_bind(reg, name, &wl_output_interface, version < 2 ? version : 2);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        tc->ddm = wl_registry_bind(reg, name, &wl_data_device_manager_interface, version < 3 ? version : 3);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        tc->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 2 ? version : 2);
    } else if (strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
        tc->inhibit_manager = (struct wl_proxy *)wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1);
    } else if (strcmp(iface, ext_idle_notifier_v1_interface.name) == 0) {
        tc->idle_notifier = (struct wl_proxy *)wl_registry_bind(reg, name, &ext_idle_notifier_v1_interface, 1);
    } else if (strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
        tc->lock_manager = (struct wl_proxy *)wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1);
    } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        tc->screencopy = (struct wl_proxy *)wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, 3);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        tc->layer_shell = (struct wl_proxy *)wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
    }
}

static void tc_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener tc_registry_listener = {
    .global = tc_registry_global,
    .global_remove = tc_registry_remove,
};

static int tc_pump(TClient *tc, int rounds) {
    WmwlHost *h = tc->host;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(tc->display);
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(tc->display) < 0) return 0;
        if (wl_display_prepare_read(tc->display) == 0) {
            struct pollfd p = { wl_display_get_fd(tc->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(tc->display);
                wl_display_dispatch_pending(tc->display);
            } else {
                wl_display_cancel_read(tc->display);
            }
        }
    }
    return 1;
}

/* Pump with a real wait: the server event loop may block up to timeout_ms so
 * idle timers can fire. */
static int tc_pump_wait(TClient *tc, int timeout_ms) {
    WmwlHost *h = tc->host;
    wl_display_flush(tc->display);
    wl_event_loop_dispatch(h->loop, timeout_ms);
    wl_display_flush_clients(h->display);
    if (wl_display_dispatch_pending(tc->display) < 0) return 0;
    if (wl_display_prepare_read(tc->display) == 0) {
        struct pollfd p = { wl_display_get_fd(tc->display), POLLIN, 0 };
        if (poll(&p, 1, 0) > 0) {
            wl_display_read_events(tc->display);
            wl_display_dispatch_pending(tc->display);
        } else {
            wl_display_cancel_read(tc->display);
        }
    }
    return 1;
}

static TClient *tc_open(WmwlHost *h) {
    if (h->socket[0] == 0) return NULL;
    TClient *tc = calloc(1, sizeof *tc);
    if (tc == NULL) return NULL;
    tc->host = h;
    tc->display = wl_display_connect(h->socket);
    if (tc->display == NULL) { free(tc); return NULL; }
    tc->registry = wl_display_get_registry(tc->display);
    wl_registry_add_listener(tc->registry, &tc_registry_listener, tc);
    tc_pump(tc, 6);
    return tc;
}

static void tc_close(TClient *tc) {
    if (tc == NULL) return;
    if (tc->display != NULL) {
        wl_display_flush(tc->display);
        wl_display_disconnect(tc->display);
    }
    free(tc);
}

static struct wl_buffer *tc_shm_buffer(TClient *tc, int32_t w, int32_t ht, uint8_t **data_out) {
    if (tc->shm == NULL || w <= 0 || ht <= 0) return NULL;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)ht;
    int fd = memfd_create("instantwm-test-buffer", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return NULL; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    memset(data, 0, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(tc->shm, fd, (int32_t)size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, ht, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (data_out != NULL) *data_out = data;
    else munmap(data, size);
    return buf;
}

/* --- clipboard round trip ------------------------------------------------- */

typedef struct TSource {
    char text[128];
} TSource;

static void tc_source_target(void *data, struct wl_data_source *src, const char *mime) {
    (void)data; (void)src; (void)mime;
}
static void tc_source_send(void *data, struct wl_data_source *src, const char *mime, int32_t fd) {
    (void)src; (void)mime;
    TSource *ts = data;
    size_t len = strlen(ts->text);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, ts->text + off, len - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
    close(fd);
}
static void tc_source_cancelled(void *data, struct wl_data_source *src) { (void)data; (void)src; }
static void tc_source_drop(void *data, struct wl_data_source *src) { (void)data; (void)src; }
static void tc_source_finished(void *data, struct wl_data_source *src) { (void)data; (void)src; }
static void tc_source_action(void *data, struct wl_data_source *src, uint32_t action) { (void)data; (void)src; (void)action; }
static const struct wl_data_source_listener tc_source_listener = {
    .target = tc_source_target,
    .send = tc_source_send,
    .cancelled = tc_source_cancelled,
    .dnd_drop_performed = tc_source_drop,
    .dnd_finished = tc_source_finished,
    .action = tc_source_action,
};

static void tc_offer_offer(void *data, struct wl_data_offer *offer, const char *mime) {
    (void)offer;
    TClient *tc = data;
    if (tc->offer_mime_count < TC_MAX_MIMES) {
        snprintf(tc->offer_mimes[tc->offer_mime_count], 64, "%s", mime);
        tc->offer_mime_count++;
    }
}
static void tc_offer_source_actions(void *data, struct wl_data_offer *offer, uint32_t actions) {
    (void)data; (void)offer; (void)actions;
}
static void tc_offer_action(void *data, struct wl_data_offer *offer, uint32_t action) {
    (void)data; (void)offer; (void)action;
}
static const struct wl_data_offer_listener tc_offer_listener = {
    .offer = tc_offer_offer,
    .source_actions = tc_offer_source_actions,
    .action = tc_offer_action,
};

static void tc_dd_data_offer(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)dd;
    TClient *tc = data;
    tc->offer = offer;
    tc->offer_mime_count = 0;
    wl_data_offer_add_listener(offer, &tc_offer_listener, tc);
}
static void tc_dd_enter(void *data, struct wl_data_device *dd, uint32_t serial, struct wl_surface *surface,
                       wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *offer) {
    (void)data; (void)dd; (void)serial; (void)surface; (void)x; (void)y; (void)offer;
}
static void tc_dd_leave(void *data, struct wl_data_device *dd) { (void)data; (void)dd; }
static void tc_dd_motion(void *data, struct wl_data_device *dd, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)dd; (void)time; (void)x; (void)y;
}

static void tc_dd_drop(void *data, struct wl_data_device *dd) { (void)data; (void)dd; }
static void tc_dd_selection(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)dd;
    TClient *tc = data;
    if (offer != NULL) tc->selection_count++;
}
static const struct wl_data_device_listener tc_dd_listener = {
    .data_offer = tc_dd_data_offer,
    .enter = tc_dd_enter,
    .leave = tc_dd_leave,
    .motion = tc_dd_motion,
    .drop = tc_dd_drop,
    .selection = tc_dd_selection,
};

int32_t wmwl_test_clipboard(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *a = tc_open(h);
    TClient *b = tc_open(h);
    int32_t rc = 0;
    if (a == NULL || b == NULL) goto out;
    if (a->ddm == NULL || b->ddm == NULL || a->seat == NULL || b->seat == NULL) goto out;

    a->data_device = wl_data_device_manager_get_data_device(a->ddm, a->seat);
    wl_data_device_add_listener(a->data_device, &tc_dd_listener, a);
    b->data_device = wl_data_device_manager_get_data_device(b->ddm, b->seat);
    wl_data_device_add_listener(b->data_device, &tc_dd_listener, b);
    tc_pump(a, 4);

    TSource ts;
    snprintf(ts.text, sizeof ts.text, "hello nested clipboard");
    struct wl_data_source *src = wl_data_device_manager_create_data_source(a->ddm);
    wl_data_source_add_listener(src, &tc_source_listener, &ts);
    wl_data_source_offer(src, "text/plain;charset=utf-8");
    wl_data_source_offer(src, "UTF8_STRING");
    wl_data_device_set_selection(a->data_device, src, 1u);
    tc_pump(a, 8);
    tc_pump(b, 8);

    int mime_ok = 0;
    for (int i = 0; i < b->offer_mime_count; i++) {
        if (strcmp(b->offer_mimes[i], "text/plain;charset=utf-8") == 0) mime_ok = 1;
    }
    if (b->offer != NULL && mime_ok && b->selection_count > 0) {
        int fds[2];
        if (pipe(fds) == 0) {
            wl_data_offer_receive(b->offer, "text/plain;charset=utf-8", fds[1]);
            close(fds[1]);
            fcntl(fds[0], F_SETFL, O_NONBLOCK);
            char buf[256];
            size_t got = 0;
            uint64_t deadline = (uint64_t)now_ms() + 2000u;
            while (got < sizeof buf && (uint64_t)now_ms() < deadline) {
                tc_pump(a, 2);
                tc_pump(b, 1);
                ssize_t n = read(fds[0], buf + got, sizeof buf - got);
                if (n > 0) got += (size_t)n;
                else if (n == 0) break;
                else if (errno != EAGAIN) break;
            }
            close(fds[0]);
            buf[got < sizeof buf ? got : sizeof buf - 1] = 0;
            if (strcmp(buf, ts.text) == 0) rc = 1;
        }
    }
    wl_data_source_destroy(src);
    if (rc == 0) fprintf(stderr, "instantwm[test]: clipboard rc=%d offer=%p mimes=%d sel=%d\n",
                        (int)rc, (void *)b->offer, b->offer_mime_count, b->selection_count);
out:
    tc_close(a);
    tc_close(b);
    return rc;
}

/* --- popup placement and grab --------------------------------------------- */

typedef struct TWin {
    int configured;
} TWin;

static void tc_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener tc_xs_listener = { .configure = tc_xs_configure };

static void tc_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t ht, struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)ht; (void)states;
}
static void tc_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void tc_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t ht) { (void)data; (void)tl; (void)w; (void)ht; }
static void tc_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) { (void)data; (void)tl; (void)caps; }
static const struct xdg_toplevel_listener tc_tl_listener = {
    .configure = tc_tl_configure,
    .close = tc_tl_close,
    .configure_bounds = tc_tl_bounds,
    .wm_capabilities = tc_tl_caps,
};

typedef struct TPopup {
    int32_t x, y, w, ht;
    int configured;
    int done;
} TPopup;

static void tc_popup_configure(void *data, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t ht) {
    (void)p;
    TPopup *pu = data;
    pu->x = x;
    pu->y = y;
    pu->w = w;
    pu->ht = ht;
    pu->configured = 1;
}
static void tc_popup_done(void *data, struct xdg_popup *p) { (void)p; ((TPopup *)data)->done = 1; }
static void tc_popup_repositioned(void *data, struct xdg_popup *p, uint32_t token) { (void)data; (void)p; (void)token; }
static const struct xdg_popup_listener tc_popup_listener = {
    .configure = tc_popup_configure,
    .popup_done = tc_popup_done,
    .repositioned = tc_popup_repositioned,
};

static void tc_pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
                             wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)serial; (void)s;
    TClient *tc = data;
    tc->ptr_enter_count++;
    tc->last_ptr_x = x;
    tc->last_ptr_y = y;
}
static void tc_pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
    (void)p; (void)serial;
    TClient *tc = data;
    tc->ptr_leave_count++;
    if (s == NULL) tc->ptr_leave_null++;
}
static void tc_pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)p; (void)time; (void)x; (void)y;
}
static void tc_pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                              uint32_t button, uint32_t state) {
    (void)p; (void)time; (void)button; (void)state;
    TClient *tc = data;
    tc->last_button_serial = serial;
}
static void tc_pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t v) {
    (void)data; (void)p; (void)time; (void)axis; (void)v;
}
static void tc_pointer_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void tc_pointer_axis_source(void *data, struct wl_pointer *p, uint32_t src) { (void)data; (void)p; (void)src; }
static void tc_pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void tc_pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {
    (void)data; (void)p; (void)axis; (void)d;
}
static const struct wl_pointer_listener tc_pointer_listener = {
    .enter = tc_pointer_enter,
    .leave = tc_pointer_leave,
    .motion = tc_pointer_motion,
    .button = tc_pointer_button,
    .axis = tc_pointer_axis,
    .frame = tc_pointer_frame,
    .axis_source = tc_pointer_axis_source,
    .axis_stop = tc_pointer_axis_stop,
    .axis_discrete = tc_pointer_axis_discrete,
};

static void tc_kb_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) {
    (void)data; (void)k; (void)format; (void)size;
    close(fd);
}
static void tc_kb_enter(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
                        struct wl_array *keys) {
    (void)k; (void)serial; (void)s; (void)keys;
    ((TClient *)data)->kb_enter_count++;
}
static void tc_kb_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
    (void)k; (void)serial;
    TClient *tc = data;
    tc->kb_leave_count++;
    if (s == NULL) tc->kb_leave_null++;
}
static void tc_kb_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time,
                      uint32_t key, uint32_t state) {
    (void)data; (void)k; (void)serial; (void)time; (void)key; (void)state;
}
static void tc_kb_modifiers(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t dep,
                            uint32_t lat, uint32_t lock, uint32_t group) {
    (void)data; (void)k; (void)serial; (void)dep; (void)lat; (void)lock; (void)group;
}
static void tc_kb_repeat(void *data, struct wl_keyboard *k, int32_t rate, int32_t delay) {
    (void)data; (void)k; (void)rate; (void)delay;
}
static const struct wl_keyboard_listener tc_keyboard_listener = {
    .keymap = tc_kb_keymap,
    .enter = tc_kb_enter,
    .leave = tc_kb_leave,
    .key = tc_kb_key,
    .modifiers = tc_kb_modifiers,
    .repeat_info = tc_kb_repeat,
};

/* Request pointer and keyboard on the test seat; the listeners count enters
 * and leaves for the focus regression tests. */
static void tc_get_input(TClient *c) {
    if (c->seat == NULL) return;
    if (c->pointer == NULL) {
        c->pointer = wl_seat_get_pointer(c->seat);
        wl_pointer_add_listener(c->pointer, &tc_pointer_listener, c);
    }
    if (c->keyboard == NULL) {
        c->keyboard = wl_seat_get_keyboard(c->seat);
        wl_keyboard_add_listener(c->keyboard, &tc_keyboard_listener, c);
    }
}

/* Pop the next WM event of `kind`, discarding others. */
static uint32_t tc_expect_event(WmwlHost *h, uint32_t kind) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == kind) return ev.win;
    }
    return 0;
}

int32_t wmwl_test_popup_placement(uint64_t handle, WmwlRect *out) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0 || out == NULL) return -1;
    TClient *c = tc_open(h);
    int32_t rc = 0;
    if (c == NULL) return 0;
    if (c->compositor == NULL || c->xdg == NULL || c->seat == NULL) goto out;

    /* A mapped parent toplevel at (100, 50), 200x100. */
    struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
    struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
    TWin tw = { 0 };
    xdg_surface_add_listener(xs, &tc_xs_listener, &tw);
    struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
    xdg_toplevel_add_listener(tl, &tc_tl_listener, &tw);
    wl_surface_commit(surf);
    tc_pump(c, 6);
    uint32_t win = tc_expect_event(h, WM_EVENT_MAP_REQUEST);
    if (win == 0) goto out;
    /* Far enough right/down that the popup below overflows the output. */
    if (!wmwl_configure(handle, win, 400, 300, 200, 100)) goto out;
    if (!wmwl_map(handle, win)) goto out;
    tc_pump(c, 6);

    /* A popup anchored at the parent's bottom-right corner: without
     * constraint adjustment it would hang off the output, so flip has to
     * bring it to (80, 10). */
    struct wl_surface *psurf = wl_compositor_create_surface(c->compositor);
    struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c->xdg, psurf);
    xdg_surface_add_listener(pxs, &tc_xs_listener, &tw);
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
    xdg_positioner_set_size(pos, 100, 80);
    xdg_positioner_set_anchor_rect(pos, 180, 92, 20, 10);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(pos,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y
        | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
    TPopup pu = { 0, 0, 0, 0, 0, 0 };
    struct xdg_popup *pop = xdg_surface_get_popup(pxs, xs, pos);
    xdg_popup_add_listener(pop, &tc_popup_listener, &pu);
    xdg_positioner_destroy(pos);
    wl_surface_commit(psurf);
    tc_pump(c, 8);
    if (!pu.configured) goto out_pop;
    out->x = pu.x;
    out->y = pu.y;
    out->w = pu.w;
    out->h = pu.ht;

    /* Grab: needs the serial of a real input event, then a click outside
     * dismisses the popup. */
    c->pointer = wl_seat_get_pointer(c->seat);
    wl_pointer_add_listener(c->pointer, &tc_pointer_listener, c);
    (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 1);
    (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 0);
    tc_pump(c, 8);
    xdg_popup_grab(pop, c->seat, c->last_button_serial);
    tc_pump(c, 4);
    (void)wmwl_test_inject_pointer(handle, 10, 10, 0x110u, 1);
    tc_pump(c, 8);
    rc = pu.done ? 1 : 0;

out_pop:
    if (rc == 0) {
        out->x = pu.x;
        out->y = pu.y;
        out->w = pu.w;
        out->h = pu.ht;
    }
    xdg_popup_destroy(pop);
    xdg_surface_destroy(pxs);
    wl_surface_destroy(psurf);
    xdg_toplevel_destroy(tl);
    xdg_surface_destroy(xs);
    wl_surface_destroy(surf);
    tc_pump(c, 4);
out:
    tc_close(c);
    return rc;
}

/* --- shm pool offsets, window geometry and focus leaves -------------------- */

typedef struct TMapWin {
    struct wl_surface *surf;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    uint32_t win;
    TWin state;
} TMapWin;

/* Create an xdg toplevel, let the WM place and map it, and return it in `out`. */
static int tc_map_toplevel(TClient *c, int32_t x, int32_t y, int32_t w, int32_t ht, TMapWin *out) {
    memset(out, 0, sizeof *out);
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    out->surf = wl_compositor_create_surface(c->compositor);
    out->xs = xdg_wm_base_get_xdg_surface(c->xdg, out->surf);
    xdg_surface_add_listener(out->xs, &tc_xs_listener, &out->state);
    out->tl = xdg_surface_get_toplevel(out->xs);
    xdg_toplevel_add_listener(out->tl, &tc_tl_listener, &out->state);
    wl_surface_commit(out->surf);
    tc_pump(c, 6);
    out->win = tc_expect_event(c->host, WM_EVENT_MAP_REQUEST);
    if (out->win == 0) return 0;
    if (!wmwl_configure(host_handle(), out->win, x, y, w, ht)) return 0;
    if (!wmwl_map(host_handle(), out->win)) return 0;
    tc_pump(c, 6);
    return 1;
}

static void tc_map_win_destroy(TMapWin *mw) {
    if (mw->tl != NULL) { xdg_toplevel_destroy(mw->tl); mw->tl = NULL; }
    if (mw->xs != NULL) { xdg_surface_destroy(mw->xs); mw->xs = NULL; }
    if (mw->surf != NULL) { wl_surface_destroy(mw->surf); mw->surf = NULL; }
}

/* Regression: a wl_shm buffer whose pixels live at a nonzero pool offset must
 * upload from pool->data + offset. foot keeps its content at 128 MiB into a
 * 512 MiB pool; uploading from the pool base produced an all-zero, fully
 * transparent texture. The pool below is zero at the base and opaque at the
 * offset, so the captured pixel proves which one was read. */
int32_t wmwl_test_offset_buffer(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct wl_buffer *buf = NULL;
    uint8_t *map = NULL;
    size_t map_size = 0;
    if (!tc_map_toplevel(c, 0, 0, 128, 96, &mw)) goto out;

    int32_t w = 128, ht = 96, stride = w * 4;
    int32_t offset = 128 * 1024;
    map_size = (size_t)offset + (size_t)stride * (size_t)ht;
    int fd = memfd_create("instantwm-test-offset", MFD_CLOEXEC);
    if (fd < 0) goto out;
    if (ftruncate(fd, (off_t)map_size) != 0) { close(fd); goto out; }
    map = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { map = NULL; close(fd); goto out; }
    memset(map, 0, map_size);
    for (int32_t row = 0; row < ht; row++) {
        uint8_t *p = map + offset + (size_t)row * (size_t)stride;
        for (int32_t col = 0; col < w; col++) {
            p[col * 4 + 0] = 0x60; /* B */
            p[col * 4 + 1] = 0x40; /* G */
            p[col * 4 + 2] = 0x20; /* R */
            p[col * 4 + 3] = 0xFF; /* A */
        }
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)map_size);
    buf = wl_shm_pool_create_buffer(pool, offset, w, ht, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (buf == NULL) goto out;
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, w, ht);
    wl_surface_commit(mw.surf);
    tc_pump(c, 8);

    uint8_t px[128 * 96 * 4];
    if (!capture_scene_rgba(h, 0, 0, 128, 96, px)) { rc = -1; goto out; } /* no GL: skip */
    size_t i = (48u * 128u + 64u) * 4u;
    /* GL reads the client's little-endian ARGB8888 as R=B,G=G,B=R; the point
     * is that it is the opaque content, not the zeroed pool base. */
    rc = (px[i] > 0x18u && px[i + 1] > 0x30u && px[i + 2] > 0x50u) ? 1 : 0;
    if (rc == 0) {
        fprintf(stderr, "instantwm[test]: offset buffer pixel %02x%02x%02x\n",
                px[i], px[i + 1], px[i + 2]);
    }
out:
    if (buf != NULL) wl_buffer_destroy(buf);
    if (map != NULL) munmap(map, map_size);
    tc_map_win_destroy(&mw);
    tc_pump(c, 4);
    tc_close(c);
    return rc;
}

/* Regression: set_window_geometry is the window's logical bounds. The WM must
 * report its size (bar titles / props), place the buffer at the WM rect minus
 * the geometry origin, and translate pointer coordinates by the same origin. */
int32_t wmwl_test_window_geometry(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct wl_buffer *buf = NULL;
    uint8_t *data = NULL;
    if (!tc_map_toplevel(c, 10, 20, 100, 80, &mw)) goto out;
    tc_get_input(c);

    buf = tc_shm_buffer(c, 100, 80, &data);
    if (buf == NULL) goto out;
    for (size_t i = 0; i < (size_t)100 * 80; i++) {
        data[i * 4 + 0] = 0x10; /* B */
        data[i * 4 + 1] = 0x80; /* G */
        data[i * 4 + 2] = 0xF0; /* R */
        data[i * 4 + 3] = 0xFF; /* A */
    }
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 100, 80);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);

    /* Geometry starts 10 px above the buffer: the window is 100x90 and its
     * content is drawn 10 px below the WM rect's top edge. */
    xdg_surface_set_window_geometry(mw.xs, 0, -10, 100, 90);
    wl_surface_commit(mw.surf);
    tc_pump(c, 8);

    WmwlProps props;
    if (!wmwl_read_props(handle, mw.win, &props)) goto out;
    if (props.w != 100 || props.h != 90) {
        fprintf(stderr, "instantwm[test]: geometry props %dx%d\n", (int)props.w, (int)props.h);
        goto out;
    }
    uint8_t px[200 * 150 * 4];
    if (!capture_scene_rgba(h, 0, 0, 200, 150, px)) { rc = -1; goto out; }
    /* (50,60) is inside the buffer placed at (10,30); (50,25) is inside the
     * WM rect but above the buffer (the geometry offset area). */
    size_t inside = (60u * 200u + 50u) * 4u;
    size_t above = (25u * 200u + 50u) * 4u;
    int drawn = px[inside] > 0x60u && px[inside + 1] > 0x40u && px[inside + 2] < 0x40u;
    int empty = px[above] < 0x40u && px[above + 1] < 0x40u && px[above + 2] < 0x50u;
    if (!drawn || !empty) {
        fprintf(stderr, "instantwm[test]: geometry pixels %02x%02x%02x / %02x%02x%02x\n",
                px[inside], px[inside + 1], px[inside + 2],
                px[above], px[above + 1], px[above + 2]);
        goto out;
    }
    /* Pointer at window (50,25): surface-local y = 25 - (20 - (-10)) = -5. */
    (void)wmwl_test_inject_pointer(handle, 50, 25, 0, 0);
    tc_pump(c, 6);
    if (c->ptr_enter_count < 1 || c->last_ptr_x != wl_fixed_from_int(40)
        || c->last_ptr_y != wl_fixed_from_int(-5)) {
        fprintf(stderr, "instantwm[test]: geometry pointer %d,%d\n",
                (int)wl_fixed_to_int(c->last_ptr_x), (int)wl_fixed_to_int(c->last_ptr_y));
        goto out;
    }
    rc = 1;
out:
    if (buf != NULL) wl_buffer_destroy(buf);
    if (data != NULL) munmap(data, (size_t)100 * 80 * 4u);
    tc_map_win_destroy(&mw);
    tc_pump(c, 4);
    tc_close(c);
    return rc;
}

/* Regression: destroying a focused wl_surface while it still has role objects
 * used to marshal wl_keyboard/pointer.leave with a NULL surface (the resource
 * was nulled before the role destructors cleared focus). Exactly one leave per
 * device must arrive and the server must never attempt a NULL marshal. */
int32_t wmwl_test_leave_once(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct wl_buffer *buf = NULL;
    if (!tc_map_toplevel(c, 0, 0, 64, 64, &mw)) goto out;
    tc_get_input(c);
    buf = tc_shm_buffer(c, 64, 64, NULL);
    if (buf == NULL) goto out;
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);

    (void)wmwl_focus(handle, mw.win);
    (void)wmwl_test_inject_pointer(handle, 10, 10, 0, 0);
    tc_pump(c, 8);
    int entered = c->kb_enter_count >= 1 && c->ptr_enter_count >= 1;

    wl_surface_destroy(mw.surf);
    mw.surf = NULL;
    tc_pump(c, 8);
    /* The client's surface proxy is gone before the leave event demarshals,
     * so the client-side surface argument is expected to be NULL; what must
     * hold is exactly one leave per device and no NULL marshal attempt on the
     * server (h->leave_null_attempts). */
    rc = (entered && c->kb_leave_count == 1 && c->ptr_leave_count == 1
          && h->leave_null_attempts == 0) ? 1 : 0;
    if (rc == 0) {
        fprintf(stderr, "instantwm[test]: leave counts kb %d/%d null %d, ptr %d/%d null %d, null attempts %d\n",
                c->kb_enter_count, c->kb_leave_count, c->kb_leave_null,
                c->ptr_enter_count, c->ptr_leave_count, c->ptr_leave_null,
                (int)h->leave_null_attempts);
    }
out:
    if (buf != NULL) wl_buffer_destroy(buf);
    /* After the surface died the role proxies are already gone server-side:
     * only disconnect, never marshal on them again. */
    if (mw.surf != NULL) tc_map_win_destroy(&mw);
    tc_close(c);
    return rc;
}

/* --- layer-shell exclusive zones ----------------------------------------- */

enum {
    LAYER_GET_SURFACE = 0, /* get_layer_surface; destroy = 1 */
    LAYER_SET_SIZE = 0,
    LAYER_SET_ANCHOR = 1,
    LAYER_SET_EXCLUSIVE = 2,
    LAYER_SET_MARGIN = 3,
    LAYER_SET_KEYBOARD = 4,
    LAYER_GET_POPUP = 5,
    LAYER_ACK = 6,
    LAYER_DESTROY = 7,
    LAYER_SET_LAYER = 8,
};

typedef struct TLayer {
    int configured;
    uint32_t serial, w, h;
} TLayer;

static void tc_layer_configure(void *data, struct wl_proxy *p, uint32_t serial, uint32_t w, uint32_t h) {
    TLayer *l = data;
    l->serial = serial;
    l->w = w;
    l->h = h;
    l->configured = 1;
    wl_proxy_marshal_flags(p, LAYER_ACK, NULL, wl_proxy_get_version(p), 0, serial);
}
static void tc_layer_closed(void *data, struct wl_proxy *p) { (void)data; (void)p; }
static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, struct wl_proxy *);
} tc_layer_listener = { tc_layer_configure, tc_layer_closed };

/* Map one exclusive layer surface; returns 1 when it reached the compositor. */
static int tc_layer_map(TClient *c, uint32_t anchor, int32_t exclusive, int32_t size,
                        uint32_t layer, TLayer *out) {
    if (c->layer_shell == NULL || c->compositor == NULL || c->shm == NULL) return 0;
    struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
    struct wl_proxy *ls = wl_proxy_marshal_flags(c->layer_shell, LAYER_GET_SURFACE,
                                                &zwlr_layer_surface_v1_interface,
                                                wl_proxy_get_version(c->layer_shell), 0,
                                                NULL, surf, c->output, layer, "test");
    if (ls == NULL) return 0;
    wl_proxy_add_listener(ls, (void (**)(void))&tc_layer_listener, out);
    wl_proxy_marshal_flags(ls, LAYER_SET_ANCHOR, NULL, wl_proxy_get_version(ls), 0, anchor);
    wl_proxy_marshal_flags(ls, LAYER_SET_EXCLUSIVE, NULL, wl_proxy_get_version(ls), 0, exclusive);
    wl_proxy_marshal_flags(ls, LAYER_SET_SIZE, NULL, wl_proxy_get_version(ls), 0, 0u, (uint32_t)size);
    wl_surface_commit(surf);
    tc_pump(c, 6);
    if (!out->configured) return 0;
    struct wl_buffer *buf = tc_shm_buffer(c, 64, size > 0 ? size : 1, NULL);
    if (buf == NULL) return 0;
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage(surf, 0, 0, 64, size);
    wl_surface_commit(surf);
    tc_pump(c, 6);
    return 1;
}

int32_t wmwl_test_layer_zone(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    int32_t rc = 0;
    if (c == NULL) return 0;
    TLayer top = { 0, 0, 0, 0 };
    TLayer bottom = { 0, 0, 0, 0 };
    if (!tc_layer_map(c, 1u, 20, 20, 2u, &top)) goto out;      /* top edge, 20px */
    if (!tc_layer_map(c, 2u, 30, 30, 1u, &bottom)) goto out;   /* bottom edge, 30px */
    tc_pump(c, 6);
    WmwlReserve reserves[8];
    uint32_t n = wmwl_exclusive_reserves(handle, reserves, 8);
    int top_ok = 0, bottom_ok = 0;
    for (uint32_t i = 0; i < n && i < 8; i++) {
        if (reserves[i].edge == 1u && reserves[i].amount == 20) top_ok = 1;
        if (reserves[i].edge == 2u && reserves[i].amount == 30) bottom_ok = 1;
    }
    rc = (n == 2u && top_ok && bottom_ok) ? 1 : 0;
    if (rc == 0) fprintf(stderr, "instantwm[test]: layer reserves n=%u top=%d bottom=%d\n", n, top_ok, bottom_ok);
out:
    tc_close(c);
    return rc;
}

/* --- idle inhibit / idle notify ------------------------------------------ */

enum {
    IDLE_INHIBIT_CREATE = 1, /* destroy = 0 */
    IDLE_INHIBITOR_DESTROY = 0,
    IDLE_NOTIFIER_GET = 1,   /* destroy = 0, get_idle_notification = 1 */
    IDLE_NOTIFICATION_DESTROY = 0,
};

typedef struct TIdle {
    int idled;
    int resumed;
} TIdle;

static void tc_idle_idled(void *data, struct wl_proxy *p) { (void)p; ((TIdle *)data)->idled++; }
static void tc_idle_resumed(void *data, struct wl_proxy *p) { (void)p; ((TIdle *)data)->resumed++; }
static const struct {
    void (*idled)(void *, struct wl_proxy *);
    void (*resumed)(void *, struct wl_proxy *);
} tc_idle_listener = { tc_idle_idled, tc_idle_resumed };

static int tc_idle_pump(TClient *c, int timeout_ms) {
    for (int i = 0; i < 4; i++) tc_pump_wait(c, timeout_ms / 4 > 0 ? timeout_ms / 4 : 1);
    return 1;
}

int32_t wmwl_test_idle_cycle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    int32_t rc = 0;
    if (c == NULL) return 0;
    if (c->inhibit_manager == NULL || c->idle_notifier == NULL || c->compositor == NULL || c->seat == NULL) goto out;
    struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
    struct wl_proxy *inhibitor = wl_proxy_marshal_flags(c->inhibit_manager, IDLE_INHIBIT_CREATE,
                                                       &zwp_idle_inhibitor_v1_interface,
                                                       wl_proxy_get_version(c->inhibit_manager), 0,
                                                       NULL, surf);
    TIdle idle = { 0, 0 };
    struct wl_proxy *notif = wl_proxy_marshal_flags(c->idle_notifier, IDLE_NOTIFIER_GET,
                                                   &ext_idle_notification_v1_interface,
                                                   wl_proxy_get_version(c->idle_notifier), 0,
                                                   NULL, 20u, c->seat);
    wl_proxy_add_listener(notif, (void (**)(void))&tc_idle_listener, &idle);
    tc_pump(c, 4);
    /* Inhibited: the 20ms timeout must not produce idled. */
    tc_idle_pump(c, 60);
    int inhibited_ok = idle.idled == 0 ? 1 : 0;
    /* Releasing the inhibitor restarts the timer. */
    wl_proxy_marshal_flags(inhibitor, IDLE_INHIBITOR_DESTROY, NULL,
                          wl_proxy_get_version(inhibitor), WL_MARSHAL_FLAG_DESTROY);
    tc_idle_pump(c, 80);
    int idled_ok = idle.idled >= 1 ? 1 : 0;
    /* Input resumes the notification. */
    (void)wmwl_test_inject_key(handle, 30, 1);
    (void)wmwl_test_inject_key(handle, 30, 0);
    tc_idle_pump(c, 40);
    int resumed_ok = idle.resumed >= 1 ? 1 : 0;
    rc = (inhibited_ok && idled_ok && resumed_ok) ? 1 : 0;
    if (rc == 0) fprintf(stderr, "instantwm[test]: idle inhibited=%d idled=%d resumed=%d\n",
                        inhibited_ok, idled_ok, resumed_ok);
    wl_proxy_marshal_flags(notif, IDLE_NOTIFICATION_DESTROY, NULL,
                          wl_proxy_get_version(notif), WL_MARSHAL_FLAG_DESTROY);
    wl_surface_destroy(surf);
out:
    tc_close(c);
    return rc;
}

/* --- session lock --------------------------------------------------------- */

enum {
    LOCK_MANAGER_LOCK = 1,       /* destroy = 0 */
    LOCK_GET_SURFACE = 1,        /* destroy = 0, get_lock_surface = 1, unlock_and_destroy = 2 */
    LOCK_UNLOCK = 2,
    LOCK_SURFACE_ACK = 1,        /* destroy = 0 */
};

typedef struct TLock {
    int locked;
    int finished;
} TLock;

static void tc_lock_locked(void *data, struct wl_proxy *p) { (void)p; ((TLock *)data)->locked = 1; }
static void tc_lock_finished(void *data, struct wl_proxy *p) { (void)p; ((TLock *)data)->finished = 1; }
static const struct {
    void (*locked)(void *, struct wl_proxy *);
    void (*finished)(void *, struct wl_proxy *);
} tc_lock_listener = { tc_lock_locked, tc_lock_finished };

typedef struct TLockSurface {
    int configured;
    uint32_t serial, w, h;
} TLockSurface;

static void tc_lock_surface_configure(void *data, struct wl_proxy *p, uint32_t serial,
                                      uint32_t w, uint32_t h) {
    TLockSurface *ls = data;
    ls->serial = serial;
    ls->w = w;
    ls->h = h;
    ls->configured = 1;
    wl_proxy_marshal_flags(p, LOCK_SURFACE_ACK, NULL, wl_proxy_get_version(p), 0, serial);
}
static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
} tc_lock_surface_listener = { tc_lock_surface_configure };

int32_t wmwl_test_session_lock(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    int32_t rc = 0;
    if (c == NULL) return 0;
    if (c->lock_manager == NULL || c->compositor == NULL || c->output == NULL) goto out;
    TLock lock = { 0, 0 };
    struct wl_proxy *lk = wl_proxy_marshal_flags(c->lock_manager, LOCK_MANAGER_LOCK,
                                                &ext_session_lock_v1_interface,
                                                wl_proxy_get_version(c->lock_manager), 0, NULL);
    wl_proxy_add_listener(lk, (void (**)(void))&tc_lock_listener, &lock);
    tc_pump(c, 8);
    if (!lock.locked || wmwl_session_locked(handle) != 1) goto out_unlock;
    struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
    TLockSurface ls = { 0, 0, 0, 0 };
    struct wl_proxy *lsurf = wl_proxy_marshal_flags(lk, LOCK_GET_SURFACE,
                                                   &ext_session_lock_surface_v1_interface,
                                                   wl_proxy_get_version(lk), 0,
                                                   NULL, surf, c->output);
    wl_proxy_add_listener(lsurf, (void (**)(void))&tc_lock_surface_listener, &ls);
    tc_pump(c, 8);
    /* The lock surface covers the output and owns keyboard focus; WM focus
     * requests are rejected while locked. */
    if (!ls.configured || ls.w != (uint32_t)h->width || ls.h != (uint32_t)h->height) goto out_surface;
    if (h->lock_focus == NULL || h->lock_focus->role != WM_ROLE_LOCK) goto out_surface;
    if (wmwl_focus(handle, 12345u) != 0) goto out_surface;
    rc = 1;
out_surface:
    wl_surface_destroy(surf);
out_unlock:
    wl_proxy_marshal_flags(lk, LOCK_UNLOCK, NULL, wl_proxy_get_version(lk), WL_MARSHAL_FLAG_DESTROY);
    tc_pump(c, 8);
    if (rc == 1 && wmwl_session_locked(handle) != 0) rc = 0;
out:
    tc_close(c);
    return rc;
}

/* --- spawned client placement -------------------------------------------- */

/* Run a real client (weston-simple-shm) from this process's environment and
 * check that its surface reaches *our* display. This is the automated proof of
 * the child-environment rule: nested sessions point spawned clients at their
 * own socket, so the MapRequest shows up here instead of in the parent. */
int32_t wmwl_test_spawn_client(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    const char *wl = getenv("WAYLAND_DISPLAY");
    if (wl == NULL || strcmp(wl, h->socket) != 0) return -1; /* only nested */
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        execlp("weston-simple-shm", "weston-simple-shm", (char *)NULL);
        _exit(127);
    }
    int found = 0;
    for (int i = 0; i < 500 && !found; i++) {
        wl_event_loop_dispatch(h->loop, 10);
        wl_display_flush_clients(h->display);
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_MAP_REQUEST) { found = 1; break; }
        }
    }
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    return found ? 1 : 0;
}

/* Bit i set when the i-th expected compatibility global is advertised:
 * xwayland-shell, xdg-decoration, xdg-activation, cursor-shape,
 * fractional-scale, text-input-v3, xdg-toplevel-icon. */
int32_t wmwl_test_extra_globals(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    const char *want[] = {
        "xwayland_shell_v1", "zxdg_decoration_manager_v1", "xdg_activation_v1",
        "wp_cursor_shape_manager_v1", "wp_fractional_scale_manager_v1",
        "zwp_text_input_manager_v3", "xdg_toplevel_icon_manager_v1", NULL,
    };
    int32_t mask = 0;
    for (int i = 0; want[i] != NULL; i++) {
        for (int j = 0; j < c->seen_count; j++) {
            if (strcmp(c->seen[j], want[i]) == 0) { mask |= (int32_t)(1u << i); break; }
        }
    }
    tc_close(c);
    return mask;
}

/* --- screencopy ----------------------------------------------------------- */

typedef struct TFrame {
    TClient *client;
    struct wl_buffer *buffer;
    uint8_t *data;
    uint32_t format, w, h, stride;
    int have_buffer, buffer_done, ready, failed;
} TFrame;

static void tc_frame_buffer(void *data, struct wl_proxy *p, uint32_t format, uint32_t w,
                            uint32_t h, uint32_t stride) {
    (void)p;
    TFrame *f = data;
    f->format = format;
    f->w = w;
    f->h = h;
    f->stride = stride;
    f->buffer = tc_shm_buffer(f->client, (int32_t)w, (int32_t)h, &f->data);
    f->have_buffer = f->buffer != NULL;
}
static void tc_frame_flags(void *data, struct wl_proxy *p, uint32_t flags) {
    (void)data; (void)p; (void)flags;
}
static void tc_frame_buffer_done(void *data, struct wl_proxy *p) { (void)p; ((TFrame *)data)->buffer_done = 1; }
static void tc_frame_ready(void *data, struct wl_proxy *p, uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec) {
    (void)p; (void)sec_hi; (void)sec_lo; (void)nsec;
    ((TFrame *)data)->ready = 1;
}
static void tc_frame_failed(void *data, struct wl_proxy *p) { (void)p; ((TFrame *)data)->failed = 1; }
static void tc_frame_damage(void *data, struct wl_proxy *p, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)data; (void)p; (void)x; (void)y; (void)w; (void)h;
}
static void tc_frame_dmabuf(void *data, struct wl_proxy *p, uint32_t format, uint32_t plane) {
    (void)data; (void)p; (void)format; (void)plane;
}
static const struct {
    void (*buffer)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*flags)(void *, struct wl_proxy *, uint32_t);
    void (*ready)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*failed)(void *, struct wl_proxy *);
    void (*damage)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*linux_dmabuf)(void *, struct wl_proxy *, uint32_t, uint32_t);
    void (*buffer_done)(void *, struct wl_proxy *);
} tc_frame_listener = {
    tc_frame_buffer, tc_frame_flags, tc_frame_ready, tc_frame_failed,
    tc_frame_damage, tc_frame_dmabuf, tc_frame_buffer_done,
};

int32_t wmwl_test_screencopy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    int32_t rc = 0;
    if (c == NULL) return 0;
    if (c->screencopy == NULL || c->output == NULL) goto out;

    /* A known red bar in the top-left corner. */
    uint32_t bar = wmwl_create_bar(handle, 0, 0, 64, 10);
    if (bar == 0) goto out;
    if (!wmwl_draw_begin(handle, bar, 64, 10)) goto out;
    if (!wmwl_draw_rect(handle, 0, 0, 64, 10, 0xFFFF0000u)) goto out;
    if (!wmwl_draw_present(handle, bar)) goto out;

    TFrame fr;
    memset(&fr, 0, sizeof fr);
    fr.client = c;
    struct wl_proxy *frame = wl_proxy_marshal_flags(c->screencopy, 1 /* capture_output_region */,
                                                   &zwlr_screencopy_frame_v1_interface,
                                                   wl_proxy_get_version(c->screencopy), 0,
                                                   NULL, 0, c->output, 0, 0, 64, 32);
    if (frame == NULL) goto out;
    wl_proxy_add_listener(frame, (void (**)(void))&tc_frame_listener, &fr);
    tc_pump(c, 6);
    if (!fr.have_buffer || !fr.buffer_done) goto out;
    wl_proxy_marshal_flags(frame, 0 /* copy */, NULL, wl_proxy_get_version(frame), 0, fr.buffer);
    tc_pump(c, 8);
    if (fr.failed) rc = -1; /* capture needs GL; -1 lets the Blood test skip */
    if (fr.ready && !fr.failed && fr.data != NULL) {
        /* (5,5) is inside the bar, (5,20) below it. */
        size_t i = (5u * (size_t)fr.stride) + 5u * 4u;
        size_t j = (20u * (size_t)fr.stride) + 5u * 4u;
        int inside = fr.data[i + 2] > 200u && fr.data[i + 1] < 60u;
        int below = fr.data[j + 2] < 60u && fr.data[j + 1] < 60u;
        rc = (inside && below) ? 1 : 0;
        if (rc == 0) fprintf(stderr, "instantwm[test]: screencopy pixels %02x%02x%02x / %02x%02x%02x\n",
                             fr.data[i], fr.data[i + 1], fr.data[i + 2],
                             fr.data[j], fr.data[j + 1], fr.data[j + 2]);
    }
    munmap(fr.data, (size_t)fr.stride * (size_t)fr.h);
    wl_buffer_destroy(fr.buffer);
out:
    tc_close(c);
    return rc;
}
