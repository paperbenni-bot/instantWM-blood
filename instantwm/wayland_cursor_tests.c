/*
 * wayland_cursor_tests.c - native protocol + headless pixel tests for client
 * cursor surfaces (wl_pointer.set_cursor) in the nested Wayland host.
 *
 * Each hook opens a real libwayland client over the headless host socket,
 * maps a background toplevel for pointer focus, drives set_cursor/commit/
 * destroy sequences, and inspects rendered pixels plus the exported cursor
 * image/capture sessions. Returns 1 on success, 0 on failure, -1 when the
 * environment cannot run it (no socket or no GL driver).
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "xdg-shell-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"

#define CT_MAX_GLOBALS 128
#define CT_MAX_SHMS 32
#define CT_NAME_MAX 80

typedef struct CtShm {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int32_t w, h;
} CtShm;

typedef struct CtClient {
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
    struct wl_pointer *pointer;
    char seen_name[CT_MAX_GLOBALS][CT_NAME_MAX];
    uint32_t seen_id[CT_MAX_GLOBALS];
    uint32_t seen_ver[CT_MAX_GLOBALS];
    int seen_count;
    int alive;
    uint32_t enter_serial;
    struct wl_surface *enter_surface;
    int enter_count, leave_count, motion_count;
    int xdg_configured;
    struct wl_surface *top_surface;
    struct xdg_surface *top_xdg;
    struct xdg_toplevel *top_tl;
    uint32_t win;
    CtShm shms[CT_MAX_SHMS];
    int shm_count;
} CtClient;

static int ct_pump(CtClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (c->display == NULL) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, 0);
        xwl_process_pending(h);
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

static void ct_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    CtClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < CT_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], CT_NAME_MAX, "%s", iface);
        c->seen_id[c->seen_count] = name;
        c->seen_ver[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0)
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (strcmp(iface, wl_subcompositor_interface.name) == 0)
        c->subcompositor = wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
    else if (strcmp(iface, wl_shm_interface.name) == 0)
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (strcmp(iface, wl_seat_interface.name) == 0)
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 9 ? version : 9);
    else if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL)
        c->output = wl_registry_bind(reg, name, &wl_output_interface, version < 4 ? version : 4);
    else if (strcmp(iface, xdg_wm_base_interface.name) == 0)
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 2 ? version : 2);
}

static void ct_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener ct_registry_listener = {
    .global = ct_registry_global,
    .global_remove = ct_registry_remove,
};

static void *ct_bind(CtClient *c, const char *iface, const struct wl_interface *iface_ptr,
                     uint32_t max_version) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], iface) != 0) continue;
        uint32_t v = c->seen_ver[i];
        if (max_version != 0u && v > max_version) v = max_version;
        return wl_registry_bind(c->registry, c->seen_id[i], iface_ptr, v);
    }
    return NULL;
}

static CtShm *ct_shm_create(CtClient *c, int32_t w, int32_t h, uint32_t format) {
    if (c->shm == NULL || c->shm_count >= CT_MAX_SHMS || w <= 0 || h <= 0) return NULL;
    CtShm *b = &c->shms[c->shm_count];
    memset(b, 0, sizeof *b);
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("instantwm-cursor-test", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return NULL; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    memset(data, 0, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return NULL; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride, format);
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

static void ct_shm_put(CtShm *b, int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t bl, uint8_t a) {
    uint8_t *p = b->data + ((size_t)y * (size_t)b->w + (size_t)x) * 4u;
    p[0] = bl;
    p[1] = g;
    p[2] = r;
    p[3] = a;
}

static void ct_shm_fill(CtShm *b, uint8_t r, uint8_t g, uint8_t bl, uint8_t a) {
    for (int32_t y = 0; y < b->h; y++)
        for (int32_t x = 0; x < b->w; x++) ct_shm_put(b, x, y, r, g, bl, a);
}

static void ct_shm_quadrants(CtShm *b) {
    for (int32_t y = 0; y < b->h; y++) {
        for (int32_t x = 0; x < b->w; x++) {
            if (x < b->w / 2 && y < b->h / 2) ct_shm_put(b, x, y, 255, 0, 0, 255);
            else if (x >= b->w / 2 && y < b->h / 2) ct_shm_put(b, x, y, 0, 255, 0, 255);
            else if (x < b->w / 2 && y >= b->h / 2) ct_shm_put(b, x, y, 0, 0, 255, 255);
            else ct_shm_put(b, x, y, 255, 255, 255, 255);
        }
    }
}

static void ct_ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)x; (void)y;
    CtClient *c = data;
    c->enter_serial = serial;
    c->enter_surface = surface;
    c->enter_count++;
}
static void ct_ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *surface) {
    (void)p; (void)serial; (void)surface;
    ((CtClient *)data)->leave_count++;
}
static void ct_ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                          wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)time; (void)x; (void)y;
    ((CtClient *)data)->motion_count++;
}
static void ct_ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                          uint32_t button, uint32_t state) {
    (void)data; (void)p; (void)serial; (void)time; (void)button; (void)state;
}
static void ct_ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
                        wl_fixed_t value) {
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}
static void ct_ptr_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void ct_ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src) {
    (void)data; (void)p; (void)src;
}
static void ct_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void ct_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {
    (void)data; (void)p; (void)axis; (void)d;
}
static void ct_ptr_axis_v120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v) {
    (void)data; (void)p; (void)axis; (void)v;
}
static void ct_ptr_axis_rel(void *data, struct wl_pointer *p, uint32_t axis, uint32_t dir) {
    (void)data; (void)p; (void)axis; (void)dir;
}
static const struct wl_pointer_listener ct_pointer_listener = {
    .enter = ct_ptr_enter, .leave = ct_ptr_leave, .motion = ct_ptr_motion,
    .button = ct_ptr_button, .axis = ct_ptr_axis, .frame = ct_ptr_frame,
    .axis_source = ct_ptr_axis_source, .axis_stop = ct_ptr_axis_stop,
    .axis_discrete = ct_ptr_axis_discrete, .axis_value120 = ct_ptr_axis_v120,
    .axis_relative_direction = ct_ptr_axis_rel,
};

static void ct_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    CtClient *c = data;
    c->xdg_configured = 1;
    xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener ct_xs_listener = { .configure = ct_xs_configure };

static void ct_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                            struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void ct_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void ct_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void ct_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener ct_tl_listener = {
    .configure = ct_tl_configure, .close = ct_tl_close,
    .configure_bounds = ct_tl_bounds, .wm_capabilities = ct_tl_caps,
};

static int ct_open(CtClient *c, WmwlHost *h, uint64_t handle) {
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
        c->alive = 0;
        return 0;
    }
    wl_registry_add_listener(c->registry, &ct_registry_listener, c);
    ct_pump(c, 6);
    return c->alive;
}

static void ct_host_pump(WmwlHost *h, int rounds) {
    if (h == NULL || h->display == NULL || h->loop == NULL) return;
    for (int i = 0; i < rounds; i++) {
        wl_event_loop_dispatch(h->loop, 0);
        xwl_process_pending(h);
        wl_display_flush_clients(h->display);
    }
}

static void ct_close(CtClient *c) {
    if (c == NULL) return;
    if (c->display != NULL) {
        for (int i = 0; i < c->shm_count; i++) {
            CtShm *b = &c->shms[i];
            if (b->buffer != NULL) wl_buffer_destroy(b->buffer);
            if (b->data != NULL) munmap(b->data, b->size);
            b->buffer = NULL;
            b->data = NULL;
        }
        c->shm_count = 0;
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    ct_host_pump(c->host, 6);
}

/* Abrupt client disconnect (crash path): no destructors for client objects. */
static void ct_disconnect(CtClient *c) {
    if (c == NULL) return;
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    for (int i = 0; i < c->shm_count; i++) {
        CtShm *b = &c->shms[i];
        if (b->data != NULL) munmap(b->data, b->size);
        b->data = NULL;
        b->buffer = NULL;
    }
    c->shm_count = 0;
    c->alive = 0;
    ct_host_pump(c->host, 10);
}

static uint32_t ct_expect_event(WmwlHost *h, uint32_t kind) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) return 0u;
        if (ev.kind == kind) return ev.win;
    }
    return 0u;
}

static int ct_map_toplevel(CtClient *c, int32_t x, int32_t y, int32_t w, int32_t h,
                           uint8_t br, uint8_t bg, uint8_t bb) {
    if (c->compositor == NULL || c->xdg == NULL || c->shm == NULL) return 0;
    c->top_surface = wl_compositor_create_surface(c->compositor);
    c->top_xdg = xdg_wm_base_get_xdg_surface(c->xdg, c->top_surface);
    xdg_surface_add_listener(c->top_xdg, &ct_xs_listener, c);
    c->top_tl = xdg_surface_get_toplevel(c->top_xdg);
    xdg_toplevel_add_listener(c->top_tl, &ct_tl_listener, c);
    xdg_toplevel_set_title(c->top_tl, "cursor-test");
    wl_surface_commit(c->top_surface);
    ct_pump(c, 8);
    if (!c->alive) return 0;
    uint32_t win = ct_expect_event(c->host, WM_EVENT_MAP_REQUEST);
    if (win == 0u) return 0;
    if (!wmwl_configure(c->handle, win, x, y, w, h)) return 0;
    if (!wmwl_map(c->handle, win)) return 0;
    for (int i = 0; i < 8 && !c->xdg_configured; i++) ct_pump(c, 2);
    if (!c->xdg_configured) return 0;
    CtShm *bg_shm = ct_shm_create(c, w, h, WL_SHM_FORMAT_ARGB8888);
    if (bg_shm == NULL) return 0;
    ct_shm_fill(bg_shm, br, bg, bb, 255);
    wl_surface_attach(c->top_surface, bg_shm->buffer, 0, 0);
    wl_surface_damage(c->top_surface, 0, 0, w, h);
    wl_surface_commit(c->top_surface);
    ct_pump(c, 8);
    c->win = win;
    return c->alive;
}

static struct wl_pointer *ct_get_pointer(CtClient *c) {
    if (c->seat == NULL) return NULL;
    c->pointer = wl_seat_get_pointer(c->seat);
    if (c->pointer == NULL) return NULL;
    wl_pointer_add_listener(c->pointer, &ct_pointer_listener, c);
    ct_pump(c, 6);
    return c->pointer;
}

static struct wl_surface *ct_cursor_surface(CtClient *c, CtShm *shm,
                                            int32_t buffer_scale, int32_t buffer_transform) {
    struct wl_surface *s = wl_compositor_create_surface(c->compositor);
    if (s == NULL) return NULL;
    if (buffer_scale > 0) wl_surface_set_buffer_scale(s, buffer_scale);
    if (buffer_transform >= 0 && buffer_transform <= 7)
        wl_surface_set_buffer_transform(s, buffer_transform);
    wl_surface_attach(s, shm->buffer, 0, 0);
    wl_surface_damage(s, 0, 0, shm->w, shm->h);
    wl_surface_commit(s);
    return s;
}

static void ct_set_cursor(CtClient *c, struct wl_surface *surface, uint32_t serial,
                          int32_t hot_x, int32_t hot_y) {
    wl_pointer_set_cursor(c->pointer, serial, surface, hot_x, hot_y);
    ct_pump(c, 6);
}

static int ct_px_near(const uint8_t *px, int32_t width, int32_t x, int32_t y,
                      int r, int g, int b, int tol) {
    const uint8_t *p = px + ((size_t)y * (size_t)width + (size_t)x) * 4u;
    return abs((int)p[0] - r) <= tol && abs((int)p[1] - g) <= tol
        && abs((int)p[2] - b) <= tol;
}

static int32_t ct_capture(WmwlHost *h, uint8_t *px, int32_t w, int32_t ht) {
    return capture_scene_rgba(h, 0, 0, w, ht, px) ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Core protocol + pixels (serial, hotspot, alpha, hide, replace, transform,  */
/* buffer scale, commit timing, destroy fallback, disconnect)                 */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_client_cursor(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    uint8_t probe[4];
    if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) return -1;
    if (!wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1)) return 0;
    CtClient c;
    if (!ct_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    struct wl_surface *cs1 = NULL, *cs_alpha = NULL, *cs2 = NULL, *cs_rot = NULL, *cs_scale = NULL;
    uint8_t px[120 * 120 * 4];
    if (!ct_map_toplevel(&c, 0, 0, 120, 120, 0x20, 0x40, 0x60)) goto out;
    if (!wmwl_test_inject_pointer(handle, 50, 50, 0, 0)) goto out;
    if (ct_get_pointer(&c) == NULL || c.enter_serial == 0u) goto out;

    /* Cursor A: 4x4 RGBA quadrants, hotspot (1,1). */
    CtShm *shm1 = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm1 == NULL) goto out;
    ct_shm_quadrants(shm1);
    cs1 = ct_cursor_surface(&c, shm1, 1, 0);
    if (cs1 == NULL) goto out;
    ct_pump(&c, 4);

    /* Wrong (stale) serial must be ignored. */
    ct_set_cursor(&c, cs1, c.enter_serial ^ 0x55u, 1, 1);
    if (client_cursor_presentation(h) != 0) goto out;
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 0x20, 0x40, 0x60, 8)) goto out;

    /* Correct serial: drawn at pointer (50,50) - hotspot (1,1) = (49,49). */
    ct_set_cursor(&c, cs1, c.enter_serial, 1, 1);
    if (client_cursor_presentation(h) != 1) goto out;
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 51, 49, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 49, 51, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 51, 51, 255, 255, 255, 10)
        || !ct_px_near(px, 120, 48, 48, 0x20, 0x40, 0x60, 8)
        || !ct_px_near(px, 120, 53, 53, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: base cursor pixels/hotspot mismatch\n");
        goto out;
    }

    /* Negative hotspot clamps to (0,0): image starts at the pointer. */
    ct_set_cursor(&c, cs1, c.enter_serial, -9, -9);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 50, 50, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 52, 50, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 50, 52, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 52, 52, 255, 255, 255, 10)
        || !ct_px_near(px, 120, 49, 49, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: negative hotspot clamp mismatch\n");
        goto out;
    }

    /* Large hotspot clamps to (w-1,h-1)=(3,3): origin (47,47). */
    ct_set_cursor(&c, cs1, c.enter_serial, 1000, 1000);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 47, 47, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 49, 47, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 47, 49, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 49, 49, 255, 255, 255, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: large hotspot clamp mismatch\n");
        goto out;
    }

    /* Premultiplied ARGB alpha blending over the scene (ONE, 1-SRC_ALPHA). */
    CtShm *shm_alpha = ct_shm_create(&c, 2, 2, WL_SHM_FORMAT_ARGB8888);
    if (shm_alpha == NULL) goto out;
    for (int32_t y = 0; y < 2; y++)
        for (int32_t x = 0; x < 2; x++) ct_shm_put(shm_alpha, x, y, 128, 0, 0, 128);
    cs_alpha = ct_cursor_surface(&c, shm_alpha, 1, 0);
    if (cs_alpha == NULL) goto out;
    ct_set_cursor(&c, cs_alpha, c.enter_serial, 0, 0);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    /* src + dst*(1-a) with a=128/255: red ~144, green ~32, blue ~48. */
    if (!ct_px_near(px, 120, 50, 50, 144, 32, 48, 12)
        || !ct_px_near(px, 120, 51, 51, 144, 32, 48, 12)) {
        const uint8_t *p = px + ((size_t)50 * 120u + 50u) * 4u;
        fprintf(stderr, "instantwm[cursor-test]: alpha blend got %02x%02x%02x\n",
                p[0], p[1], p[2]);
        goto out;
    }

    /* XRGB cursor (opaque, no alpha channel) draws with alpha forced to 1. */
    CtShm *shm_xrgb = ct_shm_create(&c, 2, 2, WL_SHM_FORMAT_XRGB8888);
    if (shm_xrgb == NULL) goto out;
    ct_shm_fill(shm_xrgb, 0xF0, 0x10, 0x80, 0);
    struct wl_surface *cs_xrgb = ct_cursor_surface(&c, shm_xrgb, 1, 0);
    if (cs_xrgb == NULL) goto out;
    ct_set_cursor(&c, cs_xrgb, c.enter_serial, 0, 0);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 50, 50, 0xF0, 0x10, 0x80, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: XRGB cursor mismatch\n");
        goto out;
    }

    /* NULL surface hides the cursor completely (also over a WM shape). */
    wmwl_set_cursor(handle, 2u);
    ct_set_cursor(&c, NULL, c.enter_serial, 0, 0);
    if (client_cursor_presentation(h) != 2) {
        fprintf(stderr, "instantwm[cursor-test]: null cursor presentation=%d\n",
                client_cursor_presentation(h));
        goto out;
    }
    int32_t qw = 0, qh = 0;
    if (host_cursor_rgba(h, NULL, 0, &qw, &qh, NULL, NULL)) {
        fprintf(stderr, "instantwm[cursor-test]: hidden cursor exported an image\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 50, 50, 0x20, 0x40, 0x60, 8)
        || !ct_px_near(px, 120, 52, 52, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: hidden cursor still drawn\n");
        goto out;
    }

    /* WM/compositor shape remains stored while client cursor wins. */
    wmwl_set_cursor(handle, 4u);
    if (h->cursor_shape != 4u) goto out;
    ct_set_cursor(&c, cs1, c.enter_serial, 1, 1);
    if (h->cursor_shape != 4u || client_cursor_presentation(h) != 1) goto out;
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 255, 0, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: WM shape overwrote client cursor\n");
        goto out;
    }

    /* Replace with cursor B (yellow) and verify pixels update. */
    CtShm *shm2 = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm2 == NULL) goto out;
    ct_shm_fill(shm2, 255, 255, 0, 255);
    cs2 = ct_cursor_surface(&c, shm2, 1, 0);
    if (cs2 == NULL) goto out;
    ct_set_cursor(&c, cs2, c.enter_serial, 1, 1);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 255, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: replaced cursor pixels wrong\n");
        goto out;
    }

    /* Commit timing: attach new cyan buffer without commit -> old yellow stays. */
    CtShm *shm_cyan = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm_cyan == NULL) goto out;
    ct_shm_fill(shm_cyan, 0, 255, 255, 255);
    wl_surface_attach(cs2, shm_cyan->buffer, 0, 0);
    wl_surface_damage(cs2, 0, 0, 4, 4);
    ct_pump(&c, 4);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 255, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: uncommitted buffer shown early\n");
        goto out;
    }
    wl_surface_commit(cs2);
    ct_pump(&c, 4);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 0, 255, 255, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: committed buffer not shown\n");
        goto out;
    }

    /* Cursor surface buffer_transform=90 rotates the quadrant image. */
    CtShm *shm_rot = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm_rot == NULL) goto out;
    ct_shm_quadrants(shm_rot);
    cs_rot = ct_cursor_surface(&c, shm_rot, 1, 1);
    if (cs_rot == NULL) goto out;
    ct_set_cursor(&c, cs_rot, c.enter_serial, 1, 1);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    /* Transform 1 expected quadrants: TL=blue(2), TR=red(0), BL=white(3), BR=green(1). */
    if (!ct_px_near(px, 120, 49, 49, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 51, 49, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 49, 51, 255, 255, 255, 10)
        || !ct_px_near(px, 120, 51, 51, 0, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor buffer transform mismatch\n");
        goto out;
    }

    /* Cursor buffer_scale=2 halves logical size to 2x2; hotspot is logical. */
    CtShm *shm_scale = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm_scale == NULL) goto out;
    ct_shm_quadrants(shm_scale);
    cs_scale = ct_cursor_surface(&c, shm_scale, 2, 0);
    if (cs_scale == NULL) goto out;
    ct_set_cursor(&c, cs_scale, c.enter_serial, 1, 1);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 50, 49, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 49, 50, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 50, 50, 255, 255, 255, 10)
        || !ct_px_near(px, 120, 51, 49, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor buffer scale mismatch\n");
        goto out;
    }

    /* A cursor surface with no committed buffer hides the cursor until its
     * first commit; destroying the active surface falls back to the WM shape. */
    struct wl_surface *cs_nobuf = wl_compositor_create_surface(c.compositor);
    if (cs_nobuf == NULL) goto out;
    ct_set_cursor(&c, cs_nobuf, c.enter_serial, 1, 1);
    if (client_cursor_presentation(h) != 1) goto out;
    if (host_cursor_rgba(h, NULL, 0, &qw, &qh, NULL, NULL)) {
        fprintf(stderr, "instantwm[cursor-test]: bufferless cursor exported\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: bufferless cursor drawn\n");
        goto out;
    }
    CtShm *shm_late = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm_late == NULL) goto out;
    ct_shm_fill(shm_late, 0, 255, 0, 255);
    wl_surface_attach(cs_nobuf, shm_late->buffer, 0, 0);
    wl_surface_damage(cs_nobuf, 0, 0, 4, 4);
    wl_surface_commit(cs_nobuf);
    ct_pump(&c, 4);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 0, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: late cursor commit not drawn\n");
        goto out;
    }
    wl_surface_destroy(cs_nobuf);
    cs_nobuf = NULL;
    ct_pump(&c, 6);
    if (h->client_cursor_mode != 0 || h->client_cursor_surface != NULL
        || client_cursor_presentation(h) != 0) {
        fprintf(stderr, "instantwm[cursor-test]: destroy fallback state mismatch\n");
        goto out;
    }
    if (h->cursor_shape != 4u) goto out;
    if (!host_cursor_rgba(h, NULL, 0, &qw, &qh, NULL, NULL) || qw <= 0 || qh <= 0) {
        fprintf(stderr, "instantwm[cursor-test]: shape cursor fallback missing\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor still drawn after destroy\n");
        goto out;
    }

    /* Focus fallback: pointer leaving the client surface shows the shape
     * cursor (no client overlay); re-entering needs/sets the new enter serial. */
    ct_set_cursor(&c, cs_rot, c.enter_serial, 1, 1);
    if (client_cursor_presentation(h) != 1) goto out;
    if (!wmwl_test_inject_pointer(handle, 130, 130, 0, 0)) goto out;
    ct_pump(&c, 6);
    if (client_cursor_presentation(h) != 0) {
        fprintf(stderr, "instantwm[cursor-test]: client cursor stayed effective off-focus\n");
        goto out;
    }
    if (!wmwl_test_inject_pointer(handle, 50, 50, 0, 0)) goto out;
    ct_pump(&c, 6);
    if (c.enter_serial == 0u) goto out;
    ct_set_cursor(&c, cs_rot, c.enter_serial, 1, 1);
    if (client_cursor_presentation(h) != 1) goto out;
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 0, 0, 255, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: re-entered cursor not drawn\n");
        goto out;
    }

    /* Abrupt client disconnect restores the compositor shape fallback. */
    ct_set_cursor(&c, cs_rot, c.enter_serial, 1, 1);
    if (client_cursor_presentation(h) != 1) goto out;
    ct_disconnect(&c);
    if (h->client_cursor_mode != 0 || h->client_cursor_surface != NULL
        || client_cursor_presentation(h) != 0) {
        fprintf(stderr, "instantwm[cursor-test]: disconnect cleanup missing mode=%d surf=%p\n",
                h->client_cursor_mode, (void *)h->client_cursor_surface);
        goto out;
    }
    if (!host_cursor_rgba(h, NULL, 0, &qw, &qh, NULL, NULL) || qw <= 0 || qh <= 0) {
        fprintf(stderr, "instantwm[cursor-test]: disconnect shape fallback missing\n");
        goto out;
    }
    rc = 1;
out:
    ct_close(&c);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Output scale 2 projection: hotspot/logical cursor scaled to raw pixels     */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_client_cursor_projection(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    uint8_t probe[4];
    if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) return -1;
    if (!wmwl_apply_output_config(handle, 1, 200, 200, 60000, 0, 0, 0, 2)) return 0;
    CtClient c;
    if (!ct_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    uint8_t *px = malloc(200u * 200u * 4u);
    if (px == NULL) return 0;
    if (!ct_map_toplevel(&c, 0, 0, 100, 100, 0x20, 0x40, 0x60)) goto out;
    if (!wmwl_test_inject_pointer(handle, 30, 30, 0, 0)) goto out;
    if (ct_get_pointer(&c) == NULL || c.enter_serial == 0u) goto out;
    CtShm *shm = ct_shm_create(&c, 8, 8, WL_SHM_FORMAT_ARGB8888);
    if (shm == NULL) goto out;
    ct_shm_quadrants(shm);
    struct wl_surface *cs = ct_cursor_surface(&c, shm, 2, 0); /* logical 4x4 */
    if (cs == NULL) goto out;
    ct_set_cursor(&c, cs, c.enter_serial, 2, 2); /* logical origin (28,28) */
    if (!capture_scene_rgba(h, 0, 0, 200, 200, px)) { rc = -1; goto out; }
    /* Raw origin = logical (30-2)*2 = (56,56); logical 4x4 -> raw 8x8. */
    if (!ct_px_near(px, 200, 56, 56, 255, 0, 0, 10)
        || !ct_px_near(px, 200, 60, 56, 0, 255, 0, 10)
        || !ct_px_near(px, 200, 56, 60, 0, 0, 255, 10)
        || !ct_px_near(px, 200, 60, 60, 255, 255, 255, 10)
        || !ct_px_near(px, 200, 55, 55, 0x20, 0x40, 0x60, 8)
        || !ct_px_near(px, 200, 64, 64, 0x20, 0x40, 0x60, 8)) {
        const uint8_t *a = px + ((size_t)56 * 200u + 56u) * 4u;
        const uint8_t *b = px + ((size_t)60 * 200u + 60u) * 4u;
        fprintf(stderr, "instantwm[cursor-test]: scale2 cursor pixels %02x%02x%02x / %02x%02x%02x\n",
                a[0], a[1], a[2], b[0], b[1], b[2]);
        goto out;
    }
    rc = 1;
out:
    free(px);
    ct_close(&c);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Output transform 90 projection: cursor overlay follows wlrender projection */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_client_cursor_output_transform(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    uint8_t probe[4];
    if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) return -1;
    if (!wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 1, 1)) return 0;
    CtClient c;
    if (!ct_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    uint8_t px[120 * 120 * 4];
    if (!ct_map_toplevel(&c, 0, 0, 120, 120, 0x20, 0x40, 0x60)) goto out;
    if (!wmwl_test_inject_pointer(handle, 60, 60, 0, 0)) goto out;
    if (ct_get_pointer(&c) == NULL || c.enter_serial == 0u) goto out;
    CtShm *shm = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm == NULL) goto out;
    ct_shm_fill(shm, 255, 0, 255, 255); /* magenta */
    struct wl_surface *cs = ct_cursor_surface(&c, shm, 1, 0);
    if (cs == NULL) goto out;
    ct_set_cursor(&c, cs, c.enter_serial, 1, 1);
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    /* Logical cursor rect (59,59)-(63,63); map corners through the output
     * projection to find its raw framebuffer box. */
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    double xs[4] = { 59.0, 63.0, 59.0, 63.0 };
    double ys[4] = { 59.0, 59.0, 63.0, 63.0 };
    for (int i = 0; i < 4; i++) {
        double rx = 0.0, ry = 0.0;
        wmwl_output_logical_to_raw(h, xs[i], ys[i], &rx, &ry);
        if (rx < x0) x0 = rx;
        if (ry < y0) y0 = ry;
        if (rx > x1) x1 = rx;
        if (ry > y1) y1 = ry;
    }
    int32_t cx = (int32_t)((x0 + x1) / 2.0);
    int32_t cy = (int32_t)((y0 + y1) / 2.0);
    if (!ct_px_near(px, 120, cx, cy, 255, 0, 255, 10)) {
        const uint8_t *p = px + ((size_t)cy * 120u + (size_t)cx) * 4u;
        fprintf(stderr, "instantwm[cursor-test]: transform cursor center (%d,%d) got %02x%02x%02x\n",
                cx, cy, p[0], p[1], p[2]);
        goto out;
    }
    /* A pixel well outside the mapped cursor box stays background. */
    int32_t ox = (int32_t)x0 - 2, oy = (int32_t)y0 - 2;
    if (ox < 0) ox = 0;
    if (oy < 0) oy = 0;
    if (!ct_px_near(px, 120, ox, oy, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: transform cursor leaked outside box\n");
        goto out;
    }
    rc = 1;
out:
    ct_close(&c);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Surface role conflicts: set_cursor on a toplevel -> wl_pointer.role error; */
/* an existing cursor surface cannot later take the xdg_surface role.         */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_client_cursor_roles(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1)) return 0;
    int32_t rc = 0;

    /* Phase 1: toplevel surface passed to set_cursor must raise wl_pointer.role. */
    CtClient a;
    if (!ct_open(&a, h, handle)) return 0;
    if (!ct_map_toplevel(&a, 0, 0, 120, 120, 0x20, 0x40, 0x60)) goto out_a;
    if (!wmwl_test_inject_pointer(handle, 50, 50, 0, 0)) goto out_a;
    if (ct_get_pointer(&a) == NULL || a.enter_serial == 0u) goto out_a;
    wl_pointer_set_cursor(a.pointer, a.enter_serial, a.top_surface, 0, 0);
    ct_pump(&a, 6);
    if (a.alive) {
        fprintf(stderr, "instantwm[cursor-test]: role conflict did not error\n");
        goto out_a;
    }
    {
        const struct wl_interface *err_iface = NULL;
        uint32_t err_id = 0;
        uint32_t code = wl_display_get_protocol_error(a.display, &err_iface, &err_id);
        if (err_iface != &wl_pointer_interface || code != WL_POINTER_ERROR_ROLE) {
            fprintf(stderr, "instantwm[cursor-test]: wrong pointer role error iface=%p code=%u\n",
                    (const void *)err_iface, code);
            goto out_a;
        }
    }
    if (h->client_cursor_mode != 0 || client_cursor_presentation(h) != 0) {
        fprintf(stderr, "instantwm[cursor-test]: rejected role changed cursor state\n");
        goto out_a;
    }
    ct_disconnect(&a);

    /* Phase 2: cursor-role surface cannot acquire xdg_surface role. */
    CtClient b;
    if (!ct_open(&b, h, handle)) goto out_b;
    if (!ct_map_toplevel(&b, 0, 0, 120, 120, 0x20, 0x40, 0x60)) goto out_b;
    if (!wmwl_test_inject_pointer(handle, 50, 50, 0, 0)) goto out_b;
    if (ct_get_pointer(&b) == NULL || b.enter_serial == 0u) goto out_b;
    CtShm *shm = ct_shm_create(&b, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm == NULL) goto out_b;
    ct_shm_quadrants(shm);
    struct wl_surface *csurf = ct_cursor_surface(&b, shm, 1, 0);
    if (csurf == NULL) goto out_b;
    ct_set_cursor(&b, csurf, b.enter_serial, 1, 1);
    if (client_cursor_presentation(h) != 1) goto out_b;
    (void)xdg_wm_base_get_xdg_surface(b.xdg, csurf);
    ct_pump(&b, 6);
    if (b.alive) {
        fprintf(stderr, "instantwm[cursor-test]: cursor surface took xdg role\n");
        goto out_b;
    }
    {
        const struct wl_interface *err_iface = NULL;
        uint32_t err_id = 0;
        uint32_t code = wl_display_get_protocol_error(b.display, &err_iface, &err_id);
        if (err_iface != &xdg_wm_base_interface || code != XDG_WM_BASE_ERROR_ROLE) {
            fprintf(stderr, "instantwm[cursor-test]: wrong xdg role error iface=%p code=%u\n",
                    (const void *)err_iface, code);
            goto out_b;
        }
    }
    ct_disconnect(&b);
    if (h->client_cursor_mode != 0 || client_cursor_presentation(h) != 0) {
        fprintf(stderr, "instantwm[cursor-test]: disconnect after role error left cursor state\n");
        goto out_b;
    }
    rc = 1;
out_b:
    ct_close(&b);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return rc;
out_a:
    ct_close(&a);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Cursor export: host_cursor_rgba snapshot, ext-image-copy-capture cursor   */
/* session + paint_cursors, buffer_scale snapshot, null hide leave/re-enter  */
/* ------------------------------------------------------------------------- */

typedef struct CtCursorCapture {
    int enter, leave, position, hotspot;
    int32_t px, py, hx, hy;
} CtCursorCapture;

static void ct_cap_enter(void *d, struct ext_image_copy_capture_cursor_session_v1 *s) {
    (void)s; ((CtCursorCapture *)d)->enter++;
}
static void ct_cap_leave(void *d, struct ext_image_copy_capture_cursor_session_v1 *s) {
    (void)s; ((CtCursorCapture *)d)->leave++;
}
static void ct_cap_pos(void *d, struct ext_image_copy_capture_cursor_session_v1 *s,
                       int32_t x, int32_t y) {
    (void)s; CtCursorCapture *c = d; c->position++; c->px = x; c->py = y;
}
static void ct_cap_hotspot(void *d, struct ext_image_copy_capture_cursor_session_v1 *s,
                           int32_t x, int32_t y) {
    (void)s; CtCursorCapture *c = d; c->hotspot++; c->hx = x; c->hy = y;
}
static const struct ext_image_copy_capture_cursor_session_v1_listener ct_cap_cursor_listener = {
    .enter = ct_cap_enter, .leave = ct_cap_leave,
    .position = ct_cap_pos, .hotspot = ct_cap_hotspot,
};

typedef struct CtSession {
    int done, stopped, shm_format_events;
    uint32_t w, h, format;
} CtSession;

static void ct_ses_size(void *d, struct ext_image_copy_capture_session_v1 *s,
                        uint32_t w, uint32_t h) {
    (void)s; CtSession *st = d; st->w = w; st->h = h;
}
static void ct_ses_shm(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t fmt) {
    (void)s; CtSession *st = d; st->shm_format_events++; st->format = fmt;
}
static void ct_ses_dma_dev(void *d, struct ext_image_copy_capture_session_v1 *s,
                           struct wl_array *device) {
    (void)d; (void)s; (void)device;
}
static void ct_ses_dma_fmt(void *d, struct ext_image_copy_capture_session_v1 *s,
                           uint32_t fmt, struct wl_array *mods) {
    (void)d; (void)s; (void)fmt; (void)mods;
}
static void ct_ses_done(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)s; ((CtSession *)d)->done++;
}
static void ct_ses_stopped(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)s; ((CtSession *)d)->stopped++;
}
static const struct ext_image_copy_capture_session_v1_listener ct_session_listener = {
    .buffer_size = ct_ses_size, .shm_format = ct_ses_shm,
    .dmabuf_device = ct_ses_dma_dev, .dmabuf_format = ct_ses_dma_fmt,
    .done = ct_ses_done, .stopped = ct_ses_stopped,
};

typedef struct CtFrame {
    int ready, failed;
    uint32_t reason;
} CtFrame;

static void ct_fr_transform(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) {
    (void)d; (void)f; (void)t;
}
static void ct_fr_damage(void *d, struct ext_image_copy_capture_frame_v1 *f,
                         int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)d; (void)f; (void)x; (void)y; (void)w; (void)h;
}
static void ct_fr_time(void *d, struct ext_image_copy_capture_frame_v1 *f,
                       uint32_t a, uint32_t b, uint32_t c) {
    (void)d; (void)f; (void)a; (void)b; (void)c;
}
static void ct_fr_ready(void *d, struct ext_image_copy_capture_frame_v1 *f) {
    (void)f; ((CtFrame *)d)->ready++;
}
static void ct_fr_failed(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason) {
    (void)f; CtFrame *st = d; st->failed++; st->reason = reason;
}
static const struct ext_image_copy_capture_frame_v1_listener ct_frame_listener = {
    .transform = ct_fr_transform, .damage = ct_fr_damage,
    .presentation_time = ct_fr_time, .ready = ct_fr_ready, .failed = ct_fr_failed,
};

static int ct_capture_frame(CtClient *c, struct ext_image_copy_capture_session_v1 *ses,
                            CtShm *shm, uint32_t w, uint32_t ht) {
    struct ext_image_copy_capture_frame_v1 *frame =
        ext_image_copy_capture_session_v1_create_frame(ses);
    if (frame == NULL) return 0;
    CtFrame fs;
    memset(&fs, 0, sizeof fs);
    ext_image_copy_capture_frame_v1_add_listener(frame, &ct_frame_listener, &fs);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, shm->buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, (int32_t)w, (int32_t)ht);
    ext_image_copy_capture_frame_v1_capture(frame);
    ct_pump(c, 8);
    int ok = fs.ready == 1 && fs.failed == 0;
    if (!ok) fprintf(stderr, "instantwm[cursor-test]: capture frame failed reason=%u ready=%d\n",
                     fs.reason, fs.ready);
    ext_image_copy_capture_frame_v1_destroy(frame);
    return ok;
}

int32_t wmwl_test_client_cursor_export(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    uint8_t probe[4];
    if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) return -1;
    if (!wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1)) return 0;
    CtClient c;
    if (!ct_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_output_image_capture_source_manager_v1 *osrc_mgr = NULL;
    struct ext_image_capture_source_v1 *src = NULL;
    struct ext_image_copy_capture_cursor_session_v1 *cs = NULL;
    struct ext_image_copy_capture_session_v1 *cursor_ses = NULL;
    struct ext_image_copy_capture_session_v1 *paint_ses = NULL;
    uint8_t rgba[4 * 4 * 4];
    if (!ct_map_toplevel(&c, 0, 0, 120, 120, 0x20, 0x40, 0x60)) goto out;
    if (!wmwl_test_inject_pointer(handle, 50, 50, 0, 0)) goto out;
    if (ct_get_pointer(&c) == NULL || c.enter_serial == 0u) goto out;

    CtShm *shm = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm == NULL) goto out;
    ct_shm_quadrants(shm);
    struct wl_surface *csurf = ct_cursor_surface(&c, shm, 1, 0);
    if (csurf == NULL) goto out;
    ct_set_cursor(&c, csurf, c.enter_serial, 1, 2);

    int32_t ew = 0, eh = 0, ehx = 0, ehy = 0;
    if (!host_cursor_rgba(h, NULL, 0, &ew, &eh, &ehx, &ehy)
        || ew != 4 || eh != 4 || ehx != 1 || ehy != 2) {
        fprintf(stderr, "instantwm[cursor-test]: export query %dx%d hot %d,%d\n",
                ew, eh, ehx, ehy);
        goto out;
    }
    if (!host_cursor_rgba(h, rgba, sizeof rgba, &ew, &eh, &ehx, &ehy)) goto out;
    if (!(rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 0 && rgba[3] == 255)
        || !(rgba[(0u * 4u + 3u) * 4u + 1] == 255)) {
        fprintf(stderr, "instantwm[cursor-test]: export RGBA pixels wrong\n");
        goto out;
    }

    mgr = ct_bind(&c, "ext_image_copy_capture_manager_v1",
                  &ext_image_copy_capture_manager_v1_interface, 1);
    osrc_mgr = ct_bind(&c, "ext_output_image_capture_source_manager_v1",
                       &ext_output_image_capture_source_manager_v1_interface, 1);
    if (mgr == NULL || osrc_mgr == NULL || c.output == NULL) goto out;
    src = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src == NULL) goto out;
    cs = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(mgr, src, c.pointer);
    if (cs == NULL) goto out;
    CtCursorCapture cc;
    memset(&cc, 0, sizeof cc);
    ext_image_copy_capture_cursor_session_v1_add_listener(cs, &ct_cap_cursor_listener, &cc);
    ct_pump(&c, 6);
    if (cc.enter < 1 || cc.position < 1 || cc.hotspot < 1
        || cc.px != 50 || cc.py != 50 || cc.hx != 1 || cc.hy != 2) {
        fprintf(stderr, "instantwm[cursor-test]: cursor session enter=%d pos=%d,%d hot=%d,%d\n",
                cc.enter, cc.px, cc.py, cc.hx, cc.hy);
        goto out;
    }
    cursor_ses = ext_image_copy_capture_cursor_session_v1_get_capture_session(cs);
    if (cursor_ses == NULL) goto out;
    CtSession cur_ss;
    memset(&cur_ss, 0, sizeof cur_ss);
    ext_image_copy_capture_session_v1_add_listener(cursor_ses, &ct_session_listener, &cur_ss);
    ct_pump(&c, 6);
    if (!cur_ss.done || cur_ss.w != 4u || cur_ss.h != 4u
        || cur_ss.format != WL_SHM_FORMAT_ARGB8888) {
        fprintf(stderr, "instantwm[cursor-test]: cursor constraints %ux%u fmt=%u done=%d\n",
                cur_ss.w, cur_ss.h, cur_ss.format, cur_ss.done);
        goto out;
    }
    CtShm *cap_shm = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (cap_shm == NULL) goto out;
    if (!ct_capture_frame(&c, cursor_ses, cap_shm, 4, 4)) goto out;
    if (!(cap_shm->data[2] > 200 && cap_shm->data[0] < 60 && cap_shm->data[3] > 200)) {
        const uint8_t *p = cap_shm->data;
        fprintf(stderr, "instantwm[cursor-test]: exported cursor pixel %02x%02x%02x%02x\n",
                p[0], p[1], p[2], p[3]);
        goto out;
    }

    /* Explicit null hide emits cursor-session leave and clears the export. */
    int leaves = cc.leave;
    ct_set_cursor(&c, NULL, c.enter_serial, 0, 0);
    if (cc.leave <= leaves) {
        fprintf(stderr, "instantwm[cursor-test]: hidden cursor did not leave capture\n");
        goto out;
    }
    if (host_cursor_rgba(h, NULL, 0, &ew, &eh, NULL, NULL)) goto out;
    int enters = cc.enter;
    ct_set_cursor(&c, csurf, c.enter_serial, 1, 2);
    if (cc.enter <= enters) {
        fprintf(stderr, "instantwm[cursor-test]: re-shown cursor did not enter capture\n");
        goto out;
    }

    /* Output capture with paint_cursors: client cursor overlay is already in
     * the scene readback, so it must appear exactly once at pointer-hotspot. */
    paint_ses = ext_image_copy_capture_manager_v1_create_session(
        mgr, src, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS);
    if (paint_ses == NULL) goto out;
    CtSession paint_ss;
    memset(&paint_ss, 0, sizeof paint_ss);
    ext_image_copy_capture_session_v1_add_listener(paint_ses, &ct_session_listener, &paint_ss);
    ct_pump(&c, 6);
    if (!paint_ss.done || paint_ss.w != 120u || paint_ss.h != 120u
        || paint_ss.format != WL_SHM_FORMAT_XRGB8888) {
        fprintf(stderr, "instantwm[cursor-test]: paint constraints %ux%u fmt=%u\n",
                paint_ss.w, paint_ss.h, paint_ss.format);
        goto out;
    }
    CtShm *paint_shm = ct_shm_create(&c, 120, 120, WL_SHM_FORMAT_XRGB8888);
    if (paint_shm == NULL) goto out;
    if (!ct_capture_frame(&c, paint_ses, paint_shm, 120, 120)) goto out;
    /* Origin (50-1, 50-2) = (49,48); shm memory is BGRX. */
    const uint8_t *cp = paint_shm->data + ((size_t)48 * 120u + 49u) * 4u;
    const uint8_t *bp = paint_shm->data + ((size_t)48 * 120u + 45u) * 4u;
    if (!(cp[2] > 200 && cp[0] < 60 && cp[1] < 60)
        || !(abs((int)bp[2] - 0x20) < 10 && abs((int)bp[1] - 0x40) < 10
             && abs((int)bp[0] - 0x60) < 10)) {
        fprintf(stderr, "instantwm[cursor-test]: paint cursor got %02x%02x%02x bg %02x%02x%02x\n",
                cp[0], cp[1], cp[2], bp[0], bp[1], bp[2]);
        goto out;
    }

    /* buffer_scale=2 exports a logical 2x2 cursor snapshot + logical hotspot. */
    CtShm *shm_scaled = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (shm_scaled == NULL) goto out;
    ct_shm_quadrants(shm_scaled);
    struct wl_surface *csurf_scaled = ct_cursor_surface(&c, shm_scaled, 2, 0);
    if (csurf_scaled == NULL) goto out;
    ct_set_cursor(&c, csurf_scaled, c.enter_serial, 1, 1);
    if (!host_cursor_rgba(h, NULL, 0, &ew, &eh, &ehx, &ehy)
        || ew != 2 || eh != 2 || ehx != 1 || ehy != 1) {
        fprintf(stderr, "instantwm[cursor-test]: scaled export query %dx%d hot %d,%d\n",
                ew, eh, ehx, ehy);
        goto out;
    }
    uint8_t rgba2[2 * 2 * 4];
    if (!host_cursor_rgba(h, rgba2, sizeof rgba2, &ew, &eh, &ehx, &ehy)) goto out;
    /* Snapshot logical pixels sample buffer (1,1)=red, (3,1)=green,
     * (1,3)=blue, (3,3)=white. */
    if (!(rgba2[0] == 255 && rgba2[1] == 0 && rgba2[2] == 0)
        || !(rgba2[4] == 0 && rgba2[5] == 255 && rgba2[6] == 0)
        || !(rgba2[8] == 0 && rgba2[9] == 0 && rgba2[10] == 255)
        || !(rgba2[12] == 255 && rgba2[13] == 255 && rgba2[14] == 255)) {
        fprintf(stderr, "instantwm[cursor-test]: scaled export pixels wrong\n");
        goto out;
    }
    rc = 1;
out:
    if (paint_ses != NULL) ext_image_copy_capture_session_v1_destroy(paint_ses);
    if (cursor_ses != NULL) ext_image_copy_capture_session_v1_destroy(cursor_ses);
    if (cs != NULL) ext_image_copy_capture_cursor_session_v1_destroy(cs);
    if (src != NULL) ext_image_capture_source_v1_destroy(src);
    if (osrc_mgr != NULL) ext_output_image_capture_source_manager_v1_destroy(osrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    ct_close(&c);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* wl_surface.attach x/y hotspot decrement on a client cursor surface         */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_client_cursor_attach_offset(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    uint8_t probe[4];
    if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) return -1;
    if (!wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1)) return 0;
    CtClient c;
    if (!ct_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    uint8_t px[120 * 120 * 4];
    if (!ct_map_toplevel(&c, 0, 0, 120, 120, 0x20, 0x40, 0x60)) goto out;
    if (!wmwl_test_inject_pointer(handle, 50, 50, 0, 0)) goto out;
    if (ct_get_pointer(&c) == NULL || c.enter_serial == 0u) goto out;

    CtShm *base = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (base == NULL) goto out;
    ct_shm_quadrants(base);
    struct wl_surface *cs = ct_cursor_surface(&c, base, 1, 0);
    if (cs == NULL) goto out;
    ct_set_cursor(&c, cs, c.enter_serial, 3, 3);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 47, 47, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 49, 49, 255, 255, 255, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: base attach-offset hotspot setup wrong\n");
        goto out;
    }

    /* Attach a new buffer at (1,2): hotspot (3,3) decrements to (2,1), so the
     * image origin moves from (47,47) to (48,49). */
    CtShm *yellow = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (yellow == NULL) goto out;
    ct_shm_fill(yellow, 255, 255, 0, 255);
    wl_surface_attach(cs, yellow->buffer, 1, 2);
    wl_surface_damage(cs, 0, 0, 4, 4);
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 48, 49, 255, 255, 0, 10)
        || !ct_px_near(px, 120, 51, 52, 255, 255, 0, 10)
        || !ct_px_near(px, 120, 47, 49, 0x20, 0x40, 0x60, 8)
        || !ct_px_near(px, 120, 52, 49, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: attach x/y hotspot decrement wrong\n");
        goto out;
    }
    int32_t ew = 0, eh = 0, ehx = 0, ehy = 0;
    if (!host_cursor_rgba(h, NULL, 0, &ew, &eh, &ehx, &ehy)
        || ew != 4 || eh != 4 || ehx != 2 || ehy != 1) {
        fprintf(stderr, "instantwm[cursor-test]: attach x/y exported hotspot %d,%d size %dx%d\n",
                ehx, ehy, ew, eh);
        goto out;
    }

    /* A second attach offset (0,1) accumulates the decrement: hotspot (2,0). */
    CtShm *green = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (green == NULL) goto out;
    ct_shm_fill(green, 0, 255, 0, 255);
    wl_surface_attach(cs, green->buffer, 0, 1);
    wl_surface_damage(cs, 0, 0, 4, 4);
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 48, 50, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 51, 53, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 47, 50, 0x20, 0x40, 0x60, 8)
        || !host_cursor_rgba(h, NULL, 0, &ew, &eh, &ehx, &ehy)
        || ew != 4 || eh != 4 || ehx != 2 || ehy != 0) {
        fprintf(stderr, "instantwm[cursor-test]: accumulated attach offset wrong (%d,%d)\n",
                ehx, ehy);
        goto out;
    }

    /* A fresh set_cursor on the same surface resets the hotspot before the
     * next commit (no further offset request). */
    ct_set_cursor(&c, cs, c.enter_serial, 3, 3);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 47, 47, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 50, 50, 0, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: set_cursor reset hotspot wrong\n");
        goto out;
    }

    /* Large offset drives the hotspot negative; rendering/hotspot clamp to
     * the leading edge exactly like the existing hotspot clamp tests. */
    CtShm *blue = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (blue == NULL) goto out;
    ct_shm_fill(blue, 0, 0, 255, 255);
    wl_surface_attach(cs, blue->buffer, 4, 4);
    wl_surface_damage(cs, 0, 0, 4, 4);
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 50, 50, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 53, 53, 0, 0, 255, 10)
        || !host_cursor_rgba(h, NULL, 0, &ew, &eh, &ehx, &ehy)
        || ehx != 0 || ehy != 0) {
        fprintf(stderr, "instantwm[cursor-test]: negative attach-offset hotspot clamp wrong\n");
        goto out;
    }
    rc = 1;
out:
    ct_close(&c);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Cursor surface subsurface tree: offsets, sync, stacking and export         */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_client_cursor_subsurface(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    uint8_t probe[4];
    if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) return -1;
    if (!wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1)) return 0;
    CtClient c;
    if (!ct_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    uint8_t px[120 * 120 * 4];
    if (!ct_map_toplevel(&c, 0, 0, 120, 120, 0x20, 0x40, 0x60)) goto out;
    if (!wmwl_test_inject_pointer(handle, 50, 50, 0, 0)) goto out;
    if (ct_get_pointer(&c) == NULL || c.enter_serial == 0u) goto out;
    if (c.subcompositor == NULL) goto out;

    CtShm *main_shm = ct_shm_create(&c, 8, 8, WL_SHM_FORMAT_ARGB8888);
    if (main_shm == NULL) goto out;
    ct_shm_fill(main_shm, 255, 0, 0, 255);
    struct wl_surface *cs = ct_cursor_surface(&c, main_shm, 1, 0);
    if (cs == NULL) goto out;
    ct_set_cursor(&c, cs, c.enter_serial, 0, 0);
    if (!ct_capture(h, px, 120, 120) || !ct_px_near(px, 120, 55, 55, 255, 0, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor tree base wrong\n");
        goto out;
    }

    /* Child A at (4,0): synchronized commit is invisible until the cursor
     * surface itself commits, then renders at the parent-relative offset. */
    struct wl_surface *ca = wl_compositor_create_surface(c.compositor);
    struct wl_subsurface *sa = wl_subcompositor_get_subsurface(c.subcompositor, ca, cs);
    if (ca == NULL || sa == NULL) goto out;
    wl_subsurface_set_position(sa, 4, 0);
    CtShm *ga = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (ga == NULL) goto out;
    ct_shm_fill(ga, 0, 255, 0, 255);
    wl_surface_attach(ca, ga->buffer, 0, 0);
    wl_surface_damage(ca, 0, 0, 4, 4);
    wl_surface_commit(ca);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120) || !ct_px_near(px, 120, 55, 51, 255, 0, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor subsurface committed before parent\n");
        goto out;
    }
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 55, 51, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 53, 51, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 58, 51, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor subsurface offset/placement wrong\n");
        goto out;
    }
    int32_t ew = 0, eh = 0, ehx = 0, ehy = 0;
    uint8_t exp[8 * 8 * 4];
    if (!host_cursor_rgba(h, exp, sizeof exp, &ew, &eh, &ehx, &ehy)
        || ew != 8 || eh != 8 || ehx != 0 || ehy != 0
        || !(exp[((size_t)1 * 8u + 5u) * 4u + 1u] > 200u)
        || !(exp[((size_t)1 * 8u + 0u) * 4u + 0u] > 200u)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor tree export wrong %dx%d\n", ew, eh);
        goto out;
    }

    /* Child B at (4,2) overlaps A; default stacking puts B above A. */
    struct wl_surface *cb = wl_compositor_create_surface(c.compositor);
    struct wl_subsurface *sb = wl_subcompositor_get_subsurface(c.subcompositor, cb, cs);
    if (cb == NULL || sb == NULL) goto out;
    wl_subsurface_set_position(sb, 4, 2);
    CtShm *gb = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (gb == NULL) goto out;
    ct_shm_fill(gb, 255, 255, 0, 255);
    wl_surface_attach(cb, gb->buffer, 0, 0);
    wl_surface_damage(cb, 0, 0, 4, 4);
    wl_surface_commit(cb);
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 55, 51, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 55, 53, 255, 255, 0, 10)
        || !ct_px_near(px, 120, 55, 54, 255, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor sibling default stacking wrong\n");
        goto out;
    }

    /* place_below(B, A) brings A back on top of the overlap. */
    wl_subsurface_place_below(sb, ca);
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 55, 53, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 55, 54, 255, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor sibling restack wrong\n");
        goto out;
    }

    /* Synchronized child buffer update waits for the cursor parent commit. */
    CtShm *blue = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (blue == NULL) goto out;
    ct_shm_fill(blue, 0, 0, 255, 255);
    wl_surface_attach(ca, blue->buffer, 0, 0);
    wl_surface_damage(ca, 0, 0, 4, 4);
    wl_surface_commit(ca);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120) || !ct_px_near(px, 120, 55, 53, 0, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor child sync commit visible early\n");
        goto out;
    }
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 55, 53, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 55, 54, 255, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: cursor child sync commit not applied\n");
        goto out;
    }

    wl_subsurface_destroy(sa);
    wl_subsurface_destroy(sb);
    wl_surface_destroy(ca);
    wl_surface_destroy(cb);
    ct_pump(&c, 4);
    rc = 1;
out:
    ct_close(&c);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return rc;
}
