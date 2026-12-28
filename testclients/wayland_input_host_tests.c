/*
 * wayland_input_host_tests.c - test-only native protocol regression clients
 * for backend/wayland/input/input_host_policy.blood and the keyboard layout apply path.
 *
 * These clients compile only into the test source list (package.blood
 * c_sources); production wayland_input.c/wayland_input_ext.c hold no client
 * harness. Each hook opens real in-process libwayland clients against the
 * headless host socket and returns 1 on success, 0 on failure. The Blood
 * integration tests assert the hook result strictly (no rc<0 skip).
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include "../instantwm/protocols/pointer-constraints-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/pointer-warp-v1-client-protocol.h"
#include "../instantwm/protocols/virtual-keyboard-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-virtual-pointer-unstable-v1-client-protocol.h"

#include <poll.h>

#define IH_MAX_GLOBALS 96
#define IH_NAME 96

typedef struct IhClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *xdg;
    struct wl_pointer *pointer;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    uint32_t win;
    int configured;
    char seen_name[IH_MAX_GLOBALS][IH_NAME];
    uint32_t seen_id[IH_MAX_GLOBALS];
    uint32_t seen_ver[IH_MAX_GLOBALS];
    int seen_count;
    int ptr_enter, ptr_leave, ptr_motion, ptr_press, ptr_release;
    struct wl_surface *enter_surface;
    uint32_t enter_serial, button_serial;
    wl_fixed_t motion_x, motion_y;
} IhClient;

static int ih_pump(IhClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (c->display == NULL) return 0;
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

static void ih_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    IhClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < IH_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], IH_NAME, "%s", iface);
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
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   version < 9u ? version : 9u);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
    }
}

static void ih_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener ih_registry_listener = {
    .global = ih_registry_global,
    .global_remove = ih_registry_remove,
};

static void *ih_bind(IhClient *c, const char *iface_name,
                     const struct wl_interface *iface, uint32_t max_version) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], iface_name) != 0) continue;
        uint32_t v = c->seen_ver[i];
        if (max_version != 0u && v > max_version) v = max_version;
        return wl_registry_bind(c->registry, c->seen_id[i], iface, v);
    }
    return NULL;
}

static void ih_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    xdg_surface_ack_configure(xs, serial);
    ((IhClient *)data)->configured = 1;
}
static const struct xdg_surface_listener ih_xs_listener = { .configure = ih_xs_configure };
static void ih_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                            struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void ih_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void ih_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void ih_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener ih_tl_listener = {
    .configure = ih_tl_configure,
    .close = ih_tl_close,
    .configure_bounds = ih_tl_bounds,
    .wm_capabilities = ih_tl_caps,
};

static void ih_ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)x; (void)y;
    IhClient *c = data;
    c->ptr_enter++;
    c->enter_serial = serial;
    c->enter_surface = surface;
}
static void ih_ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *surface) {
    (void)p; (void)serial; (void)surface;
    ((IhClient *)data)->ptr_leave++;
}
static void ih_ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                          wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)time;
    IhClient *c = data;
    c->ptr_motion++;
    c->motion_x = x;
    c->motion_y = y;
}
static void ih_ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                          uint32_t button, uint32_t state) {
    (void)p; (void)time; (void)button;
    IhClient *c = data;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        c->button_serial = serial;
        c->ptr_press++;
    } else {
        c->ptr_release++;
    }
}
static void ih_ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
                        wl_fixed_t value) {
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}
static void ih_ptr_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void ih_ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src) {
    (void)data; (void)p; (void)src;
}
static void ih_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void ih_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {
    (void)data; (void)p; (void)axis; (void)d;
}
static void ih_ptr_axis_value120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v) {
    (void)data; (void)p; (void)axis; (void)v;
}
static void ih_ptr_axis_dir(void *data, struct wl_pointer *p, uint32_t axis, uint32_t dir) {
    (void)data; (void)p; (void)axis; (void)dir;
}
static const struct wl_pointer_listener ih_pointer_listener = {
    .enter = ih_ptr_enter, .leave = ih_ptr_leave, .motion = ih_ptr_motion,
    .button = ih_ptr_button, .axis = ih_ptr_axis, .frame = ih_ptr_frame,
    .axis_source = ih_ptr_axis_source, .axis_stop = ih_ptr_axis_stop,
    .axis_discrete = ih_ptr_axis_discrete, .axis_value120 = ih_ptr_axis_value120,
    .axis_relative_direction = ih_ptr_axis_dir,
};

static struct wl_buffer *ih_shm_buffer(IhClient *c, int32_t w, int32_t h) {
    if (c->shm == NULL) return NULL;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("instantwm-input-host-test", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return NULL; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    memset(data, 0x80, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride,
                                                      WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    munmap(data, size);
    close(fd);
    return buf;
}

static int ih_open(IhClient *c, WmwlHost *h, uint64_t handle) {
    memset(c, 0, sizeof *c);
    if (h == NULL || h->socket[0] == 0) return 0;
    c->host = h;
    c->handle = handle;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) return 0;
    c->registry = wl_display_get_registry(c->display);
    wl_registry_add_listener(c->registry, &ih_registry_listener, c);
    if (!ih_pump(c, 6)) return 0;
    return c->compositor != NULL && c->shm != NULL && c->seat != NULL && c->xdg != NULL;
}

static int ih_get_pointer(IhClient *c) {
    if (c->pointer == NULL && c->seat != NULL) {
        c->pointer = wl_seat_get_pointer(c->seat);
        wl_pointer_add_listener(c->pointer, &ih_pointer_listener, c);
    }
    return c->pointer != NULL;
}

static int ih_map_toplevel(IhClient *c, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    c->surface = wl_compositor_create_surface(c->compositor);
    if (c->surface == NULL) return 0;
    c->xdg_surface = xdg_wm_base_get_xdg_surface(c->xdg, c->surface);
    xdg_surface_add_listener(c->xdg_surface, &ih_xs_listener, c);
    c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
    xdg_toplevel_add_listener(c->toplevel, &ih_tl_listener, c);
    wl_surface_commit(c->surface);
    if (!ih_pump(c, 6)) return 0;
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { c->win = ev.win; break; }
    }
    if (c->win == 0u) return 0;
    if (!wmwl_configure(c->handle, c->win, x, y, w, h)) return 0;
    if (!wmwl_map(c->handle, c->win)) return 0;
    if (!ih_pump(c, 6)) return 0;
    struct wl_buffer *buf = ih_shm_buffer(c, w, h);
    if (buf == NULL) return 0;
    wl_surface_attach(c->surface, buf, 0, 0);
    wl_surface_damage(c->surface, 0, 0, w, h);
    wl_surface_commit(c->surface);
    if (!ih_pump(c, 6)) return 0;
    return 1;
}

static void ih_close(IhClient *c) {
    if (c->display == NULL) return;
    if (c->toplevel != NULL) xdg_toplevel_destroy(c->toplevel);
    if (c->xdg_surface != NULL) xdg_surface_destroy(c->xdg_surface);
    if (c->surface != NULL) wl_surface_destroy(c->surface);
    if (c->pointer != NULL) wl_pointer_release(c->pointer);
    if (c->seat != NULL) wl_seat_release(c->seat);
    if (c->xdg != NULL) xdg_wm_base_destroy(c->xdg);
    if (c->shm != NULL) wl_shm_destroy(c->shm);
    if (c->compositor != NULL) wl_compositor_destroy(c->compositor);
    if (c->registry != NULL) wl_registry_destroy(c->registry);
    wl_display_flush(c->display);
    wl_display_disconnect(c->display);
    c->display = NULL;
    for (int i = 0; i < 4; i++) host_pump_events(c->host);
}

/* --- keyboard layout client (moved out of production wayland_input.c) --- */

typedef struct KbTestClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_keyboard *keyboard;
    struct xdg_wm_base *xdg;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    uint32_t win;
    int enter_count;
    int keymap_count;
    char *keymap;
    int key_count;
    uint32_t last_key;
    uint32_t last_key_state;
    int mod_count;
    uint32_t mods_depressed, mods_latched, mods_locked, mods_group;
} KbTestClient;

static int kbt_pump(KbTestClient *c, int rounds) {
    WmwlHost *h = c->host;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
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

static void kbt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                const char *iface, uint32_t version) {
    KbTestClient *c = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        uint32_t v = version < 7u ? version : 7u;
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
    }
}

static void kbt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener kbt_registry_listener = {
    .global = kbt_registry_global,
    .global_remove = kbt_registry_remove,
};

static void kbt_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xs, serial);
}

static const struct xdg_surface_listener kbt_xs_listener = { .configure = kbt_xs_configure };

static void kbt_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                             struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void kbt_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void kbt_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void kbt_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}

static const struct xdg_toplevel_listener kbt_tl_listener = {
    .configure = kbt_tl_configure,
    .close = kbt_tl_close,
    .configure_bounds = kbt_tl_bounds,
    .wm_capabilities = kbt_tl_caps,
};

static void kbt_kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
                          int32_t fd, uint32_t size) {
    (void)kb;
    KbTestClient *c = data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0u) {
        close(fd);
        return;
    }
    char *buf = malloc((size_t)size + 1u);
    if (buf == NULL) { close(fd); return; }
    size_t got = 0;
    while (got < (size_t)size) {
        ssize_t n = read(fd, buf + got, (size_t)size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = 0;
    free(c->keymap);
    c->keymap = buf;
    c->keymap_count++;
}

static void kbt_kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                         struct wl_surface *surface, struct wl_array *keys) {
    (void)kb; (void)serial; (void)surface; (void)keys;
    ((KbTestClient *)data)->enter_count++;
}
static void kbt_kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                         struct wl_surface *surface) {
    (void)data; (void)kb; (void)serial; (void)surface;
}
static void kbt_kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
                       uint32_t key, uint32_t state) {
    (void)kb; (void)serial; (void)time;
    KbTestClient *c = data;
    c->key_count++;
    c->last_key = key;
    c->last_key_state = state;
}
static void kbt_kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                             uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    (void)kb; (void)serial;
    KbTestClient *k = data;
    k->mod_count++;
    k->mods_depressed = a;
    k->mods_latched = b;
    k->mods_locked = c;
    k->mods_group = d;
}
static void kbt_kb_repeat(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener kbt_kb_listener = {
    .keymap = kbt_kb_keymap,
    .enter = kbt_kb_enter,
    .leave = kbt_kb_leave,
    .key = kbt_kb_key,
    .modifiers = kbt_kb_modifiers,
    .repeat_info = kbt_kb_repeat,
};

static int kbt_keymap_resolves(const char *keymap, xkb_keycode_t kc, xkb_keysym_t want) {
    if (keymap == NULL) return 0;
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (ctx == NULL) return 0;
    struct xkb_keymap *km = xkb_keymap_new_from_string(
        ctx, keymap, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    int ok = 0;
    if (km != NULL) {
        struct xkb_state *st = xkb_state_new(km);
        if (st != NULL) {
            ok = xkb_state_key_get_one_sym(st, kc) == want;
            xkb_state_unref(st);
        }
        xkb_keymap_unref(km);
    }
    xkb_context_unref(ctx);
    return ok;
}

static int kbt_map(KbTestClient *c) {
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    c->surface = wl_compositor_create_surface(c->compositor);
    if (c->surface == NULL) return 0;
    c->xdg_surface = xdg_wm_base_get_xdg_surface(c->xdg, c->surface);
    xdg_surface_add_listener(c->xdg_surface, &kbt_xs_listener, c);
    c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
    xdg_toplevel_add_listener(c->toplevel, &kbt_tl_listener, c);
    wl_surface_commit(c->surface);
    kbt_pump(c, 6);
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { c->win = ev.win; break; }
    }
    if (c->win == 0u) return 0;
    if (!wmwl_configure(c->handle, c->win, 0, 0, 200, 200)) return 0;
    if (!wmwl_map(c->handle, c->win)) return 0;
    kbt_pump(c, 6);
    if (!wmwl_focus(c->handle, c->win)) return 0;
    kbt_pump(c, 6);
    if (c->seat == NULL) return 0;
    c->keyboard = wl_seat_get_keyboard(c->seat);
    if (c->keyboard == NULL) return 0;
    wl_keyboard_add_listener(c->keyboard, &kbt_kb_listener, c);
    kbt_pump(c, 6);
    return kbt_pump(c, 2);
}

static void kbt_close(KbTestClient *c) {
    if (c->toplevel != NULL) { xdg_toplevel_destroy(c->toplevel); c->toplevel = NULL; }
    if (c->xdg_surface != NULL) { xdg_surface_destroy(c->xdg_surface); c->xdg_surface = NULL; }
    if (c->surface != NULL) { wl_surface_destroy(c->surface); c->surface = NULL; }
    if (c->keyboard != NULL) { wl_keyboard_release(c->keyboard); c->keyboard = NULL; }
    if (c->seat != NULL) { wl_seat_release(c->seat); c->seat = NULL; }
    if (c->xdg != NULL) { xdg_wm_base_destroy(c->xdg); c->xdg = NULL; }
    if (c->shm != NULL) { wl_shm_destroy(c->shm); c->shm = NULL; }
    if (c->compositor != NULL) { wl_compositor_destroy(c->compositor); c->compositor = NULL; }
    if (c->registry != NULL) { wl_registry_destroy(c->registry); c->registry = NULL; }
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(c->host->loop, 0);
        wl_display_flush_clients(c->host->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
        for (int i = 0; i < 4; i++) {
            wl_event_loop_dispatch(c->host->loop, 0);
            wl_display_flush_clients(c->host->display);
        }
    }
    free(c->keymap);
    c->keymap = NULL;
}

static int kbt_apply(uint64_t handle, const char *layout, const char *variant,
                     const char *options, const char *model) {
    return wmwl_set_keyboard_layout(
        handle,
        (const uint8_t *)"evdev", 5u,
        (const uint8_t *)layout, layout != NULL ? strlen(layout) : 0u,
        (const uint8_t *)(variant != NULL ? variant : ""), variant != NULL ? strlen(variant) : 0u,
        (const uint8_t *)(options != NULL ? options : ""), options != NULL ? strlen(options) : 0u,
        (const uint8_t *)(model != NULL ? model : ""), model != NULL ? strlen(model) : 0u);
}

int32_t wmwl_test_keyboard_layout(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (kbt_apply(handle, "us", "", "", "") != 1) return 0;
    KbTestClient c;
    memset(&c, 0, sizeof c);
    c.host = h;
    c.handle = handle;
    c.display = wl_display_connect(h->socket);
    if (c.display == NULL) return 0;
    c.registry = wl_display_get_registry(c.display);
    wl_registry_add_listener(c.registry, &kbt_registry_listener, &c);
    if (!kbt_pump(&c, 6)) goto fail;
    if (!kbt_map(&c)) goto fail;
    if (c.keymap_count < 1 || c.keymap == NULL || c.enter_count < 1) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_y) goto fail;
    if (!kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_y)) goto fail;

    int before = c.keymap_count;
    if (kbt_apply(handle, "de", "", "", "") != 1) goto fail;
    if (!kbt_pump(&c, 6)) goto fail;
    if (c.keymap_count <= before) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_z) goto fail;
    if (!kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_z)) goto fail;

    before = c.keymap_count;
    if (kbt_apply(handle, "de", "", "caps:swapescape", "") != 1) goto fail;
    if (!kbt_pump(&c, 6)) goto fail;
    if (c.keymap_count <= before) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 58u) != XKB_KEY_Escape) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 1u) != XKB_KEY_Caps_Lock) goto fail;
    if (!kbt_keymap_resolves(c.keymap, 66u, XKB_KEY_Escape)) goto fail;

    /* Invalid layout leaves the previous keymap active and rejects. */
    if (kbt_apply(handle, "definitely_no_such_layout_xyz", "", "", "") != 0) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_z) goto fail;

    kbt_close(&c);
    return 1;
fail:
    kbt_close(&c);
    return 0;
}

/* --- per-device virtual keyboard keymaps -------------------------------- */

typedef struct VkClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_seat *seat;
    struct zwp_virtual_keyboard_manager_v1 *manager;
    struct zwp_virtual_keyboard_v1 *vkbd;
} VkClient;

static void vkc_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                const char *iface, uint32_t version) {
    VkClient *v = data;
    if (strcmp(iface, wl_seat_interface.name) == 0) {
        uint32_t ver = version < 7u ? version : 7u;
        v->seat = wl_registry_bind(reg, name, &wl_seat_interface, ver);
    } else if (strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
        v->manager = wl_registry_bind(
            reg, name, &zwp_virtual_keyboard_manager_v1_interface, 1u);
    }
}
static void vkc_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener vkc_registry_listener = {
    .global = vkc_registry_global,
    .global_remove = vkc_registry_remove,
};

static int vkc_pump(VkClient *v, int rounds) {
    for (int i = 0; i < rounds; i++) {
        if (v->display != NULL) wl_display_flush(v->display);
        host_pump_events(v->host);
        if (v->display == NULL) continue;
        if (wl_display_dispatch_pending(v->display) < 0) return 0;
        if (wl_display_prepare_read(v->display) == 0) {
            struct pollfd p = { wl_display_get_fd(v->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(v->display);
                if (wl_display_dispatch_pending(v->display) < 0) return 0;
            } else {
                wl_display_cancel_read(v->display);
            }
        }
    }
    return 1;
}

static int vkc_open(VkClient *v, WmwlHost *h) {
    memset(v, 0, sizeof *v);
    v->host = h;
    v->display = wl_display_connect(h->socket);
    if (v->display == NULL) return 0;
    v->registry = wl_display_get_registry(v->display);
    wl_registry_add_listener(v->registry, &vkc_registry_listener, v);
    if (!vkc_pump(v, 6)) return 0;
    return v->seat != NULL && v->manager != NULL;
}

static int vkc_create(VkClient *v) {
    if (v->manager == NULL || v->seat == NULL) return 0;
    v->vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(
        v->manager, v->seat);
    return v->vkbd != NULL;
}

static int vkc_sync(VkClient *v, KbTestClient *focused) {
    if (!vkc_pump(v, 2)) return 0;
    return kbt_pump(focused, 6);
}

static int vkc_send_layout(VkClient *v, const char *layout) {
    if (v->vkbd == NULL) return 0;
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (ctx == NULL) return 0;
    struct xkb_rule_names names = {
        .rules = "evdev", .model = "pc105", .layout = layout,
        .variant = "", .options = "",
    };
    struct xkb_keymap *km = xkb_keymap_new_from_names(
        ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (km == NULL) { xkb_context_unref(ctx); return 0; }
    char *text = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (text == NULL) {
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);
        return 0;
    }
    size_t size = strlen(text) + 1u;
    int fd = memfd_create("instantwm-vkbd-keymap", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size) != 0) {
        if (fd >= 0) close(fd);
        free(text);
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);
        return 0;
    }
    uint8_t *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        free(text);
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);
        return 0;
    }
    memcpy(map, text, size);
    munmap(map, size);
    zwp_virtual_keyboard_v1_keymap(
        v->vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)size);
    close(fd);
    free(text);
    xkb_keymap_unref(km);
    xkb_context_unref(ctx);
    return 1;
}

static void vkc_destroy_vkbd(VkClient *v) {
    if (v->vkbd != NULL) {
        zwp_virtual_keyboard_v1_destroy(v->vkbd);
        v->vkbd = NULL;
    }
}

static void vkc_disconnect_without_destroy(VkClient *v) {
    if (v->display != NULL) {
        wl_display_disconnect(v->display);
        v->display = NULL;
    }
    v->vkbd = NULL;
    v->manager = NULL;
    v->seat = NULL;
    v->registry = NULL;
}

static void vkc_close(VkClient *v) {
    if (v->vkbd != NULL) {
        zwp_virtual_keyboard_v1_destroy(v->vkbd);
        v->vkbd = NULL;
    }
    if (v->manager != NULL) {
        zwp_virtual_keyboard_manager_v1_destroy(v->manager);
        v->manager = NULL;
    }
    if (v->seat != NULL) {
        wl_seat_release(v->seat);
        v->seat = NULL;
    }
    if (v->registry != NULL) {
        wl_registry_destroy(v->registry);
        v->registry = NULL;
    }
    if (v->display != NULL) {
        wl_display_flush(v->display);
        wl_display_disconnect(v->display);
        v->display = NULL;
    }
}

static void drain_host_events(WmwlHost *h) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
}

static int kbt_open_focused(KbTestClient *c, WmwlHost *h, uint64_t handle) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) return 0;
    c->registry = wl_display_get_registry(c->display);
    wl_registry_add_listener(c->registry, &kbt_registry_listener, c);
    if (!kbt_pump(c, 6)) return 0;
    return kbt_map(c);
}

int32_t wmwl_test_input_host_virtual_keymap(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    KbTestClient c;
    memset(&c, 0, sizeof c);
    KbTestClient c2;
    memset(&c2, 0, sizeof c2);
    VkClient va;
    memset(&va, 0, sizeof va);
    VkClient vb;
    memset(&vb, 0, sizeof vb);
    int32_t rc = 0;
    int stage = 0;

    if (kbt_apply(handle, "us", "", "", "") != 1) goto out;
    if (!kbt_open_focused(&c, h, handle)) goto out;
    if (c.keymap_count < 1 || c.keymap == NULL || c.enter_count < 1) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_y) goto out;
    if (!kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_y)) goto out;

    /* Virtual keyboard keymap selects its own map; explicit destroy restores
     * the physical keymap, WM lookup and client key delivery. */
    stage = 1;
    if (!vkc_open(&va, h) || !vkc_create(&va)) goto out;
    int before = c.keymap_count;
    if (!vkc_send_layout(&va, "de")) goto out;
    if (!vkc_sync(&va, &c)) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_z) goto out;
    if (c.keymap_count <= before || !kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_z)) goto out;
    if (h->active_keyboard_device == 0u || h->physical_xkb_keymap == NULL) goto out;

    int keys_before = c.key_count;
    zwp_virtual_keyboard_v1_key(va.vkbd, 0u, 21u, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(va.vkbd, 0u, 21u, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (!vkc_sync(&va, &c)) goto out;
    if (c.key_count < keys_before + 2 || c.last_key != 21u ||
        c.last_key_state != WL_KEYBOARD_KEY_STATE_RELEASED) goto out;
    drain_host_events(h);

    before = c.keymap_count;
    vkc_destroy_vkbd(&va);
    if (!vkc_sync(&va, &c)) goto out;
    if (h->active_keyboard_device != 0u) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_y) goto out;
    if (c.keymap_count <= before || !kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_y)) goto out;

    keys_before = c.key_count;
    if (wmwl_test_inject_key(handle, 21u, 1) != 1) goto out;
    if (wmwl_test_inject_key(handle, 21u, 0) != 1) goto out;
    if (!kbt_pump(&c, 6)) goto out;
    if (c.key_count < keys_before + 2 || c.last_key != 21u) goto out;
    drain_host_events(h);

    /* Simultaneous virtual keyboards keep independent maps; physical input
     * resumes physical modifiers, and destroying the active one restores it. */
    stage = 2;
    if (!vkc_create(&va)) goto out;
    if (!vkc_open(&vb, h) || !vkc_create(&vb)) goto out;
    wmwl_keyboard_physical_modifiers(h, 1u, 0u, 0u, 0u);
    if (!kbt_pump(&c, 4)) goto out;
    if (c.mod_count == 0 || c.mods_depressed != 1u) goto out;

    if (!vkc_send_layout(&va, "de")) goto out;
    if (!vkc_sync(&va, &c)) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_z) goto out;
    if (!kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_z)) goto out;
    if (c.mods_depressed != 0u) goto out;

    before = c.keymap_count;
    if (!vkc_send_layout(&vb, "fr")) goto out;
    if (!vkc_sync(&vb, &c)) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 30u) != XKB_KEY_q) goto out;
    if (c.keymap_count <= before || !kbt_keymap_resolves(c.keymap, 38u, XKB_KEY_q)) goto out;
    if (c.mods_depressed != 0u) goto out;

    keys_before = c.key_count;
    before = c.keymap_count;
    zwp_virtual_keyboard_v1_key(va.vkbd, 0u, 21u, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(va.vkbd, 0u, 21u, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (!vkc_sync(&va, &c)) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_z) goto out;
    if (c.keymap_count <= before || !kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_z)) goto out;
    if (c.key_count < keys_before + 2 || c.last_key != 21u) goto out;
    drain_host_events(h);

    keys_before = c.key_count;
    before = c.keymap_count;
    zwp_virtual_keyboard_v1_key(vb.vkbd, 0u, 30u, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(vb.vkbd, 0u, 30u, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (!vkc_sync(&vb, &c)) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 30u) != XKB_KEY_q) goto out;
    if (c.keymap_count <= before || !kbt_keymap_resolves(c.keymap, 38u, XKB_KEY_q)) goto out;
    if (c.key_count < keys_before + 2 || c.last_key != 30u) goto out;
    drain_host_events(h);

    int mods_before = c.mod_count;
    zwp_virtual_keyboard_v1_modifiers(va.vkbd, 4u, 0u, 0u, 0u);
    if (!vkc_sync(&va, &c)) goto out;
    if (c.mod_count <= mods_before || c.mods_depressed != 4u) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_z) goto out;

    before = c.keymap_count;
    mods_before = c.mod_count;
    vkc_destroy_vkbd(&va);
    if (!vkc_sync(&va, &c)) goto out;
    if (h->active_keyboard_device != 0u) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_y) goto out;
    if (c.keymap_count <= before || !kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_y)) goto out;
    if (c.mod_count <= mods_before || c.mods_depressed != 1u) goto out;

    /* Destroying the inactive virtual keyboard leaves physical state alone. */
    before = c.keymap_count;
    vkc_destroy_vkbd(&vb);
    if (!vkc_sync(&vb, &c)) goto out;
    if (h->active_keyboard_device != 0u) goto out;
    if (c.keymap_count != before) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_y) goto out;
    wmwl_keyboard_physical_modifiers(h, 0u, 0u, 0u, 0u);
    if (!kbt_pump(&c, 4)) goto out;
    drain_host_events(h);

    /* A new focused keyboard gets the active virtual map; focus changes and a
     * virtual-keyboard client disconnect without destroy still restore physical. */
    stage = 3;
    if (!vkc_create(&va)) goto out;
    if (!vkc_send_layout(&va, "de")) goto out;
    if (!vkc_sync(&va, &c)) goto out;
    if (!kbt_open_focused(&c2, h, handle)) goto out;
    if (c2.keymap_count < 1 || !kbt_keymap_resolves(c2.keymap, 29u, XKB_KEY_z)) goto out;
    kbt_close(&c2);
    if (!wmwl_focus(handle, c.win)) goto out;
    if (!kbt_pump(&c, 6)) goto out;
    before = c.keymap_count;
    vkc_disconnect_without_destroy(&va);
    if (!kbt_pump(&c, 10)) goto out;
    if (h->active_keyboard_device != 0u) goto out;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_y) goto out;
    if (c.keymap_count <= before || !kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_y)) goto out;
    rc = 1;
out:
    if (rc != 1) {
        fprintf(stderr,
                "instantwm[input-test]: virtual keymap failed at stage %d\n",
                stage);
    }
    vkc_close(&vb);
    vkc_close(&va);
    kbt_close(&c2);
    kbt_close(&c);
    return rc;
}

/* --- claimed border-ring button routing -------------------------------- */

int32_t wmwl_test_input_host_claimed_buttons(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    IhClient c;
    if (!ih_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    int32_t ring_x = -1, ring_y = -1, content_x = -1, content_y = -1;
    if (!ih_map_toplevel(&c, 10, 20, 100, 80)) goto out;
    if (!wmwl_set_border(handle, c.win, 3, 0xFFFF0000u)) goto out;
    if (!wmwl_configure(handle, c.win, 10, 20, 100, 80)) goto out;
    if (!ih_pump(&c, 6)) goto out;
    if (!ih_get_pointer(&c)) goto out;
    if (!wmwl_focus(handle, c.win)) goto out;
    if (!ih_pump(&c, 4)) goto out;

    WmwlSurface *s = surface_by_id(h, c.win);
    if (s == NULL) goto out;
    for (int32_t y = 0; y < h->height && (ring_x < 0 || content_x < 0); y++) {
        for (int32_t x = 0; x < h->width; x++) {
            int is_ring = wmwl_border_ring_surface_at(h, x, y) != NULL;
            if (is_ring && ring_x < 0) { ring_x = x; ring_y = y; }
            if (!is_ring && content_x < 0 && surface_at(h, x, y) == s) {
                content_x = x;
                content_y = y;
            }
            if (ring_x >= 0 && content_x >= 0) break;
        }
    }
    if (ring_x < 0 || content_x < 0) goto out;

    static const uint32_t buttons[9] = {
        0x110u, 0x111u, 0x112u, 0x113u, 0x114u,
        0x115u, 0x116u, 0x117u, 0x118u,
    };
    (void)wmwl_test_inject_pointer(handle, ring_x, ring_y, 0, 0);
    ih_pump(&c, 2);
    for (int i = 0; i < 8; i++) {
        (void)wmwl_test_inject_pointer(handle, ring_x, ring_y, buttons[i], 1);
        ih_pump(&c, 1);
    }
    if (h->wm_claimed_button_count != 8u) goto out;
    /* Duplicate and full-table presses do not grow or corrupt the claim set. */
    (void)wmwl_test_inject_pointer(handle, ring_x, ring_y, buttons[0], 1);
    (void)wmwl_test_inject_pointer(handle, ring_x, ring_y, buttons[8], 1);
    ih_pump(&c, 1);
    if (h->wm_claimed_button_count != 8u) goto out;
    (void)wmwl_test_inject_pointer(handle, ring_x, ring_y, buttons[8], 0);
    for (int i = 0; i < 8; i++) {
        (void)wmwl_test_inject_pointer(handle, ring_x, ring_y, buttons[i], 0);
        ih_pump(&c, 1);
    }
    if (h->wm_claimed_button_count != 0u) goto out;

    /* A claimed press stays withheld when the release lands over content. */
    int before_press = c.ptr_press;
    int before_release = c.ptr_release;
    (void)wmwl_test_inject_pointer(handle, ring_x, ring_y, buttons[0], 1);
    ih_pump(&c, 1);
    (void)wmwl_test_inject_pointer(handle, content_x, content_y, 0, 0);
    ih_pump(&c, 4);
    if (h->wm_claimed_button_count != 1u) goto out;
    (void)wmwl_test_inject_pointer(handle, content_x, content_y, buttons[0], 0);
    ih_pump(&c, 4);
    if (h->wm_claimed_button_count != 0u) goto out;
    if (c.ptr_press != before_press || c.ptr_release != before_release) goto out;

    /* A normal content click still reaches the focused client. */
    (void)wmwl_test_inject_pointer(handle, content_x, content_y, buttons[0], 1);
    ih_pump(&c, 3);
    (void)wmwl_test_inject_pointer(handle, content_x, content_y, buttons[0], 0);
    ih_pump(&c, 3);
    if (c.ptr_press != before_press + 1 ||
        c.ptr_release != before_release + 1) goto out;
    rc = 1;
out:
    if (rc != 1)
        fprintf(stderr, "instantwm[input-test]: claimed buttons failed ring=%d,%d content=%d,%d count=%u\n",
                ring_x, ring_y, content_x, content_y, h->wm_claimed_button_count);
    ih_close(&c);
    return rc;
}

/* --- wp_pointer_warp_v1 gating and clamping ----------------------------- */

int32_t wmwl_test_input_host_pointer_warp(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    IhClient c;
    if (!ih_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    struct wp_pointer_warp_v1 *warp = NULL;
    struct zwp_pointer_constraints_v1 *cons = NULL;
    struct zwp_locked_pointer_v1 *lock = NULL;
    struct wl_region *region = NULL;
    int stage = 1;
    if (!ih_map_toplevel(&c, 20, 30, 120, 100)) goto out;
    stage = 2;
    if (!ih_get_pointer(&c)) goto out;
    if (!wmwl_focus(handle, c.win)) goto out;
    (void)wmwl_test_inject_pointer(handle, 50, 50, 0, 0);
    if (!ih_pump(&c, 4)) goto out;
    stage = 3;
    /* Establish a current pointer serial through a real button event. */
    (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 1);
    if (!ih_pump(&c, 2)) goto out;
    (void)wmwl_test_inject_pointer(handle, 50, 50, 0x110u, 0);
    if (!ih_pump(&c, 2)) goto out;
    stage = 4;
    if (c.button_serial == 0u) goto out;
    warp = ih_bind(&c, "wp_pointer_warp_v1", &wp_pointer_warp_v1_interface, 1u);
    if (warp == NULL) goto out;
    stage = 5;

    WmwlPoint pt;
    /* Stale serial is ignored. */
    wp_pointer_warp_v1_warp_pointer(warp, c.surface, c.pointer,
                                    wl_fixed_from_int(5), wl_fixed_from_int(6),
                                    c.button_serial ^ 0x55u);
    ih_pump(&c, 3);
    if (!wmwl_pointer_location(handle, &pt) || pt.x != 50 || pt.y != 50) goto out;
    stage = 6;

    /* Valid serial translates surface-local to global and clamps to bounds. */
    int motions = c.ptr_motion;
    wp_pointer_warp_v1_warp_pointer(warp, c.surface, c.pointer,
                                    wl_fixed_from_int(5), wl_fixed_from_int(6),
                                    c.button_serial);
    ih_pump(&c, 4);
    if (!wmwl_pointer_location(handle, &pt) || pt.x != 25 || pt.y != 36) goto out;
    if (c.ptr_motion <= motions) goto out;
    stage = 7;
    wp_pointer_warp_v1_warp_pointer(warp, c.surface, c.pointer,
                                    wl_fixed_from_int(-100), wl_fixed_from_int(-100),
                                    c.button_serial);
    ih_pump(&c, 3);
    if (!wmwl_pointer_location(handle, &pt) || pt.x != 0 || pt.y != 0) goto out;
    stage = 8;
    /* Moving to the corner left the surface: re-enter content before warping. */
    (void)wmwl_test_inject_pointer(handle, 50, 50, 0, 0);
    ih_pump(&c, 4);
    wp_pointer_warp_v1_warp_pointer(warp, c.surface, c.pointer,
                                    wl_fixed_from_int(100000), wl_fixed_from_int(100000),
                                    c.button_serial);
    ih_pump(&c, 3);
    if (!wmwl_pointer_location(handle, &pt) ||
        pt.x != h->width - 1 || pt.y != h->height - 1) goto out;
    stage = 9;

    /* Return to content, then an active pointer lock blocks warps. */
    (void)wmwl_test_inject_pointer(handle, 50, 50, 0, 0);
    ih_pump(&c, 4);
    if (!wmwl_focus(handle, c.win)) goto out;
    cons = ih_bind(&c, "zwp_pointer_constraints_v1",
                   &zwp_pointer_constraints_v1_interface, 1u);
    if (cons == NULL) goto out;
    stage = 10;
    region = wl_compositor_create_region(c.compositor);
    wl_region_add(region, 0, 0, 120, 100);
    lock = zwp_pointer_constraints_v1_lock_pointer(
        cons, c.surface, c.pointer, region,
        ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    wl_region_destroy(region);
    region = NULL;
    ih_pump(&c, 4);
    WmwlSurface *s = surface_by_id(h, c.win);
    if (s == NULL || pointer_lock_surface(h) != s) goto out;
    stage = 11;
    wp_pointer_warp_v1_warp_pointer(warp, c.surface, c.pointer,
                                    wl_fixed_from_int(10), wl_fixed_from_int(10),
                                    c.button_serial);
    ih_pump(&c, 3);
    if (!wmwl_pointer_location(handle, &pt) || pt.x != 50 || pt.y != 50) goto out;
    stage = 12;
    zwp_locked_pointer_v1_destroy(lock);
    lock = NULL;
    ih_pump(&c, 3);
    wp_pointer_warp_v1_warp_pointer(warp, c.surface, c.pointer,
                                    wl_fixed_from_int(10), wl_fixed_from_int(10),
                                    c.button_serial);
    ih_pump(&c, 4);
    if (!wmwl_pointer_location(handle, &pt) || pt.x != 30 || pt.y != 40) goto out;
    stage = 13;
    rc = 1;
out:
    if (rc != 1)
        fprintf(stderr, "instantwm[input-test]: pointer warp failed stage=%d win=%u serial=%u lock=%p\n",
                stage, c.win, c.button_serial, (void *)lock);
    if (lock != NULL) zwp_locked_pointer_v1_destroy(lock);
    if (region != NULL) wl_region_destroy(region);
    if (cons != NULL) zwp_pointer_constraints_v1_destroy(cons);
    if (warp != NULL) wp_pointer_warp_v1_destroy(warp);
    ih_close(&c);
    return rc;
}

/* --- virtual pointer absolute coordinates and scroll-factor clamp ------- */

int32_t wmwl_test_input_host_virtual_axis(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    IhClient c;
    if (!ih_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    struct zwlr_virtual_pointer_manager_v1 *vpm = NULL;
    struct zwlr_virtual_pointer_v1 *vptr = NULL;
    /* Scroll-factor endpoint clamping is part of the shared policy. */
    if (!wmwl_set_scroll_factor(handle, 20000000)) goto out;
    if (!(h->scroll_factor > 999.99 && h->scroll_factor < 1000.01)) goto out;
    if (!wmwl_set_scroll_factor(handle, -5000)) goto out;
    if (!(h->scroll_factor > -0.001 && h->scroll_factor < 0.001)) goto out;
    if (!wmwl_set_scroll_factor(handle, 10000)) goto out;
    if (!(h->scroll_factor > 0.999 && h->scroll_factor < 1.001)) goto out;

    vpm = ih_bind(&c, "zwlr_virtual_pointer_manager_v1",
                  &zwlr_virtual_pointer_manager_v1_interface, 1u);
    if (vpm == NULL) goto out;
    vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vpm, NULL);
    if (vptr == NULL) goto out;
    ih_pump(&c, 4);
    WmwlPoint pt;
    (void)wmwl_test_inject_pointer(handle, 40, 40, 0, 0);
    ih_pump(&c, 3);
    /* Zero extents reject absolute motion and leave the pointer untouched. */
    zwlr_virtual_pointer_v1_motion_absolute(vptr, 0u, 10u, 10u, 0u, 0u);
    zwlr_virtual_pointer_v1_frame(vptr);
    ih_pump(&c, 4);
    if (!wmwl_pointer_location(handle, &pt) || pt.x != 40 || pt.y != 40) goto out;
    /* Full-output extent maps to the requested output coordinates. */
    zwlr_virtual_pointer_v1_motion_absolute(
        vptr, 0u, (uint32_t)(h->width / 4), (uint32_t)(h->height / 4),
        (uint32_t)h->width, (uint32_t)h->height);
    zwlr_virtual_pointer_v1_frame(vptr);
    ih_pump(&c, 4);
    if (!wmwl_pointer_location(handle, &pt) ||
        pt.x != h->width / 4 || pt.y != h->height / 4) goto out;
    rc = 1;
out:
    if (rc != 1)
        fprintf(stderr, "instantwm[input-test]: virtual axis failed scroll=%.3f\n",
                h->scroll_factor);
    if (vptr != NULL) zwlr_virtual_pointer_v1_destroy(vptr);
    if (vpm != NULL) zwlr_virtual_pointer_manager_v1_destroy(vpm);
    ih_close(&c);
    return rc;
}
