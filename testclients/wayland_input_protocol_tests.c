/*
 * wayland_input_protocol_tests.c - in-process client roundtrips for touch,
 * pointer gestures, tablet-v2 and text-input-v3/input-method-v2.
 *
 * Each hook opens real libwayland clients over the host's own socket, drives
 * the protocol or the host-side event entry points, and returns 1 on success,
 * 0 on failure, -1 when the host has no socket.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include "../instantwm/protocols/pointer-gestures-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/tablet-v2-client-protocol.h"
#include "../instantwm/protocols/text-input-unstable-v3-client-protocol.h"
#include "../instantwm/protocols/input-method-unstable-v2-client-protocol.h"

#include "../instantwm/protocols/virtual-keyboard-unstable-v1-client-protocol.h"

#define IP_MAX_GLOBALS 128
#define IP_NAME 80

typedef struct IPClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *xdg;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct wl_touch *touch;
    int seen_count;
    char seen[IP_MAX_GLOBALS][IP_NAME];
    uint32_t seen_name[IP_MAX_GLOBALS];
    uint32_t seen_version[IP_MAX_GLOBALS];
    uint32_t want_seat_version;
    uint32_t seat_version;
    uint32_t seat_caps;
    int caps_events;
    /* mapped toplevel */
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    uint32_t win;
    int configured;
    /* pointer trace */
    int ptr_enter, ptr_leave, ptr_motion, ptr_button_press, ptr_button_release;
    struct wl_surface *ptr_surface;
    /* keyboard trace */
    int kb_enter, kb_leave, kb_key;
    /* touch trace */
    int touch_down, touch_up, touch_motion, touch_frame, touch_cancel;
    int touch_shape, touch_orientation;
    int32_t touch_id;
    uint32_t touch_serial;
    struct wl_surface *touch_surface;
    wl_fixed_t touch_x, touch_y;
    wl_fixed_t touch_major, touch_minor, touch_orientation_value;
} IPClient;

static int ip_pump(IPClient *c, int rounds) {
    WmwlHost *h = c->host;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(h);
        if (wl_display_dispatch_pending(c->display) < 0) return 0;
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) return 0;
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return 1;
}

static void ip_drain_host(WmwlHost *h) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
}

static int ip_expect_event(WmwlHost *h, uint32_t kind, WmwlEvent *out) {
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

static void ip_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)seat;
    IPClient *c = data;
    c->seat_caps = caps;
    c->caps_events++;
}
static void ip_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}
static const struct wl_seat_listener ip_seat_listener = {
    .capabilities = ip_seat_caps,
    .name = ip_seat_name,
};

static void ip_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    IPClient *c = data;
    if (c->seen_count < IP_MAX_GLOBALS) {
        snprintf(c->seen[c->seen_count], sizeof c->seen[0], "%s", iface);
        c->seen_name[c->seen_count] = name;
        c->seen_version[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4 ? version : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        uint32_t v = version;
        if (c->want_seat_version != 0u && v > c->want_seat_version) v = c->want_seat_version;
        if (v > 9u) v = 9u;
        c->seat_version = v;
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
        wl_seat_add_listener(c->seat, &ip_seat_listener, c);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 2 ? version : 2);
    }
}

static void ip_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener ip_registry_listener = {
    .global = ip_registry_global,
    .global_remove = ip_registry_remove,
};

static IPClient *ip_open(WmwlHost *h, uint64_t handle, IPClient *c, uint32_t seat_version) {
    memset(c, 0, sizeof *c);
    if (h == NULL || h->socket[0] == 0) return NULL;
    c->host = h;
    c->handle = handle;
    c->want_seat_version = seat_version;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) return NULL;
    c->registry = wl_display_get_registry(c->display);
    wl_registry_add_listener(c->registry, &ip_registry_listener, c);
    ip_pump(c, 6);
    return c;
}

static void ip_close(IPClient *c) {
    if (c == NULL || c->display == NULL) return;
    wl_display_flush(c->display);
    wl_display_disconnect(c->display);
    c->display = NULL;
    for (int i = 0; i < 4; i++) {
        host_pump_events(c->host);
    }
}

static void *ip_bind(IPClient *c, const char *iface_name,
                     const struct wl_interface *iface, uint32_t version) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen[i], iface_name) == 0) {
            uint32_t v = c->seen_version[i] < version ? c->seen_version[i] : version;
            return wl_registry_bind(c->registry, c->seen_name[i], iface, v);
        }
    }
    return NULL;
}

static int ip_has_global(IPClient *c, const char *iface_name) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen[i], iface_name) == 0) return 1;
    }
    return 0;
}

static struct wl_buffer *ip_shm_buffer(IPClient *c, int32_t w, int32_t ht) {
    if (c->shm == NULL) return NULL;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)ht;
    int fd = memfd_create("instantwm-input-test", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return NULL; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    memset(data, 0x80, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, ht, (int32_t)stride,
                                                      WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    munmap(data, size);
    close(fd);
    return buf;
}

static void ip_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    xdg_surface_ack_configure(xs, serial);
    ((IPClient *)data)->configured = 1;
}
static const struct xdg_surface_listener ip_xs_listener = { .configure = ip_xs_configure };
static void ip_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t ht,
                            struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)ht; (void)states;
}
static void ip_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void ip_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t ht) {
    (void)data; (void)tl; (void)w; (void)ht;
}
static void ip_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener ip_tl_listener = {
    .configure = ip_tl_configure,
    .close = ip_tl_close,
    .configure_bounds = ip_tl_bounds,
    .wm_capabilities = ip_tl_caps,
};

static int ip_map_toplevel(IPClient *c, int32_t x, int32_t y, int32_t w, int32_t ht) {
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    c->surface = wl_compositor_create_surface(c->compositor);
    c->xdg_surface = xdg_wm_base_get_xdg_surface(c->xdg, c->surface);
    xdg_surface_add_listener(c->xdg_surface, &ip_xs_listener, c);
    c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
    xdg_toplevel_add_listener(c->toplevel, &ip_tl_listener, c);
    wl_surface_commit(c->surface);
    ip_pump(c, 6);
    WmwlEvent ev;
    if (!ip_expect_event(c->host, WM_EVENT_MAP_REQUEST, &ev)) return 0;
    c->win = ev.win;
    if (c->win == 0) return 0;
    if (!wmwl_configure(c->handle, c->win, x, y, w, ht)) return 0;
    if (!wmwl_map(c->handle, c->win)) return 0;
    ip_pump(c, 6);
    struct wl_buffer *buf = ip_shm_buffer(c, w, ht);
    if (buf != NULL) {
        wl_surface_attach(c->surface, buf, 0, 0);
        wl_surface_damage(c->surface, 0, 0, w, ht);
        wl_surface_commit(c->surface);
        ip_pump(c, 4);
    }
    return 1;
}

/* --- pointer / touch listeners ------------------------------------------- */

static void ip_ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)serial; (void)x; (void)y;
    IPClient *c = data;
    c->ptr_enter++;
    c->ptr_surface = s;
}
static void ip_ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *s) {
    (void)p; (void)serial; (void)s;
    ((IPClient *)data)->ptr_leave++;
}
static void ip_ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                          wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)time; (void)x; (void)y;
    ((IPClient *)data)->ptr_motion++;
}
static void ip_ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                          uint32_t button, uint32_t state) {
    (void)p; (void)serial; (void)time; (void)button;
    IPClient *c = data;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) c->ptr_button_press++;
    else c->ptr_button_release++;
}
static void ip_ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
                        wl_fixed_t value) {
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}
static void ip_ptr_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void ip_ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src) {
    (void)data; (void)p; (void)src;
}
static void ip_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void ip_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {
    (void)data; (void)p; (void)axis; (void)d;
}
static void ip_ptr_axis_value120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v) {
    (void)data; (void)p; (void)axis; (void)v;
}
static void ip_ptr_axis_dir(void *data, struct wl_pointer *p, uint32_t axis, uint32_t dir) {
    (void)data; (void)p; (void)axis; (void)dir;
}
static const struct wl_pointer_listener ip_pointer_listener = {
    .enter = ip_ptr_enter, .leave = ip_ptr_leave, .motion = ip_ptr_motion,
    .button = ip_ptr_button, .axis = ip_ptr_axis, .frame = ip_ptr_frame,
    .axis_source = ip_ptr_axis_source, .axis_stop = ip_ptr_axis_stop,
    .axis_discrete = ip_ptr_axis_discrete, .axis_value120 = ip_ptr_axis_value120,
    .axis_relative_direction = ip_ptr_axis_dir,
};

static void ip_kb_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd,
                         uint32_t size) {
    (void)data; (void)k; (void)format; (void)size;
    close(fd);
}
static void ip_kb_enter(void *data, struct wl_keyboard *k, uint32_t serial,
                        struct wl_surface *s, struct wl_array *keys) {
    (void)k; (void)serial; (void)s; (void)keys;
    ((IPClient *)data)->kb_enter++;
}
static void ip_kb_leave(void *data, struct wl_keyboard *k, uint32_t serial,
                        struct wl_surface *s) {
    (void)k; (void)serial; (void)s;
    ((IPClient *)data)->kb_leave++;
}
static void ip_kb_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time,
                      uint32_t key, uint32_t state) {
    (void)k; (void)serial; (void)time; (void)key; (void)state;
    ((IPClient *)data)->kb_key++;
}
static void ip_kb_modifiers(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t a,
                            uint32_t b, uint32_t c, uint32_t d) {
    (void)data; (void)k; (void)serial; (void)a; (void)b; (void)c; (void)d;
}
static void ip_kb_repeat(void *data, struct wl_keyboard *k, int32_t rate, int32_t delay) {
    (void)data; (void)k; (void)rate; (void)delay;
}
static const struct wl_keyboard_listener ip_keyboard_listener = {
    .keymap = ip_kb_keymap, .enter = ip_kb_enter, .leave = ip_kb_leave,
    .key = ip_kb_key, .modifiers = ip_kb_modifiers, .repeat_info = ip_kb_repeat,
};

static void ip_touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                          struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)time;
    IPClient *c = data;
    c->touch_down++;
    c->touch_serial = serial;
    c->touch_id = id;
    c->touch_surface = s;
    c->touch_x = x;
    c->touch_y = y;
}
static void ip_touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                        int32_t id) {
    (void)t; (void)serial; (void)time; (void)id;
    ((IPClient *)data)->touch_up++;
}
static void ip_touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id,
                            wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)time; (void)id;
    IPClient *c = data;
    c->touch_motion++;
    c->touch_x = x;
    c->touch_y = y;
}
static void ip_touch_frame(void *data, struct wl_touch *t) {
    (void)t; ((IPClient *)data)->touch_frame++;
}
static void ip_touch_cancel(void *data, struct wl_touch *t) {
    (void)t; ((IPClient *)data)->touch_cancel++;
}
static void ip_touch_shape(void *data, struct wl_touch *t, int32_t id, wl_fixed_t major,
                           wl_fixed_t minor) {
    (void)t; (void)id;
    IPClient *c = data;
    c->touch_shape++;
    c->touch_major = major;
    c->touch_minor = minor;
}
static void ip_touch_orientation(void *data, struct wl_touch *t, int32_t id, wl_fixed_t o) {
    (void)t; (void)id;
    IPClient *c = data;
    c->touch_orientation++;
    c->touch_orientation_value = o;
}
static const struct wl_touch_listener ip_touch_listener = {
    .down = ip_touch_down, .up = ip_touch_up, .motion = ip_touch_motion,
    .frame = ip_touch_frame, .cancel = ip_touch_cancel,
    .shape = ip_touch_shape, .orientation = ip_touch_orientation,
};

static void ip_get_pointer(IPClient *c) {
    if (c->pointer == NULL && c->seat != NULL) {
        c->pointer = wl_seat_get_pointer(c->seat);
        wl_pointer_add_listener(c->pointer, &ip_pointer_listener, c);
    }
}
static void ip_get_keyboard(IPClient *c) {
    if (c->keyboard == NULL && c->seat != NULL) {
        c->keyboard = wl_seat_get_keyboard(c->seat);
        wl_keyboard_add_listener(c->keyboard, &ip_keyboard_listener, c);
    }
}
static void ip_get_touch(IPClient *c) {
    if (c->touch == NULL && c->seat != NULL) {
        c->touch = wl_seat_get_touch(c->seat);
        wl_touch_add_listener(c->touch, &ip_touch_listener, c);
    }
}

/* --- advertised globals -------------------------------------------------- */

int32_t wmwl_test_input_protocol_globals(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    IPClient c;
    if (ip_open(h, handle, &c, 9u) == NULL) return 0;
    int32_t mask = 0;
    if (ip_has_global(&c, "zwp_pointer_gestures_v1")) mask |= 1;
    if (ip_has_global(&c, "zwp_tablet_manager_v2")) mask |= 2;
    if (ip_has_global(&c, "zwp_text_input_manager_v3")) mask |= 4;
    if (ip_has_global(&c, "zwp_input_method_manager_v2")) mask |= 8;
    ip_close(&c);
    return mask;
}

/* --- touch --------------------------------------------------------------- */

int32_t wmwl_test_touch(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int stage = 0;
    WmwlEvent ev;
    if (!wmwl_test_set_touch_capable(handle, 1)) goto out;
    {
        IPClient c;
        if (ip_open(h, handle, &c, 5u) == NULL) goto out;
        stage = 1;
        if (!ip_map_toplevel(&c, 50, 40, 120, 100)) { ip_close(&c); goto out; }
        stage = 2;
        if ((c.seat_caps & WL_SEAT_CAPABILITY_TOUCH) == 0u) { ip_close(&c); goto out; }
        ip_get_touch(&c);
        ip_pump(&c, 4);
        if (c.touch == NULL) { ip_close(&c); goto out; }
        ip_drain_host(h);
        host_touch_down(h, 7, 1000u, 80.0, 70.0);
        if (h->touch_cursor_hidden == 0) { ip_close(&c); goto out; }
        host_touch_shape(h, 7, wl_fixed_from_int(12), wl_fixed_from_int(6));
        host_touch_orientation(h, 7, wl_fixed_from_int(45));
        host_touch_motion(h, 7, 1010u, 90.0, 70.0);
        host_touch_frame(h);
        ip_pump(&c, 6);
        stage = 3;
        if (c.touch_down != 1 || c.touch_id != 7 || c.touch_surface != c.surface
            || c.touch_motion != 1 || c.touch_frame != 1 || c.touch_up != 0
            || wl_fixed_to_int(c.touch_x) != 40 || wl_fixed_to_int(c.touch_y) != 30
            || c.touch_shape != 0 || c.touch_orientation != 0) {
            ip_close(&c); goto out;
        }
        stage = 4;
        if (!ip_expect_event(h, WM_EVENT_TOUCH_BEGIN, &ev) || ev.win != c.win) {
            ip_close(&c); goto out;
        }
        host_touch_up(h, 7, 1020u);
        ip_pump(&c, 6);
        stage = 5;
        if (c.touch_up != 1) { ip_close(&c); goto out; }
        if (!ip_expect_event(h, WM_EVENT_TOUCH_END, &ev)) { ip_close(&c); goto out; }
        host_touch_down(h, 8, 1030u, 80.0, 70.0);
        host_touch_cancel(h);
        ip_pump(&c, 6);
        stage = 6;
        if (c.touch_cancel < 1) { ip_close(&c); goto out; }
        if (h->touch_cursor_hidden == 0) { ip_close(&c); goto out; }
        host_pointer_motion(h, 95.0, 75.0);
        if (h->touch_cursor_hidden != 0) { ip_close(&c); goto out; }
        ip_close(&c);
        goto touch_v9;
    }
touch_v9:
    {
        IPClient c;
        if (ip_open(h, handle, &c, 9u) == NULL) goto out;
        stage = 7;
        if (!ip_map_toplevel(&c, 50, 40, 120, 100)) { ip_close(&c); goto out; }
        ip_get_touch(&c);
        ip_pump(&c, 4);
        ip_drain_host(h);
        host_touch_down(h, 3, 1100u, 60.0, 60.0);
        host_touch_shape(h, 3, wl_fixed_from_int(12), wl_fixed_from_int(6));
        host_touch_orientation(h, 3, wl_fixed_from_int(45));
        host_touch_frame(h);
        ip_pump(&c, 6);
        stage = 8;
        if (c.touch_down != 1 || c.touch_shape != 1 || c.touch_orientation != 1
            || wl_fixed_to_int(c.touch_major) != 12 || wl_fixed_to_int(c.touch_minor) != 6
            || wl_fixed_to_int(c.touch_orientation_value) != 45) {
            ip_close(&c); goto out;
        }
        host_touch_up(h, 3, 1110u);
        ip_pump(&c, 4);
        ip_close(&c);
    }
    {
        IPClient c;
        if (ip_open(h, handle, &c, 5u) == NULL) goto out;
        stage = 9;
        if (!ip_map_toplevel(&c, 200, 40, 100, 100)) { ip_close(&c); goto out; }
        ip_get_pointer(&c);
        ip_pump(&c, 4);
        stage = 10;
        if (c.pointer == NULL) { ip_close(&c); goto out; }
        ip_drain_host(h);
        host_touch_down(h, 1, 2000u, 230.0, 70.0);
        host_touch_motion(h, 1, 2010u, 240.0, 70.0);
        host_touch_frame(h);
        ip_pump(&c, 6);
        stage = 11;
        if (c.ptr_enter < 1 || c.ptr_button_press < 1 || c.ptr_surface != c.surface
            || c.ptr_motion < 1) {
            ip_close(&c); goto out;
        }
        host_touch_up(h, 1, 2020u);
        ip_pump(&c, 6);
        stage = 12;
        if (c.ptr_button_release < 1) { ip_close(&c); goto out; }
        ip_close(&c);
    }
    rc = 1;
out:
    (void)wmwl_test_set_touch_capable(handle, 0);
    if (rc != 1) fprintf(stderr, "instantwm[test]: touch failed at stage %d\n", stage);
    return rc;
}

/* --- pointer gestures ---------------------------------------------------- */

typedef struct GState {
    int swipe_begin, swipe_update, swipe_end;
    int32_t swipe_fingers, swipe_cancelled;
    wl_fixed_t swipe_dx, swipe_dy;
    int pinch_begin, pinch_update, pinch_end;
    int32_t pinch_fingers, pinch_cancelled;
    wl_fixed_t pinch_dx, pinch_dy, pinch_scale, pinch_rotation;
    int hold_begin, hold_end;
    int32_t hold_fingers, hold_cancelled;
    struct wl_surface *begin_surface;
} GState;

static void g_swipe_begin(void *d, struct zwp_pointer_gesture_swipe_v1 *g, uint32_t serial,
                          uint32_t time, struct wl_surface *s, uint32_t fingers) {
    (void)g; (void)serial; (void)time;
    GState *st = d;
    st->swipe_begin++; st->swipe_fingers = (int32_t)fingers; st->begin_surface = s;
}
static void g_swipe_update(void *d, struct zwp_pointer_gesture_swipe_v1 *g, uint32_t time,
                           wl_fixed_t dx, wl_fixed_t dy) {
    (void)g; (void)time;
    GState *st = d;
    st->swipe_update++; st->swipe_dx = dx; st->swipe_dy = dy;
}
static void g_swipe_end(void *d, struct zwp_pointer_gesture_swipe_v1 *g, uint32_t serial,
                        uint32_t time, int32_t cancelled) {
    (void)g; (void)serial; (void)time;
    GState *st = d;
    st->swipe_end++; st->swipe_cancelled = cancelled;
}
static const struct zwp_pointer_gesture_swipe_v1_listener g_swipe_listener = {
    .begin = g_swipe_begin, .update = g_swipe_update, .end = g_swipe_end,
};

static void g_pinch_begin(void *d, struct zwp_pointer_gesture_pinch_v1 *g, uint32_t serial,
                          uint32_t time, struct wl_surface *s, uint32_t fingers) {
    (void)g; (void)serial; (void)time; (void)s;
    GState *st = d;
    st->pinch_begin++; st->pinch_fingers = (int32_t)fingers;
}
static void g_pinch_update(void *d, struct zwp_pointer_gesture_pinch_v1 *g, uint32_t time,
                           wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t scale, wl_fixed_t rot) {
    (void)g; (void)time;
    GState *st = d;
    st->pinch_update++; st->pinch_dx = dx; st->pinch_dy = dy;
    st->pinch_scale = scale; st->pinch_rotation = rot;
}
static void g_pinch_end(void *d, struct zwp_pointer_gesture_pinch_v1 *g, uint32_t serial,
                        uint32_t time, int32_t cancelled) {
    (void)g; (void)serial; (void)time;
    GState *st = d;
    st->pinch_end++; st->pinch_cancelled = cancelled;
}
static const struct zwp_pointer_gesture_pinch_v1_listener g_pinch_listener = {
    .begin = g_pinch_begin, .update = g_pinch_update, .end = g_pinch_end,
};

static void g_hold_begin(void *d, struct zwp_pointer_gesture_hold_v1 *g, uint32_t serial,
                         uint32_t time, struct wl_surface *s, uint32_t fingers) {
    (void)g; (void)serial; (void)time; (void)s;
    GState *st = d;
    st->hold_begin++; st->hold_fingers = (int32_t)fingers;
}
static void g_hold_end(void *d, struct zwp_pointer_gesture_hold_v1 *g, uint32_t serial,
                       uint32_t time, int32_t cancelled) {
    (void)g; (void)serial; (void)time;
    GState *st = d;
    st->hold_end++; st->hold_cancelled = cancelled;
}
static const struct zwp_pointer_gesture_hold_v1_listener g_hold_listener = {
    .begin = g_hold_begin, .end = g_hold_end,
};

int32_t wmwl_test_gestures(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int stage = 0;
    {
        IPClient c;
        if (ip_open(h, handle, &c, 9u) == NULL) goto out;
        stage = 1;
        if (!ip_map_toplevel(&c, 20, 20, 120, 100)) { ip_close(&c); goto out; }
        ip_get_pointer(&c);
        ip_pump(&c, 4);
        wmwl_test_inject_pointer(handle, 60, 60, 0, 0);
        ip_pump(&c, 4);
        stage = 2;
        if (c.pointer == NULL || c.ptr_enter < 1) { ip_close(&c); goto out; }
        struct zwp_pointer_gestures_v1 *mgr = ip_bind(&c, "zwp_pointer_gestures_v1",
                                                      &zwp_pointer_gestures_v1_interface, 3);
        if (mgr == NULL) { ip_close(&c); goto out; }
        GState st;
        memset(&st, 0, sizeof st);
        struct zwp_pointer_gesture_swipe_v1 *swipe =
            zwp_pointer_gestures_v1_get_swipe_gesture(mgr, c.pointer);
        struct zwp_pointer_gesture_pinch_v1 *pinch =
            zwp_pointer_gestures_v1_get_pinch_gesture(mgr, c.pointer);
        struct zwp_pointer_gesture_hold_v1 *hold =
            zwp_pointer_gestures_v1_get_hold_gesture(mgr, c.pointer);
        zwp_pointer_gesture_swipe_v1_add_listener(swipe, &g_swipe_listener, &st);
        zwp_pointer_gesture_pinch_v1_add_listener(pinch, &g_pinch_listener, &st);
        zwp_pointer_gesture_hold_v1_add_listener(hold, &g_hold_listener, &st);
        ip_pump(&c, 4);
        host_gesture_swipe_begin(h, 100u, 3u);
        host_gesture_swipe_update(h, 110u, wl_fixed_from_int(5), wl_fixed_from_int(-2));
        host_gesture_swipe_end(h, 120u, 0);
        host_gesture_pinch_begin(h, 200u, 2u);
        host_gesture_pinch_update(h, 210u, wl_fixed_from_int(1), wl_fixed_from_int(-1),
                                  wl_fixed_from_double(2.0), wl_fixed_from_int(30));
        host_gesture_pinch_end(h, 220u, 1);
        host_gesture_hold_begin(h, 300u, 1u);
        host_gesture_hold_end(h, 310u, 0);
        ip_pump(&c, 6);
        stage = 3;
        if (st.swipe_begin != 1 || st.swipe_update != 1 || st.swipe_end != 1
            || st.swipe_fingers != 3 || st.swipe_cancelled != 0
            || st.begin_surface != c.surface
            || wl_fixed_to_int(st.swipe_dx) != 5 || wl_fixed_to_int(st.swipe_dy) != -2
            || st.pinch_begin != 1 || st.pinch_update != 1 || st.pinch_end != 1
            || st.pinch_fingers != 2 || st.pinch_cancelled != 1
            || wl_fixed_to_double(st.pinch_scale) < 1.99
            || wl_fixed_to_double(st.pinch_scale) > 2.01
            || wl_fixed_to_int(st.pinch_rotation) != 30
            || st.hold_begin != 1 || st.hold_end != 1 || st.hold_fingers != 1
            || st.hold_cancelled != 0) {
            ip_close(&c); goto out;
        }
        /* Unfocused pointer: no gesture events reach the client. */
        wmwl_test_inject_pointer(handle, h->width - 5, h->height - 5, 0, 0);
        ip_pump(&c, 4);
        int sb = st.swipe_begin, pb = st.pinch_begin, hb = st.hold_begin;
        host_gesture_swipe_begin(h, 400u, 3u);
        host_gesture_pinch_begin(h, 410u, 2u);
        host_gesture_hold_begin(h, 420u, 1u);
        host_gesture_hold_end(h, 430u, 0);
        ip_pump(&c, 4);
        stage = 4;
        if (st.swipe_begin != sb || st.pinch_begin != pb || st.hold_begin != hb) {
            ip_close(&c); goto out;
        }
        ip_close(&c);
    }
    /* v1 manager client gets swipe/pinch objects without hold. */
    {
        IPClient c;
        if (ip_open(h, handle, &c, 9u) == NULL) goto out;
        if (!ip_map_toplevel(&c, 20, 20, 120, 100)) { ip_close(&c); goto out; }
        ip_get_pointer(&c);
        ip_pump(&c, 4);
        wmwl_test_inject_pointer(handle, 60, 60, 0, 0);
        ip_pump(&c, 4);
        struct zwp_pointer_gestures_v1 *mgr = ip_bind(&c, "zwp_pointer_gestures_v1",
                                                      &zwp_pointer_gestures_v1_interface, 1);
        stage = 5;
        if (mgr == NULL) { ip_close(&c); goto out; }
        GState st;
        memset(&st, 0, sizeof st);
        struct zwp_pointer_gesture_swipe_v1 *swipe =
            zwp_pointer_gestures_v1_get_swipe_gesture(mgr, c.pointer);
        zwp_pointer_gesture_swipe_v1_add_listener(swipe, &g_swipe_listener, &st);
        ip_pump(&c, 4);
        host_gesture_swipe_begin(h, 500u, 3u);
        host_gesture_swipe_end(h, 510u, 0);
        ip_pump(&c, 4);
        stage = 6;
        if (st.swipe_begin != 1 || st.swipe_end != 1) { ip_close(&c); goto out; }
        ip_close(&c);
    }
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: gestures failed at stage %d\n", stage);
    return rc;
}

/* --- tablet-v2 ----------------------------------------------------------- */

typedef struct TState {
    int tablet_added, tool_added, pad_added;
    char tablet_name[128];
    uint32_t vid, pid, bustype;
    char tablet_path[256];
    int tablet_done, tablet_removed;
    uint32_t tool_type;
    uint64_t tool_serial, tool_wacom;
    uint32_t tool_caps;
    int tool_done;
    int proximity_in, proximity_out, down, up, frame;
    struct wl_surface *tool_surface;
    int motion, pressure, distance, tilt, rotation, slider, wheel, button;
    wl_fixed_t motion_x, motion_y;
    uint32_t pressure_value, distance_value;
    wl_fixed_t tilt_x, tilt_y, rotation_deg, wheel_deg;
    int32_t slider_pos, wheel_clicks;
    uint32_t button_code, button_state;
    int pad_done, pad_enter, pad_leave, pad_button;
    char pad_path[256];
    uint32_t pad_buttons, pad_button_state, pad_mode;
    int pad_group, pad_group_buttons, pad_group_modes, pad_group_done;
    int has_ring, has_strip, has_dial;
    int ring_source, ring_angle, ring_stop, ring_frame;
    uint32_t ring_source_value;
    wl_fixed_t ring_angle_value;
    int strip_source, strip_position, strip_stop, strip_frame;
    uint32_t strip_source_value, strip_position_value;
    int dial_delta, dial_frame;
    int32_t dial_value120;
    int mode_switch;
} TState;

static void t_seat_tablet_added(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_v2 *id);
static void t_seat_tool_added(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_tool_v2 *id);
static void t_seat_pad_added(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_pad_v2 *id);

static void t_tablet_name(void *d, struct zwp_tablet_v2 *t, const char *name) {
    (void)t; if (name != NULL) snprintf(((TState *)d)->tablet_name, 128, "%s", name);
}
static void t_tablet_id(void *d, struct zwp_tablet_v2 *t, uint32_t vid, uint32_t pid) {
    (void)t; TState *st = d; st->vid = vid; st->pid = pid;
}
static void t_tablet_path(void *d, struct zwp_tablet_v2 *t, const char *path) {
    (void)t; if (path != NULL) snprintf(((TState *)d)->tablet_path, 256, "%s", path);
}
static void t_tablet_done(void *d, struct zwp_tablet_v2 *t) {
    (void)t; ((TState *)d)->tablet_done++;
}
static void t_tablet_removed(void *d, struct zwp_tablet_v2 *t) {
    (void)t; ((TState *)d)->tablet_removed++;
}
static void t_tablet_bustype(void *d, struct zwp_tablet_v2 *t, uint32_t bustype) {
    (void)t; ((TState *)d)->bustype = bustype;
}
static const struct zwp_tablet_v2_listener t_tablet_listener = {
    .name = t_tablet_name, .id = t_tablet_id, .path = t_tablet_path,
    .done = t_tablet_done, .removed = t_tablet_removed, .bustype = t_tablet_bustype,
};

static void t_tool_type(void *d, struct zwp_tablet_tool_v2 *t, uint32_t type) {
    (void)t; ((TState *)d)->tool_type = type;
}
static void t_tool_serial(void *d, struct zwp_tablet_tool_v2 *t, uint32_t hi, uint32_t lo) {
    (void)t; ((TState *)d)->tool_serial = ((uint64_t)hi << 32) | lo;
}
static void t_tool_wacom(void *d, struct zwp_tablet_tool_v2 *t, uint32_t hi, uint32_t lo) {
    (void)t; ((TState *)d)->tool_wacom = ((uint64_t)hi << 32) | lo;
}
static void t_tool_cap(void *d, struct zwp_tablet_tool_v2 *t, uint32_t cap) {
    (void)t; TState *st = d; if (cap < 32u) st->tool_caps |= (1u << cap);
}
static void t_tool_done(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((TState *)d)->tool_done++;
}
static void t_tool_removed(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; (void)d; (void)t;
}
static void t_tool_prox_in(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial,
                           struct zwp_tablet_v2 *tab, struct wl_surface *s) {
    (void)t; (void)serial; (void)tab;
    TState *st = d;
    st->proximity_in++;
    st->tool_surface = s;
}
static void t_tool_prox_out(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((TState *)d)->proximity_out++;
}
static void t_tool_down(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial) {
    (void)t; (void)serial; ((TState *)d)->down++;
}
static void t_tool_up(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((TState *)d)->up++;
}
static void t_tool_motion(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t x, wl_fixed_t y) {
    (void)t; TState *st = d; st->motion++; st->motion_x = x; st->motion_y = y;
}
static void t_tool_pressure(void *d, struct zwp_tablet_tool_v2 *t, uint32_t p) {
    (void)t; TState *st = d; st->pressure++; st->pressure_value = p;
}
static void t_tool_distance(void *d, struct zwp_tablet_tool_v2 *t, uint32_t v) {
    (void)t; TState *st = d; st->distance++; st->distance_value = v;
}
static void t_tool_tilt(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t x, wl_fixed_t y) {
    (void)t; TState *st = d; st->tilt++; st->tilt_x = x; st->tilt_y = y;
}
static void t_tool_rotation(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t v) {
    (void)t; TState *st = d; st->rotation++; st->rotation_deg = v;
}
static void t_tool_slider(void *d, struct zwp_tablet_tool_v2 *t, int32_t pos) {
    (void)t; TState *st = d; st->slider++; st->slider_pos = pos;
}
static void t_tool_wheel(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t deg, int32_t c) {
    (void)t; TState *st = d; st->wheel++; st->wheel_deg = deg; st->wheel_clicks = c;
}
static void t_tool_button(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial,
                          uint32_t button, uint32_t state) {
    (void)t; (void)serial;
    TState *st = d;
    st->button++; st->button_code = button; st->button_state = state;
}
static void t_tool_frame(void *d, struct zwp_tablet_tool_v2 *t, uint32_t time) {
    (void)t; (void)time; ((TState *)d)->frame++;
}
static const struct zwp_tablet_tool_v2_listener t_tool_listener = {
    .type = t_tool_type, .hardware_serial = t_tool_serial,
    .hardware_id_wacom = t_tool_wacom, .capability = t_tool_cap,
    .done = t_tool_done, .removed = t_tool_removed,
    .proximity_in = t_tool_prox_in, .proximity_out = t_tool_prox_out,
    .down = t_tool_down, .up = t_tool_up, .motion = t_tool_motion,
    .pressure = t_tool_pressure, .distance = t_tool_distance,
    .tilt = t_tool_tilt, .rotation = t_tool_rotation, .slider = t_tool_slider,
    .wheel = t_tool_wheel, .button = t_tool_button, .frame = t_tool_frame,
};

static void t_ring_source(void *d, struct zwp_tablet_pad_ring_v2 *r, uint32_t src) {
    (void)r; TState *st = d; st->ring_source++; st->ring_source_value = src;
}
static void t_ring_angle(void *d, struct zwp_tablet_pad_ring_v2 *r, wl_fixed_t deg) {
    (void)r; TState *st = d; st->ring_angle++; st->ring_angle_value = deg;
}
static void t_ring_stop(void *d, struct zwp_tablet_pad_ring_v2 *r) {
    (void)r; ((TState *)d)->ring_stop++;
}
static void t_ring_frame(void *d, struct zwp_tablet_pad_ring_v2 *r, uint32_t time) {
    (void)r; (void)time; ((TState *)d)->ring_frame++;
}
static const struct zwp_tablet_pad_ring_v2_listener t_ring_listener = {
    .source = t_ring_source, .angle = t_ring_angle,
    .stop = t_ring_stop, .frame = t_ring_frame,
};

static void t_strip_source(void *d, struct zwp_tablet_pad_strip_v2 *s, uint32_t src) {
    (void)s; TState *st = d; st->strip_source++; st->strip_source_value = src;
}
static void t_strip_position(void *d, struct zwp_tablet_pad_strip_v2 *s, uint32_t pos) {
    (void)s; TState *st = d; st->strip_position++; st->strip_position_value = pos;
}
static void t_strip_stop(void *d, struct zwp_tablet_pad_strip_v2 *s) {
    (void)s; ((TState *)d)->strip_stop++;
}
static void t_strip_frame(void *d, struct zwp_tablet_pad_strip_v2 *s, uint32_t time) {
    (void)s; (void)time; ((TState *)d)->strip_frame++;
}
static const struct zwp_tablet_pad_strip_v2_listener t_strip_listener = {
    .source = t_strip_source, .position = t_strip_position,
    .stop = t_strip_stop, .frame = t_strip_frame,
};

static void t_dial_delta(void *d, struct zwp_tablet_pad_dial_v2 *di, int32_t v120) {
    (void)di; TState *st = d; st->dial_delta++; st->dial_value120 = v120;
}
static void t_dial_frame(void *d, struct zwp_tablet_pad_dial_v2 *di, uint32_t time) {
    (void)di; (void)time; ((TState *)d)->dial_frame++;
}
static const struct zwp_tablet_pad_dial_v2_listener t_dial_listener = {
    .delta = t_dial_delta, .frame = t_dial_frame,
};

static void t_group_buttons(void *d, struct zwp_tablet_pad_group_v2 *g, struct wl_array *b) {
    (void)g; TState *st = d;
    st->pad_group_buttons = (b != NULL) ? (int)(b->size / sizeof(uint32_t)) : 0;
}
static void t_group_ring(void *d, struct zwp_tablet_pad_group_v2 *g, struct zwp_tablet_pad_ring_v2 *ring) {
    (void)g; TState *st = d;
    st->has_ring = 1;
    if (ring != NULL) zwp_tablet_pad_ring_v2_add_listener(ring, &t_ring_listener, st);
}
static void t_group_strip(void *d, struct zwp_tablet_pad_group_v2 *g, struct zwp_tablet_pad_strip_v2 *strip) {
    (void)g; TState *st = d;
    st->has_strip = 1;
    if (strip != NULL) zwp_tablet_pad_strip_v2_add_listener(strip, &t_strip_listener, st);
}
static void t_group_modes(void *d, struct zwp_tablet_pad_group_v2 *g, uint32_t modes) {
    (void)g; ((TState *)d)->pad_group_modes = (int)modes;
}
static void t_group_done(void *d, struct zwp_tablet_pad_group_v2 *g) {
    (void)g; ((TState *)d)->pad_group_done++;
}
static void t_group_mode_switch(void *d, struct zwp_tablet_pad_group_v2 *g, uint32_t time,
                                uint32_t serial, uint32_t mode) {
    (void)g; (void)time; (void)serial;
    TState *st = d; st->mode_switch++; st->pad_mode = mode;
}
static void t_group_dial(void *d, struct zwp_tablet_pad_group_v2 *g, struct zwp_tablet_pad_dial_v2 *dial) {
    (void)g; TState *st = d;
    st->has_dial = 1;
    if (dial != NULL) zwp_tablet_pad_dial_v2_add_listener(dial, &t_dial_listener, st);
}
static const struct zwp_tablet_pad_group_v2_listener t_group_listener = {
    .buttons = t_group_buttons, .ring = t_group_ring, .strip = t_group_strip,
    .modes = t_group_modes, .done = t_group_done,
    .mode_switch = t_group_mode_switch, .dial = t_group_dial,
};

static void t_pad_group(void *d, struct zwp_tablet_pad_v2 *p, struct zwp_tablet_pad_group_v2 *g) {
    (void)p; TState *st = d;
    st->pad_group++;
    if (g != NULL) zwp_tablet_pad_group_v2_add_listener(g, &t_group_listener, st);
}
static void t_pad_path(void *d, struct zwp_tablet_pad_v2 *p, const char *path) {
    (void)p; if (path != NULL) snprintf(((TState *)d)->pad_path, 256, "%s", path);
}
static void t_pad_buttons(void *d, struct zwp_tablet_pad_v2 *p, uint32_t buttons) {
    (void)p; ((TState *)d)->pad_buttons = buttons;
}
static void t_pad_done(void *d, struct zwp_tablet_pad_v2 *p) {
    (void)p; ((TState *)d)->pad_done++;
}
static void t_pad_button(void *d, struct zwp_tablet_pad_v2 *p, uint32_t time,
                         uint32_t button, uint32_t state) {
    (void)p; (void)time;
    TState *st = d; st->pad_button++; st->pad_button_state = state;
    (void)button;
}
static void t_pad_enter(void *d, struct zwp_tablet_pad_v2 *p, uint32_t serial,
                        struct zwp_tablet_v2 *tab, struct wl_surface *s) {
    (void)p; (void)serial; (void)tab; (void)s;
    ((TState *)d)->pad_enter++;
}
static void t_pad_leave(void *d, struct zwp_tablet_pad_v2 *p, uint32_t serial,
                        struct wl_surface *s) {
    (void)p; (void)serial; (void)s;
    ((TState *)d)->pad_leave++;
}
static void t_pad_removed(void *d, struct zwp_tablet_pad_v2 *p) {
    (void)p; (void)d;
}
static const struct zwp_tablet_pad_v2_listener t_pad_listener = {
    .group = t_pad_group, .path = t_pad_path, .buttons = t_pad_buttons,
    .done = t_pad_done, .button = t_pad_button, .enter = t_pad_enter,
    .leave = t_pad_leave, .removed = t_pad_removed,
};

static void t_seat_tablet_added(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_v2 *id) {
    (void)s; TState *st = d;
    st->tablet_added++;
    if (id != NULL) zwp_tablet_v2_add_listener(id, &t_tablet_listener, st);
}
static void t_seat_tool_added(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_tool_v2 *id) {
    (void)s; TState *st = d;
    st->tool_added++;
    if (id != NULL) zwp_tablet_tool_v2_add_listener(id, &t_tool_listener, st);
}
static void t_seat_pad_added(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_pad_v2 *id) {
    (void)s; TState *st = d;
    st->pad_added++;
    if (id != NULL) zwp_tablet_pad_v2_add_listener(id, &t_pad_listener, st);
}
static const struct zwp_tablet_seat_v2_listener t_seat_listener = {
    .tablet_added = t_seat_tablet_added, .tool_added = t_seat_tool_added,
    .pad_added = t_seat_pad_added,
};

int32_t wmwl_test_tablet(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int stage = 0;
    IPClient c;
    if (ip_open(h, handle, &c, 9u) == NULL) goto out;
    if (!ip_map_toplevel(&c, 20, 20, 160, 140)) { ip_close(&c); goto out; }
    ip_get_pointer(&c);
    ip_pump(&c, 4);
    struct zwp_tablet_manager_v2 *tm = ip_bind(&c, "zwp_tablet_manager_v2",
                                               &zwp_tablet_manager_v2_interface, 2);
    stage = 1;
    if (tm == NULL || c.seat == NULL) { ip_close(&c); goto out; }
    struct zwp_tablet_seat_v2 *ts = zwp_tablet_manager_v2_get_tablet_seat(tm, c.seat);
    TState st;
    memset(&st, 0, sizeof st);
    zwp_tablet_seat_v2_add_listener(ts, &t_seat_listener, &st);
    ip_pump(&c, 4);
    int ti = host_tablet_add(h, "TestPen", 0x056a, 0x1234, "/dev/test-tablet", 3);
    int oi = host_tablet_tool_add(h, 0x140, 0x1122334455667788ull, 0x802ull,
                                  (1u << 1) | (1u << 2));
    int pi = host_tablet_pad_add(h, "/dev/test-pad", 4, 1, 1, 1);
    stage = 2;
    if (ti < 0 || oi < 0 || pi < 0) { ip_close(&c); goto out; }
    ip_pump(&c, 10);
    stage = 3;
    if (st.tablet_added != 1 || st.tool_added != 1 || st.pad_added != 1
        || strcmp(st.tablet_name, "TestPen") != 0 || st.vid != 0x056a || st.pid != 0x1234
        || strcmp(st.tablet_path, "/dev/test-tablet") != 0 || st.bustype != 3
        || st.tablet_done != 1
        || st.tool_type != 0x140 || st.tool_serial != 0x1122334455667788ull
        || st.tool_wacom != 0x802ull || st.tool_caps != ((1u << 1) | (1u << 2))
        || st.tool_done != 1
        || strcmp(st.pad_path, "/dev/test-pad") != 0 || st.pad_buttons != 4
        || st.pad_group != 1 || st.pad_group_buttons != 4 || st.pad_group_modes != 1
        || st.pad_group_done != 1 || !st.has_ring || !st.has_strip || !st.has_dial
        || st.pad_done != 1) {
        fprintf(stderr, "instantwm[test]: tablet descriptor mismatch add=%d/%d/%d name='%s' vid=%u pid=%u path='%s' bus=%u td=%d type=%u ser=%llu wac=%llu caps=%u tt=%d ppath='%s' pbtn=%u pg=%d pgb=%d pgm=%d pgd=%d ring=%d strip=%d dial=%d tp=%d\n",
                st.tablet_added, st.tool_added, st.pad_added, st.tablet_name, st.vid, st.pid,
                st.tablet_path, st.bustype, st.tablet_done, st.tool_type,
                (unsigned long long)st.tool_serial, (unsigned long long)st.tool_wacom,
                st.tool_caps, st.tool_done, st.pad_path, st.pad_buttons, st.pad_group,
                st.pad_group_buttons, st.pad_group_modes, st.pad_group_done,
                st.has_ring, st.has_strip, st.has_dial, st.pad_done);
        ip_close(&c); goto out;
    }
    ip_drain_host(h);
    host_tablet_tool_proximity_in(h, oi, ti, 60.0, 60.0, 1000u);
    host_tablet_tool_pressure(h, oi, 500u);
    host_tablet_tool_distance(h, oi, 300u);
    host_tablet_tool_tilt(h, oi, wl_fixed_from_int(10), wl_fixed_from_int(-5));
    host_tablet_tool_rotation(h, oi, wl_fixed_from_int(90));
    host_tablet_tool_slider(h, oi, 1000);
    host_tablet_tool_wheel(h, oi, wl_fixed_from_int(5), 2);
    host_tablet_tool_frame(h, oi, 1000u);
    ip_pump(&c, 8);
    stage = 4;
    if (st.proximity_in != 1 || st.tool_surface != c.surface || st.motion != 1
        || wl_fixed_to_int(st.motion_x) != 40 || wl_fixed_to_int(st.motion_y) != 40
        || st.pressure != 1 || st.pressure_value != 500 || st.distance != 1
        || st.distance_value != 300 || st.tilt != 1
        || wl_fixed_to_int(st.tilt_x) != 10 || wl_fixed_to_int(st.tilt_y) != -5
        || st.rotation != 1 || wl_fixed_to_int(st.rotation_deg) != 90
        || st.slider != 1 || st.slider_pos != 1000 || st.wheel != 1
        || wl_fixed_to_int(st.wheel_deg) != 5 || st.wheel_clicks != 2
        || st.frame != 1) {
        fprintf(stderr, "instantwm[test]: tablet tool events mismatch prox=%d motion=%d p=%d\n",
                st.proximity_in, st.motion, st.pressure);
        ip_close(&c); goto out;
    }
    host_tablet_tool_down(h, oi, 1010u);
    host_tablet_tool_button(h, oi, 0x14a, 1);
    host_tablet_tool_button(h, oi, 0x14a, 0);
    host_tablet_tool_frame(h, oi, 1010u);
    ip_pump(&c, 8);
    stage = 5;
    if (st.down != 1 || st.button != 2 || st.frame != 2) {
        ip_close(&c); goto out;
    }
    WmwlEvent ev;
    if (!ip_expect_event(h, WM_EVENT_CLIENT_MESSAGE, &ev) || ev.win != c.win
        || ev.data[0] != 2) {
        ip_close(&c); goto out;
    }
    host_tablet_tool_up(h, oi, 1020u);
    host_tablet_tool_proximity_out(h, oi, 1030u);
    host_tablet_tool_frame(h, oi, 1030u);
    ip_pump(&c, 6);
    stage = 6;
    if (st.up != 1 || st.proximity_out != 1) { ip_close(&c); goto out; }
    /* Pad events need a focused surface for enter/leave. */
    wmwl_focus(handle, c.win);
    ip_pump(&c, 4);
    host_tablet_pad_enter(h, pi, 2000u);
    host_tablet_pad_button(h, pi, 2001u, 1u, 1);
    host_tablet_pad_button(h, pi, 2002u, 1u, 0);
    host_tablet_pad_ring_source(h, pi, 1u);
    host_tablet_pad_ring_angle(h, pi, wl_fixed_from_int(120));
    host_tablet_pad_ring_frame(h, pi, 2003u);
    host_tablet_pad_strip_source(h, pi, 1u);
    host_tablet_pad_strip_position(h, pi, 12345u);
    host_tablet_pad_strip_frame(h, pi, 2004u);
    host_tablet_pad_dial_delta(h, pi, -120);
    host_tablet_pad_dial_frame(h, pi, 2005u);
    host_tablet_pad_mode(h, pi, 2006u, 1u);
    host_tablet_pad_leave(h, pi, 2007u);
    ip_pump(&c, 10);
    stage = 7;
    if (st.pad_enter != 1 || st.pad_leave != 1 || st.pad_button != 2
        || st.ring_source != 1 || st.ring_angle != 1 || st.ring_frame != 1
        || st.strip_source != 1 || st.strip_position != 1 || st.strip_frame != 1
        || st.strip_position_value != 12345u
        || st.dial_delta != 1 || st.dial_value120 != -120 || st.dial_frame != 1
        || st.mode_switch != 1 || st.pad_mode != 1u) {
        fprintf(stderr, "instantwm[test]: pad events enter=%d leave=%d btn=%d ring=%d/%d str=%d/%d dial=%d mode=%d\n",
                st.pad_enter, st.pad_leave, st.pad_button, st.ring_source, st.ring_angle,
                st.strip_source, st.strip_position, st.dial_delta, st.mode_switch);
        ip_close(&c); goto out;
    }
    ip_close(&c);
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: tablet failed at stage %d\n", stage);
    return rc;
}

/* --- text input v3 + input method v2 ------------------------------------ */

typedef struct TIState {
    int enter, leave;
    char preedit[128];
    int32_t preedit_begin, preedit_end;
    char commit[128];
    uint32_t delete_before, delete_after;
    int delete_count;
    int done_count;
    uint32_t done_serial;
} TIState;

typedef struct IMState {
    int activate, deactivate, unavailable;
    char surrounding[128];
    uint32_t cursor, anchor, cause, hint, purpose;
    int done_count;
} IMState;

typedef struct PopupState {
    int rect_count;
    int32_t x, y, w, ht;
} PopupState;

typedef struct GrabState {
    int keymap_count, modifiers_count, repeat_count, key_count;
    uint32_t last_key, last_state;
    int32_t rate, delay;
} GrabState;

static void ti_enter(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) {
    (void)ti; (void)s; ((TIState *)d)->enter++;
}
static void ti_leave(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) {
    (void)ti; (void)s; ((TIState *)d)->leave++;
}
static void ti_preedit(void *d, struct zwp_text_input_v3 *ti, const char *text,
                       int32_t begin, int32_t end) {
    (void)ti; TIState *st = d;
    if (text != NULL) snprintf(st->preedit, sizeof st->preedit, "%s", text);
    else st->preedit[0] = 0;
    st->preedit_begin = begin; st->preedit_end = end;
}
static void ti_commit(void *d, struct zwp_text_input_v3 *ti, const char *text) {
    (void)ti; TIState *st = d;
    if (text != NULL) snprintf(st->commit, sizeof st->commit, "%s", text);
    else st->commit[0] = 0;
}
static void ti_delete(void *d, struct zwp_text_input_v3 *ti, uint32_t before, uint32_t after) {
    (void)ti; TIState *st = d;
    st->delete_count++; st->delete_before = before; st->delete_after = after;
}
static void ti_done(void *d, struct zwp_text_input_v3 *ti, uint32_t serial) {
    (void)ti; TIState *st = d;
    st->done_count++; st->done_serial = serial;
}
static const struct zwp_text_input_v3_listener ti_listener = {
    .enter = ti_enter, .leave = ti_leave, .preedit_string = ti_preedit,
    .commit_string = ti_commit, .delete_surrounding_text = ti_delete, .done = ti_done,
};

static void im_activate_cb(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((IMState *)d)->activate++;
}
static void im_deactivate_cb(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((IMState *)d)->deactivate++;
}
static void im_surrounding_cb(void *d, struct zwp_input_method_v2 *im, const char *text,
                              uint32_t cursor, uint32_t anchor) {
    (void)im; IMState *st = d;
    if (text != NULL) snprintf(st->surrounding, sizeof st->surrounding, "%s", text);
    st->cursor = cursor; st->anchor = anchor;
}
static void im_cause_cb(void *d, struct zwp_input_method_v2 *im, uint32_t cause) {
    (void)im; ((IMState *)d)->cause = cause;
}
static void im_content_cb(void *d, struct zwp_input_method_v2 *im, uint32_t hint, uint32_t purpose) {
    (void)im; IMState *st = d; st->hint = hint; st->purpose = purpose;
}
static void im_done_cb(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((IMState *)d)->done_count++;
}
static void im_unavailable_cb(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((IMState *)d)->unavailable++;
}
static const struct zwp_input_method_v2_listener im_listener = {
    .activate = im_activate_cb, .deactivate = im_deactivate_cb,
    .surrounding_text = im_surrounding_cb, .text_change_cause = im_cause_cb,
    .content_type = im_content_cb, .done = im_done_cb, .unavailable = im_unavailable_cb,
};

static void popup_rect(void *d, struct zwp_input_popup_surface_v2 *p, int32_t x, int32_t y,
                       int32_t w, int32_t ht) {
    (void)p; PopupState *st = d;
    st->rect_count++; st->x = x; st->y = y; st->w = w; st->ht = ht;
}
static const struct zwp_input_popup_surface_v2_listener popup_listener = {
    .text_input_rectangle = popup_rect,
};

static void grab_keymap(void *d, struct zwp_input_method_keyboard_grab_v2 *g, uint32_t format,
                        int32_t fd, uint32_t size) {
    (void)g; (void)format; (void)size;
    close(fd);
    ((GrabState *)d)->keymap_count++;
}
static void grab_key(void *d, struct zwp_input_method_keyboard_grab_v2 *g, uint32_t serial,
                     uint32_t time, uint32_t key, uint32_t state) {
    (void)g; (void)serial; (void)time;
    GrabState *st = d; st->key_count++; st->last_key = key; st->last_state = state;
}
static void grab_modifiers(void *d, struct zwp_input_method_keyboard_grab_v2 *g, uint32_t serial,
                           uint32_t a, uint32_t b, uint32_t c, uint32_t group) {
    (void)g; (void)serial; (void)a; (void)b; (void)c; (void)group;
    ((GrabState *)d)->modifiers_count++;
}
static void grab_repeat(void *d, struct zwp_input_method_keyboard_grab_v2 *g, int32_t rate,
                        int32_t delay) {
    (void)g; GrabState *st = d; st->repeat_count++; st->rate = rate; st->delay = delay;
}
static const struct zwp_input_method_keyboard_grab_v2_listener grab_listener = {
    .keymap = grab_keymap, .key = grab_key, .modifiers = grab_modifiers,
    .repeat_info = grab_repeat,
};

extern int32_t wmwl_drm_flush(uint64_t handle);
extern int32_t wmwl_test_drm_frame(uint64_t handle, int32_t active, int32_t dirty,
                                   int32_t accepted, int32_t blocked, int32_t *out);

int32_t wmwl_test_text_input(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int stage = 0;
    IPClient c1, c2;
    memset(&c1, 0, sizeof c1);
    memset(&c2, 0, sizeof c2);
    struct zwp_text_input_manager_v3 *tim = NULL;
    struct zwp_text_input_v3 *ti = NULL;
    struct zwp_input_method_manager_v2 *imm = NULL;
    struct zwp_input_method_v2 *im = NULL;
    struct zwp_input_popup_surface_v2 *popup = NULL;
    struct zwp_input_method_keyboard_grab_v2 *grab = NULL;
    struct wl_surface *popup_surf = NULL;
    TIState tis;
    IMState ims;
    PopupState pops;
    GrabState grabs;
    memset(&tis, 0, sizeof tis);
    memset(&ims, 0, sizeof ims);
    memset(&pops, 0, sizeof pops);
    memset(&grabs, 0, sizeof grabs);
    if (ip_open(h, handle, &c1, 9u) == NULL) goto out;
    if (!ip_map_toplevel(&c1, 10, 10, 160, 120)) goto out_c1;
    ip_get_keyboard(&c1);
    ip_pump(&c1, 4);
    wmwl_focus(handle, c1.win);
    ip_pump(&c1, 4);
    tim = ip_bind(&c1, "zwp_text_input_manager_v3", &zwp_text_input_manager_v3_interface, 1);
    stage = 1;
    if (tim == NULL || c1.seat == NULL) goto out_c1;
    ti = zwp_text_input_manager_v3_get_text_input(tim, c1.seat);
    zwp_text_input_v3_add_listener(ti, &ti_listener, &tis);
    ip_pump(&c1, 4);
    stage = 2;
    if (tis.enter != 1) goto out_c1;
    zwp_text_input_v3_enable(ti);
    zwp_text_input_v3_set_surrounding_text(ti, "hello", 5, 3);
    zwp_text_input_v3_set_text_change_cause(ti, 1);
    zwp_text_input_v3_set_content_type(ti, 1, 2);
    zwp_text_input_v3_set_cursor_rectangle(ti, 4, 5, 20, 30);
    zwp_text_input_v3_commit(ti);
    ip_pump(&c1, 6);
    stage = 3;
    if (tis.done_count != 1 || tis.done_serial != 1) goto out_c1;

    if (ip_open(h, handle, &c2, 9u) == NULL) goto out_c1;
    imm = ip_bind(&c2, "zwp_input_method_manager_v2",
                  &zwp_input_method_manager_v2_interface, 1);
    stage = 4;
    if (imm == NULL || c2.seat == NULL) goto out_c2;
    im = zwp_input_method_manager_v2_get_input_method(imm, c2.seat);
    zwp_input_method_v2_add_listener(im, &im_listener, &ims);
    ip_pump(&c2, 6);
    stage = 5;
    if (ims.activate != 1 || ims.done_count != 1 || strcmp(ims.surrounding, "hello") != 0
        || ims.cursor != 5 || ims.anchor != 3 || ims.cause != 1
        || ims.hint != 1 || ims.purpose != 2) {
        fprintf(stderr, "instantwm[test]: IM state act=%d done=%d surr='%s' c=%u a=%u cause=%u hint=%u purpose=%u\n",
                ims.activate, ims.done_count, ims.surrounding, ims.cursor, ims.anchor,
                ims.cause, ims.hint, ims.purpose);
        goto out_c2;
    }
    popup_surf = wl_compositor_create_surface(c2.compositor);
    popup = zwp_input_method_v2_get_input_popup_surface(im, popup_surf);
    zwp_input_popup_surface_v2_add_listener(popup, &popup_listener, &pops);
    ip_pump(&c2, 4);
    stage = 6;
    if (pops.rect_count < 1 || pops.x != 4 || pops.y != 5 || pops.w != 20 || pops.ht != 30)
        goto out_c2;
    zwp_input_method_v2_set_preedit_string(im, "ni", 1, 2);
    zwp_input_method_v2_commit_string(im, "ni");
    zwp_input_method_v2_delete_surrounding_text(im, 1, 2);
    zwp_input_method_v2_commit(im, (uint32_t)ims.done_count);
    ip_pump(&c2, 4);
    ip_pump(&c1, 6);
    stage = 7;
    if (strcmp(tis.preedit, "ni") != 0 || tis.preedit_begin != 1 || tis.preedit_end != 2
        || strcmp(tis.commit, "ni") != 0 || tis.delete_count != 1
        || tis.delete_before != 1 || tis.delete_after != 2) {
        fprintf(stderr, "instantwm[test]: text input IME events preedit='%s' commit='%s' del=%d\n",
                tis.preedit, tis.commit, tis.delete_count);
        goto out_c2;
    }
    /* Stale serial is ignored. */
    zwp_input_method_v2_commit_string(im, "stale");
    zwp_input_method_v2_commit(im, 0u);
    ip_pump(&c2, 4);
    ip_pump(&c1, 4);
    stage = 8;
    if (strcmp(tis.commit, "ni") != 0) goto out_c2;
    /* Keyboard grab receives keys instead of WM/clients. */
    grab = zwp_input_method_v2_grab_keyboard(im);
    zwp_input_method_keyboard_grab_v2_add_listener(grab, &grab_listener, &grabs);
    ip_pump(&c2, 6);
    stage = 9;
    if (grabs.keymap_count != 1 || grabs.modifiers_count < 1 || grabs.repeat_count != 1)
        goto out_c2;
    ip_drain_host(h);
    /* Even after a fast presentation, mapping a candidate popup between
     * the two edges must not block delivery of a short tap to the IME. */
    int32_t probe[3] = {0};
    if (!wmwl_test_drm_frame(handle, 1, 1, 1, 0, probe) ||
        probe[0] != 1 || probe[1] != 1 || probe[2] != 0) goto out_c2;
    if (!wmwl_test_drm_key_input_at(handle, 57, 1, 1000)) goto out_c2;
    h->dirty = 1;
    if (!wmwl_drm_flush(handle) || !h->dirty) goto out_c2;
    if (!wmwl_test_drm_key_input_at(handle, 57, 0, 1030)) goto out_c2;
    ip_pump(&c2, 6);
    stage = 10;
    if (grabs.key_count < 2 || grabs.last_key != 57u || grabs.last_state != 0u)
        goto out_c2;
    {
        WmwlEvent ev;
        int saw_key = 0;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_KEY_PRESS || ev.kind == WM_EVENT_KEY_RELEASE) saw_key = 1;
        }
        if (saw_key) goto out_c2;
    }
    /* The IM's injected stream goes to c1, never back into c2's grab. */
    stage = 15;
    struct zwp_virtual_keyboard_manager_v1 *vkm = ip_bind(&c2,
        "zwp_virtual_keyboard_manager_v1", &zwp_virtual_keyboard_manager_v1_interface, 1);
    if (!vkm || !h->keymap_str) goto out_c2;
    struct zwp_virtual_keyboard_v1 *vk =
        zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkm, c2.seat);
    int fd = memfd_create("ime-keymap", MFD_CLOEXEC);
    if (fd < 0) goto out_c2;
    size_t size = strlen(h->keymap_str) + 1;
    ssize_t written = write(fd, h->keymap_str, size);
    if (written != (ssize_t)size) { close(fd); goto out_c2; }
    int keys = grabs.key_count, mods = grabs.modifiers_count, delivered = c1.kb_key;
    zwp_virtual_keyboard_v1_keymap(vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
    close(fd);
    zwp_virtual_keyboard_v1_modifiers(vk, 0, 0, 0, 0);
    zwp_virtual_keyboard_v1_key(vk, 1, 31, 1);
    zwp_virtual_keyboard_v1_key(vk, 2, 31, 0);
    ip_pump(&c2, 6);
    ip_pump(&c1, 6);
    if (grabs.key_count != keys || grabs.modifiers_count != mods ||
        c1.kb_key != delivered + 2) goto out_c2;
    /* A virtual keyboard taking focus mid-drag must not hide a
     * physically held Ctrl from the WM's button-release snapshot. */
    stage = 16;
    ip_drain_host(h);
    wmwl_test_inject_pointer(handle, 20, 10, 0x110, 1);
    wmwl_test_drm_key_input(handle, 29, 1);
    zwp_virtual_keyboard_v1_modifiers(vk, 0, 0, 0, 0);
    ip_pump(&c2, 4);
    wmwl_test_inject_pointer(handle, 100, 10, 0x110, 0);
    wmwl_test_drm_key_input(handle, 29, 0);
    WmwlEvent drag;
    int saw_ctrl = 0;
    while (pop_event(h, &drag)) {
        if (drag.kind == WM_EVENT_BUTTON_RELEASE && (drag.mods & 4)) saw_ctrl = 1;
    }
    if (!saw_ctrl) goto out_c2;
    zwp_virtual_keyboard_v1_destroy(vk);
    zwp_virtual_keyboard_manager_v1_destroy(vkm);
    ip_pump(&c2, 4);
    zwp_input_method_keyboard_grab_v2_release(grab);
    grab = NULL;
    ip_pump(&c2, 4);
    wmwl_test_inject_key(handle, 31u, 1);
    wmwl_test_inject_key(handle, 31u, 0);
    ip_pump(&c1, 4);
    stage = 11;
    {
        WmwlEvent ev;
        int saw_key = 0;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_KEY_PRESS && ev.code == 31u) saw_key = 1;
        }
        if (!saw_key) goto out_c2;
    }
    /* Disable deactivates the input method and completes the text commit. */
    zwp_text_input_v3_disable(ti);
    zwp_text_input_v3_commit(ti);
    ip_pump(&c1, 6);
    ip_pump(&c2, 6);
    ip_pump(&c1, 4);
    stage = 12;
    if (ims.deactivate != 1 || tis.done_count < 2) goto out_c2;
    /* Focus leaving sends text-input leave. */
    wmwl_focus(handle, 0u);
    ip_pump(&c1, 6);
    stage = 13;
    if (tis.leave != 1) goto out_c2;
    rc = 1;
out_c2:
    if (grab != NULL) zwp_input_method_keyboard_grab_v2_release(grab);
    if (popup != NULL) zwp_input_popup_surface_v2_destroy(popup);
    if (popup_surf != NULL) wl_surface_destroy(popup_surf);
    if (im != NULL) zwp_input_method_v2_destroy(im);
    if (imm != NULL) zwp_input_method_manager_v2_destroy(imm);
    ip_close(&c2);
out_c1:
    if (ti != NULL) zwp_text_input_v3_destroy(ti);
    if (tim != NULL) zwp_text_input_manager_v3_destroy(tim);
    ip_close(&c1);
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: text input failed at stage %d\n", stage);
    return rc;
}
