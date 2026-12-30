/*
 * wayland_hostwin_tests.c - native regression hooks for
 * backend/wayland/hostwin/hostwin_policy.blood and wayland_hostwin.c policy dispatch.
 *
 * Hooks run against the headless host (wmwl_open_headless) and real in-process
 * libwayland clients. They return 1 on success and 0 on failure; the Blood
 * tests assert == 1 (no skip on missing services).
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include <poll.h>

/* ------------------------------------------------------------------------- */
/* Small libwayland test client for protocol/pointer/keyboard regressions     */
/* ------------------------------------------------------------------------- */

typedef struct HwShm {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int fd;
    int32_t w, h;
} HwShm;

typedef struct HwClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *xdg;
    struct wl_keyboard *keyboard;
    struct wl_pointer *pointer;
    int alive;
    int xdg_configured;
    uint32_t win;
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    HwShm top_shm;
    int top_shm_active;
    uint32_t pointer_enter_serial;
    struct wl_surface *pointer_enter_surface;
    uint32_t button_trace;
    int pointer_enter_count, pointer_leave_count, pointer_motion_count, pointer_button_count;
    int key_count, key_release_count;
    uint32_t last_key, last_key_state;
} HwClient;

static int hw_pump(HwClient *c, int rounds) {
    if (c == NULL || c->display == NULL) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(c->host);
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

static void hw_kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int fd, uint32_t size) {
    (void)data; (void)kb; (void)format; (void)size;
    if (fd >= 0) close(fd);
}
static void hw_kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                        struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}
static void hw_kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                        struct wl_surface *surface) {
    (void)data; (void)kb; (void)serial; (void)surface;
}
static void hw_kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
                      uint32_t key, uint32_t state) {
    (void)kb; (void)serial; (void)time;
    HwClient *c = data;
    c->key_count++;
    c->last_key = key;
    c->last_key_state = state;
    if (state == WL_KEYBOARD_KEY_STATE_RELEASED) c->key_release_count++;
}
static void hw_kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                            uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    (void)data; (void)kb; (void)serial; (void)depressed; (void)latched; (void)locked; (void)group;
}
static void hw_kb_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}
static const struct wl_keyboard_listener hw_keyboard_listener = {
    .keymap = hw_kb_keymap, .enter = hw_kb_enter, .leave = hw_kb_leave,
    .key = hw_kb_key, .modifiers = hw_kb_modifiers, .repeat_info = hw_kb_repeat_info,
};

static void hw_ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    (void)p; (void)sx; (void)sy;
    HwClient *c = data;
    c->pointer_enter_serial = serial;
    c->pointer_enter_surface = surface;
    c->pointer_enter_count++;
}
static void hw_ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *surface) {
    (void)p; (void)serial; (void)surface;
    ((HwClient *)data)->pointer_leave_count++;
}
static void hw_ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                          wl_fixed_t sx, wl_fixed_t sy) {
    (void)p; (void)time; (void)sx; (void)sy;
    ((HwClient *)data)->pointer_motion_count++;
}
static void hw_ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                          uint32_t button, uint32_t state) {
    (void)p; (void)serial; (void)time; (void)button; (void)state;
    HwClient *c = data;
    c->pointer_button_count++;
    c->button_trace = (c->button_trace << 4) | ((button - BTN_LEFT) << 1) | state;
}
static void hw_ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
                        wl_fixed_t value) {
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}
static void hw_ptr_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void hw_ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src) {
    (void)data; (void)p; (void)src;
}
static void hw_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void hw_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {
    (void)data; (void)p; (void)axis; (void)d;
}
static void hw_ptr_axis_v120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v) {
    (void)data; (void)p; (void)axis; (void)v;
}
static void hw_ptr_axis_rel(void *data, struct wl_pointer *p, uint32_t axis, uint32_t dir) {
    (void)data; (void)p; (void)axis; (void)dir;
}
static const struct wl_pointer_listener hw_pointer_listener = {
    .enter = hw_ptr_enter, .leave = hw_ptr_leave, .motion = hw_ptr_motion,
    .button = hw_ptr_button, .axis = hw_ptr_axis, .frame = hw_ptr_frame,
    .axis_source = hw_ptr_axis_source, .axis_stop = hw_ptr_axis_stop,
    .axis_discrete = hw_ptr_axis_discrete, .axis_value120 = hw_ptr_axis_v120,
    .axis_relative_direction = hw_ptr_axis_rel,
};

static void hw_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    HwClient *c = data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0u && c->keyboard == NULL) {
        c->keyboard = wl_seat_get_keyboard(seat);
        if (c->keyboard != NULL)
            wl_keyboard_add_listener(c->keyboard, &hw_keyboard_listener, c);
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0u && c->pointer == NULL) {
        c->pointer = wl_seat_get_pointer(seat);
        if (c->pointer != NULL)
            wl_pointer_add_listener(c->pointer, &hw_pointer_listener, c);
    }
}
static void hw_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}
static const struct wl_seat_listener hw_seat_listener = {
    .capabilities = hw_seat_caps,
    .name = hw_seat_name,
};

static void hw_xdg_ping(void *data, struct xdg_wm_base *base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener hw_xdg_base_listener = {
    .ping = hw_xdg_ping,
};

static void hw_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    HwClient *c = data;
    if (iface == NULL) return;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   version < 9u ? version : 9u);
        if (c->seat != NULL)
            wl_seat_add_listener(c->seat, &hw_seat_listener, c);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
        if (c->xdg != NULL)
            xdg_wm_base_add_listener(c->xdg, &hw_xdg_base_listener, c);
    }
}
static void hw_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener hw_registry_listener = {
    .global = hw_registry_global,
    .global_remove = hw_registry_remove,
};

static void hw_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    HwClient *c = data;
    xdg_surface_ack_configure(xs, serial);
    c->xdg_configured = 1;
}
static const struct xdg_surface_listener hw_xs_listener = {
    .configure = hw_xs_configure,
};
static void hw_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                            struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void hw_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void hw_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void hw_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener hw_tl_listener = {
    .configure = hw_tl_configure, .close = hw_tl_close,
    .configure_bounds = hw_tl_bounds, .wm_capabilities = hw_tl_caps,
};

static int hw_shm_create(HwClient *c, HwShm *b, int32_t w, int32_t h,
                         uint32_t format, uint32_t argb) {
    memset(b, 0, sizeof *b);
    b->fd = -1;
    if (c->shm == NULL || w <= 0 || h <= 0) return 0;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("instantwm-hostwin-test", MFD_CLOEXEC);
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
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride, format);
    wl_shm_pool_destroy(pool);
    b->data = data;
    b->size = size;
    b->fd = fd;
    b->w = w;
    b->h = h;
    return b->buffer != NULL;
}

static void hw_shm_destroy(HwShm *b) {
    if (b == NULL) return;
    if (b->buffer != NULL) wl_buffer_destroy(b->buffer);
    if (b->data != NULL && b->size > 0u) munmap(b->data, b->size);
    if (b->fd >= 0) close(b->fd);
    memset(b, 0, sizeof *b);
    b->fd = -1;
}

static int hw_open(WmwlHost *h, uint64_t handle, HwClient *c) {
    if (h == NULL || h->socket[0] == 0) return 0;
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->top_shm.fd = -1;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) return 0;
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        return 0;
    }
    wl_registry_add_listener(c->registry, &hw_registry_listener, c);
    if (!hw_pump(c, 10) || c->compositor == NULL || c->shm == NULL ||
        c->xdg == NULL || c->seat == NULL || c->keyboard == NULL ||
        c->pointer == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        return 0;
    }
    return 1;
}

static void hw_close(HwClient *c) {
    if (c == NULL) return;
    WmwlHost *h = c->host;
    /* Destroy proxy-backed buffers while the client display is still alive;
     * wl_display_disconnect frees every proxy. */
    if (c->top_shm_active) {
        hw_shm_destroy(&c->top_shm);
        c->top_shm_active = 0;
    }
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    if (h != NULL && h->display != NULL && h->loop != NULL) {
        for (int i = 0; i < 4; i++) {
            wl_event_loop_dispatch(h->loop, 0);
            wl_display_flush_clients(h->display);
        }
    }
}

static int hw_map_toplevel(HwClient *c, int32_t x, int32_t y, int32_t w, int32_t ht) {
    if (c->compositor == NULL || c->xdg == NULL || c->shm == NULL) return 0;
    c->surface = wl_compositor_create_surface(c->compositor);
    c->xs = xdg_wm_base_get_xdg_surface(c->xdg, c->surface);
    xdg_surface_add_listener(c->xs, &hw_xs_listener, c);
    c->tl = xdg_surface_get_toplevel(c->xs);
    xdg_toplevel_add_listener(c->tl, &hw_tl_listener, c);
    xdg_toplevel_set_title(c->tl, "hostwin-test");
    wl_surface_commit(c->surface);
    if (!hw_pump(c, 6)) return 0;
    uint32_t win = 0u;
    WmwlEvent ev;
    for (int i = 0; i < 2048; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { win = ev.win; break; }
    }
    if (win == 0u) return 0;
    if (!wmwl_configure(c->handle, win, x, y, w, ht)) return 0;
    if (!wmwl_map(c->handle, win)) return 0;
    for (int i = 0; i < 12 && !c->xdg_configured; i++)
        if (!hw_pump(c, 2)) return 0;
    if (!c->xdg_configured) return 0;
    if (!hw_shm_create(c, &c->top_shm, w, ht, WL_SHM_FORMAT_ARGB8888, 0xFF336699u))
        return 0;
    c->top_shm_active = 1;
    wl_surface_attach(c->surface, c->top_shm.buffer, 0, 0);
    wl_surface_damage(c->surface, 0, 0, w, ht);
    wl_surface_commit(c->surface);
    if (!hw_pump(c, 6)) return 0;
    c->win = win;
    return 1;
}

static void hw_drain_events(WmwlHost *h) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
}

/* ------------------------------------------------------------------------- */
/* Production scale helpers over synthetic parent outputs                    */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_hostwin_scale(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    int ok = 1;
    WmwlParentOutput a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.host = h;
    a.proxy = (struct wl_output *)(uintptr_t)0x101u;
    a.name = 1u;
    a.scale = 2;
    b.host = h;
    b.proxy = (struct wl_output *)(uintptr_t)0x102u;
    b.name = 2u;
    b.scale = 3;
    wl_list_insert(h->host_outputs.prev, &a.link);
    wl_list_insert(h->host_outputs.prev, &b.link);
    hw_drain_events(h);

    /* Before host_surface exists the first output seeds the scale. */
    h->host_surface = NULL;
    h->scale = 1;
    h->scale_milli = 1000;
    host_refresh_scale(h);
    WmwlEvent ev;
    if (h->scale != 2 || h->scale_milli != 2000) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_RANDR_NOTIFY ||
        ev.w != h->width || ev.h != h->height) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    host_refresh_scale(h);
    if (pop_event(h, &ev)) ok = 0;

    /* Once mapped, only entered outputs participate and the largest wins. */
    h->host_surface = (struct wl_surface *)(uintptr_t)0x201u;
    b.entered = 1;
    host_refresh_scale(h);
    if (h->scale != 3 || h->scale_milli != 3000) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_RANDR_NOTIFY) ok = 0;
    b.entered = 0;
    host_refresh_scale(h);
    if (h->scale != 3 || h->scale_milli != 3000) ok = 0;
    if (pop_event(h, &ev)) ok = 0;

    host_parent_output_membership(h, a.proxy, 1);
    if (a.entered != 1 || h->scale != 2 || h->scale_milli != 2000) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_RANDR_NOTIFY) ok = 0;
    host_parent_output_membership(h, (struct wl_output *)(uintptr_t)0x999u, 1);
    if (h->scale_milli != 2000) ok = 0;
    if (pop_event(h, &ev)) ok = 0;

    host_parent_output_scale(&a, 0);
    host_parent_output_scale(&a, -3);
    host_parent_output_scale(&a, 1025);
    if (a.scale != 2 || h->scale_milli != 2000) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    host_parent_output_scale(&a, 4);
    if (a.scale != 4 || h->scale != 4 || h->scale_milli != 4000) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_RANDR_NOTIFY) ok = 0;
    host_parent_output_scale(&a, 1024);
    if (a.scale != 1024 || h->scale != 1024 || h->scale_milli != 1024000) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_RANDR_NOTIFY) ok = 0;

    host_parent_output_membership(h, a.proxy, 0);
    if (a.entered != 0 || h->scale_milli != 1024000) ok = 0;
    if (pop_event(h, &ev)) ok = 0;

    wl_list_remove(&a.link);
    wl_list_remove(&b.link);
    h->host_surface = NULL;
    return ok ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Host xdg configure/close helper dispatch                                  */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_hostwin_window_config(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    int ok = 1;
    WmwlEvent ev;
    hw_drain_events(h);
    h->host_closed = 0;
    h->width = 320;
    h->height = 240;
    if (host_apply_toplevel_configure(h, 0, 0) != 0) ok = 0;
    if (h->width != 320 || h->height != 240) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    if (host_apply_toplevel_configure(h, 800, 600) != 1) ok = 0;
    if (h->width != 800 || h->height != 600) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_RANDR_NOTIFY ||
        ev.w != 800 || ev.h != 600) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    if (host_apply_toplevel_configure(h, 32, 16) != 1) ok = 0;
    if (h->width != 64 || h->height != 64) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_RANDR_NOTIFY ||
        ev.w != 64 || ev.h != 64) ok = 0;
    if (host_apply_toplevel_configure(h, -1, 0) != 0) ok = 0;
    if (h->width != 64 || h->height != 64) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    if (host_apply_toplevel_configure(h, 0, 500) != 1) ok = 0;
    if (h->width != 64 || h->height != 500) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_RANDR_NOTIFY ||
        ev.w != 64 || ev.h != 500) ok = 0;
    if (host_request_close(h) != 1) ok = 0;
    if (h->host_closed != 1) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_HOST_CLOSED) ok = 0;
    if (host_request_close(h) != 0) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    return ok ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Host key routing, deferral and shortcut repeat                            */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_hostwin_key_routing(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    int ok = 1;
    WmwlEvent ev;
    hw_drain_events(h);
    h->key_policy = 0;
    h->dropped_events = 0;

    /* Normal WM event publication without deferral. */
    host_key(h, 30u, 1);
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_PRESS ||
        ev.code != 30u || ev.keysym == 0u) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    if (h->pk_head != h->pk_tail) ok = 0;
    host_key(h, 30u, 0);
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_RELEASE ||
        ev.code != 30u) ok = 0;
    if (pop_event(h, &ev)) ok = 0;

    /* Missing xkb state is dropped before any reserve/publish. */
    struct xkb_state *saved_xkb = h->xkb_state;
    h->xkb_state = NULL;
    host_key(h, 30u, 1);
    h->xkb_state = saved_xkb;
    if (pop_event(h, &ev)) ok = 0;

    /* Deferred key policy holds the client verdict slot per press/release. */
    if (wmwl_set_key_policy(handle, 1) != 1) ok = 0;
    host_key(h, 31u, 1);
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_PRESS ||
        ev.code != 31u) ok = 0;
    if (h->pk_head == h->pk_tail) ok = 0;
    if (wmwl_key_result(handle, 1) != 1) ok = 0;
    if (h->pk_head != h->pk_tail) ok = 0;
    host_key(h, 31u, 0);
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_RELEASE ||
        ev.code != 31u) ok = 0;
    if (h->pk_head == h->pk_tail) ok = 0;
    if (wmwl_key_result(handle, 0) != 1) ok = 0;
    if (h->pk_head != h->pk_tail) ok = 0;

    /* Shortcut repeat requeues a press and defers its verdict. */
    h->shortcut_timer = wl_event_loop_add_timer(h->loop, shortcut_repeat, h);
    if (h->shortcut_timer == NULL) {
        ok = 0;
    } else {
        h->repeat_rate = 25;
        h->repeat_delay = 10;
        host_key(h, 105u, 1);
        if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_PRESS ||
            ev.code != 105u || h->shortcut.code != 105u) ok = 0;
        if (wmwl_key_result(handle, 1) != 1) ok = 0;
        shortcut_repeat(h);
        if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_PRESS ||
            ev.code != 105u) ok = 0;
        if (h->pk_head == h->pk_tail) ok = 0;
        if (wmwl_key_result(handle, 1) != 1) ok = 0;
        if (h->pk_head != h->pk_tail) ok = 0;
        if (pop_event(h, &ev)) ok = 0;
        /* Disabling key policy cancels the pending shortcut on repeat. */
        if (wmwl_set_key_policy(handle, 0) != 1) ok = 0;
        shortcut_repeat(h);
        if (h->shortcut.code != 0u) ok = 0;
        if (pop_event(h, &ev)) ok = 0;

        /* A delayed press verdict must not resurrect a released arrow. */
        if (wmwl_set_key_policy(handle, 1) != 1) ok = 0;
        host_key(h, 106u, 1);
        host_key(h, 106u, 0);
        if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_PRESS ||
            wmwl_key_result(handle, 1) != 1) ok = 0;
        shortcut_repeat(h);
        if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_RELEASE ||
            wmwl_key_result(handle, 0) != 1 || pop_event(h, &ev)) ok = 0;

        /* Modifier mismatch cancels instead of requeueing. */
        if (wmwl_set_key_policy(handle, 1) != 1) ok = 0;
        host_key(h, 106u, 1);
        if (!pop_event(h, &ev) || ev.code != 106u || h->shortcut.code != 106u)
            ok = 0;
        if (wmwl_key_result(handle, 1) != 1) ok = 0;
        h->shortcut.mods ^= 0x80u;
        shortcut_repeat(h);
        if (h->shortcut.code != 0u) ok = 0;
        if (pop_event(h, &ev)) ok = 0;
        host_key(h, 106u, 0);
        if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_RELEASE ||
            ev.code != 106u) ok = 0;
        if (wmwl_key_result(handle, 1) != 1) ok = 0;

        wl_event_source_remove(h->shortcut_timer);
        h->shortcut_timer = NULL;
    }
    if (wmwl_set_key_policy(handle, 0) != 1) ok = 0;
    if (h->dropped_events != 0u) ok = 0;
    hw_drain_events(h);

    /* Session lock routes keys to the lock focus only (none in headless). */
    WmwlSessionLock *saved_lock = h->session_lock;
    h->session_lock = (WmwlSessionLock *)(uintptr_t)1u;
    host_key(h, 46u, 1);
    h->session_lock = saved_lock;
    if (pop_event(h, &ev)) ok = 0;
    return ok ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Protocol lookup, pointer hover/coalesce/button and keyboard inhibition    */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_hostwin_pointer_protocol(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    HwClient c;
    if (!hw_open(h, handle, &c)) return 0;
    int ok = 1;
    WmwlEvent ev;
    if (!hw_map_toplevel(&c, 10, 10, 60, 60)) {
        hw_close(&c);
        return 0;
    }
    if (wmwl_window_protocol(handle, c.win) != 2) ok = 0;
    if (wmwl_window_protocol(handle, 0u) != 0) ok = 0;
    if (wmwl_window_protocol(handle, c.win + 10000u) != 0) ok = 0;
    if (window_at(h, 20, 20) != c.win) ok = 0;
    hw_drain_events(h);

    /* First motion emits MOTION then ENTER. */
    if (!wmwl_test_inject_pointer(handle, 20, 20, 0u, 0)) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_MOTION ||
        ev.x != 20 || ev.y != 20) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_ENTER || ev.win != c.win) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    hw_pump(&c, 4);

    /* Same hover target emits only MOTION. */
    if (!wmwl_test_inject_pointer(handle, 25, 25, 0u, 0)) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_MOTION ||
        ev.x != 25 || ev.y != 25) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    hw_pump(&c, 4);

    /* Consecutive motions coalesce into the newest queued slot. */
    push_event(h, event_new(WM_EVENT_UNMAP_NOTIFY, 99u));
    if (!wmwl_test_inject_pointer(handle, 26, 26, 0u, 0)) ok = 0;
    if (!wmwl_test_inject_pointer(handle, 27, 27, 0u, 0)) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_UNMAP_NOTIFY || ev.win != 99u)
        ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_MOTION ||
        ev.x != 27 || ev.y != 27) ok = 0;
    if (pop_event(h, &ev)) ok = 0;

    /* Moving off the window emits LEAVE. */
    if (!wmwl_test_inject_pointer(handle, 200, 200, 0u, 0)) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_MOTION) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_LEAVE || ev.win != c.win) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    hw_pump(&c, 4);
    if (!wmwl_test_inject_pointer(handle, 20, 20, 0u, 0)) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_MOTION) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_ENTER || ev.win != c.win) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    hw_pump(&c, 4);

    /* Press/release publish WM events and reach the focused client pointer. */
    int buttons_before = c.pointer_button_count;
    if (!wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 1)) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_MOTION) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_BUTTON_PRESS ||
        ev.win != c.win || ev.code != BTN_LEFT) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    hw_pump(&c, 4);
    if (!wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 0)) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_MOTION) ok = 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_BUTTON_RELEASE ||
        ev.win != c.win || ev.code != BTN_LEFT) ok = 0;
    if (pop_event(h, &ev)) ok = 0;
    hw_pump(&c, 4);
    if (c.pointer_button_count < buttons_before + 2) ok = 0;

    /* Batch clicks before the first verdict. Consume only the middle
     * click and verify the actual wl_pointer stream and final grab. */
    buttons_before = c.pointer_button_count;
    c.button_trace = 0;
    if (!wmwl_set_pointer_policy(handle, 1)) ok = 0;
    for (int i = 0; i < 3; i++) {
        host_pointer_button(h, BTN_LEFT + i, 1);
        host_pointer_button(h, BTN_LEFT + i, 0);
    }
    for (int i = 0; i < 3; i++) {
        if (!pop_event(h, &ev) || ev.kind != WM_EVENT_BUTTON_PRESS) ok = 0;
        if (!wmwl_pointer_button_result(handle, i == 1)) ok = 0;
        if (!pop_event(h, &ev) || ev.kind != WM_EVENT_BUTTON_RELEASE) ok = 0;
    }
    hw_pump(&c, 4);
    if (c.pointer_button_count != buttons_before + 4 || c.button_trace != 0x1054u ||
        h->implicit_grab || h->wm_claimed_button_count) ok = 0;
    if (!wmwl_set_pointer_policy(handle, 0)) ok = 0;

    /* Focused shortcuts-inhibited client receives keys without WM events. */
    if (wmwl_focus(handle, c.win) != 1) ok = 0;
    hw_pump(&c, 6);
    WmwlSurface *s = surface_by_id(h, c.win);
    if (s == NULL) ok = 0;
    if (s != NULL) {
        hw_drain_events(h);
        int keys_before = c.key_count;
        s->shortcuts_inhibited = 1;
        host_key(h, 30u, 1);
        if (pop_event(h, &ev)) ok = 0;
        hw_pump(&c, 4);
        if (c.key_count != keys_before + 1 || c.last_key != 30u ||
            c.last_key_state != WL_KEYBOARD_KEY_STATE_PRESSED) ok = 0;
        s->shortcuts_inhibited = 0;
        host_key(h, 30u, 0);
        if (!pop_event(h, &ev) || ev.kind != WM_EVENT_KEY_RELEASE ||
            ev.code != 30u) ok = 0;
        hw_pump(&c, 4);
    }

    hw_close(&c);
    return ok ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Cursor config precedence and cache fallback                               */
/* ------------------------------------------------------------------------- */

static char *hw_save_env(const char *name) {
    const char *v = getenv(name);
    return v != NULL ? strdup(v) : NULL;
}

static void hw_restore_env(const char *name, char *saved) {
    if (saved != NULL) setenv(name, saved, 1);
    else unsetenv(name);
    free(saved);
}

int32_t wmwl_test_hostwin_cursor_config(uint64_t handle, int32_t mode) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    int ok = 1;
    char *saved_theme = hw_save_env("XCURSOR_THEME");
    char *saved_size = hw_save_env("XCURSOR_SIZE");
    if (mode == 0) {
        unsetenv("XCURSOR_THEME");
        unsetenv("XCURSOR_SIZE");
        if (wmwl_set_cursor_config(handle, (const uint8_t *)"cfg-one", 999) != 1)
            ok = 0;
        if (strcmp(h->cursor_theme_name, "cfg-one") != 0 ||
            h->cursor_theme_size != 255) ok = 0;
        if (wmwl_set_cursor_config(handle, (const uint8_t *)"cfg-two", 0) != 1)
            ok = 0;
        if (strcmp(h->cursor_theme_name, "cfg-two") != 0 ||
            h->cursor_theme_size != 24) ok = 0;
        if (wmwl_set_cursor_config(handle, (const uint8_t *)"", 40) != 1)
            ok = 0;
        if (strcmp(h->cursor_theme_name, "Adwaita") != 0 ||
            h->cursor_theme_size != 40) ok = 0;
        int32_t w = 0, ht = 0, hx = 0, hy = 0;
        if (host_cursor_rgba(h, NULL, 0, &w, &ht, &hx, &hy) != 1 ||
            w <= 0 || ht <= 0) ok = 0;
        int32_t w2 = 0, ht2 = 0;
        if (host_cursor_rgba(h, NULL, 0, &w2, &ht2, NULL, NULL) != 1 ||
            w2 != w || ht2 != ht) ok = 0;
        if (h->cursor_img_valid == 0) ok = 0;
    } else {
        setenv("XCURSOR_THEME", "env-theme", 1);
        setenv("XCURSOR_SIZE", "32", 1);
        if (wmwl_set_cursor_config(handle, (const uint8_t *)"ignored", 99) != 1)
            ok = 0;
        if (strcmp(h->cursor_theme_name, "env-theme") != 0 ||
            h->cursor_theme_size != 32) ok = 0;
        /* Later environment/config edits do not override the captured env. */
        setenv("XCURSOR_THEME", "changed", 1);
        setenv("XCURSOR_SIZE", "99", 1);
        if (wmwl_set_cursor_config(handle, (const uint8_t *)"other", 42) != 1)
            ok = 0;
        if (strcmp(h->cursor_theme_name, "env-theme") != 0 ||
            h->cursor_theme_size != 32) ok = 0;
    }
    hw_restore_env("XCURSOR_THEME", saved_theme);
    hw_restore_env("XCURSOR_SIZE", saved_size);
    return ok ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Client cursor export eligibility over real wl_pointer.set_cursor           */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_hostwin_cursor_export(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    HwClient c;
    if (!hw_open(h, handle, &c)) return 0;
    int ok = 1;
    if (!hw_map_toplevel(&c, 0, 0, 80, 80)) {
        hw_close(&c);
        return 0;
    }
    if (!wmwl_test_inject_pointer(handle, 40, 40, 0u, 0)) ok = 0;
    hw_pump(&c, 8);
    hw_drain_events(h);
    if (c.pointer_enter_serial == 0u || c.pointer_enter_surface != c.surface)
        ok = 0;

    HwShm cursor_shm;
    memset(&cursor_shm, 0, sizeof cursor_shm);
    cursor_shm.fd = -1;
    struct wl_surface *cursor_surface = NULL;
    if (!hw_shm_create(&c, &cursor_shm, 8, 8, WL_SHM_FORMAT_ARGB8888,
                       0xFFC86432u))
        ok = 0;
    if (cursor_shm.buffer != NULL && c.compositor != NULL) {
        cursor_surface = wl_compositor_create_surface(c.compositor);
        if (cursor_surface == NULL) ok = 0;
    }
    if (cursor_surface != NULL) {
        wl_surface_attach(cursor_surface, cursor_shm.buffer, 0, 0);
        wl_surface_damage(cursor_surface, 0, 0, 8, 8);
        wl_surface_commit(cursor_surface);
        hw_pump(&c, 4);
        if (c.pointer != NULL && c.pointer_enter_serial != 0u) {
            wl_pointer_set_cursor(c.pointer, c.pointer_enter_serial,
                                  cursor_surface, 1, 1);
        } else {
            ok = 0;
        }
        hw_pump(&c, 8);
    }
    if (ok) {
        if (client_cursor_presentation(h) != 1) ok = 0;
        uint8_t rgba[8 * 8 * 4];
        memset(rgba, 0, sizeof rgba);
        int32_t w = 0, ht = 0, hx = 0, hy = 0;
        if (host_cursor_rgba(h, rgba, sizeof rgba, &w, &ht, &hx, &hy) != 1 ||
            w != 8 || ht != 8 || hx != 1 || hy != 1) ok = 0;
        if (rgba[0] != 200u || rgba[1] != 100u || rgba[2] != 50u || rgba[3] != 255u)
            ok = 0;
        if (c.pointer != NULL && c.pointer_enter_serial != 0u) {
            wl_pointer_set_cursor(c.pointer, c.pointer_enter_serial, NULL, 0, 0);
        } else {
            ok = 0;
        }
        hw_pump(&c, 8);
        if (client_cursor_presentation(h) != 2) ok = 0;
        int32_t ew = 0, eh = 0;
        if (host_cursor_rgba(h, rgba, sizeof rgba, &ew, &eh, NULL, NULL) != 0)
            ok = 0;
    }
    if (cursor_surface != NULL) wl_surface_destroy(cursor_surface);
    hw_shm_destroy(&cursor_shm);
    hw_close(&c);
    return ok ? 1 : 0;
}
