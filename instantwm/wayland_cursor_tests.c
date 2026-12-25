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
#include "linux-dmabuf-v1-client-protocol.h"
#include "single-pixel-buffer-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include <drm_fourcc.h>
#include <sys/ioctl.h>
#include <linux/udmabuf.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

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
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct wp_viewporter *viewporter;
    struct wp_single_pixel_buffer_manager_v1 *single_pixel;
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
        if (c->dmabuf != NULL) zwp_linux_dmabuf_v1_destroy(c->dmabuf);
        if (c->viewporter != NULL) wp_viewporter_destroy(c->viewporter);
        if (c->single_pixel != NULL) wp_single_pixel_buffer_manager_v1_destroy(c->single_pixel);
        c->dmabuf = NULL;
        c->viewporter = NULL;
        c->single_pixel = NULL;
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

/* --- dmabuf cursor test helpers ------------------------------------------- */

typedef struct CtDma {
    struct wl_buffer *buffer;
    uint8_t *map;
    size_t map_size;
    uint32_t format;
    uint32_t stride;
    int32_t w, h;
    int ri, gi, bi, ai;
    int has_alpha;
    int dmafd, memfd, ufd, card_fd;
    uint32_t dumb_handle;
    int have_dumb;
} CtDma;

static void ct_dma_init(CtDma *d) {
    memset(d, 0, sizeof *d);
    d->dmafd = d->memfd = d->ufd = d->card_fd = -1;
}

static int ct_dma_channels(uint32_t format, int *ri, int *gi, int *bi, int *ai,
                           int *has_alpha) {
    switch (format) {
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
        *ri = 2; *gi = 1; *bi = 0; *ai = 3;
        *has_alpha = format == DRM_FORMAT_ARGB8888;
        return 1;
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_XBGR8888:
        *ri = 0; *gi = 1; *bi = 2; *ai = 3;
        *has_alpha = format == DRM_FORMAT_ABGR8888;
        return 1;
    case DRM_FORMAT_RGBA8888:
    case DRM_FORMAT_RGBX8888:
        *ri = 3; *gi = 2; *bi = 1; *ai = 0;
        *has_alpha = format == DRM_FORMAT_RGBA8888;
        return 1;
    case DRM_FORMAT_BGRA8888:
    case DRM_FORMAT_BGRX8888:
        *ri = 1; *gi = 2; *bi = 3; *ai = 0;
        *has_alpha = format == DRM_FORMAT_BGRA8888;
        return 1;
    default:
        return 0;
    }
}

static int ct_dma_alloc(CtDma *d, int32_t w, int32_t h) {
    ct_dma_init(d);
    d->w = w;
    d->h = h;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    size_t aligned = (size + 4095u) & ~(size_t)4095u;
    d->ufd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (d->ufd >= 0) {
        d->memfd = memfd_create("instantwm-cursor-dmabuf", MFD_CLOEXEC);
        if (d->memfd >= 0 && ftruncate(d->memfd, (off_t)aligned) == 0) {
            d->map = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, d->memfd, 0);
            if (d->map != MAP_FAILED) {
                struct udmabuf_create create;
                memset(&create, 0, sizeof create);
                create.memfd = (uint32_t)d->memfd;
                create.flags = UDMABUF_FLAGS_CLOEXEC;
                create.offset = 0;
                create.size = aligned;
                d->dmafd = (int)ioctl(d->ufd, UDMABUF_CREATE, &create);
                if (d->dmafd >= 0) {
                    d->map_size = aligned;
                    d->stride = (uint32_t)stride;
                    memset(d->map, 0, aligned);
                    return 1;
                }
                munmap(d->map, aligned);
                d->map = NULL;
            }
        }
        if (d->memfd >= 0) { close(d->memfd); d->memfd = -1; }
        close(d->ufd);
        d->ufd = -1;
    }
    /* Fallback: DRM dumb buffer exported as a dma-buf (video-group access). */
    d->card_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (d->card_fd < 0) return 0;
    struct drm_mode_create_dumb creq;
    memset(&creq, 0, sizeof creq);
    creq.width = (uint32_t)w;
    creq.height = (uint32_t)h;
    creq.bpp = 32;
    if (ioctl(d->card_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) != 0) goto fail;
    d->dumb_handle = creq.handle;
    d->have_dumb = 1;
    d->stride = creq.pitch;
    d->map_size = creq.size;
    if (drmPrimeHandleToFD(d->card_fd, creq.handle, DRM_CLOEXEC, &d->dmafd) != 0
        || d->dmafd < 0) goto fail;
    struct drm_mode_map_dumb mreq;
    memset(&mreq, 0, sizeof mreq);
    mreq.handle = creq.handle;
    if (ioctl(d->card_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) != 0) goto fail;
    d->map = mmap(NULL, d->map_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                  d->card_fd, (off_t)mreq.offset);
    if (d->map == MAP_FAILED) { d->map = NULL; goto fail; }
    memset(d->map, 0, d->map_size);
    return 1;
fail:
    if (d->map != NULL) { munmap(d->map, d->map_size); d->map = NULL; }
    if (d->dmafd >= 0) { close(d->dmafd); d->dmafd = -1; }
    if (d->have_dumb) {
        struct drm_mode_destroy_dumb dreq;
        memset(&dreq, 0, sizeof dreq);
        dreq.handle = d->dumb_handle;
        (void)ioctl(d->card_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        d->have_dumb = 0;
    }
    if (d->card_fd >= 0) { close(d->card_fd); d->card_fd = -1; }
    return 0;
}

static void ct_dma_drop_buffer(CtDma *d) {
    if (d == NULL || d->buffer == NULL) return;
    wl_buffer_destroy(d->buffer);
    d->buffer = NULL;
}

static void ct_dma_release(CtDma *d) {
    if (d == NULL) return;
    ct_dma_drop_buffer(d);
    if (d->map != NULL) {
        munmap(d->map, d->map_size);
        d->map = NULL;
    }
    if (d->dmafd >= 0) { close(d->dmafd); d->dmafd = -1; }
    if (d->memfd >= 0) { close(d->memfd); d->memfd = -1; }
    if (d->ufd >= 0) { close(d->ufd); d->ufd = -1; }
    if (d->have_dumb && d->card_fd >= 0) {
        struct drm_mode_destroy_dumb dreq;
        memset(&dreq, 0, sizeof dreq);
        dreq.handle = d->dumb_handle;
        (void)ioctl(d->card_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        d->have_dumb = 0;
    }
    if (d->card_fd >= 0) { close(d->card_fd); d->card_fd = -1; }
}

static void ct_dma_params_created(void *data, struct zwp_linux_buffer_params_v1 *p,
                                  struct wl_buffer *b) {
    (void)data; (void)p; (void)b;
}
static void ct_dma_params_failed(void *data, struct zwp_linux_buffer_params_v1 *p) {
    (void)p;
    int *failed = data;
    if (failed != NULL) *failed = 1;
}
static const struct zwp_linux_buffer_params_v1_listener ct_dma_params_listener = {
    .created = ct_dma_params_created, .failed = ct_dma_params_failed,
};

static int ct_dma_try_format(CtClient *c, CtDma *d, uint32_t format, uint64_t modifier) {
    if (c->dmabuf == NULL) {
        c->dmabuf = ct_bind(c, "zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, 4);
        if (c->dmabuf == NULL) return 0;
    }
    struct zwp_linux_buffer_params_v1 *params =
        zwp_linux_dmabuf_v1_create_params(c->dmabuf);
    if (params == NULL) return 0;
    int failed = 0;
    zwp_linux_buffer_params_v1_add_listener(params, &ct_dma_params_listener, &failed);
    zwp_linux_buffer_params_v1_add(params, d->dmafd, 0, 0, d->stride,
                                   (uint32_t)(modifier >> 32),
                                   (uint32_t)(modifier & 0xFFFFFFFFu));
    struct wl_buffer *buf = zwp_linux_buffer_params_v1_create_immed(
        params, d->w, d->h, format, 0);
    ct_pump(c, 6);
    zwp_linux_buffer_params_v1_destroy(params);
    if (buf == NULL || failed) {
        if (buf != NULL) wl_buffer_destroy(buf);
        return 0;
    }
    d->buffer = buf;
    d->format = format;
    return 1;
}

static int ct_dma_create(CtClient *c, CtDma *d, int32_t w, int32_t h) {
    if (!ct_dma_alloc(d, w, h)) return 0;
    static const uint32_t formats[] = {
        DRM_FORMAT_ARGB8888, DRM_FORMAT_ABGR8888,
        DRM_FORMAT_RGBA8888, DRM_FORMAT_BGRA8888,
    };
    for (size_t i = 0; i < sizeof formats / sizeof formats[0]; i++) {
        int ri = 0, gi = 0, bi = 0, ai = 0, has_alpha = 0;
        if (!ct_dma_channels(formats[i], &ri, &gi, &bi, &ai, &has_alpha)) continue;
        if (!ct_dma_try_format(c, d, formats[i], DRM_FORMAT_MOD_LINEAR)) continue;
        d->ri = ri; d->gi = gi; d->bi = bi; d->ai = ai;
        d->has_alpha = has_alpha;
        return 1;
    }
    ct_dma_release(d);
    return 0;
}

static void ct_dma_put(CtDma *d, int32_t x, int32_t y,
                       uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint8_t *p = d->map + (size_t)y * (size_t)d->stride + (size_t)x * 4u;
    p[d->ri] = r;
    p[d->gi] = g;
    p[d->bi] = b;
    p[d->ai] = a;
}

static void ct_dma_fill(CtDma *d, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    for (int32_t y = 0; y < d->h; y++)
        for (int32_t x = 0; x < d->w; x++) ct_dma_put(d, x, y, r, g, b, a);
}

static void ct_dma_quadrants(CtDma *d) {
    for (int32_t y = 0; y < d->h; y++) {
        for (int32_t x = 0; x < d->w; x++) {
            if (x < d->w / 2 && y < d->h / 2) ct_dma_put(d, x, y, 255, 0, 0, 255);
            else if (x >= d->w / 2 && y < d->h / 2) ct_dma_put(d, x, y, 0, 255, 0, 255);
            else if (x < d->w / 2 && y >= d->h / 2) ct_dma_put(d, x, y, 0, 0, 255, 255);
            else ct_dma_put(d, x, y, 255, 255, 255, 255);
        }
    }
}

static int ct_dma_px_near(CtDma *d, int32_t x, int32_t y,
                          int r, int g, int b, int a, int tol) {
    const uint8_t *p = d->map + (size_t)y * (size_t)d->stride + (size_t)x * 4u;
    return abs((int)p[d->ri] - r) <= tol && abs((int)p[d->gi] - g) <= tol
        && abs((int)p[d->bi] - b) <= tol && abs((int)p[d->ai] - a) <= tol;
}

static int ct_rgba_px_near(const uint8_t *px, int32_t width, int32_t x, int32_t y,
                           int r, int g, int b, int a, int tol) {
    const uint8_t *p = px + ((size_t)y * (size_t)width + (size_t)x) * 4u;
    return abs((int)p[0] - r) <= tol && abs((int)p[1] - g) <= tol
        && abs((int)p[2] - b) <= tol && abs((int)p[3] - a) <= tol;
}

static int ct_shm_px_near(CtShm *s, int32_t x, int32_t y,
                          int r, int g, int b, int a, int tol) {
    const uint8_t *p = s->data + ((size_t)y * (size_t)s->w + (size_t)x) * 4u;
    return abs((int)p[2] - r) <= tol && abs((int)p[1] - g) <= tol
        && abs((int)p[0] - b) <= tol && abs((int)p[3] - a) <= tol;
}

static struct wl_surface *ct_cursor_surface_buffer(CtClient *c, struct wl_buffer *buf,
                                                   int32_t bw, int32_t bh,
                                                   int32_t buffer_scale,
                                                   int32_t buffer_transform) {
    struct wl_surface *s = wl_compositor_create_surface(c->compositor);
    if (s == NULL) return NULL;
    if (buffer_scale > 0) wl_surface_set_buffer_scale(s, buffer_scale);
    if (buffer_transform >= 0 && buffer_transform <= 7)
        wl_surface_set_buffer_transform(s, buffer_transform);
    wl_surface_attach(s, buf, 0, 0);
    wl_surface_damage(s, 0, 0, bw, bh);
    wl_surface_commit(s);
    return s;
}

static int ct_count_dmabuf_buffers(WmwlHost *h) {
    int n = 0;
    WmwlBuffer *b;
    wl_list_for_each(b, &h->buffers, link) {
        if (b->kind == WM_BUF_DMABUF) n++;
    }
    return n;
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

    /* A hide request made during a move takes effect when the move ends. */
    wmwl_set_cursor(handle, 2u);
    ct_set_cursor(&c, NULL, c.enter_serial, 0, 0);
    if (client_cursor_presentation(h) != 0 || h->cursor_shape != 2u) goto out;
    wmwl_set_cursor(handle, 0u);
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

    /* Resizing masks a new surface request until release or cancellation. */
    wmwl_set_cursor(handle, 4u);
    if (h->cursor_shape != 4u) goto out;
    ct_set_cursor(&c, cs1, c.enter_serial, 1, 1);
    if (h->cursor_shape != 4u || client_cursor_presentation(h) != 0) goto out;
    wmwl_set_cursor(handle, 0u);
    if (client_cursor_presentation(h) != 1) goto out;
    if (!ct_capture(h, px, 120, 120)) { rc = -1; goto out; }
    if (!ct_px_near(px, 120, 49, 49, 255, 0, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: WM shape overwrote client cursor\n");
        goto out;
    }

    if (!capture_scene_with_cursor(h, 0, 0, 120, 120, px, CURSOR_PASS_NONE) ||
        !ct_px_near(px, 120, 49, 49, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: clean capture included a client cursor\n");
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
    if (h->cursor_shape != 0u) goto out;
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

static int ct_capture_frame_buf(CtClient *c, struct ext_image_copy_capture_session_v1 *ses,
                                struct wl_buffer *buffer, uint32_t w, uint32_t ht) {
    struct ext_image_copy_capture_frame_v1 *frame =
        ext_image_copy_capture_session_v1_create_frame(ses);
    if (frame == NULL) return 0;
    CtFrame fs;
    memset(&fs, 0, sizeof fs);
    ext_image_copy_capture_frame_v1_add_listener(frame, &ct_frame_listener, &fs);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, (int32_t)w, (int32_t)ht);
    ext_image_copy_capture_frame_v1_capture(frame);
    ct_pump(c, 8);
    int ok = fs.ready == 1 && fs.failed == 0;
    if (!ok) fprintf(stderr, "instantwm[cursor-test]: capture frame failed reason=%u ready=%d\n",
                     fs.reason, fs.ready);
    ext_image_copy_capture_frame_v1_destroy(frame);
    return ok;
}

static int ct_capture_frame(CtClient *c, struct ext_image_copy_capture_session_v1 *ses,
                            CtShm *shm, uint32_t w, uint32_t ht) {
    return ct_capture_frame_buf(c, ses, shm->buffer, w, ht);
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

/* ------------------------------------------------------------------------- */
/* dmabuf-backed client cursor: export pixels, cursor session live updates,  */
/* dmabuf frame target, alpha/scale/transform/viewporter, cleanup/fallback   */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_client_cursor_dmabuf(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    uint8_t probe[4];
    if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) return -1;
    if (!wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1)) return 0;
    CtClient c;
    if (!ct_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    CtDma d1, d2, d3, d4, d5, d6, frame_dma;
    ct_dma_init(&d1); ct_dma_init(&d2); ct_dma_init(&d3);
    ct_dma_init(&d4); ct_dma_init(&d5); ct_dma_init(&d6);
    ct_dma_init(&frame_dma);
    struct wl_surface *cs1 = NULL, *cs_alpha = NULL, *cs_scale = NULL;
    struct wl_surface *cs_rot = NULL, *cs_vp = NULL, *cs_bad = NULL;
    struct wp_viewport *vp = NULL;
    struct wl_buffer *bad_buf = NULL;
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_output_image_capture_source_manager_v1 *osrc_mgr = NULL;
    struct ext_image_capture_source_v1 *src = NULL;
    struct ext_image_copy_capture_cursor_session_v1 *csess = NULL;
    struct ext_image_copy_capture_session_v1 *cursor_ses = NULL;
    CtCursorCapture cc;
    memset(&cc, 0, sizeof cc);
    CtSession cur_ss;
    memset(&cur_ss, 0, sizeof cur_ss);
    CtShm cap_shm;
    memset(&cap_shm, 0, sizeof cap_shm);
    CtShm cap_shm2;
    memset(&cap_shm2, 0, sizeof cap_shm2);
    uint8_t px[120 * 120 * 4];
    uint8_t rgba[4 * 4 * 4];
    uint8_t rgba2[2 * 2 * 4];
    int32_t ew = 0, eh = 0, ehx = 0, ehy = 0;
    int baseline_dma = ct_count_dmabuf_buffers(h);

    if (!ct_map_toplevel(&c, 0, 0, 120, 120, 0x20, 0x40, 0x60)) goto out;
    if (!wmwl_test_inject_pointer(handle, 50, 50, 0, 0)) goto out;
    if (ct_get_pointer(&c) == NULL || c.enter_serial == 0u) goto out;

    /* 4x4 dmabuf cursor with quadrants, hotspot (1,1). */
    if (!ct_dma_create(&c, &d1, 4, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor setup unavailable\n");
        rc = -1;
        goto out;
    }
    ct_dma_quadrants(&d1);
    cs1 = ct_cursor_surface_buffer(&c, d1.buffer, 4, 4, 1, 0);
    if (cs1 == NULL) goto out;
    ct_set_cursor(&c, cs1, c.enter_serial, 1, 1);
    if (client_cursor_presentation(h) != 1) goto out;

    if (!host_cursor_rgba(h, NULL, 0, &ew, &eh, &ehx, &ehy)
        || ew != 4 || eh != 4 || ehx != 1 || ehy != 1) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf export query %dx%d hot %d,%d\n",
                ew, eh, ehx, ehy);
        goto out;
    }
    if (!host_cursor_rgba(h, rgba, sizeof rgba, &ew, &eh, &ehx, &ehy)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf export failed\n");
        goto out;
    }
    if (!ct_rgba_px_near(rgba, 4, 0, 0, 255, 0, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 4, 3, 0, 0, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 4, 0, 3, 0, 0, 255, 255, 4)
        || !ct_rgba_px_near(rgba, 4, 3, 3, 255, 255, 255, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf export pixels wrong\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 49, 49, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 51, 49, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 49, 51, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 51, 51, 255, 255, 255, 10)
        || !ct_px_near(px, 120, 48, 48, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf scene cursor pixels wrong\n");
        goto out;
    }

    /* Pointer-cursor session: constraints, shm frame, dmabuf frame. */
    mgr = ct_bind(&c, "ext_image_copy_capture_manager_v1",
                  &ext_image_copy_capture_manager_v1_interface, 1);
    osrc_mgr = ct_bind(&c, "ext_output_image_capture_source_manager_v1",
                       &ext_output_image_capture_source_manager_v1_interface, 1);
    if (mgr == NULL || osrc_mgr == NULL || c.output == NULL) goto out;
    src = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src == NULL) goto out;
    csess = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(
        mgr, src, c.pointer);
    if (csess == NULL) goto out;
    ext_image_copy_capture_cursor_session_v1_add_listener(csess, &ct_cap_cursor_listener, &cc);
    ct_pump(&c, 6);
    if (cc.enter < 1 || cc.position < 1 || cc.hotspot < 1
        || cc.px != 50 || cc.py != 50 || cc.hx != 1 || cc.hy != 1) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor session enter=%d pos=%d,%d hot=%d,%d\n",
                cc.enter, cc.px, cc.py, cc.hx, cc.hy);
        goto out;
    }
    cursor_ses = ext_image_copy_capture_cursor_session_v1_get_capture_session(csess);
    if (cursor_ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(cursor_ses, &ct_session_listener, &cur_ss);
    ct_pump(&c, 6);
    if (!cur_ss.done || cur_ss.w != 4u || cur_ss.h != 4u
        || cur_ss.format != WL_SHM_FORMAT_ARGB8888) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor constraints %ux%u fmt=%u done=%d\n",
                cur_ss.w, cur_ss.h, cur_ss.format, cur_ss.done);
        goto out;
    }
    {
        CtShm *tmp_shm = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
        if (tmp_shm == NULL) goto out;
        cap_shm = *tmp_shm;
    }
    if (!ct_capture_frame(&c, cursor_ses, &cap_shm, 4, 4)) goto out;
    if (!ct_shm_px_near(&cap_shm, 0, 0, 255, 0, 0, 255, 4)
        || !ct_shm_px_near(&cap_shm, 3, 0, 0, 255, 0, 255, 4)
        || !ct_shm_px_near(&cap_shm, 0, 3, 0, 0, 255, 255, 4)
        || !ct_shm_px_near(&cap_shm, 3, 3, 255, 255, 255, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor shm frame pixels wrong\n");
        goto out;
    }
    if (!ct_dma_create(&c, &frame_dma, 4, 4)) goto out;
    if (!ct_capture_frame_buf(&c, cursor_ses, frame_dma.buffer, 4, 4)) goto out;
    if (!ct_dma_px_near(&frame_dma, 0, 0, 255, 0, 0, 255, 4)
        || !ct_dma_px_near(&frame_dma, 3, 0, 0, 255, 0, 255, 4)
        || !ct_dma_px_near(&frame_dma, 0, 3, 0, 0, 255, 255, 4)
        || !ct_dma_px_near(&frame_dma, 3, 3, 255, 255, 255, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor dmabuf frame pixels wrong\n");
        goto out;
    }

    /* Live content update: attach a new dmabuf buffer and commit. */
    if (!ct_dma_create(&c, &d2, 4, 4)) goto out;
    ct_dma_fill(&d2, 255, 255, 0, 255);
    wl_surface_attach(cs1, d2.buffer, 0, 0);
    wl_surface_damage(cs1, 0, 0, 4, 4);
    wl_surface_commit(cs1);
    ct_pump(&c, 6);
    if (!host_cursor_rgba(h, rgba, sizeof rgba, &ew, &eh, &ehx, &ehy)
        || !ct_rgba_px_near(rgba, 4, 0, 0, 255, 255, 0, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor live update export wrong\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 49, 49, 255, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor live update scene wrong\n");
        goto out;
    }
    if (!ct_capture_frame(&c, cursor_ses, &cap_shm, 4, 4)
        || !ct_shm_px_near(&cap_shm, 0, 0, 255, 255, 0, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor live update frame wrong\n");
        goto out;
    }

    /* Live position and hotspot updates. */
    int prev_pos = cc.position;
    if (!wmwl_test_inject_pointer(handle, 60, 60, 0, 0)) goto out;
    ct_pump(&c, 6);
    if (cc.position <= prev_pos || cc.px != 60 || cc.py != 60) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor motion pos=%d,%d\n",
                cc.px, cc.py);
        goto out;
    }
    int prev_hot = cc.hotspot;
    ct_set_cursor(&c, cs1, c.enter_serial, 2, 2);
    if (cc.hotspot <= prev_hot || cc.hx != 2 || cc.hy != 2) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor hotspot update %d,%d\n",
                cc.hx, cc.hy);
        goto out;
    }
    if (!host_cursor_rgba(h, NULL, 0, &ew, &eh, &ehx, &ehy)
        || ew != 4 || eh != 4 || ehx != 2 || ehy != 2) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor hotspot export %d,%d\n",
                ehx, ehy);
        goto out;
    }

    /* Hide/leave and re-show/enter. */
    int leaves = cc.leave;
    ct_set_cursor(&c, NULL, c.enter_serial, 0, 0);
    if (cc.leave <= leaves) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor hide did not leave\n");
        goto out;
    }
    if (host_cursor_rgba(h, NULL, 0, &ew, &eh, NULL, NULL)) goto out;
    int enters = cc.enter;
    ct_set_cursor(&c, cs1, c.enter_serial, 1, 1);
    if (cc.enter <= enters) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor re-show did not enter\n");
        goto out;
    }

    /* Premultiplied alpha: export keeps premultiplied RGBA and the scene
     * composites it with ONE/ONE_MINUS_SRC_ALPHA. */
    if (!ct_dma_create(&c, &d3, 2, 2)) goto out;
    ct_dma_fill(&d3, 128, 0, 0, 128);
    cs_alpha = ct_cursor_surface_buffer(&c, d3.buffer, 2, 2, 1, 0);
    if (cs_alpha == NULL) goto out;
    ct_set_cursor(&c, cs_alpha, c.enter_serial, 0, 0);
    if (!host_cursor_rgba(h, rgba, sizeof rgba, &ew, &eh, &ehx, &ehy)
        || ew != 2 || eh != 2 || ehx != 0 || ehy != 0
        || !ct_rgba_px_near(rgba, 2, 0, 0, 128, 0, 0, 128, 4)
        || !ct_rgba_px_near(rgba, 2, 1, 1, 128, 0, 0, 128, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf alpha export wrong\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 60, 60, 144, 32, 48, 12)
        || !ct_px_near(px, 120, 61, 61, 144, 32, 48, 12)) {
        const uint8_t *p = px + ((size_t)60 * 120u + 60u) * 4u;
        fprintf(stderr, "instantwm[cursor-test]: dmabuf alpha blend got %02x%02x%02x\n",
                p[0], p[1], p[2]);
        goto out;
    }
    ct_pump(&c, 6);
    if (cur_ss.w != 2u || cur_ss.h != 2u) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor constraints did not update %ux%u\n",
                cur_ss.w, cur_ss.h);
        goto out;
    }
    {
        CtShm *tmp_shm = ct_shm_create(&c, 2, 2, WL_SHM_FORMAT_ARGB8888);
        if (tmp_shm == NULL) goto out;
        cap_shm2 = *tmp_shm;
    }
    if (!ct_capture_frame(&c, cursor_ses, &cap_shm2, 2, 2)
        || !ct_shm_px_near(&cap_shm2, 0, 0, 128, 0, 0, 128, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf alpha frame wrong\n");
        goto out;
    }

    /* buffer_scale=2: logical 2x2 snapshot samples buffer quadrants. */
    if (!ct_dma_create(&c, &d4, 4, 4)) goto out;
    ct_dma_quadrants(&d4);
    cs_scale = ct_cursor_surface_buffer(&c, d4.buffer, 4, 4, 2, 0);
    if (cs_scale == NULL) goto out;
    ct_set_cursor(&c, cs_scale, c.enter_serial, 1, 1);
    if (!host_cursor_rgba(h, rgba2, sizeof rgba2, &ew, &eh, &ehx, &ehy)
        || ew != 2 || eh != 2 || ehx != 1 || ehy != 1
        || !ct_rgba_px_near(rgba2, 2, 0, 0, 255, 0, 0, 255, 4)
        || !ct_rgba_px_near(rgba2, 2, 1, 0, 0, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba2, 2, 0, 1, 0, 0, 255, 255, 4)
        || !ct_rgba_px_near(rgba2, 2, 1, 1, 255, 255, 255, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf scale export wrong\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 59, 59, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 60, 59, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 59, 60, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 60, 60, 255, 255, 255, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf scale scene wrong\n");
        goto out;
    }

    /* buffer_transform=90 rotates the dmabuf quadrants. */
    if (!ct_dma_create(&c, &d5, 4, 4)) goto out;
    ct_dma_quadrants(&d5);
    cs_rot = ct_cursor_surface_buffer(&c, d5.buffer, 4, 4, 1, 1);
    if (cs_rot == NULL) goto out;
    ct_set_cursor(&c, cs_rot, c.enter_serial, 1, 1);
    if (!host_cursor_rgba(h, rgba, sizeof rgba, &ew, &eh, &ehx, &ehy)
        || ew != 4 || eh != 4 || ehx != 1 || ehy != 1
        || !ct_rgba_px_near(rgba, 4, 0, 0, 0, 0, 255, 255, 4)
        || !ct_rgba_px_near(rgba, 4, 3, 0, 255, 0, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 4, 0, 3, 255, 255, 255, 255, 4)
        || !ct_rgba_px_near(rgba, 4, 3, 3, 0, 255, 0, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf transform export wrong\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 59, 59, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 62, 59, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 59, 62, 255, 255, 255, 10)
        || !ct_px_near(px, 120, 62, 62, 0, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf transform scene wrong\n");
        goto out;
    }

    /* Viewporter source crop (top-right green quadrant) + destination size. */
    if (!ct_dma_create(&c, &d6, 4, 4)) goto out;
    ct_dma_quadrants(&d6);
    if (c.viewporter == NULL) {
        c.viewporter = ct_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
        if (c.viewporter == NULL) goto out;
    }
    cs_vp = wl_compositor_create_surface(c.compositor);
    if (cs_vp == NULL) goto out;
    vp = wp_viewporter_get_viewport(c.viewporter, cs_vp);
    if (vp == NULL) goto out;
    wp_viewport_set_source(vp, wl_fixed_from_int(2), wl_fixed_from_int(0),
                           wl_fixed_from_int(2), wl_fixed_from_int(2));
    wl_surface_attach(cs_vp, d6.buffer, 0, 0);
    wl_surface_damage(cs_vp, 0, 0, 4, 4);
    wl_surface_commit(cs_vp);
    ct_set_cursor(&c, cs_vp, c.enter_serial, 0, 0);
    if (!host_cursor_rgba(h, rgba, sizeof rgba, &ew, &eh, &ehx, &ehy)
        || ew != 4 || eh != 4 || ehx != 0 || ehy != 0
        || !ct_rgba_px_near(rgba, 4, 0, 0, 0, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 4, 3, 0, 0, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 4, 0, 3, 0, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 4, 3, 3, 0, 255, 0, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf viewport source export wrong\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 60, 60, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 63, 63, 0, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf viewport source scene wrong\n");
        goto out;
    }
    wp_viewport_set_destination(vp, 2, 2);
    wl_surface_commit(cs_vp);
    ct_pump(&c, 6);
    if (!host_cursor_rgba(h, rgba2, sizeof rgba2, &ew, &eh, &ehx, &ehy)
        || ew != 2 || eh != 2 || ehx != 0 || ehy != 0
        || !ct_rgba_px_near(rgba2, 2, 0, 0, 0, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba2, 2, 1, 1, 0, 255, 0, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf viewport destination export wrong\n");
        goto out;
    }
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 60, 60, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 61, 61, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 62, 62, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf viewport destination scene wrong\n");
        goto out;
    }

    /* Unsupported dmabuf modifier/format: creation fails, attaching the dead
     * buffer is inert (no crash), and destroying the cursor surface restores
     * the shape cursor fallback. */
    {
        struct zwp_linux_buffer_params_v1 *bp =
            zwp_linux_dmabuf_v1_create_params(c.dmabuf);
        if (bp == NULL) goto out;
        int bad_failed = 0;
        zwp_linux_buffer_params_v1_add_listener(bp, &ct_dma_params_listener, &bad_failed);
        zwp_linux_buffer_params_v1_add(bp, d1.dmafd, 0, 0, d1.stride,
                                       (uint32_t)(DRM_FORMAT_MOD_INVALID >> 32),
                                       (uint32_t)(DRM_FORMAT_MOD_INVALID & 0xFFFFFFFFu));
        bad_buf = zwp_linux_buffer_params_v1_create_immed(bp, 4, 4, DRM_FORMAT_ARGB8888, 0);
        ct_pump(&c, 6);
        zwp_linux_buffer_params_v1_destroy(bp);
        if (!bad_failed) {
            fprintf(stderr, "instantwm[cursor-test]: unsupported dmabuf modifier accepted\n");
            goto out;
        }
        {
            struct zwp_linux_buffer_params_v1 *fp =
                zwp_linux_dmabuf_v1_create_params(c.dmabuf);
            if (fp == NULL) goto out;
            int fmt_failed = 0;
            zwp_linux_buffer_params_v1_add_listener(fp, &ct_dma_params_listener, &fmt_failed);
            zwp_linux_buffer_params_v1_add(fp, d1.dmafd, 0, 0, d1.stride, 0, 0);
            struct wl_buffer *fmt_buf = zwp_linux_buffer_params_v1_create_immed(
                fp, 4, 4, 0xdeadbeefu, 0);
            ct_pump(&c, 6);
            zwp_linux_buffer_params_v1_destroy(fp);
            if (fmt_buf != NULL) wl_buffer_destroy(fmt_buf);
            if (!fmt_failed) {
                fprintf(stderr, "instantwm[cursor-test]: unsupported dmabuf format accepted\n");
                goto out;
            }
        }
        cs_bad = ct_cursor_surface_buffer(&c, bad_buf, 4, 4, 1, 0);
        if (cs_bad == NULL) goto out;
        ct_set_cursor(&c, cs_bad, c.enter_serial, 0, 0);
        if (host_cursor_rgba(h, NULL, 0, &ew, &eh, NULL, NULL)) {
            fprintf(stderr, "instantwm[cursor-test]: unsupported dmabuf cursor exported\n");
            goto out;
        }
        if (!ct_capture(h, px, 120, 120)
            || !ct_px_near(px, 120, 60, 60, 0x20, 0x40, 0x60, 8)) {
            fprintf(stderr, "instantwm[cursor-test]: unsupported dmabuf cursor drew pixels\n");
            goto out;
        }
        wl_surface_destroy(cs_bad);
        cs_bad = NULL;
        wl_buffer_destroy(bad_buf);
        bad_buf = NULL;
        ct_pump(&c, 6);
        if (!host_cursor_rgba(h, NULL, 0, &ew, &eh, NULL, NULL) || ew <= 0 || eh <= 0) {
            fprintf(stderr, "instantwm[cursor-test]: shape fallback missing after unsupported dmabuf\n");
            goto out;
        }
    }

    /* Cleanup: destroy surfaces/buffers in both orders and verify no dmabuf
     * WmwlBuffer leaks. */
    wl_surface_destroy(cs1); cs1 = NULL;
    ct_dma_drop_buffer(&d1);
    ct_dma_drop_buffer(&d2);
    ct_dma_drop_buffer(&d3);
    wl_surface_destroy(cs_alpha); cs_alpha = NULL;
    wl_surface_destroy(cs_scale); cs_scale = NULL;
    ct_dma_drop_buffer(&d4);
    wl_surface_destroy(cs_rot); cs_rot = NULL;
    ct_dma_drop_buffer(&d5);
    wp_viewport_destroy(vp); vp = NULL;
    wl_surface_destroy(cs_vp); cs_vp = NULL;
    ct_dma_drop_buffer(&d6);
    ct_dma_drop_buffer(&frame_dma);
    ct_pump(&c, 8);
    if (ct_count_dmabuf_buffers(h) != baseline_dma) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor buffer leak (%d vs %d)\n",
                ct_count_dmabuf_buffers(h), baseline_dma);
        goto out;
    }
    if (h->client_cursor_mode != 0 || h->client_cursor_surface != NULL) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf cursor state not cleared\n");
        goto out;
    }
    if (!host_cursor_rgba(h, NULL, 0, &ew, &eh, NULL, NULL) || ew <= 0 || eh <= 0) {
        fprintf(stderr, "instantwm[cursor-test]: shape cursor fallback missing after cleanup\n");
        goto out;
    }
    rc = 1;
out:
    if (cursor_ses != NULL) ext_image_copy_capture_session_v1_destroy(cursor_ses);
    if (csess != NULL) ext_image_copy_capture_cursor_session_v1_destroy(csess);
    if (src != NULL) ext_image_capture_source_v1_destroy(src);
    if (osrc_mgr != NULL) ext_output_image_capture_source_manager_v1_destroy(osrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    if (vp != NULL) wp_viewport_destroy(vp);
    if (cs_bad != NULL) wl_surface_destroy(cs_bad);
    if (cs1 != NULL) wl_surface_destroy(cs1);
    if (cs_alpha != NULL) wl_surface_destroy(cs_alpha);
    if (cs_scale != NULL) wl_surface_destroy(cs_scale);
    if (cs_rot != NULL) wl_surface_destroy(cs_rot);
    if (cs_vp != NULL) wl_surface_destroy(cs_vp);
    if (bad_buf != NULL) wl_buffer_destroy(bad_buf);
    ct_dma_release(&d1);
    ct_dma_release(&d2);
    ct_dma_release(&d3);
    ct_dma_release(&d4);
    ct_dma_release(&d5);
    ct_dma_release(&d6);
    ct_dma_release(&frame_dma);
    ct_close(&c);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Cursor surface tree with mixed shm/solid/dmabuf children: compositing,    */
/* export bounding box, cursor-session frame and synchronized dmabuf update  */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_client_cursor_dmabuf_tree(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    uint8_t probe[4];
    if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) return -1;
    if (!wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1)) return 0;
    CtClient c;
    if (!ct_open(&c, h, handle)) return 0;
    int32_t rc = 0;
    CtDma d_main, d_child, d_child2;
    ct_dma_init(&d_main); ct_dma_init(&d_child); ct_dma_init(&d_child2);
    struct wl_surface *cs = NULL, *ca = NULL, *cb = NULL, *cc_surf = NULL;
    struct wl_subsurface *sa = NULL, *sb = NULL, *sc = NULL;
    struct wp_viewport *vp_b = NULL;
    struct wl_buffer *solid_buf = NULL;
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_output_image_capture_source_manager_v1 *osrc_mgr = NULL;
    struct ext_image_capture_source_v1 *src = NULL;
    struct ext_image_copy_capture_cursor_session_v1 *csess = NULL;
    struct ext_image_copy_capture_session_v1 *cursor_ses = NULL;
    CtCursorCapture cc;
    memset(&cc, 0, sizeof cc);
    CtSession cur_ss;
    memset(&cur_ss, 0, sizeof cur_ss);
    CtShm cap_shm;
    memset(&cap_shm, 0, sizeof cap_shm);
    uint8_t px[120 * 120 * 4];
    uint8_t rgba[8 * 8 * 4];
    int32_t ew = 0, eh = 0, ehx = 0, ehy = 0;
    int baseline_dma = ct_count_dmabuf_buffers(h);

    if (!ct_map_toplevel(&c, 0, 0, 120, 120, 0x20, 0x40, 0x60)) goto out;
    if (!wmwl_test_inject_pointer(handle, 50, 50, 0, 0)) goto out;
    if (ct_get_pointer(&c) == NULL || c.enter_serial == 0u) goto out;
    if (c.subcompositor == NULL) goto out;

    if (!ct_dma_create(&c, &d_main, 4, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree setup unavailable\n");
        rc = -1;
        goto out;
    }
    ct_dma_fill(&d_main, 255, 0, 0, 255);
    cs = ct_cursor_surface_buffer(&c, d_main.buffer, 4, 4, 1, 0);
    if (cs == NULL) goto out;
    ct_set_cursor(&c, cs, c.enter_serial, 0, 0);
    if (!ct_capture(h, px, 120, 120) || !ct_px_near(px, 120, 50, 50, 255, 0, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree base wrong\n");
        goto out;
    }

    /* shm child A at (4,0): green. */
    ca = wl_compositor_create_surface(c.compositor);
    sa = wl_subcompositor_get_subsurface(c.subcompositor, ca, cs);
    if (ca == NULL || sa == NULL) goto out;
    wl_subsurface_set_position(sa, 4, 0);
    CtShm *ga = ct_shm_create(&c, 4, 4, WL_SHM_FORMAT_ARGB8888);
    if (ga == NULL) goto out;
    ct_shm_fill(ga, 0, 255, 0, 255);
    wl_surface_attach(ca, ga->buffer, 0, 0);
    wl_surface_damage(ca, 0, 0, 4, 4);
    wl_surface_commit(ca);
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 50, 50, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 54, 50, 0, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree shm child wrong\n");
        goto out;
    }

    /* solid child B at (0,4), viewporter destination 4x4: blue. */
    if (c.single_pixel == NULL) {
        c.single_pixel = ct_bind(&c, "wp_single_pixel_buffer_manager_v1",
                                 &wp_single_pixel_buffer_manager_v1_interface, 1);
        if (c.single_pixel == NULL) goto out;
    }
    if (c.viewporter == NULL) {
        c.viewporter = ct_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
        if (c.viewporter == NULL) goto out;
    }
    solid_buf = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(
        c.single_pixel, 0, 0, 255, 255);
    cb = wl_compositor_create_surface(c.compositor);
    sb = wl_subcompositor_get_subsurface(c.subcompositor, cb, cs);
    if (solid_buf == NULL || cb == NULL || sb == NULL) goto out;
    wl_subsurface_set_position(sb, 0, 4);
    vp_b = wp_viewporter_get_viewport(c.viewporter, cb);
    if (vp_b == NULL) goto out;
    wp_viewport_set_destination(vp_b, 4, 4);
    wl_surface_attach(cb, solid_buf, 0, 0);
    wl_surface_damage(cb, 0, 0, 1, 1);
    wl_surface_commit(cb);
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 50, 54, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 54, 50, 0, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree solid child wrong\n");
        goto out;
    }

    /* dmabuf child C at (2,2): yellow, overlapping all three sources. */
    if (!ct_dma_create(&c, &d_child, 4, 4)) goto out;
    ct_dma_fill(&d_child, 255, 255, 0, 255);
    cc_surf = wl_compositor_create_surface(c.compositor);
    sc = wl_subcompositor_get_subsurface(c.subcompositor, cc_surf, cs);
    if (cc_surf == NULL || sc == NULL) goto out;
    wl_subsurface_set_position(sc, 2, 2);
    wl_surface_attach(cc_surf, d_child.buffer, 0, 0);
    wl_surface_damage(cc_surf, 0, 0, 4, 4);
    wl_surface_commit(cc_surf);
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 50, 50, 255, 0, 0, 10)
        || !ct_px_near(px, 120, 54, 50, 0, 255, 0, 10)
        || !ct_px_near(px, 120, 50, 54, 0, 0, 255, 10)
        || !ct_px_near(px, 120, 53, 53, 255, 255, 0, 10)
        || !ct_px_near(px, 120, 55, 53, 255, 255, 0, 10)
        || !ct_px_near(px, 120, 53, 55, 255, 255, 0, 10)
        || !ct_px_near(px, 120, 55, 55, 255, 255, 0, 10)
        || !ct_px_near(px, 120, 57, 57, 0x20, 0x40, 0x60, 8)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree mixed stacking wrong\n");
        goto out;
    }

    if (!host_cursor_rgba(h, NULL, 0, &ew, &eh, &ehx, &ehy)
        || ew != 8 || eh != 8 || ehx != 0 || ehy != 0) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree export query %dx%d hot %d,%d\n",
                ew, eh, ehx, ehy);
        goto out;
    }
    if (!host_cursor_rgba(h, rgba, sizeof rgba, &ew, &eh, &ehx, &ehy)
        || !ct_rgba_px_near(rgba, 8, 0, 0, 255, 0, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 8, 4, 0, 0, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 8, 0, 4, 0, 0, 255, 255, 4)
        || !ct_rgba_px_near(rgba, 8, 3, 3, 255, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 8, 5, 3, 255, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 8, 3, 5, 255, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 8, 5, 5, 255, 255, 0, 255, 4)
        || !ct_rgba_px_near(rgba, 8, 7, 7, 0, 0, 0, 0, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree export pixels wrong\n");
        goto out;
    }

    /* Pointer-cursor session frame for the mixed tree. */
    mgr = ct_bind(&c, "ext_image_copy_capture_manager_v1",
                  &ext_image_copy_capture_manager_v1_interface, 1);
    osrc_mgr = ct_bind(&c, "ext_output_image_capture_source_manager_v1",
                       &ext_output_image_capture_source_manager_v1_interface, 1);
    if (mgr == NULL || osrc_mgr == NULL || c.output == NULL) goto out;
    src = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src == NULL) goto out;
    csess = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(
        mgr, src, c.pointer);
    if (csess == NULL) goto out;
    ext_image_copy_capture_cursor_session_v1_add_listener(csess, &ct_cap_cursor_listener, &cc);
    ct_pump(&c, 6);
    if (cc.enter < 1 || cc.position < 1 || cc.hotspot < 1
        || cc.px != 50 || cc.py != 50 || cc.hx != 0 || cc.hy != 0) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree session enter=%d pos=%d,%d hot=%d,%d\n",
                cc.enter, cc.px, cc.py, cc.hx, cc.hy);
        goto out;
    }
    cursor_ses = ext_image_copy_capture_cursor_session_v1_get_capture_session(csess);
    if (cursor_ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(cursor_ses, &ct_session_listener, &cur_ss);
    ct_pump(&c, 6);
    if (!cur_ss.done || cur_ss.w != 8u || cur_ss.h != 8u
        || cur_ss.format != WL_SHM_FORMAT_ARGB8888) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree constraints %ux%u fmt=%u\n",
                cur_ss.w, cur_ss.h, cur_ss.format);
        goto out;
    }
    {
        CtShm *tmp_shm = ct_shm_create(&c, 8, 8, WL_SHM_FORMAT_ARGB8888);
        if (tmp_shm == NULL) goto out;
        cap_shm = *tmp_shm;
    }
    if (!ct_capture_frame(&c, cursor_ses, &cap_shm, 8, 8)
        || !ct_shm_px_near(&cap_shm, 0, 0, 255, 0, 0, 255, 4)
        || !ct_shm_px_near(&cap_shm, 4, 0, 0, 255, 0, 255, 4)
        || !ct_shm_px_near(&cap_shm, 0, 4, 0, 0, 255, 255, 4)
        || !ct_shm_px_near(&cap_shm, 3, 3, 255, 255, 0, 255, 4)
        || !ct_shm_px_near(&cap_shm, 7, 7, 0, 0, 0, 0, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree session frame pixels wrong\n");
        goto out;
    }

    /* Synchronized dmabuf child update waits for the cursor parent commit. */
    if (!ct_dma_create(&c, &d_child2, 4, 4)) goto out;
    ct_dma_fill(&d_child2, 0, 255, 255, 255);
    wl_surface_attach(cc_surf, d_child2.buffer, 0, 0);
    wl_surface_damage(cc_surf, 0, 0, 4, 4);
    wl_surface_commit(cc_surf);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 53, 53, 255, 255, 0, 10)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf child sync commit visible early\n");
        goto out;
    }
    wl_surface_commit(cs);
    ct_pump(&c, 6);
    if (!ct_capture(h, px, 120, 120)
        || !ct_px_near(px, 120, 53, 53, 0, 255, 255, 10)
        || !ct_px_near(px, 120, 55, 55, 0, 255, 255, 10)
        || !host_cursor_rgba(h, rgba, sizeof rgba, &ew, &eh, &ehx, &ehy)
        || !ct_rgba_px_near(rgba, 8, 3, 3, 0, 255, 255, 255, 4)) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf child sync commit not applied\n");
        goto out;
    }

    /* Cleanup and leak check. */
    wl_subsurface_destroy(sa); sa = NULL;
    wl_subsurface_destroy(sb); sb = NULL;
    wl_subsurface_destroy(sc); sc = NULL;
    wp_viewport_destroy(vp_b); vp_b = NULL;
    wl_surface_destroy(ca); ca = NULL;
    wl_surface_destroy(cb); cb = NULL;
    wl_surface_destroy(cc_surf); cc_surf = NULL;
    wl_surface_destroy(cs); cs = NULL;
    if (solid_buf != NULL) { wl_buffer_destroy(solid_buf); solid_buf = NULL; }
    ct_dma_drop_buffer(&d_main);
    ct_dma_drop_buffer(&d_child);
    ct_dma_drop_buffer(&d_child2);
    ct_pump(&c, 8);
    if (ct_count_dmabuf_buffers(h) != baseline_dma) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree buffer leak (%d vs %d)\n",
                ct_count_dmabuf_buffers(h), baseline_dma);
        goto out;
    }
    if (h->client_cursor_mode != 0 || h->client_cursor_surface != NULL) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree cursor state not cleared\n");
        goto out;
    }
    if (!host_cursor_rgba(h, NULL, 0, &ew, &eh, NULL, NULL) || ew <= 0 || eh <= 0) {
        fprintf(stderr, "instantwm[cursor-test]: dmabuf tree shape fallback missing\n");
        goto out;
    }
    rc = 1;
out:
    if (cursor_ses != NULL) ext_image_copy_capture_session_v1_destroy(cursor_ses);
    if (csess != NULL) ext_image_copy_capture_cursor_session_v1_destroy(csess);
    if (src != NULL) ext_image_capture_source_v1_destroy(src);
    if (osrc_mgr != NULL) ext_output_image_capture_source_manager_v1_destroy(osrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    if (sa != NULL) wl_subsurface_destroy(sa);
    if (sb != NULL) wl_subsurface_destroy(sb);
    if (sc != NULL) wl_subsurface_destroy(sc);
    if (vp_b != NULL) wp_viewport_destroy(vp_b);
    if (ca != NULL) wl_surface_destroy(ca);
    if (cb != NULL) wl_surface_destroy(cb);
    if (cc_surf != NULL) wl_surface_destroy(cc_surf);
    if (cs != NULL) wl_surface_destroy(cs);
    if (solid_buf != NULL) wl_buffer_destroy(solid_buf);
    ct_dma_release(&d_main);
    ct_dma_release(&d_child);
    ct_dma_release(&d_child2);
    ct_close(&c);
    (void)wmwl_apply_output_config(handle, 1, 120, 120, 60000, 0, 0, 0, 1);
    return rc;
}
