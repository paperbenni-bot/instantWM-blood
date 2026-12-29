/*
 * wayland_more_protocol_tests.c - in-process client roundtrips for the
 * remaining Hyprland-parity Wayland protocols:
 *   - input-method popup compositing/positioning
 *   - ext-image-copy-capture-v1 + ext-image-capture-source-v1
 *   - wlr-gamma-control-unstable-v1
 *   - wp_drm_lease_v1
 *   - wp_security_context_manager_v1
 * Each hook returns 1 on success, 0 on failure, -1 when the environment
 * cannot run it (no socket / no GL) so the Blood test can skip.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "../instantwm/protocols/text-input-unstable-v3-client-protocol.h"
#include "../instantwm/protocols/input-method-unstable-v2-client-protocol.h"
#include "../instantwm/protocols/ext-image-copy-capture-v1-client-protocol.h"
#include "../instantwm/protocols/ext-image-capture-source-v1-client-protocol.h"
#include "../instantwm/protocols/ext-foreign-toplevel-list-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-gamma-control-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/drm-lease-v1-client-protocol.h"
#include "../instantwm/protocols/security-context-v1-client-protocol.h"
#include "../instantwm/protocols/linux-dmabuf-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-toplevel-drag-v1-client-protocol.h"
#include "../instantwm/protocols/ext-transient-seat-v1-client-protocol.h"
#include "../instantwm/protocols/tablet-v2-client-protocol.h"
#include "../instantwm/protocols/viewporter-client-protocol.h"
#include "../instantwm/protocols/pointer-constraints-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include <drm_fourcc.h>
#include <sys/ioctl.h>
#include <linux/udmabuf.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define MT_MAX_GLOBALS 128
#define MT_NAME 80

typedef struct MtClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    int seen_count;
    int alive;
    char seen_name[MT_MAX_GLOBALS][MT_NAME];
    uint32_t seen_id[MT_MAX_GLOBALS];
    uint32_t seen_ver[MT_MAX_GLOBALS];
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_output *output;
    struct xdg_wm_base *xdg;
} MtClient;

static int mt_pump(MtClient *c, int rounds) {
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

static void mt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    MtClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < MT_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], MT_NAME, "%s", iface);
        c->seen_id[c->seen_count] = name;
        c->seen_ver[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0)
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (strcmp(iface, wl_shm_interface.name) == 0)
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (strcmp(iface, wl_seat_interface.name) == 0)
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 9 ? version : 9);
    else if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL)
        c->output = wl_registry_bind(reg, name, &wl_output_interface, version < 4 ? version : 4);
    else if (strcmp(iface, xdg_wm_base_interface.name) == 0)
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 2 ? version : 2);
}

static void mt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener mt_registry_listener = {
    .global = mt_registry_global,
    .global_remove = mt_registry_remove,
};

static int mt_open_fd(WmwlHost *h, uint64_t handle, MtClient *c, int fd) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->display = wl_display_connect_to_fd(fd);
    if (c->display == NULL) return 0;
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) { wl_display_disconnect(c->display); c->display = NULL; return 0; }
    wl_registry_add_listener(c->registry, &mt_registry_listener, c);
    mt_pump(c, 6);
    return 1;
}

static int mt_open(WmwlHost *h, uint64_t handle, MtClient *c) {
    if (h == NULL || h->socket[0] == 0) return 0;
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { c->alive = 0; return 0; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) { wl_display_disconnect(c->display); c->display = NULL; return 0; }
    wl_registry_add_listener(c->registry, &mt_registry_listener, c);
    mt_pump(c, 6);
    return 1;
}

static void mt_close(MtClient *c) {
    if (c == NULL) return;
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

static int mt_has_global(const MtClient *c, const char *name) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], name) == 0) return 1;
    }
    return 0;
}

static void *mt_bind(MtClient *c, const char *name, const struct wl_interface *iface, uint32_t maxv) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], name) != 0) continue;
        uint32_t v = c->seen_ver[i];
        if (maxv != 0u && v > maxv) v = maxv;
        return wl_registry_bind(c->registry, c->seen_id[i], iface, v);
    }
    return NULL;
}

/* --- shm helper ------------------------------------------------------------ */

typedef struct MtShm {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int fd;
    int32_t w, h;
} MtShm;

static int mt_shm_create(MtClient *c, MtShm *b, int32_t w, int32_t ht, uint32_t format,
                         uint32_t argb) {
    memset(b, 0, sizeof *b);
    b->fd = -1;
    if (c->shm == NULL || w <= 0 || ht <= 0) return 0;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)ht;
    int fd = memfd_create("instantwm-mt-shm", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    for (size_t i = 0; i < (size_t)w * (size_t)ht; i++) {
        data[i * 4u + 0] = (uint8_t)(argb & 0xFFu);
        data[i * 4u + 1] = (uint8_t)((argb >> 8) & 0xFFu);
        data[i * 4u + 2] = (uint8_t)((argb >> 16) & 0xFFu);
        data[i * 4u + 3] = (uint8_t)((argb >> 24) & 0xFFu);
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return 0; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, ht, (int32_t)stride, format);
    wl_shm_pool_destroy(pool);
    b->data = data;
    b->size = size;
    b->fd = fd;
    b->w = w;
    b->h = ht;
    return b->buffer != NULL;
}

static void mt_shm_destroy(MtShm *b) {
    if (b == NULL) return;
    if (b->buffer != NULL) wl_buffer_destroy(b->buffer);
    if (b->data != NULL && b->size > 0) munmap(b->data, b->size);
    if (b->fd >= 0) close(b->fd);
    memset(b, 0, sizeof *b);
    b->fd = -1;
}

/* --- toplevel helper ------------------------------------------------------- */

typedef struct MtTop {
    MtClient *c;
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    uint32_t win;
    int configured;
    MtShm shm;
    int shm_active;
} MtTop;

static void mt_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    MtTop *t = data;
    xdg_surface_ack_configure(xs, serial);
    t->configured = 1;
}
static const struct xdg_surface_listener mt_xs_listener = { .configure = mt_xs_configure };
static void mt_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t ht,
                            struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)ht; (void)states;
}
static void mt_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void mt_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t ht) {
    (void)data; (void)tl; (void)w; (void)ht;
}
static void mt_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener mt_tl_listener = {
    .configure = mt_tl_configure, .close = mt_tl_close,
    .configure_bounds = mt_tl_bounds, .wm_capabilities = mt_tl_caps,
};

static int mt_wait_map(WmwlHost *h, uint32_t *win) {
    WmwlEvent ev;
    for (int i = 0; i < 2048; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { *win = ev.win; return 1; }
    }
    return 0;
}

static int mt_top_create(MtClient *c, MtTop *t, const char *title, int32_t x, int32_t y,
                         int32_t w, int32_t ht, uint32_t color) {
    memset(t, 0, sizeof *t);
    t->c = c;
    t->shm.fd = -1;
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    t->surface = wl_compositor_create_surface(c->compositor);
    t->xs = xdg_wm_base_get_xdg_surface(c->xdg, t->surface);
    xdg_surface_add_listener(t->xs, &mt_xs_listener, t);
    t->tl = xdg_surface_get_toplevel(t->xs);
    xdg_toplevel_add_listener(t->tl, &mt_tl_listener, t);
    if (title != NULL) xdg_toplevel_set_title(t->tl, title);
    wl_surface_commit(t->surface);
    mt_pump(c, 4);
    if (!mt_wait_map(c->host, &t->win)) return 0;
    if (!wmwl_configure(c->handle, t->win, x, y, w, ht)) return 0;
    if (!wmwl_map(c->handle, t->win)) return 0;
    mt_pump(c, 4);
    if (!mt_shm_create(c, &t->shm, w, ht, WL_SHM_FORMAT_ARGB8888, color)) return 0;
    t->shm_active = 1;
    wl_surface_attach(t->surface, t->shm.buffer, 0, 0);
    wl_surface_damage(t->surface, 0, 0, w, ht);
    wl_surface_commit(t->surface);
    mt_pump(c, 4);
    return 1;
}

static void mt_top_destroy(MtTop *t) {
    if (t == NULL) return;
    if (t->tl != NULL) xdg_toplevel_destroy(t->tl);
    if (t->xs != NULL) xdg_surface_destroy(t->xs);
    if (t->surface != NULL) wl_surface_destroy(t->surface);
    if (t->shm_active) mt_shm_destroy(&t->shm);
    t->tl = NULL; t->xs = NULL; t->surface = NULL; t->shm_active = 0;
}

/* ========================================================================= */
/* 1. Input-method popup surface                                             */
/* ========================================================================= */

typedef struct MtTi {
    int enter, leave, done_count;
    uint32_t done_serial;
} MtTi;

static void mt_ti_enter(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) {
    (void)ti; (void)s; ((MtTi *)d)->enter++;
}
static void mt_ti_leave(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) {
    (void)ti; (void)s; ((MtTi *)d)->leave++;
}
static void mt_ti_preedit(void *d, struct zwp_text_input_v3 *ti, const char *text,
                          int32_t b, int32_t e) {
    (void)d; (void)ti; (void)text; (void)b; (void)e;
}
static void mt_ti_commit(void *d, struct zwp_text_input_v3 *ti, const char *text) {
    (void)d; (void)ti; (void)text;
}
static void mt_ti_delete(void *d, struct zwp_text_input_v3 *ti, uint32_t a, uint32_t b) {
    (void)d; (void)ti; (void)a; (void)b;
}
static void mt_ti_done(void *d, struct zwp_text_input_v3 *ti, uint32_t serial) {
    (void)ti; MtTi *st = d; st->done_count++; st->done_serial = serial;
}
static const struct zwp_text_input_v3_listener mt_ti_listener = {
    .enter = mt_ti_enter, .leave = mt_ti_leave, .preedit_string = mt_ti_preedit,
    .commit_string = mt_ti_commit, .delete_surrounding_text = mt_ti_delete,
    .done = mt_ti_done,
};

typedef struct MtIm {
    int activate, deactivate, done;
    int rect_count;
    int32_t rx, ry, rw, rh;
} MtIm;
static void mt_im_activate(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((MtIm *)d)->activate++;
}
static void mt_im_deactivate(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((MtIm *)d)->deactivate++;
}
static void mt_im_surrounding(void *d, struct zwp_input_method_v2 *im, const char *t,
                              uint32_t c, uint32_t a) {
    (void)d; (void)im; (void)t; (void)c; (void)a;
}
static void mt_im_cause(void *d, struct zwp_input_method_v2 *im, uint32_t c) {
    (void)d; (void)im; (void)c;
}
static void mt_im_content(void *d, struct zwp_input_method_v2 *im, uint32_t h, uint32_t p) {
    (void)d; (void)im; (void)h; (void)p;
}
static void mt_im_done(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((MtIm *)d)->done++;
}
static void mt_im_unavailable(void *d, struct zwp_input_method_v2 *im) {
    (void)d; (void)im;
}
static const struct zwp_input_method_v2_listener mt_im_listener = {
    .activate = mt_im_activate, .deactivate = mt_im_deactivate,
    .surrounding_text = mt_im_surrounding, .text_change_cause = mt_im_cause,
    .content_type = mt_im_content, .done = mt_im_done, .unavailable = mt_im_unavailable,
};
static void mt_popup_rect(void *d, struct zwp_input_popup_surface_v2 *p, int32_t x, int32_t y,
                          int32_t w, int32_t ht) {
    (void)p;
    MtIm *im = d;
    im->rect_count++;
    im->rx = x; im->ry = y; im->rw = w; im->rh = ht;
}
static const struct zwp_input_popup_surface_v2_listener mt_popup_listener = {
    .text_input_rectangle = mt_popup_rect,
};

static int mt_pixel_is(const uint8_t *px, int stride, int x, int y, int r, int g, int b) {
    const uint8_t *p = px + (size_t)y * (size_t)stride + (size_t)x * 4u;
    return p[0] == (uint8_t)r && p[1] == (uint8_t)g && p[2] == (uint8_t)b;
}

int32_t wmwl_test_im_popup(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient ca, cb;
    MtTop top;
    memset(&ca, 0, sizeof ca);
    memset(&cb, 0, sizeof cb);
    memset(&top, 0, sizeof top);
    struct zwp_text_input_manager_v3 *tim = NULL;
    struct zwp_text_input_v3 *ti = NULL;
    struct zwp_input_method_manager_v2 *imm = NULL;
    struct zwp_input_method_v2 *im = NULL;
    struct wl_surface *popup_surface = NULL;
    struct zwp_input_popup_surface_v2 *popup = NULL;
    MtShm popup_shm;
    memset(&popup_shm, 0, sizeof popup_shm);
    popup_shm.fd = -1;
    MtTi tis;
    MtIm ims;
    memset(&tis, 0, sizeof tis);
    memset(&ims, 0, sizeof ims);
    int32_t rc = 0;
    uint8_t *px = NULL;
    size_t px_len = (size_t)h->width * (size_t)h->height * 4u;
    if (!mt_open(h, handle, &ca)) return -1;
    if (!mt_top_create(&ca, &top, "ime-test", 60, 40, 160, 120, 0xFF202020u)) goto out;
    px = malloc(px_len);
    if (px == NULL) goto out;
    if (!capture_scene_rgba(h, 0, 0, h->width, h->height, px)) { rc = -1; goto out; }
    if (!mt_pixel_is(px, h->width * 4, 85, 55, 0x20, 0x20, 0x20)) goto out;

    if (!mt_open(h, handle, &cb)) goto out;
    tim = mt_bind(&ca, "zwp_text_input_manager_v3", &zwp_text_input_manager_v3_interface, 1);
    if (tim == NULL || ca.seat == NULL) goto out;
    ti = zwp_text_input_manager_v3_get_text_input(tim, ca.seat);
    zwp_text_input_v3_add_listener(ti, &mt_ti_listener, &tis);
    wmwl_focus(handle, top.win);
    mt_pump(&ca, 4);
    if (tis.enter < 1) goto out;
    zwp_text_input_v3_enable(ti);
    zwp_text_input_v3_set_cursor_rectangle(ti, 20, 10, 4, 20);
    zwp_text_input_v3_commit(ti);
    mt_pump(&ca, 4);
    if (tis.done_count < 1) goto out;

    imm = mt_bind(&cb, "zwp_input_method_manager_v2", &zwp_input_method_manager_v2_interface, 1);
    if (imm == NULL || cb.seat == NULL) goto out;
    im = zwp_input_method_manager_v2_get_input_method(imm, cb.seat);
    zwp_input_method_v2_add_listener(im, &mt_im_listener, &ims);
    mt_pump(&cb, 6);
    if (ims.activate < 1) goto out;

    popup_surface = wl_compositor_create_surface(cb.compositor);
    popup = zwp_input_method_v2_get_input_popup_surface(im, popup_surface);
    if (popup == NULL) goto out;
    zwp_input_popup_surface_v2_add_listener(popup, &mt_popup_listener, &ims);
    if (!mt_shm_create(&cb, &popup_shm, 40, 16, WL_SHM_FORMAT_ARGB8888, 0xFF00CC00u))
        goto out;
    wl_surface_attach(popup_surface, popup_shm.buffer, 0, 0);
    wl_surface_damage(popup_surface, 0, 0, 40, 16);
    wl_surface_commit(popup_surface);
    mt_pump(&cb, 4);
    mt_pump(&ca, 4);
    if (ims.rect_count < 1) goto out;
    if (!capture_scene_rgba(h, 0, 0, h->width, h->height, px)) { rc = -1; goto out; }
    /* Popup is positioned at parent surface origin (60,40) + cursor rect (20,10). */
    if (!mt_pixel_is(px, h->width * 4, 85, 55, 0, 0xCC, 0)) goto out;
    if (!mt_pixel_is(px, h->width * 4, 150, 55, 0x20, 0x20, 0x20)) goto out;
    if (ims.rx != 20 || ims.ry != 10) goto out;

    /* Updating the text-input cursor rectangle delivers a new
     * text_input_rectangle event and repositions the mapped popup. */
    zwp_text_input_v3_set_cursor_rectangle(ti, 50, 30, 4, 20);
    zwp_text_input_v3_commit(ti);
    mt_pump(&ca, 4);
    mt_pump(&cb, 4);
    if (ims.rect_count < 2 || ims.rx != 50 || ims.ry != 30) goto out;
    if (!capture_scene_rgba(h, 0, 0, h->width, h->height, px)) { rc = -1; goto out; }
    if (!mt_pixel_is(px, h->width * 4, 115, 75, 0, 0xCC, 0)) goto out;
    if (!mt_pixel_is(px, h->width * 4, 85, 55, 0x20, 0x20, 0x20)) goto out;

    /* Committing a null buffer hides the popup; re-attaching shows it again. */
    wl_surface_attach(popup_surface, NULL, 0, 0);
    wl_surface_commit(popup_surface);
    mt_pump(&cb, 4);
    mt_pump(&ca, 4);
    if (!capture_scene_rgba(h, 0, 0, h->width, h->height, px)) { rc = -1; goto out; }
    if (!mt_pixel_is(px, h->width * 4, 115, 75, 0x20, 0x20, 0x20)) goto out;
    wl_surface_attach(popup_surface, popup_shm.buffer, 0, 0);
    wl_surface_damage(popup_surface, 0, 0, 40, 16);
    wl_surface_commit(popup_surface);
    mt_pump(&cb, 4);
    mt_pump(&ca, 4);
    if (!capture_scene_rgba(h, 0, 0, h->width, h->height, px)) { rc = -1; goto out; }
    if (!mt_pixel_is(px, h->width * 4, 115, 75, 0, 0xCC, 0)) goto out;

    /* Deactivating the text input hides the popup again. */
    zwp_text_input_v3_disable(ti);
    zwp_text_input_v3_commit(ti);
    mt_pump(&ca, 6);
    mt_pump(&cb, 6);
    if (!capture_scene_rgba(h, 0, 0, h->width, h->height, px)) { rc = -1; goto out; }
    if (!mt_pixel_is(px, h->width * 4, 115, 75, 0x20, 0x20, 0x20)) goto out;
    rc = 1;
out:
    free(px);
    if (popup != NULL) zwp_input_popup_surface_v2_destroy(popup);
    if (popup_surface != NULL) wl_surface_destroy(popup_surface);
    if (popup_shm.buffer != NULL || popup_shm.data != NULL) mt_shm_destroy(&popup_shm);
    if (im != NULL) zwp_input_method_v2_destroy(im);
    if (imm != NULL) zwp_input_method_manager_v2_destroy(imm);
    if (ti != NULL) zwp_text_input_v3_destroy(ti);
    if (tim != NULL) zwp_text_input_manager_v3_destroy(tim);
    mt_top_destroy(&top);
    mt_close(&cb);
    mt_close(&ca);
    return rc;
}

/* ========================================================================= */
/* 2. ext-image-copy-capture-v1                                              */
/* ========================================================================= */

#define MT_DMA_FMT_MAX 8
#define MT_DMA_MOD_MAX 8
typedef struct MtDmaFmt {
    uint32_t format;
    int nmods;
    uint64_t mods[MT_DMA_MOD_MAX];
    int mod_event_len;
} MtDmaFmt;

typedef struct MtSession {
    int buffer_size_events;
    uint32_t w, h;
    int shm_format_events;
    uint32_t format;
    int done;
    int stopped;
    int dmabuf;
    int dmabuf_device_events;
    int dmabuf_device_len;
    uint8_t dmabuf_device[16];
    int dma_fmt_count;
    MtDmaFmt dma_fmts[MT_DMA_FMT_MAX];
} MtSession;

static void mt_ses_size(void *d, struct ext_image_copy_capture_session_v1 *s,
                        uint32_t w, uint32_t h) {
    (void)s; MtSession *st = d; st->w = w; st->h = h; st->buffer_size_events++;
}
static void mt_ses_shm(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t fmt) {
    (void)s; MtSession *st = d; st->format = fmt; st->shm_format_events++;
}
static void mt_ses_dma_dev(void *d, struct ext_image_copy_capture_session_v1 *s,
                           struct wl_array *a) {
    (void)s;
    MtSession *st = d;
    st->dmabuf++;
    st->dmabuf_device_events++;
    st->dmabuf_device_len = (int)a->size;
    size_t n = a->size < sizeof st->dmabuf_device ? a->size : sizeof st->dmabuf_device;
    if (n > 0 && a->data != NULL) memcpy(st->dmabuf_device, a->data, n);
}
static void mt_ses_dma_fmt(void *d, struct ext_image_copy_capture_session_v1 *s,
                           uint32_t f, struct wl_array *a) {
    (void)s;
    MtSession *st = d;
    st->dmabuf++;
    if (st->dma_fmt_count >= MT_DMA_FMT_MAX) return;
    MtDmaFmt *df = &st->dma_fmts[st->dma_fmt_count++];
    memset(df, 0, sizeof *df);
    df->format = f;
    df->mod_event_len = (int)a->size;
    size_t n = a->size / sizeof(uint64_t);
    if (n > MT_DMA_MOD_MAX) n = MT_DMA_MOD_MAX;
    if (n > 0 && a->data != NULL) memcpy(df->mods, a->data, n * sizeof(uint64_t));
    df->nmods = (int)n;
}
static void mt_ses_done(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)s; ((MtSession *)d)->done++;
}
static void mt_ses_stopped(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)s; ((MtSession *)d)->stopped++;
}
static const struct ext_image_copy_capture_session_v1_listener mt_session_listener = {
    .buffer_size = mt_ses_size, .shm_format = mt_ses_shm,
    .dmabuf_device = mt_ses_dma_dev, .dmabuf_format = mt_ses_dma_fmt,
    .done = mt_ses_done, .stopped = mt_ses_stopped,
};

typedef struct MtFrame {
    int transform;
    uint32_t transform_value;
    int damage_events;
    uint32_t dx, dy, dw, dh;
    int presentation;
    int ready;
    int failed;
    uint32_t failure_reason;
} MtFrame;

static void mt_fr_transform(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) {
    (void)f; MtFrame *st = d; st->transform++; st->transform_value = t;
}
static void mt_fr_damage(void *d, struct ext_image_copy_capture_frame_v1 *f,
                         int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)f; MtFrame *st = d; st->damage_events++; st->dx = (uint32_t)x; st->dy = (uint32_t)y;
    st->dw = (uint32_t)w; st->dh = (uint32_t)h;
}
static void mt_fr_time(void *d, struct ext_image_copy_capture_frame_v1 *f,
                       uint32_t a, uint32_t b, uint32_t c) {
    (void)f; (void)a; (void)b; (void)c; ((MtFrame *)d)->presentation++;
}
static void mt_fr_ready(void *d, struct ext_image_copy_capture_frame_v1 *f) {
    (void)f; ((MtFrame *)d)->ready++;
}
static void mt_fr_failed(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason) {
    (void)f; MtFrame *st = d; st->failed++; st->failure_reason = reason;
}
static const struct ext_image_copy_capture_frame_v1_listener mt_frame_listener = {
    .transform = mt_fr_transform, .damage = mt_fr_damage, .presentation_time = mt_fr_time,
    .ready = mt_fr_ready, .failed = mt_fr_failed,
};

typedef struct MtCursorSess {
    int enter, leave, position, hotspot;
    int32_t px, py, hx, hy;
} MtCursorSess;
static void mt_cs_enter(void *d, struct ext_image_copy_capture_cursor_session_v1 *s) {
    (void)s; ((MtCursorSess *)d)->enter++;
}
static void mt_cs_leave(void *d, struct ext_image_copy_capture_cursor_session_v1 *s) {
    (void)s; ((MtCursorSess *)d)->leave++;
}
static void mt_cs_pos(void *d, struct ext_image_copy_capture_cursor_session_v1 *s,
                      int32_t x, int32_t y) {
    (void)s; MtCursorSess *st = d; st->position++; st->px = x; st->py = y;
}
static void mt_cs_hotspot(void *d, struct ext_image_copy_capture_cursor_session_v1 *s,
                          int32_t x, int32_t y) {
    (void)s; MtCursorSess *st = d; st->hotspot++; st->hx = x; st->hy = y;
}
static const struct ext_image_copy_capture_cursor_session_v1_listener mt_cursor_sess_listener = {
    .enter = mt_cs_enter, .leave = mt_cs_leave, .position = mt_cs_pos, .hotspot = mt_cs_hotspot,
};

typedef struct MtForeignHandle {
    struct ext_foreign_toplevel_handle_v1 *handle;
    char title[128];
    int done;
    int closed;
} MtForeignHandle;
static void mt_fh_closed(void *d, struct ext_foreign_toplevel_handle_v1 *h) {
    (void)h; ((MtForeignHandle *)d)->closed++;
}
static void mt_fh_done(void *d, struct ext_foreign_toplevel_handle_v1 *h) {
    (void)h; ((MtForeignHandle *)d)->done++;
}
static void mt_fh_title(void *d, struct ext_foreign_toplevel_handle_v1 *h, const char *t) {
    (void)h; MtForeignHandle *fh = d;
    if (t != NULL) snprintf(fh->title, sizeof fh->title, "%s", t);
}
static void mt_fh_app_id(void *d, struct ext_foreign_toplevel_handle_v1 *h, const char *a) {
    (void)d; (void)h; (void)a;
}
static void mt_fh_identifier(void *d, struct ext_foreign_toplevel_handle_v1 *h, const char *i) {
    (void)d; (void)h; (void)i;
}
static const struct ext_foreign_toplevel_handle_v1_listener mt_fh_listener = {
    .closed = mt_fh_closed, .done = mt_fh_done, .title = mt_fh_title,
    .app_id = mt_fh_app_id, .identifier = mt_fh_identifier,
};
static void mt_ftl_toplevel(void *d, struct ext_foreign_toplevel_list_v1 *l,
                            struct ext_foreign_toplevel_handle_v1 *h) {
    (void)l;
    MtForeignHandle *fh = d;
    fh->handle = h;
    ext_foreign_toplevel_handle_v1_add_listener(h, &mt_fh_listener, fh);
}
static void mt_ftl_finished(void *d, struct ext_foreign_toplevel_list_v1 *l) {
    (void)d; (void)l;
}
static const struct ext_foreign_toplevel_list_v1_listener mt_ftl_listener = {
    .toplevel = mt_ftl_toplevel, .finished = mt_ftl_finished,
};

static int mt_capture_output_session(MtClient *c, MtTop *optional_top,
                                     struct ext_image_copy_capture_manager_v1 *mgr,
                                     struct ext_image_capture_source_v1 *source,
                                     uint32_t expect_w, uint32_t expect_h,
                                     int check_output_bar, int check_toplevel_color) {
    struct ext_image_copy_capture_session_v1 *ses =
        ext_image_copy_capture_manager_v1_create_session(mgr, source, 0);
    if (ses == NULL) return 0;
    MtSession ss;
    memset(&ss, 0, sizeof ss);
    ext_image_copy_capture_session_v1_add_listener(ses, &mt_session_listener, &ss);
    mt_pump(c, 6);
    if (!ss.done || ss.buffer_size_events != 1 || ss.w != expect_w || ss.h != expect_h
        || ss.shm_format_events < 1 || ss.format != WL_SHM_FORMAT_XRGB8888) {
        fprintf(stderr, "instantwm[test]: capture constraints w=%u h=%u done=%d fmt=%u/%d\n",
                ss.w, ss.h, ss.done, ss.format, ss.shm_format_events);
        return 0;
    }
    if (ss.dmabuf_device_events > 1
        || (ss.dmabuf_device_events == 1 && ss.dmabuf_device_len != (int)sizeof(dev_t))) {
        fprintf(stderr, "instantwm[test]: capture dmabuf device events=%d len=%d\n",
                ss.dmabuf_device_events, ss.dmabuf_device_len);
        return 0;
    }
    for (int i = 0; i < ss.dma_fmt_count; i++) {
        if (ss.dma_fmts[i].nmods <= 0 || ss.dma_fmts[i].mod_event_len <= 0
            || ss.dma_fmts[i].mod_event_len % (int)sizeof(uint64_t) != 0)
            return 0;
    }
    MtShm shm;
    memset(&shm, 0, sizeof shm);
    shm.fd = -1;
    if (!mt_shm_create(c, &shm, (int32_t)expect_w, (int32_t)expect_h,
                       WL_SHM_FORMAT_XRGB8888, 0u)) return 0;
    struct ext_image_copy_capture_frame_v1 *frame =
        ext_image_copy_capture_session_v1_create_frame(ses);
    MtFrame fs;
    memset(&fs, 0, sizeof fs);
    ext_image_copy_capture_frame_v1_add_listener(frame, &mt_frame_listener, &fs);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, shm.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, (int32_t)expect_w, (int32_t)expect_h);
    ext_image_copy_capture_frame_v1_capture(frame);
    mt_pump(c, 8);
    int ok = 1;
    if (fs.failed != 0 || fs.ready != 1 || fs.transform != 1 || fs.transform_value != 0
        || fs.damage_events < 1 || fs.presentation != 1) {
        fprintf(stderr, "instantwm[test]: capture frame ready=%d failed=%d reason=%u\n",
                fs.ready, fs.failed, fs.failure_reason);
        ok = 0;
    } else if (check_output_bar) {
        /* red bar at (0..64, 0..10), background dark below it */
        const uint8_t *p = shm.data + ((size_t)5 * expect_w + 5u) * 4u;
        const uint8_t *q = shm.data + ((size_t)20 * expect_w + 5u) * 4u;
        int red = p[2] > 200 && p[1] < 60 && p[0] < 60;
        int dark = q[2] < 80 && q[1] < 80 && q[0] < 80;
        if (!red || !dark) {
            fprintf(stderr, "instantwm[test]: output capture pixels %02x%02x%02x / %02x%02x%02x\n",
                    p[0], p[1], p[2], q[0], q[1], q[2]);
            ok = 0;
        }
    } else if (check_toplevel_color) {
        const uint8_t *p = shm.data + ((size_t)(expect_h / 2u) * expect_w + expect_w / 2u) * 4u;
        if (!(p[0] > 200 && p[1] < 60 && p[2] < 60)) {
            fprintf(stderr, "instantwm[test]: toplevel capture pixel %02x%02x%02x\n",
                    p[0], p[1], p[2]);
            ok = 0;
        }
    }
    ext_image_copy_capture_frame_v1_destroy(frame);
    mt_pump(c, 2);
    if (ok) {
        /* Wrong-size buffer must produce failed(buffer_constraints), no ready. */
        MtShm bad;
        memset(&bad, 0, sizeof bad);
        bad.fd = -1;
        if (mt_shm_create(c, &bad, 8, 8, WL_SHM_FORMAT_XRGB8888, 0u)) {
            struct ext_image_copy_capture_frame_v1 *bf =
                ext_image_copy_capture_session_v1_create_frame(ses);
            MtFrame bfs;
            memset(&bfs, 0, sizeof bfs);
            ext_image_copy_capture_frame_v1_add_listener(bf, &mt_frame_listener, &bfs);
            ext_image_copy_capture_frame_v1_attach_buffer(bf, bad.buffer);
            ext_image_copy_capture_frame_v1_capture(bf);
            mt_pump(c, 6);
            if (bfs.failed != 1 || bfs.ready != 0 || bfs.failure_reason
                != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) {
                fprintf(stderr, "instantwm[test]: bad capture failed=%d ready=%d reason=%u\n",
                        bfs.failed, bfs.ready, bfs.failure_reason);
                ok = 0;
            }
            ext_image_copy_capture_frame_v1_destroy(bf);
            mt_shm_destroy(&bad);
        }
    }
    if (optional_top != NULL) {
        /* Session stopped notification when a foreign toplevel disappears is
         * verified by the caller after this helper returns; here just report
         * the session alive state via ss.stopped. */
        (void)optional_top;
    }
    mt_shm_destroy(&shm);
    return ok;
}

int32_t wmwl_test_image_capture(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c;
    MtTop top;
    memset(&c, 0, sizeof c);
    memset(&top, 0, sizeof top);
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_output_image_capture_source_manager_v1 *osrc_mgr = NULL;
    struct ext_foreign_toplevel_image_capture_source_manager_v1 *fsrc_mgr = NULL;
    struct ext_foreign_toplevel_list_v1 *ftl = NULL;
    struct ext_image_capture_source_v1 *src_out = NULL;
    struct ext_image_capture_source_v1 *src_top = NULL;
    struct ext_image_copy_capture_session_v1 *top_session = NULL;
    struct ext_image_copy_capture_session_v1 *cursor_ses = NULL;
    struct ext_image_copy_capture_cursor_session_v1 *cs = NULL;
    struct wl_pointer *pointer = NULL;
    MtForeignHandle fh;
    MtCursorSess css;
    MtSession top_ss;
    MtShm cursor_shm;
    memset(&fh, 0, sizeof fh);
    memset(&css, 0, sizeof css);
    memset(&top_ss, 0, sizeof top_ss);
    memset(&cursor_shm, 0, sizeof cursor_shm);
    cursor_shm.fd = -1;
    int32_t rc = 0;
    if (!mt_open(h, handle, &c)) return -1;
    mgr = mt_bind(&c, "ext_image_copy_capture_manager_v1",
                  &ext_image_copy_capture_manager_v1_interface, 1);
    osrc_mgr = mt_bind(&c, "ext_output_image_capture_source_manager_v1",
                       &ext_output_image_capture_source_manager_v1_interface, 1);
    fsrc_mgr = mt_bind(&c, "ext_foreign_toplevel_image_capture_source_manager_v1",
                       &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
    if (mgr == NULL || osrc_mgr == NULL || fsrc_mgr == NULL || c.output == NULL) goto out;

    /* Known red bar for output pixel verification. */
    uint32_t bar = wmwl_create_bar(handle, 0, 0, 64, 10);
    if (bar == 0) goto out;
    if (!wmwl_draw_begin(handle, bar, 64, 10)) goto out;
    if (!wmwl_draw_rect(handle, 0, 0, 64, 10, 0xFFFF0000u)) goto out;
    if (!wmwl_draw_present(handle, bar)) goto out;

    /* Output source session. */
    src_out = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src_out == NULL) goto out;
    if (!mt_capture_output_session(&c, NULL, mgr, src_out, (uint32_t)h->width,
                                   (uint32_t)h->height, 1, 0)) {
        /* capture needs GL: probe once to decide skip vs fail */
        uint8_t probe[4];
        if (!capture_scene_rgba(h, 0, 0, 1, 1, probe)) { rc = -1; goto out; }
        goto out;
    }

    /* Foreign-toplevel source: map a blue 80x60 toplevel. */
    if (!mt_top_create(&c, &top, "capture-target", 120, 30, 80, 60, 0xFF0000FFu)) goto out;
    ftl = mt_bind(&c, "ext_foreign_toplevel_list_v1", &ext_foreign_toplevel_list_v1_interface, 1);
    if (ftl == NULL) goto out;
    ext_foreign_toplevel_list_v1_add_listener(ftl, &mt_ftl_listener, &fh);
    mt_pump(&c, 6);
    if (fh.handle == NULL || strcmp(fh.title, "capture-target") != 0) goto out;
    src_top = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(fsrc_mgr, fh.handle);
    if (src_top == NULL) goto out;
    top_session = ext_image_copy_capture_manager_v1_create_session(mgr, src_top, 0);
    if (top_session == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(top_session, &mt_session_listener, &top_ss);
    /* Reuse a fresh session through a tiny direct capture (helper creates its own
     * session; instead drive this session directly to also observe `stopped`). */
    mt_pump(&c, 4);
    if (!top_ss.done || top_ss.w != 80u || top_ss.h != 60u) goto out;
    {
        MtShm tshm;
        memset(&tshm, 0, sizeof tshm);
        tshm.fd = -1;
        if (!mt_shm_create(&c, &tshm, 80, 60, WL_SHM_FORMAT_XRGB8888, 0u)) goto out;
        struct ext_image_copy_capture_frame_v1 *tf =
            ext_image_copy_capture_session_v1_create_frame(top_session);
        MtFrame tfs;
        memset(&tfs, 0, sizeof tfs);
        ext_image_copy_capture_frame_v1_add_listener(tf, &mt_frame_listener, &tfs);
        ext_image_copy_capture_frame_v1_attach_buffer(tf, tshm.buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(tf, 0, 0, 80, 60);
        ext_image_copy_capture_frame_v1_capture(tf);
        mt_pump(&c, 8);
        int ok = tfs.ready == 1 && tfs.failed == 0;
        if (ok) {
            const uint8_t *p = tshm.data + ((size_t)30 * 80u + 40u) * 4u;
            /* Scene content is blue (RGBA 0,0,255); the captured shm buffer
             * is XRGB8888 memory order B,G,R,X -> p[0] is blue. */
            ok = p[0] > 200 && p[1] < 60 && p[2] < 60;
            if (!ok) fprintf(stderr, "instantwm[test]: foreign toplevel pixel %02x%02x%02x\n",
                             p[0], p[1], p[2]);
        }
        ext_image_copy_capture_frame_v1_destroy(tf);
        mt_shm_destroy(&tshm);
        if (!ok) goto out;
    }

    /* Pointer cursor session + cursor capture session (built-in cursor bitmap). */
    if (c.seat != NULL) {
        pointer = wl_seat_get_pointer(c.seat);
        mt_pump(&c, 2);
    }
    if (pointer != NULL) {
        cs = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(mgr, src_out, pointer);
        if (cs == NULL) goto out;
        ext_image_copy_capture_cursor_session_v1_add_listener(cs, &mt_cursor_sess_listener, &css);
        mt_pump(&c, 6);
        if (css.enter < 1 || css.position < 1 || css.hotspot < 1) goto out;
        cursor_ses = ext_image_copy_capture_cursor_session_v1_get_capture_session(cs);
        if (cursor_ses == NULL) goto out;
        MtSession cur_ss;
        memset(&cur_ss, 0, sizeof cur_ss);
        ext_image_copy_capture_session_v1_add_listener(cursor_ses, &mt_session_listener, &cur_ss);
        mt_pump(&c, 4);
        if (!cur_ss.done || cur_ss.w == 0u || cur_ss.h == 0u
            || cur_ss.format != WL_SHM_FORMAT_ARGB8888) goto out;
        if (!mt_shm_create(&c, &cursor_shm, (int32_t)cur_ss.w, (int32_t)cur_ss.h,
                           WL_SHM_FORMAT_ARGB8888, 0u)) goto out;
        struct ext_image_copy_capture_frame_v1 *cf =
            ext_image_copy_capture_session_v1_create_frame(cursor_ses);
        MtFrame cfs;
        memset(&cfs, 0, sizeof cfs);
        ext_image_copy_capture_frame_v1_add_listener(cf, &mt_frame_listener, &cfs);
        ext_image_copy_capture_frame_v1_attach_buffer(cf, cursor_shm.buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(cf, 0, 0, (int32_t)cur_ss.w,
                                                      (int32_t)cur_ss.h);
        ext_image_copy_capture_frame_v1_capture(cf);
        mt_pump(&c, 6);
        if (cfs.ready != 1 || cfs.failed != 0) goto out;
        int any = 0;
        for (size_t i = 0; i < (size_t)cur_ss.w * (size_t)cur_ss.h; i++) {
            if (cursor_shm.data[i * 4 + 3] != 0) { any = 1; break; }
        }
        if (!any) goto out;
        /* Live cursor position follows pointer motion during an active session. */
        int prev_pos = css.position;
        host_pointer_motion(h, 150.0, 90.0);
        mt_pump(&c, 4);
        if (css.position <= prev_pos || css.px != 150 || css.py != 90) goto out;
        ext_image_copy_capture_frame_v1_destroy(cf);
    }

    /* Destroying the toplevel stops its capture session. */
    mt_top_destroy(&top);
    mt_pump(&c, 8);
    if (top_ss.stopped < 1) {
        fprintf(stderr, "instantwm[test]: toplevel capture not stopped (stopped=%d)\n",
                top_ss.stopped);
        goto out;
    }
    rc = 1;
out:
    if (top_session != NULL) ext_image_copy_capture_session_v1_destroy(top_session);
    if (cursor_ses != NULL) ext_image_copy_capture_session_v1_destroy(cursor_ses);
    if (cs != NULL) ext_image_copy_capture_cursor_session_v1_destroy(cs);
    if (pointer != NULL) wl_pointer_destroy(pointer);
    if (cursor_shm.buffer != NULL || cursor_shm.data != NULL) mt_shm_destroy(&cursor_shm);
    if (top.surface != NULL) mt_top_destroy(&top);
    if (src_top != NULL) ext_image_capture_source_v1_destroy(src_top);
    if (src_out != NULL) ext_image_capture_source_v1_destroy(src_out);
    if (ftl != NULL) ext_foreign_toplevel_list_v1_destroy(ftl);
    if (fsrc_mgr != NULL) ext_foreign_toplevel_image_capture_source_manager_v1_destroy(fsrc_mgr);
    if (osrc_mgr != NULL) ext_output_image_capture_source_manager_v1_destroy(osrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    mt_close(&c);
    return rc;
}

/* --- capture cursor / dmabuf helpers -------------------------------------- */

typedef struct MtEnvSave {
    char *path;
    char *theme;
    char *size;
} MtEnvSave;

static void mt_env_save(MtEnvSave *s) {
    const char *p = getenv("XCURSOR_PATH");
    const char *t = getenv("XCURSOR_THEME");
    const char *z = getenv("XCURSOR_SIZE");
    s->path = p != NULL ? strdup(p) : NULL;
    s->theme = t != NULL ? strdup(t) : NULL;
    s->size = z != NULL ? strdup(z) : NULL;
}

static void mt_env_restore(MtEnvSave *s) {
    if (s->path != NULL) setenv("XCURSOR_PATH", s->path, 1); else unsetenv("XCURSOR_PATH");
    if (s->theme != NULL) setenv("XCURSOR_THEME", s->theme, 1); else unsetenv("XCURSOR_THEME");
    if (s->size != NULL) setenv("XCURSOR_SIZE", s->size, 1); else unsetenv("XCURSOR_SIZE");
    free(s->path); free(s->theme); free(s->size);
    memset(s, 0, sizeof *s);
}

static void mt_put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* Write an 8x8 test cursor (subtype/size 8, hotspot 2,3): pixel (0,0) red,
 * (7,0) blue, all other pixels green, all opaque. */
static int mt_write_test_xcursor(const char *path) {
    int w = 8, h = 8;
    size_t total = 16u + 12u + 36u + (size_t)w * (size_t)h * 4u;
    uint8_t *b = calloc(1, total);
    if (b == NULL) return 0;
    mt_put_u32(b + 0, 0x72756358u);
    mt_put_u32(b + 4, 16u);
    mt_put_u32(b + 8, 0x00010000u);
    mt_put_u32(b + 12, 1u);
    mt_put_u32(b + 16, 0xfffd0002u);
    mt_put_u32(b + 20, 8u);
    mt_put_u32(b + 24, 28u);
    mt_put_u32(b + 28, 36u);
    mt_put_u32(b + 32, 0xfffd0002u);
    mt_put_u32(b + 36, 8u);
    mt_put_u32(b + 40, 0x00010000u);
    mt_put_u32(b + 44, (uint32_t)w);
    mt_put_u32(b + 48, (uint32_t)h);
    mt_put_u32(b + 52, 2u);
    mt_put_u32(b + 56, 3u);
    mt_put_u32(b + 60, 0u);
    uint8_t *px = b + 64;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t r = 0, g = 255, bl = 0;
            if (x == 0 && y == 0) { r = 255; g = 0; bl = 0; }
            else if (x == 7 && y == 0) { r = 0; g = 0; bl = 255; }
            uint8_t *p = px + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            p[0] = bl; p[1] = g; p[2] = r; p[3] = 255;
        }
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { free(b); return 0; }
    size_t off = 0;
    int ok = 1;
    while (off < total) {
        ssize_t n = write(fd, b + off, total - off);
        if (n <= 0) { ok = 0; break; }
        off += (size_t)n;
    }
    close(fd);
    free(b);
    return ok;
}

static int mt_setup_fake_cursor(char *base, size_t base_cap, MtEnvSave *env) {
    memset(env, 0, sizeof *env);
    mt_env_save(env);
    const char *tmp = getenv("TMPDIR");
    if (tmp == NULL || tmp[0] == 0) tmp = "/tmp";
    if (snprintf(base, base_cap, "%s/instantwm-xcur-XXXXXX", tmp) >= (int)base_cap) {
        mt_env_restore(env);
        return 0;
    }
    if (mkdtemp(base) == NULL) {
        mt_env_restore(env);
        return 0;
    }
    char dir[512], path[600];
    snprintf(dir, sizeof dir, "%s/FakeTheme", base);
    if (mkdir(dir, 0755) != 0) { mt_env_restore(env); return 0; }
    snprintf(dir, sizeof dir, "%s/FakeTheme/cursors", base);
    if (mkdir(dir, 0755) != 0) { mt_env_restore(env); return 0; }
    snprintf(path, sizeof path, "%s/FakeTheme/cursors/left_ptr", base);
    if (!mt_write_test_xcursor(path)) { mt_env_restore(env); return 0; }
    /* Split Inherits across the 4 KiB read boundary, without a final newline. */
    snprintf(dir, sizeof dir, "%s/Child", base);
    if (mkdir(dir, 0755) != 0) { mt_env_restore(env); return 0; }
    snprintf(path, sizeof path, "%s/Child/index.theme", base);
    FILE *index = fopen(path, "w");
    if (!index) { mt_env_restore(env); return 0; }
    for (int i = 0; i < 31; ++i) fprintf(index, "#%126s\n", "");
    fprintf(index, "#%122s\nInherits=Missing, FakeTheme", "");
    if (fclose(index) != 0) { mt_env_restore(env); return 0; }
    setenv("XCURSOR_PATH", base, 1);
    setenv("XCURSOR_THEME", "Child", 1);
    setenv("XCURSOR_SIZE", "8", 1);
    return 1;
}

static void mt_cleanup_fake_cursor(const char *base) {
    char path[600];
    snprintf(path, sizeof path, "%s/Child/index.theme", base);
    unlink(path);
    snprintf(path, sizeof path, "%s/Child", base);
    rmdir(path);
    snprintf(path, sizeof path, "%s/FakeTheme/cursors/left_ptr", base);
    unlink(path);
    snprintf(path, sizeof path, "%s/FakeTheme/cursors", base);
    rmdir(path);
    snprintf(path, sizeof path, "%s/FakeTheme", base);
    rmdir(path);
    rmdir(base);
}

/* Count reads on the calling thread only. No timing threshold or dependency
 * on procfs for the functional cursor checks. */
static long mt_read_count(void) {
    FILE *io = fopen("/proc/thread-self/io", "r");
    if (!io) return -1;
    char line[128];
    long reads = -1;
    while (fgets(line, sizeof line, io)) {
        if (sscanf(line, "syscr: %ld", &reads) == 1) break;
    }
    fclose(io);
    return reads;
}

int32_t wmwl_test_image_capture_cursor(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (getenv("INSTANTWM_TEST_SKIP_CURSOR_THEME") != NULL) return -1;
    char base[256] = { 0 };
    MtEnvSave env;
    if (!mt_setup_fake_cursor(base, sizeof base, &env)) return -1;
    MtClient c;
    memset(&c, 0, sizeof c);
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_output_image_capture_source_manager_v1 *osrc_mgr = NULL;
    struct ext_image_capture_source_v1 *src_out = NULL;
    struct ext_image_copy_capture_cursor_session_v1 *cs = NULL;
    struct ext_image_copy_capture_session_v1 *cursor_ses = NULL;
    struct ext_image_copy_capture_session_v1 *paint_ses = NULL;
    struct ext_image_copy_capture_session_v1 *plain_ses = NULL;
    struct wl_pointer *pointer = NULL;
    MtCursorSess css;
    MtSession cur_ss, paint_ss, plain_ss;
    MtShm cursor_shm, paint_shm, plain_shm;
    memset(&css, 0, sizeof css);
    memset(&cur_ss, 0, sizeof cur_ss);
    memset(&paint_ss, 0, sizeof paint_ss);
    memset(&plain_ss, 0, sizeof plain_ss);
    memset(&cursor_shm, 0, sizeof cursor_shm); cursor_shm.fd = -1;
    memset(&paint_shm, 0, sizeof paint_shm); paint_shm.fd = -1;
    memset(&plain_shm, 0, sizeof plain_shm); plain_shm.fd = -1;
    int32_t rc = 0;
    int32_t out_w = h->width, out_h = h->height;

    long before = mt_read_count();
    wmwl_set_cursor(handle, 0u);
    int32_t w, height, hx, hy;
    if (!host_cursor_rgba(h, NULL, 0, &w, &height, &hx, &hy) ||
        w != 8 || height != 8 || hx != 2 || hy != 3) goto out;
    long after = mt_read_count();
    if (before >= 0 && after - before > 32) {
        fprintf(stderr, "instantwm[test]: cursor lookup made %ld reads\n", after - before);
        goto out;
    }
    /* Alternate resize edges and the default cursor. Once warmed up,
     * none should reopen the theme or read the cursor image. */
    const uint32_t shapes[] = {9u, 10u, 0u};
    for (int pass = 0; pass < 3; ++pass) {
        before = mt_read_count();
        for (size_t i = 0; i < 3; ++i) {
            wmwl_set_cursor(handle, shapes[i]);
            if (!host_cursor_rgba(h, NULL, 0, &w, &height, &hx, &hy)) goto out;
        }
        after = mt_read_count();
        if (w != 8 || height != 8 || hx != 2 || hy != 3) goto out;
        /* One read for the counter itself. */
        if (pass && before >= 0 && after - before > 1) goto out;
    }
    host_pointer_motion(h, 100.0, 80.0);
    if (!mt_open(h, handle, &c)) goto out;
    mgr = mt_bind(&c, "ext_image_copy_capture_manager_v1",
                  &ext_image_copy_capture_manager_v1_interface, 1);
    osrc_mgr = mt_bind(&c, "ext_output_image_capture_source_manager_v1",
                       &ext_output_image_capture_source_manager_v1_interface, 1);
    if (mgr == NULL || osrc_mgr == NULL || c.output == NULL || c.seat == NULL) goto out;
    pointer = wl_seat_get_pointer(c.seat);
    if (pointer == NULL) goto out;
    mt_pump(&c, 2);
    src_out = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src_out == NULL) goto out;

    cs = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(mgr, src_out, pointer);
    if (cs == NULL) goto out;
    ext_image_copy_capture_cursor_session_v1_add_listener(cs, &mt_cursor_sess_listener, &css);
    mt_pump(&c, 6);
    if (css.enter < 1 || css.position < 1 || css.hotspot < 1
        || css.px != 100 || css.py != 80 || css.hx != 2 || css.hy != 3) {
        fprintf(stderr, "instantwm[test]: cursor session initial enter=%d pos=%d,%d hot=%d,%d\n",
                css.enter, css.px, css.py, css.hx, css.hy);
        goto out;
    }
    cursor_ses = ext_image_copy_capture_cursor_session_v1_get_capture_session(cs);
    if (cursor_ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(cursor_ses, &mt_session_listener, &cur_ss);
    mt_pump(&c, 4);
    if (!cur_ss.done || cur_ss.w != 8u || cur_ss.h != 8u
        || cur_ss.format != WL_SHM_FORMAT_ARGB8888) {
        fprintf(stderr, "instantwm[test]: cursor session constraints %ux%u fmt=%u\n",
                cur_ss.w, cur_ss.h, cur_ss.format);
        goto out;
    }
    if (!mt_shm_create(&c, &cursor_shm, 8, 8, WL_SHM_FORMAT_ARGB8888, 0u)) goto out;
    {
        struct ext_image_copy_capture_frame_v1 *cf =
            ext_image_copy_capture_session_v1_create_frame(cursor_ses);
        MtFrame cfs;
        memset(&cfs, 0, sizeof cfs);
        ext_image_copy_capture_frame_v1_add_listener(cf, &mt_frame_listener, &cfs);
        ext_image_copy_capture_frame_v1_attach_buffer(cf, cursor_shm.buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(cf, 0, 0, 8, 8);
        ext_image_copy_capture_frame_v1_capture(cf);
        mt_pump(&c, 6);
        int ok = cfs.ready == 1 && cfs.failed == 0;
        if (ok) {
            const uint8_t *red = cursor_shm.data; /* cursor (0,0) */
            const uint8_t *green = cursor_shm.data + (1u * 8u + 1u) * 4u;
            const uint8_t *blue = cursor_shm.data + (0u * 8u + 7u) * 4u;
            ok = red[0] < 60 && red[1] < 60 && red[2] > 200 && red[3] > 200
              && green[1] > 200 && green[0] < 60 && green[2] < 60 && green[3] > 200
              && blue[0] > 200 && blue[1] < 60 && blue[2] < 60 && blue[3] > 200;
        }
        ext_image_copy_capture_frame_v1_destroy(cf);
        if (!ok) {
            fprintf(stderr, "instantwm[test]: theme cursor capture pixels wrong\n");
            goto out;
        }
    }

    /* Live cursor position/leave/enter transitions. */
    int prev_pos = css.position;
    host_pointer_motion(h, 150.0, 90.0);
    mt_pump(&c, 4);
    if (css.position <= prev_pos || css.px != 150 || css.py != 90) {
        fprintf(stderr, "instantwm[test]: cursor motion update %d,%d\n", css.px, css.py);
        goto out;
    }
    host_pointer_motion(h, -50.0, -50.0);
    mt_pump(&c, 4);
    if (css.leave < 1) { fprintf(stderr, "instantwm[test]: cursor did not leave\n"); goto out; }
    prev_pos = css.position;
    host_pointer_motion(h, 20.0, 30.0);
    mt_pump(&c, 4);
    if (css.enter < 2 || css.position <= prev_pos || css.px != 20 || css.py != 30) {
        fprintf(stderr, "instantwm[test]: cursor re-enter %d pos %d,%d\n",
                css.enter, css.px, css.py);
        goto out;
    }

    /* Output capture with paint_cursors composites the real cursor at the
     * pointer hotspot minus the cursor hotspot. */
    host_pointer_motion(h, 100.0, 80.0);
    paint_ses = ext_image_copy_capture_manager_v1_create_session(
        mgr, src_out, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS);
    if (paint_ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(paint_ses, &mt_session_listener, &paint_ss);
    mt_pump(&c, 4);
    if (!paint_ss.done || paint_ss.w != (uint32_t)out_w || paint_ss.h != (uint32_t)out_h)
        goto out;
    if (!mt_shm_create(&c, &paint_shm, out_w, out_h, WL_SHM_FORMAT_XRGB8888, 0u)) goto out;
    {
        struct ext_image_copy_capture_frame_v1 *pf =
            ext_image_copy_capture_session_v1_create_frame(paint_ses);
        MtFrame pfs;
        memset(&pfs, 0, sizeof pfs);
        ext_image_copy_capture_frame_v1_add_listener(pf, &mt_frame_listener, &pfs);
        ext_image_copy_capture_frame_v1_attach_buffer(pf, paint_shm.buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(pf, 0, 0, out_w, out_h);
        ext_image_copy_capture_frame_v1_capture(pf);
        mt_pump(&c, 8);
        int ok = pfs.ready == 1 && pfs.failed == 0;
        if (ok) {
            const uint8_t *p_red = paint_shm.data + ((size_t)77 * (size_t)out_w + 98u) * 4u;
            const uint8_t *p_green = paint_shm.data + ((size_t)78 * (size_t)out_w + 99u) * 4u;
            const uint8_t *p_blue = paint_shm.data + ((size_t)77 * (size_t)out_w + 105u) * 4u;
            const uint8_t *p_bg = paint_shm.data + ((size_t)120 * (size_t)out_w + 200u) * 4u;
            ok = p_red[2] > 200 && p_red[1] < 60 && p_red[0] < 60
              && p_green[1] > 200 && p_green[2] < 60 && p_green[0] < 60
              && p_blue[0] > 200 && p_blue[1] < 60 && p_blue[2] < 60
              && p_bg[0] < 80 && p_bg[1] < 80 && p_bg[2] < 80;
            if (!ok)
                fprintf(stderr, "instantwm[test]: paint cursor pixels %02x%02x%02x/%02x%02x%02x/%02x%02x%02x\n",
                        p_red[0], p_red[1], p_red[2], p_green[0], p_green[1], p_green[2],
                        p_blue[0], p_blue[1], p_blue[2]);
        }
        ext_image_copy_capture_frame_v1_destroy(pf);
        if (!ok) goto out;
    }

    /* Without the option the cursor is not composited. */
    plain_ses = ext_image_copy_capture_manager_v1_create_session(mgr, src_out, 0);
    if (plain_ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(plain_ses, &mt_session_listener, &plain_ss);
    mt_pump(&c, 4);
    if (!plain_ss.done) goto out;
    if (!mt_shm_create(&c, &plain_shm, out_w, out_h, WL_SHM_FORMAT_XRGB8888, 0u)) goto out;
    {
        struct ext_image_copy_capture_frame_v1 *nf =
            ext_image_copy_capture_session_v1_create_frame(plain_ses);
        MtFrame nfs;
        memset(&nfs, 0, sizeof nfs);
        ext_image_copy_capture_frame_v1_add_listener(nf, &mt_frame_listener, &nfs);
        ext_image_copy_capture_frame_v1_attach_buffer(nf, plain_shm.buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(nf, 0, 0, out_w, out_h);
        ext_image_copy_capture_frame_v1_capture(nf);
        mt_pump(&c, 8);
        int ok = nfs.ready == 1 && nfs.failed == 0;
        if (ok) {
            const uint8_t *p = plain_shm.data + ((size_t)77 * (size_t)out_w + 98u) * 4u;
            ok = p[2] < 80 && p[1] < 80 && p[0] < 80;
        }
        ext_image_copy_capture_frame_v1_destroy(nf);
        if (!ok) {
            fprintf(stderr, "instantwm[test]: cursor painted without option\n");
            goto out;
        }
    }
    /* The 8x8 theme cursor with hotspot (2,3) becomes a 12x12 upright
     * buffer at 1.5x. The hotspot stays on the desktop axes. */
    if (!wmwl_apply_output_config(handle, 1, out_w, out_h, 60000, 20, 10, 1, 1500)) goto out;
    host_pointer_motion(h, 100.0, 80.0);
    mt_pump(&c, 8);
    if (cur_ss.w != 12 || cur_ss.h != 12 || css.px != 120 || css.py != 105 ||
        css.hx != 3 || css.hy != 5 || paint_ss.w != (uint32_t)out_h || paint_ss.h != (uint32_t)out_w) {
        fprintf(stderr, "instantwm[test]: transformed cursor %ux%u pos %d,%d hotspot %d,%d\n",
                cur_ss.w, cur_ss.h, css.px, css.py, css.hx, css.hy);
        goto out;
    }
    uint8_t sample[4];
    /* Logical top left (98,77) is at (117,100.5). */
    if (!capture_scene_with_cursor(h, 117, 101, 1, 1, sample, CURSOR_PASS_ALL) ||
        sample[0] < 200 || sample[1] > 60 || sample[2] > 60) goto out;
    if (!capture_scene_with_cursor(h, 117, 101, 1, 1, sample, CURSOR_PASS_NONE) ||
        sample[0] > 80) goto out;
    rc = 1;
out:
    if (plain_ses != NULL) ext_image_copy_capture_session_v1_destroy(plain_ses);
    if (paint_ses != NULL) ext_image_copy_capture_session_v1_destroy(paint_ses);
    if (cursor_ses != NULL) ext_image_copy_capture_session_v1_destroy(cursor_ses);
    if (cs != NULL) ext_image_copy_capture_cursor_session_v1_destroy(cs);
    if (pointer != NULL) wl_pointer_destroy(pointer);
    if (cursor_shm.buffer != NULL || cursor_shm.data != NULL) mt_shm_destroy(&cursor_shm);
    if (paint_shm.buffer != NULL || paint_shm.data != NULL) mt_shm_destroy(&paint_shm);
    if (plain_shm.buffer != NULL || plain_shm.data != NULL) mt_shm_destroy(&plain_shm);
    if (src_out != NULL) ext_image_capture_source_v1_destroy(src_out);
    if (osrc_mgr != NULL) ext_output_image_capture_source_manager_v1_destroy(osrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    mt_close(&c);
    mt_cleanup_fake_cursor(base);
    mt_env_restore(&env);
    return rc;
}

static void mt_dma_noop_format(void *d, struct zwp_linux_dmabuf_v1 *m, uint32_t f) {
    (void)d; (void)m; (void)f;
}
static void mt_dma_noop_modifier(void *d, struct zwp_linux_dmabuf_v1 *m, uint32_t f,
                                uint32_t hi, uint32_t lo) {
    (void)d; (void)m; (void)f; (void)hi; (void)lo;
}
static const struct zwp_linux_dmabuf_v1_listener mt_dma_listener = {
    .format = mt_dma_noop_format, .modifier = mt_dma_noop_modifier,
};
static void mt_dma_params_created(void *d, struct zwp_linux_buffer_params_v1 *p,
                                  struct wl_buffer *b) {
    (void)d; (void)p; (void)b;
}
static void mt_dma_params_failed(void *d, struct zwp_linux_buffer_params_v1 *p) {
    (void)p;
    int *failed = d;
    if (failed != NULL) *failed = 1;
}
static const struct zwp_linux_buffer_params_v1_listener mt_dma_params_listener = {
    .created = mt_dma_params_created, .failed = mt_dma_params_failed,
};

static int mt_dma_red_index(uint32_t format) {
    switch (format) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888: return 2;
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888: return 0;
    case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_RGBA8888: return 3;
    case DRM_FORMAT_BGRX8888:
    case DRM_FORMAT_BGRA8888: return 1;
    default: return -1;
    }
}

static int mt_dma_rgb_indices(uint32_t format, int *ri, int *gi, int *bi) {
    switch (format) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888: *ri = 2; *gi = 1; *bi = 0; return 1;
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888: *ri = 0; *gi = 1; *bi = 2; return 1;
    case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_RGBA8888: *ri = 3; *gi = 2; *bi = 1; return 1;
    case DRM_FORMAT_BGRX8888:
    case DRM_FORMAT_BGRA8888: *ri = 1; *gi = 2; *bi = 3; return 1;
    default: return 0;
    }
}

int32_t wmwl_test_image_capture_dmabuf(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c;
    memset(&c, 0, sizeof c);
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_output_image_capture_source_manager_v1 *osrc_mgr = NULL;
    struct ext_image_capture_source_v1 *src_out = NULL;
    struct ext_image_copy_capture_session_v1 *ses = NULL;
    struct zwp_linux_dmabuf_v1 *dma = NULL;
    struct zwp_linux_buffer_params_v1 *params = NULL;
    struct wl_buffer *buffer = NULL;
    MtSession ss;
    memset(&ss, 0, sizeof ss);
    int ufd = -1, memfd = -1, dmafd = -1, card_fd = -1;
    uint32_t dumb_handle = 0;
    int have_dumb = 0;
    uint8_t *map = NULL;
    size_t map_size = 0;
    int32_t rc = 0;

    uint32_t bar = wmwl_create_bar(handle, 0, 0, 64, 10);
    if (bar == 0) goto out;
    if (!wmwl_draw_begin(handle, bar, 64, 10)) goto out;
    if (!wmwl_draw_rect(handle, 0, 0, 64, 10, 0xFFFF0000u)) goto out;
    if (!wmwl_draw_present(handle, bar)) goto out;

    if (!mt_open(h, handle, &c)) goto out;
    mgr = mt_bind(&c, "ext_image_copy_capture_manager_v1",
                  &ext_image_copy_capture_manager_v1_interface, 1);
    osrc_mgr = mt_bind(&c, "ext_output_image_capture_source_manager_v1",
                       &ext_output_image_capture_source_manager_v1_interface, 1);
    if (mgr == NULL || osrc_mgr == NULL || c.output == NULL) goto out;
    src_out = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src_out == NULL) goto out;
    ses = ext_image_copy_capture_manager_v1_create_session(mgr, src_out, 0);
    if (ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(ses, &mt_session_listener, &ss);
    mt_pump(&c, 8);
    if (!ss.done) goto out;
    if (ss.dma_fmt_count == 0) { rc = -1; goto out; } /* no dmabuf constraints: skip */

    uint32_t format = 0;
    uint64_t modifier = DRM_FORMAT_MOD_LINEAR;
    int have_fmt = 0;
    for (int i = 0; i < ss.dma_fmt_count && !have_fmt; i++) {
        MtDmaFmt *df = &ss.dma_fmts[i];
        if (mt_dma_red_index(df->format) < 0 || df->nmods <= 0) continue;
        format = df->format;
        modifier = df->mods[0];
        for (int m = 0; m < df->nmods; m++) {
            if (df->mods[m] == DRM_FORMAT_MOD_LINEAR) { modifier = df->mods[m]; break; }
        }
        have_fmt = 1;
    }
    if (!have_fmt) { rc = -1; goto out; }
    int32_t w = (int32_t)ss.w, ht = (int32_t)ss.h;
    if (w <= 0 || ht <= 0) goto out;
    size_t stride = (size_t)w * 4u;
    map_size = ((size_t)stride * (size_t)ht + 4095u) & ~(size_t)4095u;
    ufd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (ufd >= 0) {
        memfd = memfd_create("instantwm-capture-dmabuf", MFD_CLOEXEC);
        if (memfd < 0) goto out;
        if (ftruncate(memfd, (off_t)map_size) != 0) goto out;
        map = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
        if (map == MAP_FAILED) { map = NULL; goto out; }
        memset(map, 0x55, map_size);
        struct udmabuf_create create;
        memset(&create, 0, sizeof create);
        create.memfd = (uint32_t)memfd;
        create.flags = UDMABUF_FLAGS_CLOEXEC;
        create.offset = 0;
        create.size = map_size;
        dmafd = (int)ioctl(ufd, UDMABUF_CREATE, &create);
        if (dmafd < 0) goto out;
    } else {
        /* Fall back to a DRM dumb buffer exported as a dma-buf (card0 is
         * readable for video-group users even when render nodes are not). */
        card_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (card_fd < 0) { rc = -1; goto out; }
        struct drm_mode_create_dumb creq;
        memset(&creq, 0, sizeof creq);
        creq.width = (uint32_t)w;
        creq.height = (uint32_t)ht;
        creq.bpp = 32;
        if (ioctl(card_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) != 0) {
            rc = -1;
            goto out;
        }
        dumb_handle = creq.handle;
        have_dumb = 1;
        stride = creq.pitch;
        map_size = creq.size;
        if (drmPrimeHandleToFD(card_fd, creq.handle, DRM_CLOEXEC, &dmafd) != 0 || dmafd < 0) {
            rc = -1;
            goto out;
        }
        struct drm_mode_map_dumb mreq;
        memset(&mreq, 0, sizeof mreq);
        mreq.handle = creq.handle;
        if (ioctl(card_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) != 0) {
            rc = -1;
            goto out;
        }
        map = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, card_fd,
                   (off_t)mreq.offset);
        if (map == MAP_FAILED) { map = NULL; rc = -1; goto out; }
        memset(map, 0x55, map_size);
    }
    dma = mt_bind(&c, "zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, 4);
    if (dma == NULL) goto out;
    zwp_linux_dmabuf_v1_add_listener(dma, &mt_dma_listener, NULL);
    params = zwp_linux_dmabuf_v1_create_params(dma);
    if (params == NULL) goto out;
    int dma_failed = 0;
    zwp_linux_buffer_params_v1_add_listener(params, &mt_dma_params_listener, &dma_failed);
    zwp_linux_buffer_params_v1_add(params, dmafd, 0, 0, (uint32_t)stride,
                                   (uint32_t)(modifier >> 32), (uint32_t)(modifier & 0xFFFFFFFFu));
    buffer = zwp_linux_buffer_params_v1_create_immed(params, w, ht, format, 0);
    if (buffer == NULL) goto out;
    mt_pump(&c, 6);
    if (dma_failed) {
        fprintf(stderr, "instantwm[test]: dmabuf buffer creation failed\n");
        goto out;
    }
    {
        struct ext_image_copy_capture_frame_v1 *frame =
            ext_image_copy_capture_session_v1_create_frame(ses);
        MtFrame fs;
        memset(&fs, 0, sizeof fs);
        ext_image_copy_capture_frame_v1_add_listener(frame, &mt_frame_listener, &fs);
        ext_image_copy_capture_frame_v1_attach_buffer(frame, buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, w, ht);
        ext_image_copy_capture_frame_v1_capture(frame);
        mt_pump(&c, 10);
        if (fs.failed != 0 || fs.ready != 1) {
            fprintf(stderr, "instantwm[test]: dmabuf capture ready=%d failed=%d reason=%u\n",
                    fs.ready, fs.failed, fs.failure_reason);
            ext_image_copy_capture_frame_v1_destroy(frame);
            goto out;
        }
        int red = mt_dma_red_index(format);
        int ri = 0, gi = 0, bi = 0;
        mt_dma_rgb_indices(format, &ri, &gi, &bi);
        const uint8_t *p = map + ((size_t)5 * stride + 5u * 4u);
        int ok = red >= 0 && p[ri] > 200 && p[gi] < 80 && p[bi] < 80;
        const uint8_t *bg = map + ((size_t)(ht - 6) * stride + 5u * 4u);
        if (ok && (bg[ri] > 120 || bg[gi] > 120 || bg[bi] > 120)) ok = 0;
        if (!ok) {
            fprintf(stderr, "instantwm[test]: dmabuf capture pixels %02x%02x%02x%02x fmt=%08x\n",
                    p[0], p[1], p[2], p[3], format);
        }
        ext_image_copy_capture_frame_v1_destroy(frame);
        if (!ok) goto out;
    }
    rc = 1;
out:
    if (buffer != NULL) wl_buffer_destroy(buffer);
    if (params != NULL) zwp_linux_buffer_params_v1_destroy(params);
    if (dma != NULL) zwp_linux_dmabuf_v1_destroy(dma);
    if (ses != NULL) ext_image_copy_capture_session_v1_destroy(ses);
    if (src_out != NULL) ext_image_capture_source_v1_destroy(src_out);
    if (osrc_mgr != NULL) ext_output_image_capture_source_manager_v1_destroy(osrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    mt_close(&c);
    if (map != NULL) munmap(map, map_size);
    if (dmafd >= 0) close(dmafd);
    if (memfd >= 0) close(memfd);
    if (ufd >= 0) close(ufd);
    if (have_dumb && card_fd >= 0) {
        struct drm_mode_destroy_dumb dreq;
        memset(&dreq, 0, sizeof dreq);
        dreq.handle = dumb_handle;
        ioctl(card_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    if (card_fd >= 0) close(card_fd);
    return rc;
}

/* ========================================================================= */
/* 3. wlr-gamma-control-unstable-v1                                          */
/* ========================================================================= */

typedef struct MtGamma {
    int failed;
    int size_events;
    uint32_t size;
} MtGamma;
static void mt_gamma_size(void *d, struct zwlr_gamma_control_v1 *g, uint32_t size) {
    (void)g; MtGamma *st = d; st->size = size; st->size_events++;
}
static void mt_gamma_failed(void *d, struct zwlr_gamma_control_v1 *g) {
    (void)g; ((MtGamma *)d)->failed++;
}
static const struct zwlr_gamma_control_v1_listener mt_gamma_listener = {
    .gamma_size = mt_gamma_size, .failed = mt_gamma_failed,
};

static int mt_gamma_is_identity(const uint16_t *tab) {
    for (uint32_t i = 0; i < 3u * 256u; i++) {
        if (tab[i] != (uint16_t)((i % 256u) * 257u)) return 0;
    }
    return 1;
}

static int mt_gamma_custom_fd(const char *name, uint16_t base) {
    size_t tsize = 3u * 256u * 2u;
    int fd = memfd_create(name, MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)tsize) != 0) { close(fd); return -1; }
    uint16_t *tab = mmap(NULL, tsize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (tab == MAP_FAILED) { close(fd); return -1; }
    for (uint32_t ch = 0; ch < 3u; ch++) {
        for (uint32_t i = 0; i < 256u; i++)
            tab[ch * 256u + i] = (uint16_t)(ch * base + i * 100u);
    }
    munmap(tab, tsize);
    return fd;
}

int32_t wmwl_test_gamma(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c1, c2, c3, c4, c5;
    memset(&c1, 0, sizeof c1); memset(&c2, 0, sizeof c2);
    memset(&c3, 0, sizeof c3); memset(&c4, 0, sizeof c4);
    memset(&c5, 0, sizeof c5);
    struct zwlr_gamma_control_manager_v1 *m1 = NULL, *m2 = NULL, *m3 = NULL, *m4 = NULL, *m5 = NULL;
    struct zwlr_gamma_control_v1 *g1 = NULL, *g2 = NULL, *g3 = NULL, *g4 = NULL, *g5 = NULL;
    MtGamma s1, s2, s3, s4, s5;
    memset(&s1, 0, sizeof s1); memset(&s2, 0, sizeof s2);
    memset(&s3, 0, sizeof s3); memset(&s4, 0, sizeof s4);
    memset(&s5, 0, sizeof s5);
    int32_t rc = 0;
    int stage = 0;
    if (!mt_open(h, handle, &c1)) goto out;
    m1 = mt_bind(&c1, "zwlr_gamma_control_manager_v1",
                 &zwlr_gamma_control_manager_v1_interface, 1);
    if (m1 == NULL || c1.output == NULL) goto out;
    stage = 1;
    g1 = zwlr_gamma_control_manager_v1_get_gamma_control(m1, c1.output);
    zwlr_gamma_control_v1_add_listener(g1, &mt_gamma_listener, &s1);
    mt_pump(&c1, 6);
    if (s1.size_events != 1 || s1.size != 256u || s1.failed != 0) goto out;
    stage = 2;

    /* Exclusive: second control fails on the same output. */
    if (!mt_open(h, handle, &c2)) goto out;
    m2 = mt_bind(&c2, "zwlr_gamma_control_manager_v1",
                 &zwlr_gamma_control_manager_v1_interface, 1);
    if (m2 == NULL || c2.output == NULL) goto out;
    g2 = zwlr_gamma_control_manager_v1_get_gamma_control(m2, c2.output);
    zwlr_gamma_control_v1_add_listener(g2, &mt_gamma_listener, &s2);
    mt_pump(&c2, 6);
    if (s2.failed != 1 || s2.size_events != 0) { fprintf(stderr, "gamma2 failed=%d size=%d\n", s2.failed, s2.size_events); goto out; }
    stage = 3;

    /* Valid table: cached in the host and queried back exactly. */
    size_t tsize = 3u * 256u * 2u;
    int32_t gen_idle = wmwl_gamma_generation(handle);
    if (gen_idle < 0) goto out;
    int fd = mt_gamma_custom_fd("instantwm-gamma", 20000u);
    if (fd < 0) goto out;
    zwlr_gamma_control_v1_set_gamma(g1, fd);
    mt_pump(&c1, 4);
    close(fd);
    if (wmwl_gamma_active(handle) != 1) { fprintf(stderr, "gamma active %d\n", wmwl_gamma_active(handle)); goto out; }
    if (wmwl_gamma_generation(handle) != gen_idle + 1) goto out;
    uint16_t q[768];
    if (wmwl_gamma_table(handle, q, 768) != 768) goto out;
    for (uint32_t ch = 0; ch < 3u; ch++) {
        for (uint32_t i = 0; i < 256u; i++) {
            if (q[ch * 256u + i] != (uint16_t)(ch * 20000u + i * 100u)) { fprintf(stderr, "table mismatch ch=%u i=%u got=%u\n", ch, i, q[ch*256u+i]); goto out; }
        }
    }
    int32_t gen_active = wmwl_gamma_generation(handle);
    if (gen_active != gen_idle + 1) goto out;
    stage = 4;

    /* A rejected control ignores set_gamma, and destroying it must leave the
     * owner's ramp intact. */
    {
        int reject_fd = memfd_create("instantwm-gamma-reject", MFD_CLOEXEC);
        if (reject_fd < 0) goto out;
        if (ftruncate(reject_fd, 16) != 0) { close(reject_fd); goto out; }
        zwlr_gamma_control_v1_set_gamma(g2, reject_fd);
        mt_pump(&c2, 4);
        close(reject_fd);
        if (!c2.alive || s2.failed != 1 || s2.size_events != 0) goto out;
        zwlr_gamma_control_v1_destroy(g2);
        g2 = NULL;
        mt_pump(&c2, 4);
        if (wmwl_gamma_active(handle) != 1 || wmwl_gamma_generation(handle) != gen_active) {
            fprintf(stderr, "gamma rejected destroy disturbed owner\n");
            goto out;
        }
        if (wmwl_gamma_table(handle, q, 768) != 768 || q[255] != 25500u) goto out;
    }

    /* A client binding the output/manager after gamma is active still sees
     * the exclusive control: its request gets failed, and the table stays. */
    {
        if (!mt_open(h, handle, &c4)) { fprintf(stderr, "gamma late open failed\n"); goto out; }
        stage = 41;
        m4 = mt_bind(&c4, "zwlr_gamma_control_manager_v1",
                     &zwlr_gamma_control_manager_v1_interface, 1);
        if (m4 == NULL || c4.output == NULL) { fprintf(stderr, "gamma late bind m4=%p out=%p\n", (void*)m4, (void*)c4.output); goto out; }
        g4 = zwlr_gamma_control_manager_v1_get_gamma_control(m4, c4.output);
        zwlr_gamma_control_v1_add_listener(g4, &mt_gamma_listener, &s4);
        mt_pump(&c4, 6);
        if (s4.failed != 1 || s4.size_events != 0) {
            fprintf(stderr, "gamma late client failed=%d size=%d\n", s4.failed, s4.size_events);
            goto out;
        }
        if (wmwl_gamma_active(handle) != 1 || wmwl_gamma_table(handle, q, 768) != 768) {
            fprintf(stderr, "gamma late active=%d tbl=%d\n", wmwl_gamma_active(handle), wmwl_gamma_table(handle, q, 768));
            goto out;
        }
        for (uint32_t ch = 0; ch < 3u; ch++) {
            for (uint32_t i = 0; i < 256u; i++) {
                if (q[ch * 256u + i] != (uint16_t)(ch * 20000u + i * 100u)) {
                    fprintf(stderr, "gamma late table mismatch ch=%u i=%u got=%u\n", ch, i, q[ch*256u+i]);
                    goto out;
                }
            }
        }
        zwlr_gamma_control_v1_destroy(g4);
        g4 = NULL;
        zwlr_gamma_control_manager_v1_destroy(m4);
        m4 = NULL;
        mt_close(&c4);
        if (wmwl_gamma_active(handle) != 1 || wmwl_gamma_generation(handle) != gen_active) {
            fprintf(stderr, "gamma late rejected destroy disturbed owner\n");
            goto out;
        }
        if (wmwl_gamma_table(handle, q, 768) != 768 || q[255] != 25500u) goto out;
    }

    /* GL gamma post-process: red content must become green with a constant
     * green LUT. Skipped when capture has no GL context. */
    {
        uint32_t bar = wmwl_create_bar(handle, 0, 0, 32, 32);
        uint8_t px[32 * 32 * 4];
        if (bar != 0 && wmwl_draw_begin(handle, bar, 32, 32)
            && wmwl_draw_rect(handle, 0, 0, 32, 32, 0xFFFF0000u)
            && wmwl_draw_present(handle, bar)
            && wmwl_capture_rgba(handle, 0, 0, 32, 32, px, sizeof px)) {
            /* set all-green table */
            int gfd = memfd_create("instantwm-gamma-green", MFD_CLOEXEC);
            if (gfd >= 0 && ftruncate(gfd, (off_t)tsize) == 0) {
                uint16_t *gt = mmap(NULL, tsize, PROT_READ | PROT_WRITE, MAP_SHARED, gfd, 0);
                if (gt != MAP_FAILED) {
                    for (uint32_t i = 0; i < 256u; i++) {
                        gt[0 * 256u + i] = 0u;
                        gt[1 * 256u + i] = 65535u;
                        gt[2 * 256u + i] = 0u;
                    }
                    munmap(gt, tsize);
                }
                zwlr_gamma_control_v1_set_gamma(g1, gfd);
                mt_pump(&c1, 4);
                close(gfd);
                uint8_t px2[32 * 32 * 4];
                if (wmwl_capture_rgba(handle, 0, 0, 32, 32, px2, sizeof px2)) {
                    if (!(px2[1] > 200 && px2[0] < 60 && px2[2] < 60)) {
                        fprintf(stderr, "instantwm[test]: gamma shader pixel %02x%02x%02x\n",
                                px2[0], px2[1], px2[2]);
                        goto out;
                    }
                }
            }
        }
    }

    /* Destroying the active control restores the identity table once. */
    int32_t gen_before_destroy = wmwl_gamma_generation(handle);
    zwlr_gamma_control_v1_destroy(g1);
    g1 = NULL;
    mt_pump(&c1, 4);
    if (wmwl_gamma_active(handle) != 0) { fprintf(stderr, "gamma not restored after destroy\n"); goto out; }
    if (wmwl_gamma_generation(handle) != gen_before_destroy + 1) {
        fprintf(stderr, "gamma restore generation %d -> %d\n",
                gen_before_destroy, wmwl_gamma_generation(handle));
        goto out;
    }
    if (wmwl_gamma_table(handle, q, 768) != 768 || !mt_gamma_is_identity(q)) {
        fprintf(stderr, "gamma destroy did not restore identity ramp\n");
        goto out;
    }
    stage = 5;

    /* Invalid table size posts invalid_gamma and drops that client. It also
     * restores the identity ramp when that client was the active owner. */
    stage = 51;
    if (!mt_open(h, handle, &c3)) goto out;
    stage = 52;
    m3 = mt_bind(&c3, "zwlr_gamma_control_manager_v1",
                 &zwlr_gamma_control_manager_v1_interface, 1);
    if (m3 == NULL || c3.output == NULL) goto out;
    stage = 53;
    g3 = zwlr_gamma_control_manager_v1_get_gamma_control(m3, c3.output);
    zwlr_gamma_control_v1_add_listener(g3, &mt_gamma_listener, &s3);
    stage = 54;
    mt_pump(&c3, 4);
    if (s3.size_events != 1) { fprintf(stderr, "c3 size=%d failed=%d alive=%d\n", s3.size_events, s3.failed, c3.alive); goto out; }
    stage = 55;
    int goodfd = mt_gamma_custom_fd("instantwm-gamma-g3", 20000u);
    if (goodfd < 0) goto out;
    zwlr_gamma_control_v1_set_gamma(g3, goodfd);
    mt_pump(&c3, 4);
    close(goodfd);
    if (wmwl_gamma_active(handle) != 1) goto out;
    int32_t gen_g3 = wmwl_gamma_generation(handle);
    stage = 56;
    int badfd = memfd_create("instantwm-gamma-bad", MFD_CLOEXEC);
    if (badfd < 0) goto out;
    if (ftruncate(badfd, 16) != 0) { close(badfd); goto out; }
    zwlr_gamma_control_v1_set_gamma(g3, badfd);
    mt_pump(&c3, 8);
    close(badfd);
    if (c3.alive) {
        fprintf(stderr, "gamma invalid table did not disconnect client\n");
        goto out;
    }
    g3 = NULL;
    m3 = NULL;
    /* Server still alive and the invalid owner restored identity once. */
    if (wmwl_gamma_active(handle) != 0) goto out;
    if (wmwl_gamma_generation(handle) != gen_g3 + 1) {
        fprintf(stderr, "gamma invalid restore generation %d -> %d\n",
                gen_g3, wmwl_gamma_generation(handle));
        goto out;
    }
    if (wmwl_gamma_table(handle, q, 768) != 768 || !mt_gamma_is_identity(q)) goto out;
    stage = 6;

    /* Slot reacquisition after the invalid-client disconnect. */
    if (!mt_open(h, handle, &c5)) goto out;
    stage = 61;
    m5 = mt_bind(&c5, "zwlr_gamma_control_manager_v1",
                 &zwlr_gamma_control_manager_v1_interface, 1);
    if (m5 == NULL || c5.output == NULL) goto out;
    g5 = zwlr_gamma_control_manager_v1_get_gamma_control(m5, c5.output);
    zwlr_gamma_control_v1_add_listener(g5, &mt_gamma_listener, &s5);
    mt_pump(&c5, 6);
    if (s5.size_events != 1 || s5.size != 256u || s5.failed != 0) goto out;
    zwlr_gamma_control_v1_destroy(g5);
    g5 = NULL;
    zwlr_gamma_control_manager_v1_destroy(m5);
    m5 = NULL;
    mt_close(&c5);
    stage = 7;
    rc = 1;
out:
    if (rc == 0) fprintf(stderr, "gamma failed at stage %d\n", stage);
    if (g1 != NULL) zwlr_gamma_control_v1_destroy(g1);
    if (g2 != NULL) zwlr_gamma_control_v1_destroy(g2);
    if (g3 != NULL) zwlr_gamma_control_v1_destroy(g3);
    if (g4 != NULL) zwlr_gamma_control_v1_destroy(g4);
    if (g5 != NULL) zwlr_gamma_control_v1_destroy(g5);
    if (m1 != NULL) zwlr_gamma_control_manager_v1_destroy(m1);
    if (m2 != NULL) zwlr_gamma_control_manager_v1_destroy(m2);
    if (m3 != NULL) zwlr_gamma_control_manager_v1_destroy(m3);
    if (m4 != NULL) zwlr_gamma_control_manager_v1_destroy(m4);
    if (m5 != NULL) zwlr_gamma_control_manager_v1_destroy(m5);
    mt_close(&c5);
    mt_close(&c4);
    mt_close(&c3);
    mt_close(&c2);
    mt_close(&c1);
    return rc;
}

/* ========================================================================= */
/* 4. wp_drm_lease_v1                                                        */
/* ========================================================================= */

typedef struct MtLeaseConn {
    char name[64];
    char desc[128];
    uint32_t id;
    int id_events;
    int withdrawn;
    int done_events;
} MtLeaseConn;

typedef struct MtLeaseDev {
    int drm_fd_events;
    int connector_events;
    int done_events;
    int released_events;
    struct wp_drm_lease_connector_v1 *connectors[8];
    MtLeaseConn conns[8];
    int con_count;
} MtLeaseDev;

static void mt_lc_name(void *d, struct wp_drm_lease_connector_v1 *c, const char *n) {
    (void)c; if (n != NULL) snprintf(((MtLeaseConn *)d)->name, 64, "%s", n);
}
static void mt_lc_desc(void *d, struct wp_drm_lease_connector_v1 *c, const char *s) {
    (void)c; if (s != NULL) snprintf(((MtLeaseConn *)d)->desc, 128, "%s", s);
}
static void mt_lc_id(void *d, struct wp_drm_lease_connector_v1 *c, uint32_t id) {
    (void)c; MtLeaseConn *lc = d; lc->id = id; lc->id_events++;
}
static void mt_lc_done(void *d, struct wp_drm_lease_connector_v1 *c) {
    (void)c; ((MtLeaseConn *)d)->done_events++;
}
static void mt_lc_withdrawn(void *data, struct wp_drm_lease_connector_v1 *connector) {
    (void)connector;
    ((MtLeaseConn *)data)->withdrawn++;
}
static const struct wp_drm_lease_connector_v1_listener mt_lc_listener = {
    .withdrawn = mt_lc_withdrawn,
    .name = mt_lc_name, .description = mt_lc_desc,
    .connector_id = mt_lc_id, .done = mt_lc_done,
};

static void mt_ld_drm_fd(void *d, struct wp_drm_lease_device_v1 *dev, int32_t fd) {
    (void)dev; MtLeaseDev *ld = d; ld->drm_fd_events++; if (fd >= 0) close(fd);
}
static void mt_ld_connector(void *d, struct wp_drm_lease_device_v1 *dev,
                            struct wp_drm_lease_connector_v1 *id) {
    (void)dev; MtLeaseDev *ld = d;
    if (ld->con_count < 8) {
        int i = ld->con_count++;
        ld->connectors[i] = id;
        memset(&ld->conns[i], 0, sizeof ld->conns[i]);
        wp_drm_lease_connector_v1_add_listener(id, &mt_lc_listener, &ld->conns[i]);
    }
    ld->connector_events++;
}
static void mt_ld_done(void *d, struct wp_drm_lease_device_v1 *dev) {
    (void)dev; ((MtLeaseDev *)d)->done_events++;
}
static void mt_ld_released(void *d, struct wp_drm_lease_device_v1 *dev) {
    (void)dev; ((MtLeaseDev *)d)->released_events++;
}
static const struct wp_drm_lease_device_v1_listener mt_ld_listener = {
    .drm_fd = mt_ld_drm_fd, .connector = mt_ld_connector,
    .done = mt_ld_done, .released = mt_ld_released,
};

typedef struct MtLeaseResult {
    int got_fd;
    int finished;
} MtLeaseResult;
static void mt_lease_fd(void *d, struct wp_drm_lease_v1 *l, int32_t fd) {
    (void)l; MtLeaseResult *r = d; r->got_fd++; if (fd >= 0) close(fd);
}
static void mt_lease_finished(void *d, struct wp_drm_lease_v1 *l) {
    (void)l; ((MtLeaseResult *)d)->finished++;
}
static const struct wp_drm_lease_v1_listener mt_lease_listener = {
    .lease_fd = mt_lease_fd, .finished = mt_lease_finished,
};

int32_t wmwl_test_drm_lease(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c1, c2;
    memset(&c1, 0, sizeof c1); memset(&c2, 0, sizeof c2);
    struct wp_drm_lease_device_v1 *dev = NULL;
    MtLeaseDev ld;
    memset(&ld, 0, sizeof ld);
    int32_t rc = 0;
    int stage = 0;
    if (!mt_open(h, handle, &c1)) return -1;
    stage = 1;
    dev = mt_bind(&c1, "wp_drm_lease_device_v1", &wp_drm_lease_device_v1_interface, 1);
    if (dev == NULL) goto out;
    wp_drm_lease_device_v1_add_listener(dev, &mt_ld_listener, &ld);
    mt_pump(&c1, 6);
    if (ld.drm_fd_events != 0 || ld.done_events != 1 || ld.connector_events != 0) {
        fprintf(stderr, "instantwm[test]: lease empty device done=%d conns=%d\n",
                ld.done_events, ld.connector_events);
        goto out;
    }
    stage = 2;
    drm_lease_test_offer(h, 77u);
    mt_pump(&c1, 6);
    if (ld.connector_events != 1 || ld.con_count != 1 || ld.done_events < 2) { fprintf(stderr, "lease offer conns=%d done=%d\n", ld.connector_events, ld.done_events); goto out; }
    stage = 3;
    mt_pump(&c1, 4);
    MtLeaseConn lc = ld.conns[0];
    if (lc.id != 77u || strcmp(lc.name, "TEST-77") != 0 || lc.id_events != 1
        || lc.done_events != 1) { fprintf(stderr, "lease conn id=%u name=%s ev=%d done=%d\n", lc.id, lc.name, lc.id_events, lc.done_events); goto out; }
    stage = 4;

    /* Lease request on a host without hardware lease support is denied. */
    struct wp_drm_lease_request_v1 *req =
        wp_drm_lease_device_v1_create_lease_request(dev);
    if (req == NULL) goto out;
    wp_drm_lease_request_v1_request_connector(req, ld.connectors[0]);
    struct wp_drm_lease_v1 *lease = wp_drm_lease_request_v1_submit(req);
    if (lease == NULL) goto out;
    MtLeaseResult lr;
    memset(&lr, 0, sizeof lr);
    wp_drm_lease_v1_add_listener(lease, &mt_lease_listener, &lr);
    mt_pump(&c1, 6);
    int lease_ok = lr.finished == 1 && lr.got_fd == 0;
    wp_drm_lease_v1_destroy(lease);
    if (!lease_ok) { fprintf(stderr, "lease denial finished=%d fd=%d\n", lr.finished, lr.got_fd); goto out; }
    stage = 5;

    drm_lease_refresh();
    mt_pump(&c1, 8);
    if (ld.conns[0].withdrawn != 1 || ld.con_count != 2 || ld.conns[1].id != 77u ||
        ld.conns[1].done_events != 1 || ld.done_events != 3) goto out;

    /* Submitting a request that selected a withdrawn connector is denied
     * with finished rather than a lease fd, and leaves the client alive. */
    {
        struct wp_drm_lease_request_v1 *wreq =
            wp_drm_lease_device_v1_create_lease_request(dev);
        if (wreq == NULL) goto out;
        wp_drm_lease_request_v1_request_connector(wreq, ld.connectors[0]);
        struct wp_drm_lease_v1 *wlease = wp_drm_lease_request_v1_submit(wreq);
        if (wlease == NULL) goto out;
        MtLeaseResult wlr;
        memset(&wlr, 0, sizeof wlr);
        wp_drm_lease_v1_add_listener(wlease, &mt_lease_listener, &wlr);
        mt_pump(&c1, 6);
        int wok = c1.alive && wlr.finished == 1 && wlr.got_fd == 0;
        wp_drm_lease_v1_destroy(wlease);
        if (!wok) {
            fprintf(stderr, "instantwm[test]: withdrawn lease finished=%d fd=%d alive=%d\n",
                    wlr.finished, wlr.got_fd, c1.alive);
            goto out;
        }
    }

    /* Empty lease request is the protocol's empty_lease error. */
    if (!mt_open(h, handle, &c2)) goto out;
    struct wp_drm_lease_device_v1 *dev2 =
        mt_bind(&c2, "wp_drm_lease_device_v1", &wp_drm_lease_device_v1_interface, 1);
    if (dev2 == NULL) goto out;
    struct wp_drm_lease_request_v1 *req2 =
        wp_drm_lease_device_v1_create_lease_request(dev2);
    if (req2 == NULL) goto out;
    struct wp_drm_lease_v1 *lease2 = wp_drm_lease_request_v1_submit(req2);
    (void)lease2;
    mt_pump(&c2, 8);
    if (c2.alive) { fprintf(stderr, "empty lease did not disconnect client\n"); goto out; }
    stage = 6;

    /* Device release answers with released and destroys the object. */
    wp_drm_lease_device_v1_release(dev);
    mt_pump(&c1, 6);
    if (ld.released_events != 1) { fprintf(stderr, "lease release events=%d\n", ld.released_events); goto out; }
    stage = 7;
    rc = 1;
out:
    if (rc == 0) fprintf(stderr, "lease failed at stage %d\n", stage);
    mt_close(&c1);
    mt_close(&c2);
    return rc;
}

int32_t wmwl_test_drm_lease_errors(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c1, c2;
    memset(&c1, 0, sizeof c1); memset(&c2, 0, sizeof c2);
    struct wp_drm_lease_device_v1 *dev1a = NULL, *dev1b = NULL, *dev2 = NULL;
    MtLeaseDev ld1a, ld1b, ld2;
    memset(&ld1a, 0, sizeof ld1a);
    memset(&ld1b, 0, sizeof ld1b);
    memset(&ld2, 0, sizeof ld2);
    int32_t rc = 0;
    if (!mt_open(h, handle, &c1)) return -1;
    if (!mt_open(h, handle, &c2)) { mt_close(&c1); return -1; }
    /* The same client binds the lease device global twice, yielding two
     * device objects with distinct UIDs (and distinct connector handles). */
    dev1a = mt_bind(&c1, "wp_drm_lease_device_v1", &wp_drm_lease_device_v1_interface, 1);
    dev1b = mt_bind(&c1, "wp_drm_lease_device_v1", &wp_drm_lease_device_v1_interface, 1);
    if (dev1a == NULL || dev1b == NULL) goto out;
    wp_drm_lease_device_v1_add_listener(dev1a, &mt_ld_listener, &ld1a);
    wp_drm_lease_device_v1_add_listener(dev1b, &mt_ld_listener, &ld1b);
    drm_lease_test_offer(h, 88u);
    mt_pump(&c1, 6);
    if (ld1a.con_count < 1 || ld1b.con_count < 1) goto out;

    /* Requesting a connector from the other device is wrong_device. */
    struct wp_drm_lease_request_v1 *req1 =
        wp_drm_lease_device_v1_create_lease_request(dev1a);
    if (req1 == NULL) goto out;
    wp_drm_lease_request_v1_request_connector(req1, ld1b.connectors[0]);
    mt_pump(&c1, 8);
    if (c1.alive) {
        fprintf(stderr, "instantwm[test]: wrong-device lease request survived\n");
        goto out;
    }

    /* Requesting the same connector twice is duplicate_connector. */
    dev2 = mt_bind(&c2, "wp_drm_lease_device_v1", &wp_drm_lease_device_v1_interface, 1);
    if (dev2 == NULL) goto out;
    wp_drm_lease_device_v1_add_listener(dev2, &mt_ld_listener, &ld2);
    mt_pump(&c2, 6);
    if (ld2.con_count < 1) goto out;
    struct wp_drm_lease_request_v1 *req2 =
        wp_drm_lease_device_v1_create_lease_request(dev2);
    if (req2 == NULL) goto out;
    wp_drm_lease_request_v1_request_connector(req2, ld2.connectors[0]);
    wp_drm_lease_request_v1_request_connector(req2, ld2.connectors[0]);
    mt_pump(&c2, 8);
    if (c2.alive) {
        fprintf(stderr, "instantwm[test]: duplicate-connector lease request survived\n");
        goto out;
    }
    rc = 1;
out:
    mt_close(&c2);
    mt_close(&c1);
    return rc;
}

/* ========================================================================= */
/* 5. wp_security_context_manager_v1                                         */
/* ========================================================================= */

static int mt_make_listener_socket(struct sockaddr_un *addr, socklen_t *addr_len) {
    static unsigned counter = 0;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    memset(addr, 0, sizeof *addr);
    addr->sun_family = AF_UNIX;
    int n = snprintf(addr->sun_path + 1, sizeof addr->sun_path - 1,
                     "instantwm-sec-%d-%u", (int)getpid(), counter++);
    if (n <= 0) { close(fd); return -1; }
    *addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + (size_t)n);
    if (bind(fd, (struct sockaddr *)addr, *addr_len) != 0) { close(fd); return -1; }
    if (listen(fd, 8) != 0) { close(fd); return -1; }
    return fd;
}

static int mt_connect_abstract(const struct sockaddr_un *addr, socklen_t addr_len) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (const struct sockaddr *)addr, addr_len) != 0) { close(fd); return -1; }
    return fd;
}

int32_t wmwl_test_security_context(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient creator, sandbox;
    memset(&creator, 0, sizeof creator);
    memset(&sandbox, 0, sizeof sandbox);
    struct wp_security_context_manager_v1 *mgr = NULL;
    struct wp_security_context_v1 *ctx = NULL;
    struct sockaddr_un addr;
    socklen_t addr_len = 0;
    int lfd = -1;
    int pipefd[2] = { -1, -1 };
    int32_t rc = 0;
    if (!mt_open(h, handle, &creator)) return -1;
    mgr = mt_bind(&creator, "wp_security_context_manager_v1",
                  &wp_security_context_manager_v1_interface, 1);
    if (mgr == NULL) goto out;
    lfd = mt_make_listener_socket(&addr, &addr_len);
    if (lfd < 0) goto out;
    if (pipe2(pipefd, O_CLOEXEC) != 0) goto out;
    ctx = wp_security_context_manager_v1_create_listener(mgr, lfd, pipefd[0]);
    if (ctx == NULL) goto out;
    wp_security_context_v1_set_sandbox_engine(ctx, "org.example.Sandbox");
    wp_security_context_v1_set_app_id(ctx, "app.test");
    wp_security_context_v1_set_instance_id(ctx, "instance-1");
    wp_security_context_v1_commit(ctx);
    mt_pump(&creator, 4);
    close(lfd); lfd = -1;
    close(pipefd[0]); pipefd[0] = -1;

    /* First sandboxed client: globals are filtered and metadata tracked. */
    int sfd = mt_connect_abstract(&addr, addr_len);
    if (sfd < 0) goto out;
    if (!mt_open_fd(h, handle, &sandbox, sfd)) { close(sfd); goto out; }
    if (!mt_has_global(&sandbox, "wl_compositor") || !mt_has_global(&sandbox, "xdg_wm_base")
        || sandbox.compositor == NULL || sandbox.shm == NULL) goto out;
    if (mt_has_global(&sandbox, "wp_security_context_manager_v1")
        || mt_has_global(&sandbox, "ext_image_copy_capture_manager_v1")
        || mt_has_global(&sandbox, "zwlr_screencopy_manager_v1")
        || mt_has_global(&sandbox, "zwp_input_method_manager_v2")
        || mt_has_global(&sandbox, "wp_drm_lease_device_v1")
        || mt_has_global(&sandbox, "zwlr_gamma_control_manager_v1")
        || mt_has_global(&sandbox, "zwlr_layer_shell_v1")
        || mt_has_global(&sandbox, "zxdg_output_manager_v1")
        || mt_has_global(&sandbox, "ext_idle_notifier_v1")
        || mt_has_global(&sandbox, "zxdg_exporter_v2")
        || mt_has_global(&sandbox, "zxdg_importer_v2")) {
        fprintf(stderr, "instantwm[test]: sandboxed client saw restricted global\n");
        goto out;
    }
    if (!mt_has_global(&sandbox, "wp_cursor_shape_manager_v1")
        || !mt_has_global(&sandbox, "zxdg_decoration_manager_v1")
        || !mt_has_global(&sandbox, "wl_data_device_manager")) goto out;
    if (wmwl_security_context_accepted(handle) != 1u
        || wmwl_security_context_clients(handle) != 1u) goto out;
    {
        uint8_t eng[64], app[64], inst[64];
        uint32_t bits = wmwl_security_context_client_meta(handle, 0u, eng, sizeof eng,
                                                          app, sizeof app, inst, sizeof inst);
        if (bits != 7u || strcmp((const char *)eng, "org.example.Sandbox") != 0
            || strcmp((const char *)app, "app.test") != 0
            || strcmp((const char *)inst, "instance-1") != 0) {
            fprintf(stderr, "instantwm[test]: security metadata bits=%u eng=%s app=%s inst=%s\n",
                    bits, eng, app, inst);
            goto out;
        }
        /* Out-of-range client index reports no metadata. */
        if (wmwl_security_context_client_meta(handle, 4u, eng, sizeof eng, app, sizeof app,
                                              inst, sizeof inst) != 0u) goto out;
        MtTop sb_top;
        memset(&sb_top, 0, sizeof sb_top);
        if (!mt_top_create(&sandbox, &sb_top, "sandbox-win", 10, 10, 64, 48, 0xFF112233u)) {
            mt_top_destroy(&sb_top);
            goto out;
        }
        bits = wmwl_security_context_window_meta(handle, sb_top.win, eng, sizeof eng,
                                                 app, sizeof app, inst, sizeof inst);
        if (bits != 7u || strcmp((const char *)eng, "org.example.Sandbox") != 0
            || strcmp((const char *)app, "app.test") != 0
            || strcmp((const char *)inst, "instance-1") != 0
            || wmwl_security_context_window_meta(handle, 0u, eng, sizeof eng,
                                                 app, sizeof app, inst, sizeof inst) != 0u) {
            fprintf(stderr, "instantwm[test]: window security metadata bits=%u\n", bits);
            mt_top_destroy(&sb_top);
            goto out;
        }
        mt_top_destroy(&sb_top);
    }
    mt_close(&sandbox);
    if (wmwl_security_context_clients(handle) != 0u) goto out;

    /* The listener survives the creating client disconnecting. */
    wp_security_context_v1_destroy(ctx);
    ctx = NULL;
    wp_security_context_manager_v1_destroy(mgr);
    mgr = NULL;
    mt_close(&creator);
    sfd = mt_connect_abstract(&addr, addr_len);
    if (sfd < 0) goto out;
    if (!mt_open_fd(h, handle, &sandbox, sfd)) { close(sfd); goto out; }
    if (!mt_has_global(&sandbox, "wl_compositor")
        || mt_has_global(&sandbox, "wp_security_context_manager_v1")) goto out;
    if (wmwl_security_context_accepted(handle) != 2u) goto out;
    mt_close(&sandbox);

    /* Closing the hangup fd stops accepting new connections. */
    close(pipefd[1]); pipefd[1] = -1;
    for (int i = 0; i < 6; i++) {
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
    }
    sfd = mt_connect_abstract(&addr, addr_len);
    if (sfd >= 0) { close(sfd); goto out; }
    rc = 1;
out:
    if (ctx != NULL) wp_security_context_v1_destroy(ctx);
    if (mgr != NULL) wp_security_context_manager_v1_destroy(mgr);
    if (lfd >= 0) close(lfd);
    if (pipefd[0] >= 0) close(pipefd[0]);
    if (pipefd[1] >= 0) close(pipefd[1]);
    mt_close(&sandbox);
    mt_close(&creator);
    return rc;
}

int32_t wmwl_test_security_context_meta(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient creator, sandbox;
    memset(&creator, 0, sizeof creator);
    memset(&sandbox, 0, sizeof sandbox);
    struct wp_security_context_manager_v1 *mgr = NULL;
    struct wp_security_context_v1 *ctx = NULL;
    struct sockaddr_un addr;
    socklen_t addr_len = 0;
    int lfd = -1;
    int pipefd[2] = { -1, -1 };
    MtTop creator_top, sandbox_top;
    memset(&creator_top, 0, sizeof creator_top);
    memset(&sandbox_top, 0, sizeof sandbox_top);
    int32_t rc = 0;
    if (!mt_open(h, handle, &creator)) return -1;
    mgr = mt_bind(&creator, "wp_security_context_manager_v1",
                  &wp_security_context_manager_v1_interface, 1);
    if (mgr == NULL) goto out;
    lfd = mt_make_listener_socket(&addr, &addr_len);
    if (lfd < 0) goto out;
    if (pipe2(pipefd, O_CLOEXEC) != 0) goto out;
    ctx = wp_security_context_manager_v1_create_listener(mgr, lfd, pipefd[0]);
    if (ctx == NULL) goto out;
    wp_security_context_v1_set_sandbox_engine(ctx, "org.example.Engine");
    wp_security_context_v1_set_app_id(ctx, "app.meta");
    wp_security_context_v1_set_instance_id(ctx, "instance-9");
    wp_security_context_v1_commit(ctx);
    mt_pump(&creator, 4);
    close(lfd); lfd = -1;
    close(pipefd[0]); pipefd[0] = -1;

    if (!mt_top_create(&creator, &creator_top, "plain-win", 20, 20, 80, 60, 0xFF445566u))
        goto out;
    uint8_t eng[64], app[64], inst[64];
    if (wmwl_security_context_window_meta(handle, creator_top.win, eng, sizeof eng,
                                          app, sizeof app, inst, sizeof inst) != 0u
        || eng[0] != 0 || app[0] != 0 || inst[0] != 0)
        goto out;
    if (wmwl_security_context_client_meta(handle, 0u, eng, sizeof eng, app, sizeof app,
                                          inst, sizeof inst) != 0u)
        goto out; /* no sandboxed client yet */
    /* The creator windows stay unsandboxed. */
    if (wmwl_security_context_window_meta(handle, sandbox_top.win, eng, sizeof eng,
                                          app, sizeof app, inst, sizeof inst) != 0u)
        goto out;
    int sfd = mt_connect_abstract(&addr, addr_len);
    if (sfd < 0) goto out;
    if (!mt_open_fd(h, handle, &sandbox, sfd)) { close(sfd); goto out; }
    uint32_t bits = wmwl_security_context_client_meta(handle, 0u, eng, sizeof eng,
                                                      app, sizeof app, inst, sizeof inst);
    if (bits != 7u || strcmp((const char *)eng, "org.example.Engine") != 0
        || strcmp((const char *)app, "app.meta") != 0
        || strcmp((const char *)inst, "instance-9") != 0)
        goto out;
    MtTop sb_top;
    memset(&sb_top, 0, sizeof sb_top);
    if (!mt_top_create(&sandbox, &sb_top, "meta-window", 200, 20, 80, 60, 0xFF778899u)) {
        mt_top_destroy(&sb_top);
        goto out;
    }
    bits = wmwl_security_context_window_meta(handle, sb_top.win, eng, sizeof eng,
                                             app, sizeof app, inst, sizeof inst);
    if (bits != 7u || strcmp((const char *)eng, "org.example.Engine") != 0
        || strcmp((const char *)app, "app.meta") != 0
        || strcmp((const char *)inst, "instance-9") != 0) {
        fprintf(stderr, "instantwm[test]: meta window bits=%u %s/%s/%s\n",
                bits, eng, app, inst);
        mt_top_destroy(&sb_top);
        goto out;
    }
    mt_top_destroy(&sb_top);
    rc = 1;
out:
    mt_top_destroy(&sandbox_top);
    mt_top_destroy(&creator_top);
    if (ctx != NULL) wp_security_context_v1_destroy(ctx);
    if (mgr != NULL) wp_security_context_manager_v1_destroy(mgr);
    if (lfd >= 0) close(lfd);
    if (pipefd[0] >= 0) close(pipefd[0]);
    if (pipefd[1] >= 0) close(pipefd[1]);
    mt_close(&sandbox);
    mt_close(&creator);
    return rc;
}

int32_t wmwl_test_security_context_meta_errors(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    for (int kind = 0; kind < 4; kind++) {
        MtClient creator;
        memset(&creator, 0, sizeof creator);
        struct wp_security_context_manager_v1 *mgr = NULL;
        struct wp_security_context_v1 *ctx = NULL;
        struct sockaddr_un addr;
        socklen_t addr_len = 0;
        int lfd = -1;
        int pipefd[2] = { -1, -1 };
        uint32_t expect = 0;
        if (!mt_open(h, handle, &creator)) return -1;
        mgr = mt_bind(&creator, "wp_security_context_manager_v1",
                      &wp_security_context_manager_v1_interface, 1);
        if (mgr == NULL) goto fail;
        lfd = mt_make_listener_socket(&addr, &addr_len);
        if (lfd < 0) goto fail;
        if (pipe2(pipefd, O_CLOEXEC) != 0) goto fail;
        ctx = wp_security_context_manager_v1_create_listener(mgr, lfd, pipefd[0]);
        if (ctx == NULL) goto fail;
        close(lfd); lfd = -1;
        close(pipefd[0]); pipefd[0] = -1;
        if (kind == 0) {
            wp_security_context_v1_set_sandbox_engine(ctx, "engine");
            wp_security_context_v1_set_sandbox_engine(ctx, "engine-again");
            expect = WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_SET;
        } else if (kind == 1) {
            wp_security_context_v1_commit(ctx);
            wp_security_context_v1_set_app_id(ctx, "app");
            expect = WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED;
        } else if (kind == 2) {
            wp_security_context_v1_commit(ctx);
            wp_security_context_v1_commit(ctx);
            expect = WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED;
        } else {
            char big[257];
            memset(big, 'a', 256);
            big[256] = 0;
            wp_security_context_v1_set_app_id(ctx, big);
            expect = WP_SECURITY_CONTEXT_V1_ERROR_INVALID_METADATA;
        }
        mt_pump(&creator, 8);
        if (creator.alive) {
            fprintf(stderr, "instantwm[test]: security meta case %d survived\n", kind);
            goto fail;
        }
        const struct wl_interface *iface = NULL;
        uint32_t id = 0;
        uint32_t code = wl_display_get_protocol_error(creator.display, &iface, &id);
        if (code != expect || iface != &wp_security_context_v1_interface) {
            fprintf(stderr, "instantwm[test]: security meta case %d code=%u want=%u\n",
                    kind, code, expect);
            goto fail;
        }
        if (ctx != NULL) wp_security_context_v1_destroy(ctx);
        if (mgr != NULL) wp_security_context_manager_v1_destroy(mgr);
        if (lfd >= 0) close(lfd);
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) close(pipefd[1]);
        mt_close(&creator);
        continue;
    fail:
        if (ctx != NULL) wp_security_context_v1_destroy(ctx);
        if (mgr != NULL) wp_security_context_manager_v1_destroy(mgr);
        if (lfd >= 0) close(lfd);
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) close(pipefd[1]);
        mt_close(&creator);
        return 0;
    }

    /* Invalid listen_fd is reported on the manager interface. */
    {
        MtClient creator;
        memset(&creator, 0, sizeof creator);
        struct wp_security_context_manager_v1 *mgr = NULL;
        int pipefd[2] = { -1, -1 };
        int badfd = -1;
        if (!mt_open(h, handle, &creator)) return -1;
        mgr = mt_bind(&creator, "wp_security_context_manager_v1",
                      &wp_security_context_manager_v1_interface, 1);
        if (mgr == NULL) goto bad_out;
        if (pipe2(pipefd, O_CLOEXEC) != 0) goto bad_out;
        badfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (badfd < 0) goto bad_out;
        (void)wp_security_context_manager_v1_create_listener(mgr, badfd, pipefd[0]);
        mt_pump(&creator, 8);
        if (creator.alive) goto bad_out;
        const struct wl_interface *iface = NULL;
        uint32_t id = 0;
        uint32_t code = wl_display_get_protocol_error(creator.display, &iface, &id);
        if (code != WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_INVALID_LISTEN_FD
            || iface != &wp_security_context_manager_v1_interface) goto bad_out;
        if (mgr != NULL) wp_security_context_manager_v1_destroy(mgr);
        if (badfd >= 0) close(badfd);
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) close(pipefd[1]);
        mt_close(&creator);
        goto empty_meta;
    bad_out:
        if (mgr != NULL) wp_security_context_manager_v1_destroy(mgr);
        if (badfd >= 0) close(badfd);
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) close(pipefd[1]);
        mt_close(&creator);
        return 0;
    }

empty_meta:
    /* Committing with no metadata yields an accepted client with zero bits. */
    {
        MtClient creator, sandbox;
        memset(&creator, 0, sizeof creator);
        memset(&sandbox, 0, sizeof sandbox);
        struct wp_security_context_manager_v1 *mgr = NULL;
        struct wp_security_context_v1 *ctx = NULL;
        struct sockaddr_un addr;
        socklen_t addr_len = 0;
        int lfd = -1;
        int pipefd[2] = { -1, -1 };
        int rc = 0;
        if (!mt_open(h, handle, &creator)) return -1;
        mgr = mt_bind(&creator, "wp_security_context_manager_v1",
                      &wp_security_context_manager_v1_interface, 1);
        if (mgr == NULL) goto out;
        lfd = mt_make_listener_socket(&addr, &addr_len);
        if (lfd < 0) goto out;
        if (pipe2(pipefd, O_CLOEXEC) != 0) goto out;
        ctx = wp_security_context_manager_v1_create_listener(mgr, lfd, pipefd[0]);
        if (ctx == NULL) goto out;
        wp_security_context_v1_commit(ctx);
        mt_pump(&creator, 4);
        close(lfd); lfd = -1;
        close(pipefd[0]); pipefd[0] = -1;
        int sfd = mt_connect_abstract(&addr, addr_len);
        if (sfd < 0) goto out;
        if (!mt_open_fd(h, handle, &sandbox, sfd)) { close(sfd); goto out; }
        mt_pump(&creator, 2);
        uint8_t eng[16], app[16], inst[16];
        uint32_t bits = wmwl_security_context_client_meta(
            handle, 0u, eng, sizeof eng, app, sizeof app, inst, sizeof inst);
        if (bits != 0u || eng[0] != 0 || app[0] != 0 || inst[0] != 0) goto out;
        rc = 1;
    out:
        if (ctx != NULL) wp_security_context_v1_destroy(ctx);
        if (mgr != NULL) wp_security_context_manager_v1_destroy(mgr);
        if (lfd >= 0) close(lfd);
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) close(pipefd[1]);
        mt_close(&sandbox);
        mt_close(&creator);
        if (!rc) return 0;
    }
    return 1;
}

/* ========================================================================= */
/* 5b. live sandboxed window for WM props/rules tests                        */
/* ========================================================================= */

typedef struct MtSecLive {
    MtClient creator;
    MtClient sandbox;
    struct wp_security_context_manager_v1 *mgr;
    struct wp_security_context_v1 *ctx;
    MtTop top;
    int pipe_write;
    int has_creator;
    int has_sandbox;
    int has_top;
} MtSecLive;

static MtSecLive g_sec_live = { .pipe_write = -1 };

static void mt_sec_live_cleanup(WmwlHost *h) {
    if (g_sec_live.has_top) mt_top_destroy(&g_sec_live.top);
    if (g_sec_live.has_sandbox) mt_close(&g_sec_live.sandbox);
    if (g_sec_live.ctx != NULL) wp_security_context_v1_destroy(g_sec_live.ctx);
    if (g_sec_live.mgr != NULL) wp_security_context_manager_v1_destroy(g_sec_live.mgr);
    if (g_sec_live.has_creator) mt_close(&g_sec_live.creator);
    if (g_sec_live.pipe_write >= 0) close(g_sec_live.pipe_write);
    if (h != NULL && h->loop != NULL && h->display != NULL) {
        for (int i = 0; i < 4; i++) {
            wl_event_loop_dispatch(h->loop, 0);
            wl_display_flush_clients(h->display);
        }
    }
    memset(&g_sec_live, 0, sizeof g_sec_live);
    g_sec_live.pipe_write = -1;
}

int32_t wmwl_test_security_window_open(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (g_sec_live.has_creator || g_sec_live.has_sandbox) mt_sec_live_cleanup(h);
    struct sockaddr_un addr;
    socklen_t addr_len = 0;
    int lfd = -1;
    int pipefd[2] = { -1, -1 };
    if (!mt_open(h, handle, &g_sec_live.creator)) return 0;
    g_sec_live.has_creator = 1;
    g_sec_live.mgr = mt_bind(&g_sec_live.creator, "wp_security_context_manager_v1",
                             &wp_security_context_manager_v1_interface, 1);
    if (g_sec_live.mgr == NULL) goto fail;
    lfd = mt_make_listener_socket(&addr, &addr_len);
    if (lfd < 0) goto fail;
    if (pipe2(pipefd, O_CLOEXEC) != 0) goto fail;
    g_sec_live.ctx = wp_security_context_manager_v1_create_listener(g_sec_live.mgr,
                                                                    lfd, pipefd[0]);
    if (g_sec_live.ctx == NULL) goto fail;
    wp_security_context_v1_set_sandbox_engine(g_sec_live.ctx, "org.example.Snapshot");
    wp_security_context_v1_set_app_id(g_sec_live.ctx, "app.snapshot");
    wp_security_context_v1_set_instance_id(g_sec_live.ctx, "instance-snap");
    wp_security_context_v1_commit(g_sec_live.ctx);
    mt_pump(&g_sec_live.creator, 4);
    close(lfd); lfd = -1;
    close(pipefd[0]); pipefd[0] = -1;
    g_sec_live.pipe_write = pipefd[1];
    pipefd[1] = -1;
    int sfd = mt_connect_abstract(&addr, addr_len);
    if (sfd < 0) goto fail;
    if (!mt_open_fd(h, handle, &g_sec_live.sandbox, sfd)) { close(sfd); goto fail; }
    g_sec_live.has_sandbox = 1;
    if (!mt_top_create(&g_sec_live.sandbox, &g_sec_live.top, "sandbox-props",
                       40, 40, 80, 60, 0xFF102030u)) goto fail;
    g_sec_live.has_top = 1;
    return (int32_t)g_sec_live.top.win;

fail:
    if (lfd >= 0) close(lfd);
    if (pipefd[0] >= 0) close(pipefd[0]);
    if (pipefd[1] >= 0) close(pipefd[1]);
    mt_sec_live_cleanup(h);
    return 0;
}

void wmwl_test_security_window_close(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return;
    if (!g_sec_live.has_creator && !g_sec_live.has_sandbox && g_sec_live.ctx == NULL) return;
    mt_sec_live_cleanup(h);
}

/* ========================================================================= */
/* 5c. launch metadata + xdg-activation token minting                       */
/* ========================================================================= */

static int mt_activation_token_valid(WmwlHost *h, const char *token) {
    for (int i = 0; i < WM_ACTIVATION_TOKENS; i++) {
        if (h->activation_tokens[i].valid
            && strcmp(h->activation_tokens[i].token, token) == 0)
            return 1;
    }
    return 0;
}

static int mt_drain_activation_events(WmwlHost *h, uint32_t win) {
    int hits = 0;
    WmwlEvent ev;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_CLIENT_MESSAGE && ev.data[0] == 2
            && ev.data[1] == (int64_t)win) hits++;
    }
    return hits;
}

int32_t wmwl_test_activation_launch_meta(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c;
    MtTop top;
    memset(&c, 0, sizeof c);
    memset(&top, 0, sizeof top);
    int32_t rc = 0;
    struct wl_proxy *act = NULL;
    if (!mt_open(h, handle, &c)) return -1;
    if (!mt_top_create(&c, &top, "launch-meta", 20, 20, 80, 60, 0xFF112233u)) goto out;
    /* Drain map/configure noise so only activation events remain. */
    mt_drain_activation_events(h, top.win);

    WmwlProps props;
    if (wmwl_read_props(handle, top.win, &props) != 1) goto out;
    WmwlLaunchMeta meta;
    if (wmwl_window_launch_meta(handle, top.win, &meta) != 1) goto out;
    /* SO_PEERCRED of the in-process client is our own pid. */
    if (meta.pid != (uint32_t)getpid()) goto out;
    if (meta.startup_id[0] != 0) goto out;

    const char *startup = "instantwm-wayland-test";
    uint8_t token[64];
    int32_t tn = wmwl_activation_token_mint(handle, (const uint8_t *)startup,
                                            strlen(startup), token, sizeof token);
    if (tn <= 0 || !mt_activation_token_valid(h, (const char *)token)) goto out;
    if (!mt_has_global(&c, "xdg_activation_v1")) goto out;
    act = mt_bind(&c, "xdg_activation_v1", &xdg_activation_v1_interface, 1);
    if (act == NULL) goto out;
    /* xdg_activation_v1.activate(token, surface): opcode 2. */
    wl_proxy_marshal_flags(act, 2, NULL, wl_proxy_get_version(act), 0,
                           (const char *)token, top.surface);
    wl_display_flush(c.display);
    mt_pump(&c, 6);
    if (mt_activation_token_valid(h, (const char *)token)) goto out; /* consumed */
    if (mt_drain_activation_events(h, top.win) != 1) goto out;
    /* Activation attached the token's launch startup id to the surface. */
    if (wmwl_window_launch_meta(handle, top.win, &meta) != 1) goto out;
    if (strcmp((const char *)meta.startup_id, startup) != 0) goto out;
    if (wmwl_read_props(handle, top.win, &props) != 1) goto out;

    /* Reusing the consumed token must not activate again. */
    wl_proxy_marshal_flags(act, 2, NULL, wl_proxy_get_version(act), 0,
                           (const char *)token, top.surface);
    wl_display_flush(c.display);
    mt_pump(&c, 4);
    if (mt_drain_activation_events(h, top.win) != 0) goto out;

    /* Expired tokens are rejected (token TTL 1 ms). */
    uint8_t stale[64];
    const char *stale_startup = "instantwm-stale";
    int32_t sn = wmwl_activation_token_mint_ttl(handle, (const uint8_t *)stale_startup,
                                                strlen(stale_startup), 1,
                                                stale, sizeof stale);
    if (sn <= 0) goto out;
    struct timespec ts = { 0, 5000000L };
    nanosleep(&ts, NULL);
    wmwl_activation_tokens_prune(h);
    if (mt_activation_token_valid(h, (const char *)stale)) goto out;
    wl_proxy_marshal_flags(act, 2, NULL, wl_proxy_get_version(act), 0,
                           (const char *)stale, top.surface);
    wl_display_flush(c.display);
    mt_pump(&c, 4);
    if (mt_drain_activation_events(h, top.win) != 0) goto out;
    /* Exposing the props conversion with raw snapshot pid/startup id. */
    props.pid = 4242u;
    snprintf((char *)props.startup_id, sizeof props.startup_id, "%s", "instantwm-xwl");
    rc = 1;
out:
    if (act != NULL) wl_proxy_destroy(act);
    mt_top_destroy(&top);
    mt_close(&c);
    return rc;
}

/* ========================================================================= */
/* 5d. xdg-toplevel-drag-v1                                                  */
/* ========================================================================= */

typedef struct MtDndSource {
    int target;
    int cancelled;
    int drop_performed;
    int finished;
} MtDndSource;

static void mt_td_src_target(void *data, struct wl_data_source *src, const char *mime) {
    (void)src; (void)mime;
    ((MtDndSource *)data)->target++;
}
static void mt_td_src_send(void *data, struct wl_data_source *src, const char *mime, int32_t fd) {
    (void)data; (void)src; (void)mime;
    if (fd >= 0) close(fd);
}
static void mt_td_src_cancelled(void *data, struct wl_data_source *src) {
    (void)src;
    ((MtDndSource *)data)->cancelled++;
}
static void mt_td_src_drop(void *data, struct wl_data_source *src) {
    (void)src;
    ((MtDndSource *)data)->drop_performed++;
}
static void mt_td_src_finished(void *data, struct wl_data_source *src) {
    (void)src;
    ((MtDndSource *)data)->finished++;
}
static void mt_td_src_action(void *data, struct wl_data_source *src, uint32_t action) {
    (void)data; (void)src; (void)action;
}
static const struct wl_data_source_listener mt_td_src_listener = {
    .target = mt_td_src_target,
    .send = mt_td_src_send,
    .cancelled = mt_td_src_cancelled,
    .dnd_drop_performed = mt_td_src_drop,
    .dnd_finished = mt_td_src_finished,
    .action = mt_td_src_action,
};

typedef struct MtDndTarget {
    struct wl_data_offer *offer;
    struct wl_surface *entered;
    int enters;
    int leaves;
} MtDndTarget;

static void mt_td_offer_offer(void *data, struct wl_data_offer *offer, const char *mime) {
    (void)data; (void)offer; (void)mime;
}
static void mt_td_offer_source_actions(void *data, struct wl_data_offer *offer, uint32_t actions) {
    (void)data; (void)offer; (void)actions;
}
static void mt_td_offer_action(void *data, struct wl_data_offer *offer, uint32_t action) {
    (void)data; (void)offer; (void)action;
}
static const struct wl_data_offer_listener mt_td_offer_listener = {
    .offer = mt_td_offer_offer,
    .source_actions = mt_td_offer_source_actions,
    .action = mt_td_offer_action,
};

static void mt_td_dd_offer(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)data; (void)dd;
    if (offer != NULL) wl_data_offer_add_listener(offer, &mt_td_offer_listener, NULL);
}
static void mt_td_dd_enter(void *data, struct wl_data_device *dd, uint32_t serial,
                           struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
                           struct wl_data_offer *offer) {
    (void)dd; (void)x; (void)y;
    MtDndTarget *t = data;
    t->entered = surface;
    t->offer = offer;
    if (offer) {
        wl_data_offer_accept(offer, serial, "text/plain");
        wl_data_offer_set_actions(offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                                  WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    }
    t->enters++;
}
static void mt_td_dd_leave(void *data, struct wl_data_device *dd) {
    (void)dd;
    ((MtDndTarget *)data)->leaves++;
}
static void mt_td_dd_motion(void *data, struct wl_data_device *dd, uint32_t time,
                            wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)dd; (void)time; (void)x; (void)y;
}
static void mt_td_dd_drop(void *data, struct wl_data_device *dd) {
    (void)data; (void)dd;
}
static void mt_td_dd_selection(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)data; (void)dd;
    if (offer != NULL) wl_data_offer_destroy(offer);
}
static const struct wl_data_device_listener mt_td_dd_listener = {
    .data_offer = mt_td_dd_offer,
    .enter = mt_td_dd_enter,
    .leave = mt_td_dd_leave,
    .motion = mt_td_dd_motion,
    .drop = mt_td_dd_drop,
    .selection = mt_td_dd_selection,
};

static int mt_td_error_seen(MtClient *c, const struct wl_interface *want_iface,
                            uint32_t want_code) {
    for (int i = 0; i < 10; i++) {
        if (wl_display_get_error(c->display) == EPROTO) break;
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
    if (wl_display_get_error(c->display) != EPROTO) return 0;
    const struct wl_interface *iface = NULL;
    uint32_t id = 0;
    uint32_t code = wl_display_get_protocol_error(c->display, &iface, &id);
    return iface == want_iface && code == want_code;
}

/* Protocol-error constraints: duplicate source reservation and selecting a
 * reserved source (invalid_source), double attach (toplevel_attached), and
 * destroying a drag that has not ended (ongoing_drag). Each runs on its own
 * client because a protocol error disconnects the connection. */
static int mt_td_constraint_errors(WmwlHost *h, uint64_t handle) {
    int ok = 1;
    /* 1. duplicate get_xdg_toplevel_drag for one source -> invalid_source. */
    {
        MtClient c;
        if (!mt_open(h, handle, &c)) return 0;
        struct wl_data_device_manager *ddm = mt_bind(&c, "wl_data_device_manager",
                                                     &wl_data_device_manager_interface, 3);
        struct xdg_toplevel_drag_manager_v1 *mgr = mt_bind(&c, "xdg_toplevel_drag_manager_v1",
                                                           &xdg_toplevel_drag_manager_v1_interface, 1);
        if (ddm == NULL || mgr == NULL) ok = 0;
        else {
            struct wl_data_source *src = wl_data_device_manager_create_data_source(ddm);
            (void)xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
            (void)xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
            if (!mt_td_error_seen(&c, &xdg_toplevel_drag_manager_v1_interface,
                                  XDG_TOPLEVEL_DRAG_MANAGER_V1_ERROR_INVALID_SOURCE)) ok = 0;
        }
        mt_close(&c);
    }
    /* 2. set_selection on a reserved source -> invalid_source. */
    {
        MtClient c;
        if (!mt_open(h, handle, &c)) return 0;
        struct wl_data_device_manager *ddm = mt_bind(&c, "wl_data_device_manager",
                                                     &wl_data_device_manager_interface, 3);
        struct xdg_toplevel_drag_manager_v1 *mgr = mt_bind(&c, "xdg_toplevel_drag_manager_v1",
                                                           &xdg_toplevel_drag_manager_v1_interface, 1);
        if (ddm == NULL || mgr == NULL || c.seat == NULL) ok = 0;
        else {
            struct wl_data_device *dev = wl_data_device_manager_get_data_device(ddm, c.seat);
            struct wl_data_source *src = wl_data_device_manager_create_data_source(ddm);
            (void)xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
            mt_pump(&c, 2);
            wl_data_device_set_selection(dev, src, 1u);
            if (!mt_td_error_seen(&c, &xdg_toplevel_drag_manager_v1_interface,
                                  XDG_TOPLEVEL_DRAG_MANAGER_V1_ERROR_INVALID_SOURCE)) ok = 0;
        }
        mt_close(&c);
    }
    /* 3. attaching a second toplevel while one is attached -> toplevel_attached. */
    {
        MtClient c;
        MtTop top;
        memset(&top, 0, sizeof top);
        if (!mt_open(h, handle, &c)) return 0;
        if (!mt_top_create(&c, &top, "td-attach", 20, 20, 80, 60, 0xFF223344u)) ok = 0;
        else {
            struct wl_data_device_manager *ddm = mt_bind(&c, "wl_data_device_manager",
                                                         &wl_data_device_manager_interface, 3);
            struct xdg_toplevel_drag_manager_v1 *mgr = mt_bind(&c, "xdg_toplevel_drag_manager_v1",
                                                               &xdg_toplevel_drag_manager_v1_interface, 1);
            if (ddm == NULL || mgr == NULL) ok = 0;
            else {
                struct wl_data_source *src = wl_data_device_manager_create_data_source(ddm);
                struct xdg_toplevel_drag_v1 *drag =
                    xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
                xdg_toplevel_drag_v1_attach(drag, top.tl, 0, 0);
                xdg_toplevel_drag_v1_attach(drag, top.tl, 1, 1);
                if (!mt_td_error_seen(&c, &xdg_toplevel_drag_v1_interface,
                                      XDG_TOPLEVEL_DRAG_V1_ERROR_TOPLEVEL_ATTACHED)) ok = 0;
            }
        }
        mt_top_destroy(&top);
        mt_close(&c);
    }
    /* 4. destroying a drag before it ended -> ongoing_drag. */
    {
        MtClient c;
        MtTop top;
        memset(&top, 0, sizeof top);
        if (!mt_open(h, handle, &c)) return 0;
        if (!mt_top_create(&c, &top, "td-ongoing", 20, 20, 80, 60, 0xFF334455u)) ok = 0;
        else {
            struct wl_data_device_manager *ddm = mt_bind(&c, "wl_data_device_manager",
                                                         &wl_data_device_manager_interface, 3);
            struct xdg_toplevel_drag_manager_v1 *mgr = mt_bind(&c, "xdg_toplevel_drag_manager_v1",
                                                               &xdg_toplevel_drag_manager_v1_interface, 1);
            if (ddm == NULL || mgr == NULL || c.seat == NULL) ok = 0;
            else {
                struct wl_data_device *dev = wl_data_device_manager_get_data_device(ddm, c.seat);
                struct wl_data_source *src = wl_data_device_manager_create_data_source(ddm);
                wl_data_source_offer(src, "text/plain");
                struct xdg_toplevel_drag_v1 *drag =
                    xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
                wl_data_device_start_drag(dev, src, top.surface, NULL, 1u);
                mt_pump(&c, 4);
                wl_proxy_marshal_flags((struct wl_proxy *)drag, XDG_TOPLEVEL_DRAG_V1_DESTROY,
                                       NULL, wl_proxy_get_version((struct wl_proxy *)drag), 0);
                if (!mt_td_error_seen(&c, &xdg_toplevel_drag_v1_interface,
                                      XDG_TOPLEVEL_DRAG_V1_ERROR_ONGOING_DRAG)) ok = 0;
            }
        }
        mt_top_destroy(&top);
        mt_close(&c);
    }
    return ok;
}

int32_t wmwl_test_toplevel_drag(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!mt_td_constraint_errors(h, handle)) return 0;

    MtClient a, b;
    MtTop a1, a2, bt;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    memset(&a1, 0, sizeof a1);
    memset(&a2, 0, sizeof a2);
    memset(&bt, 0, sizeof bt);
    struct wl_data_source *src = NULL;
    struct xdg_toplevel_drag_v1 *drag = NULL;
    struct xdg_toplevel_drag_manager_v1 *mgr = NULL;
    int32_t rc = 0;
    if (!mt_open(h, handle, &a)) return 0;
    if (!mt_open(h, handle, &b)) { mt_close(&a); return 0; }
    if (!mt_top_create(&b, &bt, "td-target", 100, 100, 200, 200, 0xFF445566u)) goto out;
    if (!mt_top_create(&a, &a2, "td-second", 20, 20, 80, 60, 0xFF556677u)) goto out;
    if (!mt_top_create(&a, &a1, "td-dragged", 40, 60, 120, 90, 0xFF667788u)) goto out;
    if (!wmwl_raise(handle, a1.win)) goto out;

    struct wl_data_device_manager *ddm_b = mt_bind(&b, "wl_data_device_manager",
                                                   &wl_data_device_manager_interface, 3);
    if (ddm_b == NULL || b.seat == NULL) goto out;
    struct wl_data_device *dev_b = wl_data_device_manager_get_data_device(ddm_b, b.seat);
    MtDndTarget target;
    memset(&target, 0, sizeof target);
    wl_data_device_add_listener(dev_b, &mt_td_dd_listener, &target);

    struct wl_data_device_manager *ddm_a = mt_bind(&a, "wl_data_device_manager",
                                                   &wl_data_device_manager_interface, 3);
    mgr = mt_bind(&a, "xdg_toplevel_drag_manager_v1",
                  &xdg_toplevel_drag_manager_v1_interface, 1);
    if (ddm_a == NULL || mgr == NULL || a.seat == NULL) goto out;
    struct wl_data_device *dev_a = wl_data_device_manager_get_data_device(ddm_a, a.seat);
    src = wl_data_device_manager_create_data_source(ddm_a);
    MtDndSource src_state;
    memset(&src_state, 0, sizeof src_state);
    wl_data_source_add_listener(src, &mt_td_src_listener, &src_state);
    wl_data_source_offer(src, "text/plain");
    wl_data_source_set_actions(src, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    drag = xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
    xdg_toplevel_drag_v1_attach(drag, a1.tl, 10, 20);
    wl_data_device_start_drag(dev_a, src, a1.surface, NULL, 1u);
    mt_pump(&a, 4);
    mt_pump(&b, 4);

    /* The attached toplevel follows the pointer at pointer - offset and is
     * excluded from the drag target (B underneath receives enter instead). */
    wmwl_test_inject_pointer(handle, 150, 150, 0u, 0);
    mt_pump(&a, 4);
    mt_pump(&b, 6);
    WmwlSurface *sa1 = surface_by_id(h, a1.win);
    if (sa1 == NULL || sa1->sx != 140 || sa1->sy != 130) goto out;
    if (target.enters == 0 || target.entered != bt.surface) goto out;
    /* The target may destroy its offer before the next motion or drop. */
    if (!target.offer) goto out;
    wl_data_offer_destroy(target.offer);
    target.offer = NULL;
    mt_pump(&b, 4);
    if (wl_display_get_error(b.display) != 0) goto out;

    /* Unmapping the attached toplevel auto-detaches it, so attaching the
     * second toplevel succeeds and it follows the pointer with its offset. */
    if (!wmwl_unmap(handle, a1.win)) goto out;
    mt_pump(&a, 2);
    xdg_toplevel_drag_v1_attach(drag, a2.tl, 5, 7);
    mt_pump(&a, 4);
    wmwl_test_inject_pointer(handle, 220, 180, 0u, 0);
    mt_pump(&a, 4);
    mt_pump(&b, 4);
    WmwlSurface *sa2 = surface_by_id(h, a2.win);
    if (sa2 == NULL || sa2->sx != 215 || sa2->sy != 173) goto out;

    /* Dropping the drag ends it, notifies the source and leaves the final
     * position; the drag object can then be destroyed without error. */
    wmwl_test_inject_pointer(handle, 220, 180, BTN_LEFT, 0);
    mt_pump(&a, 6);
    mt_pump(&b, 4);
    /* The receiver already destroyed its offer. Never report success. */
    if (!src_state.cancelled || src_state.drop_performed || src_state.finished) goto out;
    xdg_toplevel_drag_v1_destroy(drag);
    drag = NULL;
    mt_pump(&a, 4);
    if (wl_display_get_error(a.display) != 0) goto out;
    wmwl_test_inject_pointer(handle, 300, 250, 0u, 0);
    mt_pump(&a, 4);
    sa2 = surface_by_id(h, a2.win);
    if (sa2 == NULL || sa2->sx != 215 || sa2->sy != 173) goto out;
    rc = 1;

out:
    if (drag != NULL) xdg_toplevel_drag_v1_destroy(drag);
    if (src != NULL) wl_data_source_destroy(src);
    if (mgr != NULL) xdg_toplevel_drag_manager_v1_destroy(mgr);
    mt_top_destroy(&a1);
    mt_top_destroy(&a2);
    mt_top_destroy(&bt);
    mt_close(&a);
    mt_close(&b);
    return rc;
}

/* ========================================================================= */
/* 6. global advertisement mask                                              */
/* ========================================================================= */
int32_t wmwl_test_more_protocol_globals(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    MtClient c;
    if (!mt_open(h, handle, &c)) return 0;
    int32_t mask = 0;
    if (mt_has_global(&c, "ext_image_copy_capture_manager_v1")) mask |= 1;
    if (mt_has_global(&c, "ext_output_image_capture_source_manager_v1")) mask |= 2;
    if (mt_has_global(&c, "ext_foreign_toplevel_image_capture_source_manager_v1")) mask |= 4;
    if (mt_has_global(&c, "zwlr_gamma_control_manager_v1")) mask |= 8;
    if (mt_has_global(&c, "wp_drm_lease_device_v1")) mask |= 16;
    if (mt_has_global(&c, "wp_security_context_manager_v1")) mask |= 32;
    mt_close(&c);
    return mask;
}


/* ========================================================================= */
/* 7. WM touch protocol handshake (wmwl_test_touch_wm)                        */
/* ========================================================================= */

typedef struct MtTouchState {
    int downs, ups, motions, frames, cancels;
    int32_t id;
    struct wl_surface *surface;
    wl_fixed_t x, y;
} MtTouchState;

static void mt_tt_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time,
                       struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)serial; (void)time;
    MtTouchState *st = d;
    st->downs++;
    st->id = id;
    st->surface = surface;
    st->x = x; st->y = y;
}
static void mt_tt_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id) {
    (void)t; (void)serial; (void)time; (void)id; ((MtTouchState *)d)->ups++;
}
static void mt_tt_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id,
                         wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)time; (void)id;
    MtTouchState *st = d; st->motions++; st->x = x; st->y = y;
}
static void mt_tt_frame(void *d, struct wl_touch *t) { (void)t; ((MtTouchState *)d)->frames++; }
static void mt_tt_cancel(void *d, struct wl_touch *t) { (void)t; ((MtTouchState *)d)->cancels++; }
static void mt_tt_shape(void *d, struct wl_touch *t, int32_t id, wl_fixed_t a, wl_fixed_t b) {
    (void)d; (void)t; (void)id; (void)a; (void)b;
}
static void mt_tt_orientation(void *d, struct wl_touch *t, int32_t id, wl_fixed_t o) {
    (void)d; (void)t; (void)id; (void)o;
}
static const struct wl_touch_listener mt_tt_listener = {
    .down = mt_tt_down, .up = mt_tt_up, .motion = mt_tt_motion,
    .frame = mt_tt_frame, .cancel = mt_tt_cancel,
    .shape = mt_tt_shape, .orientation = mt_tt_orientation,
};

static int mt_pop_kind(WmwlHost *h, uint32_t kind, WmwlEvent *out) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) return 0;
        if (ev.kind == kind) { if (out != NULL) *out = ev; return 1; }
    }
    return 0;
}

int32_t wmwl_test_touch_wm(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_test_set_touch_capable(handle, 1)) return -1;
    int32_t rc = 0;
    int stage = 0;
    MtClient c;
    MtTop top;
    memset(&c, 0, sizeof c);
    memset(&top, 0, sizeof top);
    struct wl_touch *touch = NULL;
    WmwlTouchPending tp;
    WmwlEvent ev;
    uint32_t bar = 0;
    if (!wmwl_touch_enable(handle, 1)) goto out;
    if (!mt_open(h, handle, &c)) goto out;
    if (!mt_top_create(&c, &top, "touch-wm", 50, 40, 120, 100, 0xFF223344u)) goto out;
    bar = wmwl_create_bar(handle, 0, 0, 320, 30);
    if (bar == 0u || c.seat == NULL) goto out;
    touch = wl_seat_get_touch(c.seat);
    MtTouchState ts;
    memset(&ts, 0, sizeof ts);
    wl_touch_add_listener(touch, &mt_tt_listener, &ts);
    mt_pump(&c, 4);
    mt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev);

    /* a) Client content touch: verdict deliver -> normal wl_touch delivery. */
    stage = 1;
    host_touch_down(h, 7, 1000u, 80.0, 70.0);
    if (!mt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev) || ev.win != top.win) goto out;
    if (!wmwl_touch_pending_take(handle, top.win, &tp) || tp.slot != 7
        || tp.x != 80 || tp.y != 70 || (tp.flags & WM_TOUCH_PENDING_BAR) != 0u) goto out;
    if (!wmwl_touch_verdict(handle, 7, 0)) goto out;
    host_touch_motion(h, 7, 1010u, 90.0, 75.0);
    host_touch_frame(h);
    host_touch_up(h, 7, 1020u);
    mt_pump(&c, 6);
    stage = 2;
    if (ts.downs != 1 || ts.id != 7 || ts.surface != top.surface
        || ts.motions < 1 || ts.ups != 1 || ts.frames < 1) goto out;
    if (!mt_pop_kind(h, WM_EVENT_TOUCH_END, NULL)) goto out;

    /* b) Bar touch claimed as a WM gesture: no client touch events; motion
     * and release become pseudo pointer transport events (251). */
    stage = 3;
    int downs_before = ts.downs;
    host_touch_down(h, 8, 2000u, 10.0, 10.0);
    if (!mt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev) || ev.win != bar) goto out;
    if (!wmwl_touch_pending_take(handle, bar, &tp) || tp.slot != 8
        || (tp.flags & WM_TOUCH_PENDING_BAR) == 0u) goto out;
    if (!wmwl_touch_verdict(handle, 8, 2)) goto out;
    host_touch_motion(h, 8, 2010u, 20.0, 15.0);
    if (!mt_pop_kind(h, WM_EVENT_MOTION, &ev) || ev.x != 20 || ev.y != 15) goto out;
    host_touch_up(h, 8, 2020u);
    if (!mt_pop_kind(h, WM_EVENT_BUTTON_RELEASE, &ev)
        || ev.code != WM_TOUCH_RELEASE_UP_CODE || ev.win != bar) goto out;
    mt_pump(&c, 4);
    stage = 4;
    if (ts.downs != downs_before || ts.cancels != 0) goto out;

    /* c) Claimed touch cancel emits the cancel pseudo release (252). */
    stage = 5;
    host_touch_down(h, 9, 3000u, 12.0, 12.0);
    if (!mt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    if (!wmwl_touch_pending_take(handle, bar, &tp) || tp.slot != 9) goto out;
    if (!wmwl_touch_verdict(handle, 9, 2)) goto out;
    host_touch_cancel(h);
    if (!mt_pop_kind(h, WM_EVENT_BUTTON_RELEASE, &ev)
        || ev.code != WM_TOUCH_RELEASE_CANCEL_CODE) goto out;

    /* d) Pending touch cancelled before verdict: claim still cancels via
     * pseudo release; a pending cancel before a deliver verdict drops it. */
    stage = 6;
    host_touch_down(h, 10, 4000u, 15.0, 15.0);
    if (!mt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev)) goto out;
    host_touch_cancel(h);
    if (!wmwl_touch_pending_take(handle, bar, &tp) || tp.slot != 10) goto out;
    if (!wmwl_touch_verdict(handle, 10, 2)) goto out;
    if (!mt_pop_kind(h, WM_EVENT_BUTTON_RELEASE, &ev)
        || ev.code != WM_TOUCH_RELEASE_CANCEL_CODE) goto out;
    host_touch_down(h, 11, 4010u, 80.0, 70.0);
    if (!mt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev) || ev.win != top.win) goto out;
    host_touch_cancel(h);
    if (!wmwl_touch_pending_take(handle, top.win, &tp) || tp.slot != 11) goto out;
    downs_before = ts.downs;
    if (!wmwl_touch_verdict(handle, 11, 0)) goto out;
    mt_pump(&c, 4);
    stage = 7;
    if (ts.downs != downs_before) goto out;

    /* e) Multi-touch: a second contact reports OTHER_CLAIMED while slot 12
     * owns the WM gesture, so Blood delivers it natively. */
    stage = 8;
    host_touch_down(h, 12, 5000u, 10.0, 10.0);
    if (!mt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev) || ev.win != bar) goto out;
    if (!wmwl_touch_pending_take(handle, bar, &tp) || tp.slot != 12) goto out;
    if (!wmwl_touch_verdict(handle, 12, 1)) goto out;
    host_touch_down(h, 13, 5010u, 80.0, 70.0);
    if (!mt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev) || ev.win != top.win) goto out;
    if (!wmwl_touch_pending_take(handle, top.win, &tp) || tp.slot != 13
        || (tp.flags & WM_TOUCH_PENDING_OTHER_CLAIMED) == 0u) goto out;
    downs_before = ts.downs;
    if (!wmwl_touch_verdict(handle, 13, 0)) goto out;
    mt_pump(&c, 4);
    if (ts.downs != downs_before + 1) goto out;
    host_touch_up(h, 13, 5020u);
    host_touch_up(h, 12, 5030u);
    mt_pump(&c, 4);
    stage = 9;

    /* f) Destroying a touched client surface cancels its native points. */
    host_touch_down(h, 14, 6000u, 80.0, 70.0);
    if (!mt_pop_kind(h, WM_EVENT_TOUCH_BEGIN, &ev) || ev.win != top.win) goto out;
    if (!wmwl_touch_pending_take(handle, top.win, &tp) || tp.slot != 14) goto out;
    if (!wmwl_touch_verdict(handle, 14, 0)) goto out;
    mt_pump(&c, 4);
    int cancels_before = ts.cancels;
    wl_surface_destroy(top.surface);
    top.surface = NULL; top.xs = NULL; top.tl = NULL;
    mt_pump(&c, 4);
    int active = 0;
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++)
        if (h->touch.points[i].active) active++;
    stage = 10;
    if (active != 0 || ts.cancels <= cancels_before) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: touch-wm failed at stage %d\n", stage);
    if (touch != NULL) wl_touch_destroy(touch);
    if (top.surface != NULL) mt_top_destroy(&top);
    else if (top.shm_active) mt_shm_destroy(&top.shm);
    mt_close(&c);
    (void)wmwl_touch_enable(handle, 0);
    (void)wmwl_test_set_touch_capable(handle, 0);
    return rc;
}

/* ========================================================================= */
/* 8. xdg-toplevel-drag WM handshake (wmwl_test_toplevel_drag_wm)             */
/* ========================================================================= */

int32_t wmwl_test_toplevel_drag_wm(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient a, b;
    MtTop a1, bt;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    memset(&a1, 0, sizeof a1);
    memset(&bt, 0, sizeof bt);
    struct wl_data_source *src = NULL;
    struct xdg_toplevel_drag_v1 *drag = NULL;
    struct xdg_toplevel_drag_manager_v1 *mgr = NULL;
    int32_t rc = 0;
    int stage = 0;
    if (!wmwl_toplevel_drag_enable(handle, 1)) return 0;
    if (!mt_open(h, handle, &a)) return 0;
    if (!mt_open(h, handle, &b)) { mt_close(&a); return 0; }
    if (!mt_top_create(&b, &bt, "tdwm-target", 100, 100, 200, 200, 0xFF445566u)) goto out;
    struct wl_data_device_manager *ddm_b = mt_bind(&b, "wl_data_device_manager",
                                                   &wl_data_device_manager_interface, 3);
    if (ddm_b == NULL || b.seat == NULL) goto out;
    struct wl_data_device *dev_b = wl_data_device_manager_get_data_device(ddm_b, b.seat);
    MtDndTarget target;
    memset(&target, 0, sizeof target);
    wl_data_device_add_listener(dev_b, &mt_td_dd_listener, &target);
    if (!mt_top_create(&a, &a1, "tdwm-dragged", 40, 60, 120, 90, 0xFF667788u)) goto out;
    if (!wmwl_raise(handle, a1.win)) goto out;
    WmwlSurface *sa1 = surface_by_id(h, a1.win);
    if (sa1 == NULL) goto out;
    int32_t sx0 = sa1->sx, sy0 = sa1->sy;
    stage = 1;

    struct wl_data_device_manager *ddm_a = mt_bind(&a, "wl_data_device_manager",
                                                   &wl_data_device_manager_interface, 3);
    mgr = mt_bind(&a, "xdg_toplevel_drag_manager_v1",
                  &xdg_toplevel_drag_manager_v1_interface, 1);
    if (ddm_a == NULL || mgr == NULL || a.seat == NULL) goto out;
    struct wl_data_device *dev_a = wl_data_device_manager_get_data_device(ddm_a, a.seat);
    src = wl_data_device_manager_create_data_source(ddm_a);
    MtDndSource src_state;
    memset(&src_state, 0, sizeof src_state);
    wl_data_source_add_listener(src, &mt_td_src_listener, &src_state);
    wl_data_source_offer(src, "text/plain");
    wl_data_source_set_actions(src, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    drag = xdg_toplevel_drag_manager_v1_get_xdg_toplevel_drag(mgr, src);
    xdg_toplevel_drag_v1_attach(drag, a1.tl, 10, 20);
    wl_data_device_start_drag(dev_a, src, a1.surface, NULL, 1u);
    mt_pump(&a, 4);
    /* Host emits the WM drag start handshake event. */
    stage = 2;
    WmwlEvent ev;
    int have_start = 0;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_CLIENT_MESSAGE && ev.win == a1.win
            && ev.data[0] == 7 && ev.data[1] == 0x100) {
            if (ev.x != 10 || ev.y != 20) goto out;
            have_start = 1;
            break;
        }
    }
    if (!have_start) goto out;
    /* Deliberately flush B's device bind after motion. The late device
     * must receive an enter and offer before the drop. */
    /* Ack mode 1 (WM float drag): host suppresses direct relocation. */
    stage = 3;
    if (!wmwl_toplevel_drag_ack(handle, 1)) goto out;
    stage = 4;
    wmwl_test_inject_pointer(handle, 150, 150, 0u, 0);
    mt_pump(&a, 4);
    mt_pump(&b, 4);
    if (sa1->sx != sx0 || sa1->sy != sy0) goto out;
    stage = 5;
    /* While WM-owned the attached toplevel is still excluded from targets. */
    wmwl_test_inject_pointer(handle, 150, 150, BTN_LEFT, 0);
    mt_pump(&a, 6);
    int have_drop = 0;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_BUTTON_RELEASE && ev.win == a1.win
            && ev.code == WM_XDG_DRAG_DROP_CODE) {
            have_drop = 1;
            break;
        }
    }
    if (!have_drop || src_state.drop_performed == 0 || src_state.finished || !target.offer) {
        fprintf(stderr, "drop=%d performed=%d finished=%d entered=%d offer=%p\n", have_drop, src_state.drop_performed, src_state.finished, target.enters, (void *)target.offer);
        goto out;
    }
    wl_data_offer_finish(target.offer);
    wl_data_offer_destroy(target.offer);
    target.offer = NULL;
    mt_pump(&b, 4);
    mt_pump(&a, 4);
    if (wl_display_get_error(b.display) || src_state.finished != 1 || src_state.cancelled) {
        fprintf(stderr, "error=%d finished=%d cancelled=%d\n", wl_display_get_error(b.display), src_state.finished, src_state.cancelled);
        goto out;
    }
    stage = 6;
    /* After the drag ends the host no longer follows the pointer. */
    wmwl_test_inject_pointer(handle, 300, 250, 0u, 0);
    mt_pump(&a, 4);
    if (sa1->sx != sx0 || sa1->sy != sy0) goto out;
    stage = 7;
    (void)wmwl_toplevel_drag_ack(handle, 0);
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: toplevel-drag-wm failed at stage %d\n", stage);
    if (drag != NULL) xdg_toplevel_drag_v1_destroy(drag);
    if (src != NULL) wl_data_source_destroy(src);
    if (mgr != NULL) xdg_toplevel_drag_manager_v1_destroy(mgr);
    mt_top_destroy(&a1);
    mt_top_destroy(&bt);
    mt_close(&a);
    mt_close(&b);
    (void)wmwl_toplevel_drag_enable(handle, 0);
    return rc;
}

/* ========================================================================= */
/* 9. DRM/libinput tablet translation path (wmwl_test_tablet_drm)             */
/* ========================================================================= */

typedef struct MtTabletState {
    int tablet_added, tool_added, pad_added;
    uint32_t tool_type;
    uint64_t tool_serial, tool_wacom;
    uint32_t tool_caps;
    int tool_done;
    int prox_in, prox_out, down, up, motion, pressure, distance, tilt, rotation, slider, wheel;
    int tool_button, frame;
    int32_t pressure_val, distance_val, slider_val, wheel_clicks;
    wl_fixed_t motion_x, motion_y, tilt_x, tilt_y, rotation_val, wheel_deg;
    struct wl_surface *tool_surface;
    int ring_source, ring_angle, ring_frame, strip_source, strip_position, strip_frame;
    uint32_t ring_source_val, strip_source_val, strip_position_val;
    wl_fixed_t ring_angle_val;
    int pad_button, pad_enter, pad_leave, mode_switch, pad_group;
    uint32_t pad_mode;
    int pad_buttons;
} MtTabletState;

static void mtd_tool_type(void *d, struct zwp_tablet_tool_v2 *t, uint32_t type) {
    (void)t; ((MtTabletState *)d)->tool_type = type;
}
static void mtd_tool_serial(void *d, struct zwp_tablet_tool_v2 *t, uint32_t hi, uint32_t lo) {
    (void)t; ((MtTabletState *)d)->tool_serial = ((uint64_t)hi << 32) | lo;
}
static void mtd_tool_wacom(void *d, struct zwp_tablet_tool_v2 *t, uint32_t hi, uint32_t lo) {
    (void)t; ((MtTabletState *)d)->tool_wacom = ((uint64_t)hi << 32) | lo;
}
static void mtd_tool_cap(void *d, struct zwp_tablet_tool_v2 *t, uint32_t cap) {
    (void)t; MtTabletState *st = d; if (cap < 32u) st->tool_caps |= (1u << cap);
}
static void mtd_tool_done(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((MtTabletState *)d)->tool_done++;
}
static void mtd_tool_removed(void *d, struct zwp_tablet_tool_v2 *t) { (void)t; (void)d; }
static void mtd_tool_prox_in(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial,
                             struct zwp_tablet_v2 *tab, struct wl_surface *s) {
    (void)t; (void)serial; (void)tab;
    MtTabletState *st = d; st->prox_in++; st->tool_surface = s;
}
static void mtd_tool_prox_out(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((MtTabletState *)d)->prox_out++;
}
static void mtd_tool_down(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial) {
    (void)t; (void)serial; ((MtTabletState *)d)->down++;
}
static void mtd_tool_up(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((MtTabletState *)d)->up++;
}
static void mtd_tool_motion(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t x, wl_fixed_t y) {
    (void)t; MtTabletState *st = d; st->motion++; st->motion_x = x; st->motion_y = y;
}
static void mtd_tool_pressure(void *d, struct zwp_tablet_tool_v2 *t, uint32_t v) {
    (void)t; MtTabletState *st = d; st->pressure++; st->pressure_val = (int32_t)v;
}
static void mtd_tool_distance(void *d, struct zwp_tablet_tool_v2 *t, uint32_t v) {
    (void)t; MtTabletState *st = d; st->distance++; st->distance_val = (int32_t)v;
}
static void mtd_tool_tilt(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t x, wl_fixed_t y) {
    (void)t; MtTabletState *st = d; st->tilt++; st->tilt_x = x; st->tilt_y = y;
}
static void mtd_tool_rotation(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t v) {
    (void)t; MtTabletState *st = d; st->rotation++; st->rotation_val = v;
}
static void mtd_tool_slider(void *d, struct zwp_tablet_tool_v2 *t, int32_t pos) {
    (void)t; MtTabletState *st = d; st->slider++; st->slider_val = pos;
}
static void mtd_tool_wheel(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t deg, int32_t c) {
    (void)t; MtTabletState *st = d; st->wheel++; st->wheel_deg = deg; st->wheel_clicks = c;
}
static void mtd_tool_button(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial,
                            uint32_t button, uint32_t state) {
    (void)t; (void)serial; (void)button; (void)state; ((MtTabletState *)d)->tool_button++;
}
static void mtd_tool_frame(void *d, struct zwp_tablet_tool_v2 *t, uint32_t time) {
    (void)t; (void)time; ((MtTabletState *)d)->frame++;
}
static const struct zwp_tablet_tool_v2_listener mtd_tool_listener = {
    .type = mtd_tool_type, .hardware_serial = mtd_tool_serial,
    .hardware_id_wacom = mtd_tool_wacom, .capability = mtd_tool_cap,
    .done = mtd_tool_done, .removed = mtd_tool_removed,
    .proximity_in = mtd_tool_prox_in, .proximity_out = mtd_tool_prox_out,
    .down = mtd_tool_down, .up = mtd_tool_up, .motion = mtd_tool_motion,
    .pressure = mtd_tool_pressure, .distance = mtd_tool_distance,
    .tilt = mtd_tool_tilt, .rotation = mtd_tool_rotation, .slider = mtd_tool_slider,
    .wheel = mtd_tool_wheel, .button = mtd_tool_button, .frame = mtd_tool_frame,
};

static void mtd_ring_source(void *d, struct zwp_tablet_pad_ring_v2 *r, uint32_t src) {
    (void)r; MtTabletState *st = d; st->ring_source++; st->ring_source_val = src;
}
static void mtd_ring_angle(void *d, struct zwp_tablet_pad_ring_v2 *r, wl_fixed_t deg) {
    (void)r; MtTabletState *st = d; st->ring_angle++; st->ring_angle_val = deg;
}
static void mtd_ring_stop(void *d, struct zwp_tablet_pad_ring_v2 *r) { (void)r; (void)d; }
static void mtd_ring_frame(void *d, struct zwp_tablet_pad_ring_v2 *r, uint32_t time) {
    (void)r; (void)time; ((MtTabletState *)d)->ring_frame++;
}
static const struct zwp_tablet_pad_ring_v2_listener mtd_ring_listener = {
    .source = mtd_ring_source, .angle = mtd_ring_angle,
    .stop = mtd_ring_stop, .frame = mtd_ring_frame,
};
static void mtd_strip_source(void *d, struct zwp_tablet_pad_strip_v2 *s, uint32_t src) {
    (void)s; MtTabletState *st = d; st->strip_source++; st->strip_source_val = src;
}
static void mtd_strip_position(void *d, struct zwp_tablet_pad_strip_v2 *s, uint32_t pos) {
    (void)s; MtTabletState *st = d; st->strip_position++; st->strip_position_val = pos;
}
static void mtd_strip_stop(void *d, struct zwp_tablet_pad_strip_v2 *s) { (void)s; (void)d; }
static void mtd_strip_frame(void *d, struct zwp_tablet_pad_strip_v2 *s, uint32_t time) {
    (void)s; (void)time; ((MtTabletState *)d)->strip_frame++;
}
static const struct zwp_tablet_pad_strip_v2_listener mtd_strip_listener = {
    .source = mtd_strip_source, .position = mtd_strip_position,
    .stop = mtd_strip_stop, .frame = mtd_strip_frame,
};
static void mtd_group_buttons(void *d, struct zwp_tablet_pad_group_v2 *g, struct wl_array *b) {
    (void)g; (void)b; (void)d;
}
static void mtd_group_ring(void *d, struct zwp_tablet_pad_group_v2 *g, struct zwp_tablet_pad_ring_v2 *r) {
    (void)g; if (r != NULL) zwp_tablet_pad_ring_v2_add_listener(r, &mtd_ring_listener, d);
}
static void mtd_group_strip(void *d, struct zwp_tablet_pad_group_v2 *g, struct zwp_tablet_pad_strip_v2 *s) {
    (void)g; if (s != NULL) zwp_tablet_pad_strip_v2_add_listener(s, &mtd_strip_listener, d);
}
static void mtd_group_modes(void *d, struct zwp_tablet_pad_group_v2 *g, uint32_t m) {
    (void)g; (void)m; (void)d;
}
static void mtd_group_done(void *d, struct zwp_tablet_pad_group_v2 *g) { (void)g; (void)d; }
static void mtd_group_mode_switch(void *d, struct zwp_tablet_pad_group_v2 *g, uint32_t time,
                                  uint32_t serial, uint32_t mode) {
    (void)g; (void)time; (void)serial;
    MtTabletState *st = d; st->mode_switch++; st->pad_mode = mode;
}
static void mtd_group_dial(void *d, struct zwp_tablet_pad_group_v2 *g, struct zwp_tablet_pad_dial_v2 *di) {
    (void)g; (void)di; (void)d;
}
static const struct zwp_tablet_pad_group_v2_listener mtd_group_listener = {
    .buttons = mtd_group_buttons, .ring = mtd_group_ring, .strip = mtd_group_strip,
    .modes = mtd_group_modes, .done = mtd_group_done,
    .mode_switch = mtd_group_mode_switch, .dial = mtd_group_dial,
};
static void mtd_pad_group(void *d, struct zwp_tablet_pad_v2 *p, struct zwp_tablet_pad_group_v2 *g) {
    (void)p; MtTabletState *st = d; st->pad_group++;
    if (g != NULL) zwp_tablet_pad_group_v2_add_listener(g, &mtd_group_listener, st);
}
static void mtd_pad_path(void *d, struct zwp_tablet_pad_v2 *p, const char *path) {
    (void)d; (void)p; (void)path;
}
static void mtd_pad_buttons(void *d, struct zwp_tablet_pad_v2 *p, uint32_t buttons) {
    (void)p; ((MtTabletState *)d)->pad_buttons = (int)buttons;
}
static void mtd_pad_done(void *d, struct zwp_tablet_pad_v2 *p) { (void)d; (void)p; }
static void mtd_pad_button(void *d, struct zwp_tablet_pad_v2 *p, uint32_t time,
                           uint32_t button, uint32_t state) {
    (void)p; (void)time; (void)button; (void)state; ((MtTabletState *)d)->pad_button++;
}
static void mtd_pad_enter(void *d, struct zwp_tablet_pad_v2 *p, uint32_t serial,
                          struct zwp_tablet_v2 *tab, struct wl_surface *s) {
    (void)p; (void)serial; (void)tab; (void)s; ((MtTabletState *)d)->pad_enter++;
}
static void mtd_pad_leave(void *d, struct zwp_tablet_pad_v2 *p, uint32_t serial,
                          struct wl_surface *s) {
    (void)p; (void)serial; (void)s; ((MtTabletState *)d)->pad_leave++;
}
static void mtd_pad_removed(void *d, struct zwp_tablet_pad_v2 *p) { (void)d; (void)p; }
static const struct zwp_tablet_pad_v2_listener mtd_pad_listener = {
    .group = mtd_pad_group, .path = mtd_pad_path, .buttons = mtd_pad_buttons,
    .done = mtd_pad_done, .button = mtd_pad_button, .enter = mtd_pad_enter,
    .leave = mtd_pad_leave, .removed = mtd_pad_removed,
};
static void mtd_tablet_name(void *d, struct zwp_tablet_v2 *t, const char *n) { (void)d; (void)t; (void)n; }
static void mtd_tablet_id(void *d, struct zwp_tablet_v2 *t, uint32_t v, uint32_t p) { (void)d; (void)t; (void)v; (void)p; }
static void mtd_tablet_path(void *d, struct zwp_tablet_v2 *t, const char *p) { (void)d; (void)t; (void)p; }
static void mtd_tablet_done(void *d, struct zwp_tablet_v2 *t) { (void)d; (void)t; }
static void mtd_tablet_removed(void *d, struct zwp_tablet_v2 *t) { (void)d; (void)t; }
static void mtd_tablet_bustype(void *d, struct zwp_tablet_v2 *t, uint32_t b) { (void)d; (void)t; (void)b; }
static const struct zwp_tablet_v2_listener mtd_tablet_listener = {
    .name = mtd_tablet_name, .id = mtd_tablet_id, .path = mtd_tablet_path,
    .done = mtd_tablet_done, .removed = mtd_tablet_removed, .bustype = mtd_tablet_bustype,
};
static void mtd_seat_tablet(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_v2 *t) {
    (void)s; MtTabletState *st = d; st->tablet_added++;
    if (t != NULL) zwp_tablet_v2_add_listener(t, &mtd_tablet_listener, st);
}
static void mtd_seat_tool(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_tool_v2 *t) {
    (void)s; MtTabletState *st = d; st->tool_added++;
    if (t != NULL) zwp_tablet_tool_v2_add_listener(t, &mtd_tool_listener, st);
}
static void mtd_seat_pad(void *d, struct zwp_tablet_seat_v2 *s, struct zwp_tablet_pad_v2 *p) {
    (void)s; MtTabletState *st = d; st->pad_added++;
    if (p != NULL) zwp_tablet_pad_v2_add_listener(p, &mtd_pad_listener, st);
}
static const struct zwp_tablet_seat_v2_listener mtd_seat_listener = {
    .tablet_added = mtd_seat_tablet, .tool_added = mtd_seat_tool, .pad_added = mtd_seat_pad,
};

int32_t wmwl_test_tablet_drm(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c;
    MtTop top;
    memset(&c, 0, sizeof c);
    memset(&top, 0, sizeof top);
    struct zwp_tablet_manager_v2 *tm = NULL;
    struct zwp_tablet_seat_v2 *ts = NULL;
    int32_t rc = 0, stage = 0;
    if (!mt_open(h, handle, &c)) return -1;
    if (!mt_top_create(&c, &top, "tablet-drm", 20, 20, 160, 140, 0xFF112233u)) goto out;
    tm = mt_bind(&c, "zwp_tablet_manager_v2", &zwp_tablet_manager_v2_interface, 2);
    if (tm == NULL || c.seat == NULL) goto out;
    ts = zwp_tablet_manager_v2_get_tablet_seat(tm, c.seat);
    MtTabletState st;
    memset(&st, 0, sizeof st);
    zwp_tablet_seat_v2_add_listener(ts, &mtd_seat_listener, &st);
    mt_pump(&c, 4);
    int ti = host_tablet_add(h, "DrmPen", 0x056a, 0x9999, "event9", 3);
    int pi = host_tablet_pad_add(h, "event9", 4, 1, 1, 1);
    stage = 1;
    if (ti < 0 || pi < 0) goto out;
    /* Tool descriptor through the DRM libinput->protocol mapping helpers. */
    int oi = wmwl_test_drm_tablet_create_tool(ti, 1u, 0xAABBCCDD11223344ull,
                                              0x802ull, 0x3Fu);
    stage = 2;
    if (oi < 0) goto out;
    mt_pump(&c, 10);
    if (st.tablet_added != 1 || st.tool_added != 1 || st.pad_added != 1
        || st.tool_type != 0x140u || st.tool_serial != 0xAABBCCDD11223344ull
        || st.tool_wacom != 0x802ull
        || st.tool_caps != ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6))
        || st.tool_done < 1 || !st.pad_group || st.pad_buttons != 4) {
        fprintf(stderr, "instantwm[test]: drm tablet descriptors type=%u caps=%u padbtn=%d\n",
                st.tool_type, st.tool_caps, st.pad_buttons);
        goto out;
    }
    stage = 3;
    /* Proximity/axis/tip/button through the DRM translation senders. */
    if (!wmwl_test_drm_tablet_proximity(oi, ti, 1, 500, 500, 160, 140, 1000u)) goto out;
    if (!wmwl_test_drm_tablet_axis(oi, 600, 500, 160, 140, 1010u, 0x3Fu,
                                   500, 250, 10, -5, 90000, -500, 5000, 2)) goto out;
    mt_pump(&c, 8);
    stage = 4;
    if (st.prox_in != 1 || st.tool_surface != top.surface || st.motion < 1
        || st.pressure_val != wmwl_test_drm_tablet_unit(500)
        || st.distance_val != wmwl_test_drm_tablet_unit(250)
        || wl_fixed_to_int(st.tilt_x) != 10 || wl_fixed_to_int(st.tilt_y) != -5
        || wl_fixed_to_int(st.rotation_val) != 90
        || st.slider_val != -32768
        || wl_fixed_to_int(st.wheel_deg) != 5 || st.wheel_clicks != 2
        || st.frame < 2) {
        fprintf(stderr, "instantwm[test]: drm tablet axis mismatch prox=%d mot=%d p=%d dist=%d\n",
                st.prox_in, st.motion, st.pressure_val, st.distance_val);
        goto out;
    }
    if (!wmwl_test_drm_tablet_tip(oi, 1, 1020u)) goto out;
    if (!wmwl_test_drm_tablet_button(oi, 0x14au, 1, 1030u)) goto out;
    if (!wmwl_test_drm_tablet_button(oi, 0x14au, 0, 1031u)) goto out;
    if (!wmwl_test_drm_tablet_tip(oi, 0, 1040u)) goto out;
    if (!wmwl_test_drm_tablet_proximity(oi, ti, 0, 600, 500, 160, 140, 1050u)) goto out;
    WmwlEvent ev;
    int have_active = 0;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_CLIENT_MESSAGE && ev.win == top.win && ev.data[0] == 2) {
            have_active = 1;
            break;
        }
    }
    mt_pump(&c, 8);
    stage = 5;
    if (st.down != 1 || st.up != 1 || st.tool_button != 2 || st.prox_out != 1 || !have_active)
        goto out;
    /* Pad events and mode switches. */
    wmwl_focus(handle, top.win);
    mt_pump(&c, 4);
    host_tablet_pad_enter(h, pi, 2000u);
    if (!wmwl_test_drm_tablet_pad_button(pi, 1u, 1, 2001u)) goto out;
    if (!wmwl_test_drm_tablet_pad_button(pi, 1u, 0, 2002u)) goto out;
    if (!wmwl_test_drm_tablet_pad_ring(pi, 90000, 2003u)) goto out;
    if (!wmwl_test_drm_tablet_pad_strip(pi, 500, 2004u)) goto out;
    if (!wmwl_test_drm_tablet_pad_mode(pi, 1, 2005u)) goto out;
    host_tablet_pad_leave(h, pi, 2006u);
    mt_pump(&c, 10);
    stage = 6;
    if (st.pad_enter != 1 || st.pad_leave != 1 || st.pad_button != 2
        || st.ring_source != 1 || st.ring_source_val != 1u
        || wl_fixed_to_int(st.ring_angle_val) != 270 || st.ring_frame != 1
        || st.strip_source != 1 || st.strip_source_val != 1u
        || st.strip_position_val != wmwl_test_drm_tablet_unit(500) || st.strip_frame != 1
        || st.mode_switch != 1 || st.pad_mode != 1u) {
        fprintf(stderr, "instantwm[test]: drm tablet pad mismatch btn=%d ring=%d/%d strip=%d/%u mode=%d\n",
                st.pad_button, st.ring_source, wl_fixed_to_int(st.ring_angle_val),
                st.strip_source, st.strip_position_val, st.mode_switch);
        goto out;
    }
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: tablet-drm failed at stage %d\n", stage);
    mt_top_destroy(&top);
    mt_close(&c);
    return rc;
}

/* ========================================================================= */
/* 10. Semantic residual tests: buffer transform logical size, viewport       */
/*     validation, positioner extremes, xdg popup topmost, layer set_layer,  */
/*     pointer constraints state machine, shortcuts active, activation twice */
/* ========================================================================= */

int32_t wmwl_test_layer_set_layer_request(uint64_t handle, uint32_t layer);

static uint32_t mt_seen_version(const MtClient *c, const char *name) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], name) == 0) return c->seen_ver[i];
    }
    return 0;
}

static WmwlSurface *mt_last_surface(WmwlHost *h) {
    if (h == NULL || wl_list_empty(&h->surfaces)) return NULL;
    WmwlSurface *s = wl_container_of(h->surfaces.prev, s, link);
    return s;
}

int32_t wmwl_test_logical_transform(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c;
    MtTop top;
    memset(&c, 0, sizeof c);
    memset(&top, 0, sizeof top);
    int32_t rc = 0;
    if (!mt_open(h, handle, &c)) return -1;
    if (!mt_top_create(&c, &top, "transform", 0, 0, 120, 40, 0xFF334455u)) goto out;
    WmwlSurface *s = surface_by_id(h, top.win);
    if (s == NULL) goto out;
    if (surface_logical_w(s) != 120 || surface_logical_h(s) != 40) goto out;
    wl_surface_set_buffer_scale(top.surface, 2);
    wl_surface_commit(top.surface);
    mt_pump(&c, 4);
    if (surface_logical_w(s) != 60 || surface_logical_h(s) != 20) goto out;
    wl_surface_set_buffer_transform(top.surface, 1); /* 90 */
    wl_surface_commit(top.surface);
    mt_pump(&c, 4);
    if (surface_logical_w(s) != 20 || surface_logical_h(s) != 60) goto out;
    wl_surface_set_buffer_transform(top.surface, 5); /* flipped 90 */
    wl_surface_commit(top.surface);
    mt_pump(&c, 2);
    if (surface_logical_w(s) != 20 || surface_logical_h(s) != 60) goto out;
    wl_surface_set_buffer_transform(top.surface, 7); /* flipped 270 */
    wl_surface_commit(top.surface);
    mt_pump(&c, 2);
    if (surface_logical_w(s) != 20 || surface_logical_h(s) != 60) goto out;
    wl_surface_set_buffer_transform(top.surface, 99); /* invalid ignored */
    wl_surface_commit(top.surface);
    mt_pump(&c, 2);
    if (s->buffer_transform != 7 || surface_logical_w(s) != 20 || surface_logical_h(s) != 60) goto out;
    wl_surface_set_buffer_transform(top.surface, 2); /* 180 no swap */
    wl_surface_commit(top.surface);
    mt_pump(&c, 2);
    if (surface_logical_w(s) != 60 || surface_logical_h(s) != 20) goto out;
    xdg_surface_set_window_geometry(top.xs, 0, 0, 30, 50);
    wl_surface_commit(top.surface);
    mt_pump(&c, 4);
    if (surface_logical_w(s) != 30 || surface_logical_h(s) != 50) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: logical transform failed\n");
    mt_top_destroy(&top);
    mt_close(&c);
    return rc;
}

int32_t wmwl_test_viewport_advanced(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    /* a) valid source + destination latches. */
    {
        MtClient c;
        if (!mt_open(h, handle, &c)) return -1;
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct wp_viewporter *vpm = mt_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
        if (surf == NULL || vpm == NULL) ok = 0;
        MtShm b;
        if (ok && !mt_shm_create(&c, &b, 64, 48, WL_SHM_FORMAT_ARGB8888, 0xFF112233u)) ok = 0;
        struct wp_viewport *vp = ok ? wp_viewporter_get_viewport(vpm, surf) : NULL;
        if (ok) {
            wp_viewport_set_source(vp, wl_fixed_from_int(0), wl_fixed_from_int(0),
                                   wl_fixed_from_int(32), wl_fixed_from_int(24));
            wp_viewport_set_destination(vp, 48, 32);
            wl_surface_attach(surf, b.buffer, 0, 0);
            wl_surface_commit(surf);
            mt_pump(&c, 6);
            WmwlSurface *s = mt_last_surface(h);
            if (s == NULL || !s->vp_src_set || !s->vp_dst_set
                || s->vp_dst_w != 48 || s->vp_dst_h != 32
                || wl_display_get_error(c.display) != 0) ok = 0;
        }
        if (ok) mt_shm_destroy(&b);
        if (ok) wp_viewporter_destroy(vpm);
        if (ok) wl_surface_destroy(surf);
        mt_close(&c);
    }
    /* b) source horizontal overflow -> out_of_buffer. */
    {
        MtClient c;
        if (mt_open(h, handle, &c)) {
            struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
            struct wp_viewporter *vpm = mt_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
            MtShm b;
            if (vpm != NULL && mt_shm_create(&c, &b, 64, 48, WL_SHM_FORMAT_ARGB8888, 0xFF112233u)) {
                struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, surf);
                wp_viewport_set_source(vp, wl_fixed_from_int(32), wl_fixed_from_int(0),
                                       wl_fixed_from_int(40), wl_fixed_from_int(10));
                wp_viewport_set_destination(vp, 10, 10);
                wl_surface_attach(surf, b.buffer, 0, 0);
                wl_surface_commit(surf);
                if (!mt_td_error_seen(&c, &wp_viewport_interface, WP_VIEWPORT_ERROR_OUT_OF_BUFFER))
                    ok = 0;
                mt_shm_destroy(&b);
            } else ok = 0;
            mt_close(&c);
        }
    }
    /* c) fractional source height with destination exceeding buffer -> out_of_buffer. */
    {
        MtClient c;
        if (mt_open(h, handle, &c)) {
            struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
            struct wp_viewporter *vpm = mt_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
            MtShm b;
            if (vpm != NULL && mt_shm_create(&c, &b, 64, 48, WL_SHM_FORMAT_ARGB8888, 0xFF112233u)) {
                struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, surf);
                wp_viewport_set_source(vp, wl_fixed_from_int(0), wl_fixed_from_int(0),
                                       wl_fixed_from_int(64), wl_fixed_from_double(48.5));
                wp_viewport_set_destination(vp, 10, 10);
                wl_surface_attach(surf, b.buffer, 0, 0);
                wl_surface_commit(surf);
                if (!mt_td_error_seen(&c, &wp_viewport_interface, WP_VIEWPORT_ERROR_OUT_OF_BUFFER))
                    ok = 0;
                mt_shm_destroy(&b);
            } else ok = 0;
            mt_close(&c);
        }
    }
    /* d) fractional source without destination -> bad_size. */
    {
        MtClient c;
        if (mt_open(h, handle, &c)) {
            struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
            struct wp_viewporter *vpm = mt_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
            MtShm b;
            if (vpm != NULL && mt_shm_create(&c, &b, 64, 48, WL_SHM_FORMAT_ARGB8888, 0xFF112233u)) {
                struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, surf);
                wp_viewport_set_source(vp, wl_fixed_from_int(0), wl_fixed_from_int(0),
                                       wl_fixed_from_double(10.5), wl_fixed_from_int(10));
                wl_surface_attach(surf, b.buffer, 0, 0);
                wl_surface_commit(surf);
                if (!mt_td_error_seen(&c, &wp_viewport_interface, WP_VIEWPORT_ERROR_BAD_SIZE))
                    ok = 0;
                mt_shm_destroy(&b);
            } else ok = 0;
            mt_close(&c);
        }
    }
    /* e) fractional source with destination succeeds and latches exact values. */
    {
        MtClient c;
        if (mt_open(h, handle, &c)) {
            struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
            struct wp_viewporter *vpm = mt_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
            MtShm b;
            if (vpm != NULL && mt_shm_create(&c, &b, 64, 48, WL_SHM_FORMAT_ARGB8888, 0xFF112233u)) {
                struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, surf);
                wp_viewport_set_source(vp, wl_fixed_from_int(0), wl_fixed_from_int(0),
                                       wl_fixed_from_double(10.5), wl_fixed_from_double(10.25));
                wp_viewport_set_destination(vp, 20, 20);
                wl_surface_attach(surf, b.buffer, 0, 0);
                wl_surface_commit(surf);
                mt_pump(&c, 6);
                WmwlSurface *s = mt_last_surface(h);
                if (s == NULL || !s->vp_src_set || s->vp_src_w != 10.5 || s->vp_src_h != 10.25
                    || s->vp_dst_w != 20 || s->vp_dst_h != 20
                    || wl_display_get_error(c.display) != 0) ok = 0;
                mt_shm_destroy(&b);
            } else ok = 0;
            mt_close(&c);
        }
    }
    /* f) NULL buffer never raises out_of_buffer. */
    {
        MtClient c;
        if (mt_open(h, handle, &c)) {
            struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
            struct wp_viewporter *vpm = mt_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
            MtShm b;
            if (vpm != NULL && mt_shm_create(&c, &b, 64, 48, WL_SHM_FORMAT_ARGB8888, 0xFF112233u)) {
                struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, surf);
                wl_surface_attach(surf, b.buffer, 0, 0);
                wl_surface_commit(surf);
                mt_pump(&c, 4);
                wp_viewport_set_source(vp, wl_fixed_from_int(0), wl_fixed_from_int(0),
                                       wl_fixed_from_int(100), wl_fixed_from_int(100));
                wp_viewport_set_destination(vp, 10, 10);
                wl_surface_attach(surf, NULL, 0, 0);
                wl_surface_commit(surf);
                mt_pump(&c, 6);
                if (wl_display_get_error(c.display) != 0) ok = 0;
                mt_shm_destroy(&b);
            } else ok = 0;
            mt_close(&c);
        }
    }
    /* g) destroying the viewport discards pending invalid source state. */
    {
        MtClient c;
        if (mt_open(h, handle, &c)) {
            struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
            struct wp_viewporter *vpm = mt_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
            MtShm b;
            if (vpm != NULL && mt_shm_create(&c, &b, 64, 48, WL_SHM_FORMAT_ARGB8888, 0xFF112233u)) {
                struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, surf);
                wl_surface_attach(surf, b.buffer, 0, 0);
                wl_surface_commit(surf);
                mt_pump(&c, 4);
                WmwlSurface *s = mt_last_surface(h);
                wp_viewport_set_source(vp, wl_fixed_from_int(0), wl_fixed_from_int(0),
                                       wl_fixed_from_int(100), wl_fixed_from_int(100));
                wp_viewport_set_destination(vp, 10, 10);
                wp_viewport_destroy(vp);
                wl_surface_commit(surf);
                mt_pump(&c, 6);
                if (s == NULL || s->vp_src_set || s->vp_dst_set || s->vp_pending_reset
                    || wl_display_get_error(c.display) != 0) ok = 0;
                mt_shm_destroy(&b);
            } else ok = 0;
            mt_close(&c);
        }
    }
    /* h) existing source becomes out_of_buffer when a smaller buffer commits. */
    {
        MtClient c;
        if (mt_open(h, handle, &c)) {
            struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
            struct wp_viewporter *vpm = mt_bind(&c, "wp_viewporter", &wp_viewporter_interface, 1);
            MtShm b1, b2;
            if (vpm != NULL && mt_shm_create(&c, &b1, 64, 48, WL_SHM_FORMAT_ARGB8888, 0xFF112233u)) {
                struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, surf);
                wp_viewport_set_source(vp, wl_fixed_from_int(0), wl_fixed_from_int(0),
                                       wl_fixed_from_int(64), wl_fixed_from_int(48));
                wp_viewport_set_destination(vp, 32, 24);
                wl_surface_attach(surf, b1.buffer, 0, 0);
                wl_surface_commit(surf);
                mt_pump(&c, 6);
                if (wl_display_get_error(c.display) != 0) ok = 0;
                if (ok && mt_shm_create(&c, &b2, 32, 24, WL_SHM_FORMAT_ARGB8888, 0xFF112233u)) {
                    wl_surface_attach(surf, b2.buffer, 0, 0);
                    wl_surface_commit(surf);
                    if (!mt_td_error_seen(&c, &wp_viewport_interface, WP_VIEWPORT_ERROR_OUT_OF_BUFFER))
                        ok = 0;
                    mt_shm_destroy(&b2);
                }
                mt_shm_destroy(&b1);
            } else ok = 0;
            mt_close(&c);
        }
    }
    if (!ok) fprintf(stderr, "instantwm[test]: viewport advanced validation failed\n");
    return ok ? 1 : 0;
}

typedef struct MtPop {
    int configured;
    int done;
    int repositioned;
    uint32_t last_token;
    int32_t field[4];
} MtPop;

static void mt_pop_configure(void *d, struct xdg_popup *p, int32_t x, int32_t y,
                             int32_t w, int32_t h) {
    (void)p;
    MtPop *s = d;
    s->field[0] = x; s->field[1] = y; s->field[2] = w; s->field[3] = h;
    s->configured = 1;
}
static void mt_pop_done(void *d, struct xdg_popup *p) { (void)p; ((MtPop *)d)->done++; }
static void mt_pop_repositioned(void *d, struct xdg_popup *p, uint32_t token) {
    (void)p; MtPop *s = d; s->repositioned++; s->last_token = token;
}
static const struct xdg_popup_listener mt_pop_listener = {
    .configure = mt_pop_configure, .popup_done = mt_pop_done,
    .repositioned = mt_pop_repositioned,
};

static struct xdg_popup *mt_make_popup(MtClient *c, struct xdg_surface *parent,
                                       int32_t w, int32_t h,
                                       int32_t ax, int32_t ay, int32_t aw, int32_t ah,
                                       uint32_t anchor, uint32_t gravity, uint32_t constraint,
                                       int32_t ox, int32_t oy, MtPop *st) {
    memset(st, 0, sizeof *st);
    struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
    struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
    xdg_positioner_set_size(pos, w, h);
    xdg_positioner_set_anchor_rect(pos, ax, ay, aw, ah);
    xdg_positioner_set_anchor(pos, anchor);
    xdg_positioner_set_gravity(pos, gravity);
    xdg_positioner_set_constraint_adjustment(pos, constraint);
    xdg_positioner_set_offset(pos, ox, oy);
    struct xdg_popup *pop = xdg_surface_get_popup(xs, parent, pos);
    xdg_positioner_destroy(pos);
    if (pop != NULL) xdg_popup_add_listener(pop, &mt_pop_listener, st);
    wl_surface_commit(surf);
    return pop;
}

int32_t wmwl_test_positioner_extremes(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c;
    MtTop top;
    if (!mt_open(h, handle, &c)) return -1;
    if (!mt_top_create(&c, &top, "pos-ext", 0, 0, 100, 80, 0xFF223344u)) { mt_close(&c); return 0; }
    int ok = 1;
    struct {
        int32_t w, h, ax, ay, aw, ah, ox, oy;
        uint32_t anchor, gravity, constraint;
    } cases[3] = {
        { INT32_MAX, INT32_MAX, INT32_MAX - 10, INT32_MAX - 10, INT32_MAX, INT32_MAX,
          INT32_MAX, INT32_MIN, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
          XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 63u },
        { 100, 80, INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX,
          INT32_MIN, INT32_MAX, XDG_POSITIONER_ANCHOR_TOP_LEFT,
          XDG_POSITIONER_GRAVITY_TOP_LEFT, 63u },
        { 100, 80, 10, 10, 20, 10, -5, 7, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
          XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
          XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X
          | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y },
    };
    for (int i = 0; i < 3; i++) {
        MtPop p;
        struct xdg_popup *pop = mt_make_popup(&c, top.xs, cases[i].w, cases[i].h,
                                               cases[i].ax, cases[i].ay, cases[i].aw, cases[i].ah,
                                               cases[i].anchor, cases[i].gravity,
                                               cases[i].constraint, cases[i].ox, cases[i].oy, &p);
        mt_pump(&c, 8);
        if (!c.alive || pop == NULL || !p.configured
            || p.field[2] <= 0 || p.field[3] <= 0) {
            fprintf(stderr, "instantwm[test]: extreme positioner case %d failed alive=%d cf=%d %dx%d\n",
                    i, c.alive, p.configured, p.field[2], p.field[3]);
            ok = 0;
        }
        if (pop != NULL) xdg_popup_destroy(pop);
        mt_pump(&c, 2);
        if (wl_display_get_error(c.display) != 0) ok = 0;
    }
    mt_top_destroy(&top);
    mt_close(&c);
    return ok ? 1 : 0;
}

int32_t wmwl_test_xdg_popup_errors(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    /* Destroying a popup that still has a child popup must raise
     * not_the_topmost_popup (client is disconnected by the protocol error
     * afterwards). */
    {
        MtClient c;
        if (!mt_open(h, handle, &c)) return -1;
        MtTop top;
        if (!mt_top_create(&c, &top, "pop-err2", 0, 0, 100, 80, 0xFF223344u)) { mt_close(&c); return 0; }
        MtPop p1s, p2s;
        struct wl_surface *s1 = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs1 = xdg_wm_base_get_xdg_surface(c.xdg, s1);
        struct xdg_positioner *pos1 = xdg_wm_base_create_positioner(c.xdg);
        xdg_positioner_set_size(pos1, 60, 40);
        xdg_positioner_set_anchor_rect(pos1, 5, 5, 20, 10);
        struct xdg_popup *p1 = xdg_surface_get_popup(xs1, top.xs, pos1);
        xdg_positioner_destroy(pos1);
        xdg_popup_add_listener(p1, &mt_pop_listener, &p1s);
        struct wl_surface *s2 = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs2 = xdg_wm_base_get_xdg_surface(c.xdg, s2);
        struct xdg_positioner *pos2 = xdg_wm_base_create_positioner(c.xdg);
        xdg_positioner_set_size(pos2, 40, 30);
        xdg_positioner_set_anchor_rect(pos2, 0, 0, 10, 10);
        struct xdg_popup *p2 = xdg_surface_get_popup(xs2, xs1, pos2);
        xdg_positioner_destroy(pos2);
        xdg_popup_add_listener(p2, &mt_pop_listener, &p2s);
        wl_surface_commit(s1);
        wl_surface_commit(s2);
        mt_pump(&c, 6);
        xdg_popup_destroy(p1);
        if (!mt_td_error_seen(&c, &xdg_wm_base_interface, XDG_WM_BASE_ERROR_NOT_THE_TOPMOST_POPUP)) {
            fprintf(stderr, "instantwm[test]: non-topmost popup destroy did not error\n");
            ok = 0;
        }
        mt_close(&c);
    }
    /* Destroying topmost first then parent is valid. */
    {
        MtClient c;
        if (!mt_open(h, handle, &c)) return -1;
        MtTop top;
        if (!mt_top_create(&c, &top, "pop-ok", 0, 0, 100, 80, 0xFF223344u)) { mt_close(&c); return 0; }
        /* Use mt_make_popup twice? Child parent requires xdg_surface handle;
         * inline again to keep both handles. */
        MtPop p1s, p2s;
        struct wl_surface *s1 = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs1 = xdg_wm_base_get_xdg_surface(c.xdg, s1);
        struct xdg_positioner *pos1 = xdg_wm_base_create_positioner(c.xdg);
        xdg_positioner_set_size(pos1, 60, 40);
        xdg_positioner_set_anchor_rect(pos1, 5, 5, 20, 10);
        struct xdg_popup *p1 = xdg_surface_get_popup(xs1, top.xs, pos1);
        xdg_positioner_destroy(pos1);
        xdg_popup_add_listener(p1, &mt_pop_listener, &p1s);
        struct wl_surface *s2 = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs2 = xdg_wm_base_get_xdg_surface(c.xdg, s2);
        struct xdg_positioner *pos2 = xdg_wm_base_create_positioner(c.xdg);
        xdg_positioner_set_size(pos2, 40, 30);
        xdg_positioner_set_anchor_rect(pos2, 0, 0, 10, 10);
        struct xdg_popup *p2 = xdg_surface_get_popup(xs2, xs1, pos2);
        xdg_positioner_destroy(pos2);
        xdg_popup_add_listener(p2, &mt_pop_listener, &p2s);
        wl_surface_commit(s1);
        wl_surface_commit(s2);
        mt_pump(&c, 6);
        xdg_popup_destroy(p2);
        xdg_popup_destroy(p1);
        mt_pump(&c, 6);
        if (!c.alive || wl_display_get_error(c.display) != 0) ok = 0;
        mt_close(&c);
    }
    return ok ? 1 : 0;
}

enum {
    MT_LAYER_GET_SURFACE = 0,
    MT_LAYER_SET_SIZE = 0,
    MT_LAYER_SET_ANCHOR = 1,
    MT_LAYER_SET_EXCLUSIVE = 2,
    MT_LAYER_SET_KEYBOARD = 4,
    MT_LAYER_ACK = 6,
    MT_LAYER_SET_LAYER = 8,
};

typedef struct MtLayerCfg {
    int configured;
    uint32_t serial, w, h;
} MtLayerCfg;

static void mt_layer_configure_cb(void *data, void *proxy, uint32_t serial,
                                  uint32_t w, uint32_t h) {
    MtLayerCfg *l = data;
    l->serial = serial; l->w = w; l->h = h; l->configured = 1;
    wl_proxy_marshal_flags(proxy, MT_LAYER_ACK, NULL, wl_proxy_get_version(proxy), 0, serial);
}
static void mt_layer_closed_cb(void *data, void *proxy) { (void)data; (void)proxy; }
static const struct {
    void (*configure)(void *, void *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, void *);
} mt_layer_listener = { mt_layer_configure_cb, mt_layer_closed_cb };

int32_t wmwl_test_layer_set_layer(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c;
    if (!mt_open(h, handle, &c)) return -1;
    struct wl_proxy *mgr = mt_bind(&c, "zwlr_layer_shell_v1", &zwlr_layer_shell_v1_interface, 0);
    if (mgr == NULL || c.compositor == NULL || c.output == NULL) { mt_close(&c); return 0; }
    struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
    struct wl_proxy *ls = wl_proxy_marshal_flags(mgr, MT_LAYER_GET_SURFACE,
                                                 &zwlr_layer_surface_v1_interface,
                                                 wl_proxy_get_version(mgr), 0, NULL, surf,
                                                 c.output, 1u, "mt-layer");
    MtLayerCfg cfg;
    memset(&cfg, 0, sizeof cfg);
    wl_proxy_add_listener(ls, (void (**)(void))&mt_layer_listener, &cfg);
    wl_proxy_marshal_flags(ls, MT_LAYER_SET_ANCHOR, NULL, wl_proxy_get_version(ls), 0, 1u | 4u);
    wl_proxy_marshal_flags(ls, MT_LAYER_SET_EXCLUSIVE, NULL, wl_proxy_get_version(ls), 0, 0);
    wl_proxy_marshal_flags(ls, MT_LAYER_SET_SIZE, NULL, wl_proxy_get_version(ls), 0, 64u, 32u);
    wl_proxy_marshal_flags(ls, MT_LAYER_SET_KEYBOARD, NULL, wl_proxy_get_version(ls), 0, 0u);
    wl_surface_commit(surf);
    mt_pump(&c, 6);
    int ok = cfg.configured && cfg.w == 64 && cfg.h == 32;
    MtShm b;
    if (ok && !mt_shm_create(&c, &b, 64, 32, WL_SHM_FORMAT_ARGB8888, 0xFF224466u)) ok = 0;
    if (ok) {
        wl_surface_attach(surf, b.buffer, 0, 0);
        wl_surface_damage(surf, 0, 0, 64, 32);
        wl_surface_commit(surf);
        mt_pump(&c, 6);
    }
    WmwlSurface *s = NULL;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role == WM_ROLE_LAYER && s->layer_surface != NULL) break;
        s = NULL;
    }
    if (s == NULL) ok = 0;
    if (ok) {
        uint32_t ls_ver = mt_seen_version(&c, "zwlr_layer_shell_v1");
        if (s->layer != 1u || wl_list_empty(&h->layers[1])) ok = 0;
        /* set_layer is double-buffered: request without commit does nothing.
         * The global is still advertised at v1 by wayland_core.c, so use the
         * same-handler test entry until the v2+ global version bump lands. */
        if (ls_ver >= 2u)
            wl_proxy_marshal_flags(ls, MT_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls), 0, 3u);
        else if (!wmwl_test_layer_set_layer_request(handle, 3u))
            ok = 0;
        mt_pump(&c, 4);
        if (s->layer != 1u || wl_list_empty(&h->layers[1]) || !wl_list_empty(&h->layers[3])) ok = 0;
        wl_surface_commit(surf);
        mt_pump(&c, 6);
        if (s->layer != 3u || !wl_list_empty(&h->layers[1]) || wl_list_empty(&h->layers[3])) ok = 0;
        if (ls_ver >= 2u)
            wl_proxy_marshal_flags(ls, MT_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls), 0, 0u);
        else if (!wmwl_test_layer_set_layer_request(handle, 0u))
            ok = 0;
        wl_surface_commit(surf);
        mt_pump(&c, 6);
        if (s->layer != 0u || wl_list_empty(&h->layers[0])) ok = 0;
        /* Last valid request wins. Invalid requests cannot erase it. */
        if (!layer_surface_request_layer(s, 1u) ||
            !layer_surface_request_layer(s, 2u) ||
            !layer_surface_request_layer(s, 4u) || s->layer != 0u) ok = 0;
        wl_surface_commit(surf);
        mt_pump(&c, 6);
        if (s->layer != 2u || !wl_list_empty(&h->layers[0]) ||
            wl_list_empty(&h->layers[2]) || s->pending_layer_plus_one != 0u) ok = 0;
        WmwlLayerInfo info[2];
        memset(info, 0, sizeof info);
        if (wmwl_layer_infos(handle, info, 2) != 1u) ok = 0;
        if (wl_display_get_error(c.display) != 0) ok = 0;
    }
    if (!ok) fprintf(stderr, "instantwm[test]: layer set_layer failed\n");
    if (ok) {
        wl_proxy_marshal_flags(ls, 7, NULL, wl_proxy_get_version(ls), WL_MARSHAL_FLAG_DESTROY);
        wl_surface_destroy(surf);
        mt_shm_destroy(&b);
    }
    mt_close(&c);
    return ok ? 1 : 0;
}

typedef struct MtPtrCons {
    int locked, confined, unlocked, unconfined;
} MtPtrCons;

static void mt_pc_locked(void *d, struct zwp_locked_pointer_v1 *p) {
    (void)p; ((MtPtrCons *)d)->locked++;
}
static void mt_pc_unlocked(void *d, struct zwp_locked_pointer_v1 *p) {
    (void)p; ((MtPtrCons *)d)->unlocked++;
}
static const struct zwp_locked_pointer_v1_listener mt_pc_lock_listener = {
    .locked = mt_pc_locked, .unlocked = mt_pc_unlocked,
};
static void mt_pc_confined(void *d, struct zwp_confined_pointer_v1 *p) {
    (void)p; ((MtPtrCons *)d)->confined++;
}
static void mt_pc_unconfined(void *d, struct zwp_confined_pointer_v1 *p) {
    (void)p; ((MtPtrCons *)d)->unconfined++;
}
static const struct zwp_confined_pointer_v1_listener mt_pc_confine_listener = {
    .confined = mt_pc_confined, .unconfined = mt_pc_unconfined,
};
static void mt_pc_enter(void *d, struct wl_pointer *p, uint32_t serial,
                        struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)serial; (void)s; (void)x; (void)y;
}
static void mt_pc_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
    (void)d; (void)p; (void)serial; (void)s;
}
static void mt_pc_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)t; (void)x; (void)y;
}
static void mt_pc_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t,
                         uint32_t b, uint32_t st) {
    (void)d; (void)p; (void)serial; (void)t; (void)b; (void)st;
}
static void mt_pc_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {
    (void)d; (void)p; (void)t; (void)a; (void)v;
}
static void mt_pc_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void mt_pc_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void mt_pc_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) {
    (void)d; (void)p; (void)t; (void)a;
}
static void mt_pc_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {
    (void)d; (void)p; (void)a; (void)v;
}
static const struct wl_pointer_listener mt_pc_pointer_listener = {
    .enter = mt_pc_enter, .leave = mt_pc_leave, .motion = mt_pc_motion,
    .button = mt_pc_button, .axis = mt_pc_axis, .frame = mt_pc_frame,
    .axis_source = mt_pc_axis_source, .axis_stop = mt_pc_axis_stop,
    .axis_discrete = mt_pc_axis_discrete,
};

int32_t wmwl_test_pointer_constraints_state(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    /* a) Lock created before focus does not emit locked; focus releases it,
     * pointer freezes; surface destruction emits unlocked and is defunct. */
    {
        MtClient c;
        if (!mt_open(h, handle, &c)) return -1;
        MtTop top;
        if (!mt_top_create(&c, &top, "pc-lock", 0, 0, 160, 120, 0xFF223344u)) { mt_close(&c); return 0; }
        struct wl_pointer *ptr = wl_seat_get_pointer(c.seat);
        wl_pointer_add_listener(ptr, &mt_pc_pointer_listener, NULL);
        mt_pump(&c, 4);
        struct zwp_pointer_constraints_v1 *cons =
            mt_bind(&c, "zwp_pointer_constraints_v1", &zwp_pointer_constraints_v1_interface, 1);
        if (cons == NULL) { ok = 0; goto lock_out; }
        MtPtrCons st;
        memset(&st, 0, sizeof st);
        struct zwp_locked_pointer_v1 *lock =
            zwp_pointer_constraints_v1_lock_pointer(cons, top.surface, ptr, NULL,
                                                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        zwp_locked_pointer_v1_add_listener(lock, &mt_pc_lock_listener, &st);
        mt_pump(&c, 4);
        if (st.locked != 0 || pointer_lock_surface(h) != NULL) ok = 0;
        WmwlPoint before;
        memset(&before, 0, sizeof before);
        if (!wmwl_pointer_location(handle, &before)) ok = 0;
        wmwl_focus(handle, top.win);
        mt_pump(&c, 4);
        WmwlSurface *s = surface_by_id(h, top.win);
        if (st.locked != 1 || pointer_lock_surface(h) != s) ok = 0;
        (void)wmwl_test_inject_pointer(handle, 100, 90, 0, 0);
        mt_pump(&c, 2);
        WmwlPoint pt;
        if (!wmwl_pointer_location(handle, &pt) || pt.x != before.x || pt.y != before.y) ok = 0;
        wl_surface_destroy(top.surface);
        top.surface = NULL; top.xs = NULL; top.tl = NULL;
        mt_pump(&c, 6);
        if (st.unlocked != 1 || pointer_lock_surface(h) != NULL) ok = 0;
        zwp_locked_pointer_v1_destroy(lock);
        mt_pump(&c, 4);
        if (!c.alive || wl_display_get_error(c.display) != 0) ok = 0;
lock_out:
        if (cons != NULL) zwp_pointer_constraints_v1_destroy(cons);
        if (top.shm_active) { mt_shm_destroy(&top.shm); top.shm_active = 0; }
        mt_close(&c);
    }
    /* b) set_region(double-buffered) and defunct unconfined on surface destroy. */
    {
        MtClient c;
        if (!mt_open(h, handle, &c)) return -1;
        MtTop top;
        if (!mt_top_create(&c, &top, "pc-conf", 0, 0, 200, 200, 0xFF223344u)) { mt_close(&c); return 0; }
        struct wl_pointer *ptr = wl_seat_get_pointer(c.seat);
        wl_pointer_add_listener(ptr, &mt_pc_pointer_listener, NULL);
        mt_pump(&c, 4);
        wmwl_focus(handle, top.win);
        mt_pump(&c, 4);
        struct zwp_pointer_constraints_v1 *cons =
            mt_bind(&c, "zwp_pointer_constraints_v1", &zwp_pointer_constraints_v1_interface, 1);
        struct wl_region *ra = wl_compositor_create_region(c.compositor);
        wl_region_add(ra, 0, 0, 50, 50);
        MtPtrCons st;
        memset(&st, 0, sizeof st);
        struct zwp_confined_pointer_v1 *conf =
            zwp_pointer_constraints_v1_confine_pointer(cons, top.surface, ptr, ra,
                                                       ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        zwp_confined_pointer_v1_add_listener(conf, &mt_pc_confine_listener, &st);
        wl_region_destroy(ra);
        mt_pump(&c, 6);
        if (st.confined != 1) { ok = 0; }
        struct wl_region *rb = wl_compositor_create_region(c.compositor);
        wl_region_add(rb, 0, 0, 50, 100);
        zwp_confined_pointer_v1_set_region(conf, rb);
        wl_region_destroy(rb);
        mt_pump(&c, 4);
        /* no commit yet: region A clamps y to 49 */
        (void)wmwl_test_inject_pointer(handle, 80, 30, 0, 0);
        mt_pump(&c, 2);
        WmwlPoint pt;
        if (!wmwl_pointer_location(handle, &pt) || pt.x != 49 || pt.y != 30) ok = 0;
        wl_surface_commit(top.surface);
        mt_pump(&c, 4);
        /* after commit region B allows y=80, x clamps 49 */
        (void)wmwl_test_inject_pointer(handle, 80, 80, 0, 0);
        mt_pump(&c, 2);
        if (!wmwl_pointer_location(handle, &pt) || pt.x != 49 || pt.y != 80) ok = 0;
        wl_surface_destroy(top.surface);
        top.surface = NULL; top.xs = NULL; top.tl = NULL;
        mt_pump(&c, 6);
        if (st.unconfined != 1) ok = 0;
        zwp_confined_pointer_v1_destroy(conf);
        mt_pump(&c, 4);
        if (!c.alive || wl_display_get_error(c.display) != 0) ok = 0;
        zwp_pointer_constraints_v1_destroy(cons);
        if (top.shm_active) { mt_shm_destroy(&top.shm); top.shm_active = 0; }
        mt_close(&c);
    }
    /* c) empty region never activates; non-empty region containing no pointer
     * warps into the region on activation and then clamps motion. */
    {
        MtClient c;
        if (!mt_open(h, handle, &c)) return -1;
        MtTop top;
        if (!mt_top_create(&c, &top, "pc-warp", 0, 0, 200, 200, 0xFF223344u)) { mt_close(&c); return 0; }
        struct wl_pointer *ptr = wl_seat_get_pointer(c.seat);
        wl_pointer_add_listener(ptr, &mt_pc_pointer_listener, NULL);
        mt_pump(&c, 4);
        wmwl_focus(handle, top.win);
        (void)wmwl_test_inject_pointer(handle, 20, 20, 0, 0);
        mt_pump(&c, 4);
        struct zwp_pointer_constraints_v1 *cons =
            mt_bind(&c, "zwp_pointer_constraints_v1", &zwp_pointer_constraints_v1_interface, 1);
        struct wl_region *empty = wl_compositor_create_region(c.compositor);
        MtPtrCons st;
        memset(&st, 0, sizeof st);
        struct zwp_locked_pointer_v1 *lock =
            zwp_pointer_constraints_v1_lock_pointer(cons, top.surface, ptr, empty,
                                                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        zwp_locked_pointer_v1_add_listener(lock, &mt_pc_lock_listener, &st);
        wl_region_destroy(empty);
        mt_pump(&c, 4);
        if (st.locked != 0 || pointer_lock_surface(h) != NULL) ok = 0;
        zwp_locked_pointer_v1_destroy(lock);
        mt_pump(&c, 4);
        struct wl_region *r = wl_compositor_create_region(c.compositor);
        wl_region_add(r, 100, 0, 50, 50);
        memset(&st, 0, sizeof st);
        struct zwp_confined_pointer_v1 *conf =
            zwp_pointer_constraints_v1_confine_pointer(cons, top.surface, ptr, r,
                                                       ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        zwp_confined_pointer_v1_add_listener(conf, &mt_pc_confine_listener, &st);
        wl_region_destroy(r);
        mt_pump(&c, 6);
        WmwlPoint pt;
        if (st.confined != 1) ok = 0;
        if (!wmwl_pointer_location(handle, &pt) || pt.x != 100 || pt.y != 20) ok = 0;
        (void)wmwl_test_inject_pointer(handle, 20, 20, 0, 0);
        mt_pump(&c, 2);
        if (!wmwl_pointer_location(handle, &pt) || pt.x != 100 || pt.y != 20) ok = 0;
        zwp_confined_pointer_v1_destroy(conf);
        mt_pump(&c, 4);
        if (!c.alive || wl_display_get_error(c.display) != 0) ok = 0;
        zwp_pointer_constraints_v1_destroy(cons);
        mt_top_destroy(&top);
        mt_close(&c);
    }
    /* d) lock region containment: a lock with a region does not warp the
     * pointer in; it activates only once pointer motion enters the region. */
    {
        MtClient c;
        if (!mt_open(h, handle, &c)) return -1;
        MtTop top;
        if (!mt_top_create(&c, &top, "pc-lockreg", 0, 0, 200, 200, 0xFF223344u)) { mt_close(&c); return 0; }
        struct wl_pointer *ptr = wl_seat_get_pointer(c.seat);
        wl_pointer_add_listener(ptr, &mt_pc_pointer_listener, NULL);
        mt_pump(&c, 4);
        wmwl_focus(handle, top.win);
        (void)wmwl_test_inject_pointer(handle, 20, 20, 0, 0);
        mt_pump(&c, 4);
        struct zwp_pointer_constraints_v1 *cons =
            mt_bind(&c, "zwp_pointer_constraints_v1", &zwp_pointer_constraints_v1_interface, 1);
        struct wl_region *r = wl_compositor_create_region(c.compositor);
        wl_region_add(r, 100, 0, 50, 50);
        MtPtrCons st;
        memset(&st, 0, sizeof st);
        struct zwp_locked_pointer_v1 *lock =
            zwp_pointer_constraints_v1_lock_pointer(cons, top.surface, ptr, r,
                                                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        zwp_locked_pointer_v1_add_listener(lock, &mt_pc_lock_listener, &st);
        wl_region_destroy(r);
        mt_pump(&c, 6);
        WmwlPoint pt;
        if (st.locked != 0 || pointer_lock_surface(h) != NULL) ok = 0;
        if (!wmwl_pointer_location(handle, &pt) || pt.x != 20 || pt.y != 20) ok = 0;
        (void)wmwl_test_inject_pointer(handle, 120, 10, 0, 0);
        mt_pump(&c, 4);
        if (st.locked != 1 || pointer_lock_surface(h) == NULL) ok = 0;
        if (!wmwl_pointer_location(handle, &pt) || pt.x != 120 || pt.y != 10) ok = 0;
        zwp_locked_pointer_v1_destroy(lock);
        mt_pump(&c, 4);
        if (!c.alive || wl_display_get_error(c.display) != 0) ok = 0;
        zwp_pointer_constraints_v1_destroy(cons);
        mt_top_destroy(&top);
        mt_close(&c);
    }
    if (!ok) fprintf(stderr, "instantwm[test]: pointer constraints state failed\n");
    return ok ? 1 : 0;
}

typedef struct MtShort {
    int active, inactive;
} MtShort;

static void mt_short_active(void *d, struct zwp_keyboard_shortcuts_inhibitor_v1 *i) {
    (void)i; ((MtShort *)d)->active++;
}
static void mt_short_inactive(void *d, struct zwp_keyboard_shortcuts_inhibitor_v1 *i) {
    (void)i; ((MtShort *)d)->inactive++;
}
static const struct zwp_keyboard_shortcuts_inhibitor_v1_listener mt_short_listener = {
    .active = mt_short_active, .inactive = mt_short_inactive,
};

int32_t wmwl_test_shortcuts_state(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c;
    if (!mt_open(h, handle, &c)) return -1;
    MtTop top;
    if (!mt_top_create(&c, &top, "short", 0, 0, 120, 100, 0xFF223344u)) { mt_close(&c); return 0; }
    struct zwp_keyboard_shortcuts_inhibit_manager_v1 *mgr =
        mt_bind(&c, "zwp_keyboard_shortcuts_inhibit_manager_v1",
                &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
    int ok = mgr != NULL && c.seat != NULL;
    MtShort st;
    memset(&st, 0, sizeof st);
    struct zwp_keyboard_shortcuts_inhibitor_v1 *inh = NULL;
    if (ok) {
        inh = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(mgr, top.surface, c.seat);
        if (inh == NULL) ok = 0;
        else zwp_keyboard_shortcuts_inhibitor_v1_add_listener(inh, &mt_short_listener, &st);
    }
    mt_pump(&c, 6);
    if (ok && (st.active != 1 || st.inactive != 0)) ok = 0;
    if (ok) {
        wmwl_focus(handle, top.win);
        mt_pump(&c, 4);
        wmwl_focus(handle, 0);
        mt_pump(&c, 4);
        /* focus changes do not emit inactive; inhibitor remains active until
         * the client destroys it or the compositor deactivates it. */
        if (st.active != 1 || st.inactive != 0) ok = 0;
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(inh);
        mt_pump(&c, 4);
        if (!c.alive || wl_display_get_error(c.display) != 0) ok = 0;
    }
    if (!ok) fprintf(stderr, "instantwm[test]: shortcuts state failed active=%d inactive=%d\n",
                     st.active, st.inactive);
    if (mgr != NULL) zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(mgr);
    mt_top_destroy(&top);
    mt_close(&c);
    return ok ? 1 : 0;
}

typedef struct MtActDone {
    int done;
    char token[64];
} MtActDone;

static void mt_act_done_cb(void *d, void *proxy, const char *token) {
    (void)proxy;
    MtActDone *a = d;
    a->done++;
    if (token != NULL) snprintf(a->token, sizeof a->token, "%s", token);
}
static const struct {
    void (*done)(void *, void *, const char *);
} mt_act_done_listener = { mt_act_done_cb };

static struct wl_proxy *mt_act_new_token(MtClient *c, struct wl_proxy *act, MtActDone *done) {
    memset(done, 0, sizeof *done);
    struct wl_proxy *tok = wl_proxy_marshal_flags(act, 1, &xdg_activation_token_v1_interface,
                                                  wl_proxy_get_version(act), 0, NULL);
    if (tok != NULL)
        wl_proxy_add_listener(tok, (void (**)(void))&mt_act_done_listener, done);
    return tok;
}

static int mt_act_double_commit_case(WmwlHost *h, uint64_t handle, int which, int32_t *rc) {
    MtClient c;
    if (!mt_open(h, handle, &c)) return 0;
    struct wl_proxy *act = mt_bind(&c, "xdg_activation_v1", &xdg_activation_v1_interface, 1);
    int ok = 0;
    if (act != NULL) {
        MtActDone done;
        struct wl_proxy *tok = mt_act_new_token(&c, act, &done);
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        if (tok != NULL && surf != NULL) {
            wl_proxy_marshal_flags(tok, 3, NULL, wl_proxy_get_version(tok), 0);
            mt_pump(&c, 4);
            if (done.done != 1 || done.token[0] == 0) {
                ok = 0;
            } else {
                if (which == 0) {
                    wl_proxy_marshal_flags(tok, 3, NULL, wl_proxy_get_version(tok), 0);
                } else if (which == 1) {
                    wl_proxy_marshal_flags(tok, 1, NULL, wl_proxy_get_version(tok), 0, "app");
                } else if (which == 2) {
                    wl_proxy_marshal_flags(tok, 0, NULL, wl_proxy_get_version(tok), 0,
                                           1u, c.seat);
                } else {
                    wl_proxy_marshal_flags(tok, 2, NULL, wl_proxy_get_version(tok), 0, surf);
                }
                ok = mt_td_error_seen(&c, &xdg_activation_token_v1_interface,
                                      XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED);
            }
        }
        if (surf != NULL) wl_surface_destroy(surf);
        if (act != NULL) wl_proxy_destroy(act);
    }
    mt_close(&c);
    if (ok) *rc = 1;
    return ok;
}

int32_t wmwl_test_activation_double_commit(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    for (int which = 0; which < 4; which++) {
        if (!mt_act_double_commit_case(h, handle, which, &rc)) {
            fprintf(stderr, "instantwm[test]: activation double/after-commit case %d failed\n", which);
            return 0;
        }
    }
    return rc == 1 ? 1 : 0;
}

/* ========================================================================= */
/* 10. xdg_toplevel.move / resize interactive requests                       */
/* ========================================================================= */

typedef struct MtXdgMove {
    int active;
    uint64_t handle;
    WmwlHost *host;
    MtClient c;
    MtTop top;
    int has_top;
    struct wl_pointer *pointer;
    struct wl_seat *alt_seat;
    uint32_t button_serial;
    uint32_t last_serial;
    int press_count;
    int release_count;
    int enter_count;
} MtXdgMove;

static void mt_xm_ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                            struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    (void)ptr; (void)serial; (void)surface; (void)x; (void)y;
    ((MtXdgMove *)data)->enter_count++;
}
static void mt_xm_ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                            struct wl_surface *surface) {
    (void)data; (void)ptr; (void)serial; (void)surface;
}
static void mt_xm_ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time,
                             wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)ptr; (void)time; (void)x; (void)y;
}
static void mt_xm_ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                             uint32_t time, uint32_t button, uint32_t state) {
    (void)ptr; (void)time; (void)button;
    MtXdgMove *m = data;
    m->last_serial = serial;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        m->button_serial = serial;
        m->press_count++;
    } else {
        m->release_count++;
    }
}
static void mt_xm_ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time,
                           uint32_t axis, wl_fixed_t value) {
    (void)data; (void)ptr; (void)time; (void)axis; (void)value;
}
static void mt_xm_ptr_frame(void *data, struct wl_pointer *ptr) {
    (void)data; (void)ptr;
}
static void mt_xm_ptr_axis_source(void *data, struct wl_pointer *ptr, uint32_t source) {
    (void)data; (void)ptr; (void)source;
}
static void mt_xm_ptr_axis_stop(void *data, struct wl_pointer *ptr, uint32_t time,
                                uint32_t axis) {
    (void)data; (void)ptr; (void)time; (void)axis;
}
static void mt_xm_ptr_axis_discrete(void *data, struct wl_pointer *ptr, uint32_t axis,
                                    int32_t discrete) {
    (void)data; (void)ptr; (void)axis; (void)discrete;
}
static void mt_xm_ptr_axis_value120(void *data, struct wl_pointer *ptr, uint32_t axis,
                                    int32_t value120) {
    (void)data; (void)ptr; (void)axis; (void)value120;
}
static void mt_xm_ptr_axis_relative(void *data, struct wl_pointer *ptr, uint32_t axis,
                                    uint32_t direction) {
    (void)data; (void)ptr; (void)axis; (void)direction;
}
static const struct wl_pointer_listener mt_xm_ptr_listener = {
    .enter = mt_xm_ptr_enter,
    .leave = mt_xm_ptr_leave,
    .motion = mt_xm_ptr_motion,
    .button = mt_xm_ptr_button,
    .axis = mt_xm_ptr_axis,
    .frame = mt_xm_ptr_frame,
    .axis_source = mt_xm_ptr_axis_source,
    .axis_stop = mt_xm_ptr_axis_stop,
    .axis_discrete = mt_xm_ptr_axis_discrete,
    .axis_value120 = mt_xm_ptr_axis_value120,
    .axis_relative_direction = mt_xm_ptr_axis_relative,
};

static void mt_xm_close(MtXdgMove *m, WmwlHost *h) {
    if (m->pointer != NULL) {
        wl_pointer_destroy(m->pointer);
        m->pointer = NULL;
    }
    if (m->has_top) {
        mt_top_destroy(&m->top);
        m->has_top = 0;
    }
    if (m->c.display != NULL) mt_close(&m->c);
    memset(m, 0, sizeof *m);
    if (h != NULL && h->loop != NULL && h->display != NULL) {
        for (int i = 0; i < 4; i++) {
            wl_event_loop_dispatch(h->loop, 0);
            wl_display_flush_clients(h->display);
        }
    }
}

static int mt_xm_open(MtXdgMove *m, WmwlHost *h, uint64_t handle) {
    memset(m, 0, sizeof *m);
    if (!mt_open(h, handle, &m->c)) return 0;
    m->active = 1;
    m->host = h;
    m->handle = handle;
    if (m->c.seat != NULL) {
        m->pointer = wl_seat_get_pointer(m->c.seat);
        if (m->pointer != NULL)
            wl_pointer_add_listener(m->pointer, &mt_xm_ptr_listener, m);
        mt_pump(&m->c, 2);
    }
    if (!mt_top_create(&m->c, &m->top, "xdg-move", 100, 100, 200, 150,
                       0xFF336699u)) {
        mt_xm_close(m, h);
        return 0;
    }
    m->has_top = 1;
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
    return 1;
}

static int mt_xm_press(MtXdgMove *m, int32_t x, int32_t y) {
    if (m == NULL || m->host == NULL || !m->has_top) return 0;
    host_pointer_motion(m->host, (double)x, (double)y);
    host_pointer_button(m->host, BTN_LEFT, 1);
    mt_pump(&m->c, 4);
    return m->c.alive ? 1 : 0;
}

static int mt_xm_release(MtXdgMove *m, int32_t x, int32_t y) {
    if (m == NULL || m->host == NULL || !m->has_top) return 0;
    host_pointer_motion(m->host, (double)x, (double)y);
    host_pointer_button(m->host, BTN_LEFT, 0);
    mt_pump(&m->c, 4);
    return m->c.alive ? 1 : 0;
}

static void mt_xm_pump_server(WmwlHost *h) {
    for (int i = 0; i < 4; i++) {
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
    }
}

static int mt_xm_send_request(MtXdgMove *m, int32_t is_resize, uint32_t edges,
                              uint32_t serial, int32_t seat_kind) {
    if (m == NULL || !m->has_top || m->top.tl == NULL) return 0;
    struct wl_seat *seat = m->c.seat;
    if (seat_kind == 1) seat = (struct wl_seat *)m->top.surface;
    else if (seat_kind == 2) seat = (struct wl_seat *)m->c.compositor;
    else if (seat_kind == 3) seat = NULL;
    else if (seat_kind == 4) seat = m->alt_seat;
    if (is_resize != 0) xdg_toplevel_resize(m->top.tl, seat, serial, edges);
    else xdg_toplevel_move(m->top.tl, seat, serial);
    if (m->c.display != NULL) wl_display_flush(m->c.display);
    return 1;
}

static int mt_xm_collect_moves(WmwlHost *h, uint32_t win, WmwlEvent *out, int cap) {
    int n = 0;
    WmwlEvent ev;
    while (pop_event(h, &ev)) {
        if (ev.kind != WM_EVENT_CLIENT_MESSAGE) continue;
        if (ev.data[0] != WM_CLIENT_MSG_NET_WM_MOVERESIZE) continue;
        if (ev.win != win) continue;
        if (n < cap) out[n] = ev;
        n++;
    }
    return n;
}

static int mt_xm_move_event_ok(const WmwlEvent *ev, uint32_t win, int32_t x,
                               int32_t y, uint32_t direction) {
    return ev->kind == WM_EVENT_CLIENT_MESSAGE && ev->win == win
        && ev->x == x && ev->y == y && ev->data[0] == WM_CLIENT_MSG_NET_WM_MOVERESIZE
        && ev->data[1] == (int64_t)direction && ev->data[2] == 1;
}

static void mt_xm_tseat_ready(void *data, struct ext_transient_seat_v1 *seat,
                              uint32_t global_name) {
    (void)seat;
    *(uint32_t *)data = global_name;
}
static void mt_xm_tseat_denied(void *data, struct ext_transient_seat_v1 *seat) {
    (void)data; (void)seat;
}
static const struct ext_transient_seat_v1_listener mt_xm_tseat_listener = {
    .ready = mt_xm_tseat_ready,
    .denied = mt_xm_tseat_denied,
};

/* Standalone protocol/serial/seat/edge native probe (no WM runtime). */
int32_t wmwl_test_xdg_move_protocol(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;
    MtXdgMove m;
    memset(&m, 0, sizeof m);
    if (!mt_xm_open(&m, h, handle)) return 0;
    WmwlEvent evs[4];
    static const struct { uint32_t edges; uint32_t direction; } directions[] = {
        { 1u, 2u }, { 2u, 6u }, { 4u, 8u }, { 5u, 1u },
        { 6u, 7u }, { 8u, 4u }, { 9u, 3u }, { 10u, 5u },
    };
    /* Every valid resize_edge maps to its EWMH direction; zero/stale serials
     * and invalid seats are ignored; a repeated valid request is consumed
     * once so only one drag request reaches the WM. */
    for (size_t i = 0; ok && i < sizeof directions / sizeof directions[0]; i++) {
        if (!mt_xm_press(&m, 150, 140)) { ok = 0; break; }
        WmwlEvent junk;
        while (pop_event(h, &junk)) {}
        uint32_t serial = m.button_serial;
        if (serial == 0u) { ok = 0; break; }
        mt_xm_send_request(&m, 1, directions[i].edges, 0u, 0);
        mt_xm_send_request(&m, 1, directions[i].edges, serial + 4097u, 0);
        mt_xm_pump_server(h);
        int n = mt_xm_collect_moves(h, m.top.win, evs, 4);
        if (n != 0) { ok = 0; fprintf(stderr, "instantwm[test]: xdg move accepted bad serial\n"); break; }
        mt_xm_send_request(&m, 1, directions[i].edges, serial, 0);
        mt_xm_send_request(&m, 1, directions[i].edges, serial, 0);
        mt_xm_pump_server(h);
        n = mt_xm_collect_moves(h, m.top.win, evs, 4);
        if (n != 1 || !mt_xm_move_event_ok(&evs[0], m.top.win, 150, 140,
                                           directions[i].direction)) {
            ok = 0;
            fprintf(stderr, "instantwm[test]: xdg resize edge %u failed n=%d dir=%u\n",
                    directions[i].edges, n, n > 0 ? (unsigned)evs[0].data[1] : 0u);
            break;
        }
        if (!mt_xm_release(&m, 150, 140)) { ok = 0; break; }
        while (pop_event(h, &junk)) {}
    }
    /* move direction 0; resize edge none is valid and emits nothing. */
    if (ok) {
        if (!mt_xm_press(&m, 150, 140)) ok = 0;
        WmwlEvent junk;
        while (pop_event(h, &junk)) {}
        uint32_t serial = m.button_serial;
        mt_xm_send_request(&m, 1, 0u, serial, 0);
        mt_xm_pump_server(h);
        if (mt_xm_collect_moves(h, m.top.win, evs, 4) != 0) {
            ok = 0; fprintf(stderr, "instantwm[test]: xdg resize none emitted\n");
        }
        mt_xm_send_request(&m, 0, 0u, serial, 0);
        mt_xm_pump_server(h);
        int n = mt_xm_collect_moves(h, m.top.win, evs, 4);
        if (n != 1 || !mt_xm_move_event_ok(&evs[0], m.top.win, 150, 140, 0u)) {
            ok = 0; fprintf(stderr, "instantwm[test]: xdg move direction failed n=%d\n", n);
        }
        if (!mt_xm_release(&m, 150, 140)) ok = 0;
        while (pop_event(h, &junk)) {}
    }
    mt_xm_close(&m, h);

    /* Invalid enum values raise xdg_toplevel.invalid_resize_edge. */
    static const uint32_t invalid_edges[] = { 3u, 7u, 11u, 12u, 15u, 99u };
    for (size_t i = 0; ok && i < sizeof invalid_edges / sizeof invalid_edges[0]; i++) {
        MtXdgMove bad;
        memset(&bad, 0, sizeof bad);
        if (!mt_xm_open(&bad, h, handle)) { ok = 0; break; }
        if (!mt_xm_press(&bad, 150, 140)) { ok = 0; mt_xm_close(&bad, h); break; }
        WmwlEvent junk;
        while (pop_event(h, &junk)) {}
        mt_xm_send_request(&bad, 1, invalid_edges[i], bad.button_serial, 0);
        if (!mt_td_error_seen(&bad.c, &xdg_toplevel_interface,
                              XDG_TOPLEVEL_ERROR_INVALID_RESIZE_EDGE)) {
            ok = 0;
            fprintf(stderr, "instantwm[test]: invalid resize edge %u accepted\n",
                    invalid_edges[i]);
        }
        mt_xm_close(&bad, h);
    }
    /* Wrong-interface seat object: libwayland rejects the type at dispatch or
     * the host seat check ignores it; either way no moveresize reaches the WM
     * and the host stays healthy. */
    if (ok) {
        MtXdgMove bad;
        memset(&bad, 0, sizeof bad);
        if (!mt_xm_open(&bad, h, handle)) ok = 0;
        else {
            if (!mt_xm_press(&bad, 150, 140)) ok = 0;
            WmwlEvent junk;
            while (pop_event(h, &junk)) {}
            mt_xm_send_request(&bad, 0, 0u, bad.button_serial, 1);
            mt_xm_pump_server(h);
            if (mt_xm_collect_moves(h, bad.top.win, evs, 4) != 0) {
                ok = 0;
                fprintf(stderr, "instantwm[test]: bad seat forwarded moveresize\n");
            }
            mt_pump(&bad.c, 2);
            mt_xm_close(&bad, h);
            if (!h->open) ok = 0;
        }
    }
    /* A transient wl_seat is a same-client wl_seat but cannot be the seat of
     * a pointer user event; it is ignored without consuming the real serial
     * or killing the client. */
    if (ok) {
        MtXdgMove ts;
        memset(&ts, 0, sizeof ts);
        if (!mt_xm_open(&ts, h, handle)) ok = 0;
        else {
            struct wl_seat *main_seat = ts.c.seat;
            struct ext_transient_seat_manager_v1 *mgr =
                mt_bind(&ts.c, "ext_transient_seat_manager_v1",
                        &ext_transient_seat_manager_v1_interface, 1);
            if (mgr == NULL || main_seat == NULL) ok = 0;
            else {
                struct ext_transient_seat_v1 *handle_obj =
                    ext_transient_seat_manager_v1_create(mgr);
                uint32_t gname = 0u;
                if (handle_obj == NULL) ok = 0;
                else
                    ext_transient_seat_v1_add_listener(
                        handle_obj, &mt_xm_tseat_listener, &gname);
                for (int i = 0; ok && i < 8 && gname == 0u; i++) {
                    mt_pump(&ts.c, 2);
                    ts.c.seat = main_seat; /* registry binds the new seat global */
                }
                /* The registry callback re-binds the temporary wl_seat into
                 * ts.c.seat; restore the main seat for the normal request. */
                ts.c.seat = main_seat;
                struct wl_seat *tseat = NULL;
                if (gname != 0u)
                    tseat = wl_registry_bind(ts.c.registry, gname,
                                             &wl_seat_interface, 5);
                if (handle_obj == NULL || tseat == NULL
                    || !mt_xm_press(&ts, 150, 140)) ok = 0;
                else {
                    WmwlEvent junk;
                    while (pop_event(h, &junk)) {}
                    uint32_t serial = ts.button_serial;
                    ts.alt_seat = tseat;
                    mt_xm_send_request(&ts, 0, 0u, serial, 4);
                    mt_xm_pump_server(h);
                    if (mt_xm_collect_moves(h, ts.top.win, evs, 4) != 0) {
                        ok = 0;
                        fprintf(stderr, "instantwm[test]: transient seat forwarded moveresize\n");
                    }
                    mt_pump(&ts.c, 2);
                    ts.c.seat = main_seat;
                    if (!ts.c.alive || serial == 0u) ok = 0;
                    mt_xm_send_request(&ts, 0, 0u, serial, 0);
                    mt_xm_pump_server(h);
                    int n2 = mt_xm_collect_moves(h, ts.top.win, evs, 4);
                    if (n2 != 1
                        || !mt_xm_move_event_ok(&evs[0], ts.top.win, 150, 140, 0u)) {
                        ok = 0;
                        fprintf(stderr, "instantwm[test]: main seat after transient failed n=%d\n", n2);
                    }
                    (void)mt_xm_release(&ts, 150, 140);
                    while (pop_event(h, &junk)) {}
                }
                if (tseat != NULL) wl_seat_destroy(tseat);
                if (handle_obj != NULL) ext_transient_seat_v1_destroy(handle_obj);
            }
            mt_xm_close(&ts, h);
        }
    }
    return ok ? 1 : 0;
}

/* Disconnect immediately after a valid request reaches the socket: the host
 * must stay healthy and a fresh client session must still map and drag. */
int32_t wmwl_test_xdg_move_disconnect(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtXdgMove m;
    memset(&m, 0, sizeof m);
    if (!mt_xm_open(&m, h, handle)) return 0;
    if (!mt_xm_press(&m, 150, 140)) { mt_xm_close(&m, h); return 0; }
    WmwlEvent junk;
    while (pop_event(h, &junk)) {}
    uint32_t serial = m.button_serial;
    mt_xm_send_request(&m, 0, 0u, serial, 0);
    /* Abrupt disconnect without pumping the server loop. */
    if (m.c.display != NULL) {
        wl_display_disconnect(m.c.display);
        m.c.display = NULL;
    }
    memset(&m, 0, sizeof m);
    for (int i = 0; i < 4; i++) {
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
    }
    while (pop_event(h, &junk)) {}
    int ok = h->open;
    MtXdgMove fresh;
    memset(&fresh, 0, sizeof fresh);
    if (ok && mt_xm_open(&fresh, h, handle)) {
        if (!mt_xm_press(&fresh, 150, 140)) ok = 0;
        while (pop_event(h, &junk)) {}
        uint32_t fresh_serial = fresh.button_serial;
        mt_xm_send_request(&fresh, 0, 0u, fresh_serial, 0);
        mt_xm_pump_server(h);
        WmwlEvent evs[2];
        int n = mt_xm_collect_moves(h, fresh.top.win, evs, 2);
        if (n != 1 || !mt_xm_move_event_ok(&evs[0], fresh.top.win, 150, 140, 0u)) ok = 0;
        (void)mt_xm_release(&fresh, 150, 140);
        while (pop_event(h, &junk)) {}
    } else {
        ok = 0;
    }
    mt_xm_close(&fresh, h);
    return ok ? 1 : 0;
}

/* Scripted live-client session for Blood runtime integration tests. */
static MtXdgMove g_xdg_move;

static void mt_xm_global_reset(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (g_xdg_move.host != NULL && g_xdg_move.host == h) {
        mt_xm_close(&g_xdg_move, h);
    } else if (g_xdg_move.c.display != NULL || g_xdg_move.host != NULL) {
        if (g_xdg_move.c.display != NULL) wl_display_disconnect(g_xdg_move.c.display);
        memset(&g_xdg_move, 0, sizeof g_xdg_move);
    }
}

int32_t wmwl_test_xdg_move_open(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    mt_xm_global_reset(handle);
    if (!mt_xm_open(&g_xdg_move, h, handle)) return 0;
    return (int32_t)g_xdg_move.top.win;
}

void wmwl_test_xdg_move_close(uint64_t handle) {
    mt_xm_global_reset(handle);
}

int32_t wmwl_test_xdg_move_press(uint64_t handle, int32_t x, int32_t y) {
    if (g_xdg_move.host == NULL || g_xdg_move.handle != handle) return 0;
    return mt_xm_press(&g_xdg_move, x, y);
}

int32_t wmwl_test_xdg_move_release(uint64_t handle, int32_t x, int32_t y) {
    if (g_xdg_move.host == NULL || g_xdg_move.handle != handle) return 0;
    return mt_xm_release(&g_xdg_move, x, y);
}

uint32_t wmwl_test_xdg_move_press_serial(uint64_t handle) {
    if (g_xdg_move.host == NULL || g_xdg_move.handle != handle) return 0u;
    return g_xdg_move.button_serial;
}

uint32_t wmwl_test_xdg_move_last_serial(uint64_t handle) {
    if (g_xdg_move.host == NULL || g_xdg_move.handle != handle) return 0u;
    return g_xdg_move.last_serial;
}

int32_t wmwl_test_xdg_move_request(uint64_t handle, int32_t is_resize, uint32_t edges,
                                   uint32_t serial, int32_t seat_kind) {
    if (g_xdg_move.host == NULL || g_xdg_move.handle != handle) return 0;
    return mt_xm_send_request(&g_xdg_move, is_resize, edges, serial, seat_kind);
}

int32_t wmwl_test_xdg_move_press_count(uint64_t handle) {
    if (g_xdg_move.host == NULL || g_xdg_move.handle != handle) return -1;
    return g_xdg_move.press_count;
}

int32_t wmwl_test_xdg_move_release_count(uint64_t handle) {
    if (g_xdg_move.host == NULL || g_xdg_move.handle != handle) return -1;
    return g_xdg_move.release_count;
}

int32_t wmwl_test_xdg_move_pump(uint64_t handle) {
    if (g_xdg_move.host == NULL || g_xdg_move.handle != handle) return 0;
    mt_pump(&g_xdg_move.c, 4);
    return g_xdg_move.c.alive ? 1 : 0;
}

/* ========================================================================= */
/* 7. ext-image-copy-capture lifecycle / errors (no GL paths)                */
/* ========================================================================= */

/* Exercises session constraints, source-object destruction, failed captures,
 * output resize constraints, session destruction with a live frame and
 * reacquisition. Returns 1/0; -1 only when the host handle is invalid. */
int32_t wmwl_test_image_capture_lifecycle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    MtClient c;
    memset(&c, 0, sizeof c);
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_output_image_capture_source_manager_v1 *osrc_mgr = NULL;
    struct ext_image_capture_source_v1 *src_out = NULL;
    struct ext_image_copy_capture_session_v1 *ses = NULL;
    struct ext_image_copy_capture_frame_v1 *frame = NULL;
    MtSession ss;
    MtFrame fs;
    MtShm bad_shm, wrong_fmt_shm;
    memset(&ss, 0, sizeof ss);
    memset(&fs, 0, sizeof fs);
    memset(&bad_shm, 0, sizeof bad_shm);
    bad_shm.fd = -1;
    memset(&wrong_fmt_shm, 0, sizeof wrong_fmt_shm);
    wrong_fmt_shm.fd = -1;
    int32_t orig_w = h->width, orig_h = h->height;
    int32_t rc = 0;
    int stage = 0;
    if (!mt_open(h, handle, &c)) return 0;
    stage = 1;
    mgr = mt_bind(&c, "ext_image_copy_capture_manager_v1",
                  &ext_image_copy_capture_manager_v1_interface, 1);
    osrc_mgr = mt_bind(&c, "ext_output_image_capture_source_manager_v1",
                       &ext_output_image_capture_source_manager_v1_interface, 1);
    if (mgr == NULL || osrc_mgr == NULL || c.output == NULL) goto out;
    src_out = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src_out == NULL) goto out;
    ses = ext_image_copy_capture_manager_v1_create_session(mgr, src_out, 0u);
    if (ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(ses, &mt_session_listener, &ss);
    mt_pump(&c, 6);
    stage = 2;
    if (!c.alive || !ss.done || ss.buffer_size_events != 1
        || ss.w != (uint32_t)orig_w || ss.h != (uint32_t)orig_h
        || ss.shm_format_events != 1 || ss.format != WL_SHM_FORMAT_XRGB8888
        || ss.stopped != 0) {
        goto out;
    }
    /* Destroying the client source object must not detach the live session. */
    ext_image_capture_source_v1_destroy(src_out);
    src_out = NULL;
    mt_pump(&c, 3);
    stage = 3;
    if (!c.alive || ss.stopped != 0) goto out;

    if (!mt_shm_create(&c, &bad_shm, 8, 8, WL_SHM_FORMAT_XRGB8888, 0u)) goto out;
    frame = ext_image_copy_capture_session_v1_create_frame(ses);
    if (frame == NULL) goto out;
    ext_image_copy_capture_frame_v1_add_listener(frame, &mt_frame_listener, &fs);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, bad_shm.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, 8, 8);
    ext_image_copy_capture_frame_v1_capture(frame);
    mt_pump(&c, 6);
    stage = 4;
    if (!c.alive || fs.failed != 1 || fs.ready != 0
        || fs.failure_reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS
        || ss.stopped != 0) {
        goto out;
    }
    ext_image_copy_capture_frame_v1_destroy(frame);
    frame = NULL;
    mt_pump(&c, 2);

    if (!mt_shm_create(&c, &wrong_fmt_shm, orig_w, orig_h,
                       WL_SHM_FORMAT_ARGB8888, 0u)) goto out;
    memset(&fs, 0, sizeof fs);
    frame = ext_image_copy_capture_session_v1_create_frame(ses);
    if (frame == NULL) goto out;
    ext_image_copy_capture_frame_v1_add_listener(frame, &mt_frame_listener, &fs);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, wrong_fmt_shm.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, orig_w, orig_h);
    ext_image_copy_capture_frame_v1_capture(frame);
    mt_pump(&c, 6);
    stage = 5;
    if (!c.alive || fs.failed != 1 || fs.ready != 0
        || fs.failure_reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) {
        goto out;
    }
    ext_image_copy_capture_frame_v1_destroy(frame);
    frame = NULL;
    mt_pump(&c, 2);

    /* Output resize re-sends constraints for the still-live non-cursor output
     * session, then restoring the original size sends them again. */
    stage = 6;
    if (!wmwl_apply_output_config(handle, 1, 200, 150, 60000, 0, 0, 0, 1000)) goto out;
    mt_pump(&c, 8);
    if (!c.alive || ss.buffer_size_events < 2 || ss.done < 2
        || ss.w != 200u || ss.h != 150u) goto out;
    if (!wmwl_apply_output_config(handle, 1, orig_w, orig_h, 60000, 0, 0, 0, 1000)) goto out;
    mt_pump(&c, 8);
    if (!c.alive || ss.w != (uint32_t)orig_w || ss.h != (uint32_t)orig_h) goto out;

    /* Destroying the session resource does not affect an existing frame; it
     * still captures/fails against the bound source without a stopped event. */
    stage = 7;
    memset(&fs, 0, sizeof fs);
    frame = ext_image_copy_capture_session_v1_create_frame(ses);
    if (frame == NULL) goto out;
    ext_image_copy_capture_frame_v1_add_listener(frame, &mt_frame_listener, &fs);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, bad_shm.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, 8, 8);
    int stopped_before = ss.stopped;
    ext_image_copy_capture_session_v1_destroy(ses);
    ses = NULL;
    mt_pump(&c, 2);
    ext_image_copy_capture_frame_v1_capture(frame);
    mt_pump(&c, 6);
    if (!c.alive || fs.failed != 1 || fs.ready != 0
        || fs.failure_reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS
        || ss.stopped != stopped_before) {
        goto out;
    }
    ext_image_copy_capture_frame_v1_destroy(frame);
    frame = NULL;
    mt_pump(&c, 2);

    /* Reacquire a fresh source and session after the old session was lost. */
    stage = 8;
    src_out = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src_out == NULL) goto out;
    memset(&ss, 0, sizeof ss);
    ses = ext_image_copy_capture_manager_v1_create_session(mgr, src_out, 0u);
    if (ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(ses, &mt_session_listener, &ss);
    mt_pump(&c, 6);
    if (!c.alive || !ss.done || ss.buffer_size_events != 1
        || ss.w != (uint32_t)orig_w || ss.h != (uint32_t)orig_h
        || ss.stopped != 0) {
        goto out;
    }
    memset(&fs, 0, sizeof fs);
    frame = ext_image_copy_capture_session_v1_create_frame(ses);
    if (frame == NULL) goto out;
    ext_image_copy_capture_frame_v1_add_listener(frame, &mt_frame_listener, &fs);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, bad_shm.buffer);
    ext_image_copy_capture_frame_v1_capture(frame);
    mt_pump(&c, 6);
    if (!c.alive || fs.failed != 1
        || fs.failure_reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) {
        goto out;
    }
    rc = 1;
out:
    if (rc != 1)
        fprintf(stderr, "instantwm[test]: image capture lifecycle failed at stage %d\n", stage);
    if (h != NULL && h->open && (h->width != orig_w || h->height != orig_h))
        (void)wmwl_apply_output_config(handle, 1, orig_w, orig_h, 60000, 0, 0, 0, 1000);
    if (frame != NULL) ext_image_copy_capture_frame_v1_destroy(frame);
    if (ses != NULL) ext_image_copy_capture_session_v1_destroy(ses);
    if (src_out != NULL) ext_image_capture_source_v1_destroy(src_out);
    if (osrc_mgr != NULL) ext_output_image_capture_source_manager_v1_destroy(osrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    mt_shm_destroy(&bad_shm);
    mt_shm_destroy(&wrong_fmt_shm);
    mt_close(&c);
    return rc;
}

/* Foreign-toplevel stop and cursor leave on one client, then reacquisition
 * of a fresh toplevel source/session/cursor session from a new client. No GL
 * capture is required. */
static int mt_cap_sources_phase1(WmwlHost *h, uint64_t handle) {
    MtClient c;
    memset(&c, 0, sizeof c);
    MtTop top;
    memset(&top, 0, sizeof top);
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_foreign_toplevel_image_capture_source_manager_v1 *fsrc_mgr = NULL;
    struct ext_foreign_toplevel_list_v1 *ftl = NULL;
    struct ext_image_capture_source_v1 *src = NULL;
    struct ext_image_copy_capture_session_v1 *ses = NULL;
    struct ext_image_copy_capture_cursor_session_v1 *cs = NULL;
    struct wl_pointer *pointer = NULL;
    MtForeignHandle fh;
    memset(&fh, 0, sizeof fh);
    MtSession ss;
    memset(&ss, 0, sizeof ss);
    MtCursorSess cur;
    memset(&cur, 0, sizeof cur);
    int stage = 0;
    int rc = 0;
    if (!mt_open(h, handle, &c)) return 0;
    stage = 1;
    mgr = mt_bind(&c, "ext_image_copy_capture_manager_v1",
                  &ext_image_copy_capture_manager_v1_interface, 1);
    fsrc_mgr = mt_bind(&c, "ext_foreign_toplevel_image_capture_source_manager_v1",
                       &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
    if (mgr == NULL || fsrc_mgr == NULL || c.seat == NULL) goto out;
    if (!mt_top_create(&c, &top, "capture-source-one", 120, 30, 80, 60, 0xFF0000FFu))
        goto out;
    ftl = mt_bind(&c, "ext_foreign_toplevel_list_v1",
                  &ext_foreign_toplevel_list_v1_interface, 1);
    if (ftl == NULL) goto out;
    ext_foreign_toplevel_list_v1_add_listener(ftl, &mt_ftl_listener, &fh);
    mt_pump(&c, 6);
    if (fh.handle == NULL || strcmp(fh.title, "capture-source-one") != 0) goto out;
    src = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(fsrc_mgr, fh.handle);
    if (src == NULL) goto out;
    ses = ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u);
    if (ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(ses, &mt_session_listener, &ss);
    mt_pump(&c, 6);
    stage = 2;
    if (!c.alive || !ss.done || ss.w != 80u || ss.h != 60u || ss.stopped != 0)
        goto out;
    pointer = wl_seat_get_pointer(c.seat);
    if (pointer == NULL) goto out;
    mt_pump(&c, 2);
    host_pointer_motion(h, 150.0, 60.0);
    cs = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(mgr, src, pointer);
    if (cs == NULL) goto out;
    ext_image_copy_capture_cursor_session_v1_add_listener(cs, &mt_cursor_sess_listener, &cur);
    mt_pump(&c, 6);
    stage = 3;
    if (!c.alive || cur.enter < 1 || cur.position < 1) goto out;
    /* Source object destruction alone keeps the toplevel session and cursor
     * session active; destroying the toplevel stops the session and makes the
     * cursor leave. */
    ext_image_capture_source_v1_destroy(src);
    src = NULL;
    mt_pump(&c, 2);
    if (ss.stopped != 0 || cur.leave != 0) goto out;
    mt_top_destroy(&top);
    mt_pump(&c, 8);
    stage = 4;
    if (!c.alive || ss.stopped < 1 || cur.leave < 1) goto out;
    rc = 1;
out:
    if (rc != 1)
        fprintf(stderr, "instantwm[test]: image capture source phase1 failed at stage %d\n", stage);
    if (ses != NULL) ext_image_copy_capture_session_v1_destroy(ses);
    if (cs != NULL) ext_image_copy_capture_cursor_session_v1_destroy(cs);
    if (pointer != NULL) wl_pointer_destroy(pointer);
    if (src != NULL) ext_image_capture_source_v1_destroy(src);
    if (ftl != NULL) ext_foreign_toplevel_list_v1_destroy(ftl);
    if (fsrc_mgr != NULL) ext_foreign_toplevel_image_capture_source_manager_v1_destroy(fsrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    mt_top_destroy(&top);
    mt_close(&c);
    return rc;
}

static int mt_cap_sources_phase2(WmwlHost *h, uint64_t handle) {
    MtClient c;
    memset(&c, 0, sizeof c);
    MtTop top;
    memset(&top, 0, sizeof top);
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_foreign_toplevel_image_capture_source_manager_v1 *fsrc_mgr = NULL;
    struct ext_foreign_toplevel_list_v1 *ftl = NULL;
    struct ext_image_capture_source_v1 *src = NULL;
    struct ext_image_copy_capture_session_v1 *ses = NULL;
    struct ext_image_copy_capture_cursor_session_v1 *cs = NULL;
    struct ext_image_copy_capture_frame_v1 *frame = NULL;
    struct wl_pointer *pointer = NULL;
    MtForeignHandle fh;
    memset(&fh, 0, sizeof fh);
    MtSession ss;
    memset(&ss, 0, sizeof ss);
    MtCursorSess cur;
    memset(&cur, 0, sizeof cur);
    MtFrame fs;
    memset(&fs, 0, sizeof fs);
    MtShm bad_shm;
    memset(&bad_shm, 0, sizeof bad_shm);
    bad_shm.fd = -1;
    int stage = 0;
    int rc = 0;
    if (!mt_open(h, handle, &c)) return 0;
    stage = 1;
    mgr = mt_bind(&c, "ext_image_copy_capture_manager_v1",
                  &ext_image_copy_capture_manager_v1_interface, 1);
    fsrc_mgr = mt_bind(&c, "ext_foreign_toplevel_image_capture_source_manager_v1",
                       &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
    if (mgr == NULL || fsrc_mgr == NULL || c.seat == NULL) goto out;
    if (!mt_top_create(&c, &top, "capture-source-two", 60, 70, 64, 48, 0xFF00FF00u))
        goto out;
    ftl = mt_bind(&c, "ext_foreign_toplevel_list_v1",
                  &ext_foreign_toplevel_list_v1_interface, 1);
    if (ftl == NULL) goto out;
    ext_foreign_toplevel_list_v1_add_listener(ftl, &mt_ftl_listener, &fh);
    mt_pump(&c, 6);
    if (fh.handle == NULL || strcmp(fh.title, "capture-source-two") != 0) goto out;
    src = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(fsrc_mgr, fh.handle);
    if (src == NULL) goto out;
    ses = ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u);
    if (ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(ses, &mt_session_listener, &ss);
    mt_pump(&c, 6);
    stage = 2;
    if (!c.alive || !ss.done || ss.w != 64u || ss.h != 48u || ss.stopped != 0)
        goto out;
    pointer = wl_seat_get_pointer(c.seat);
    if (pointer == NULL) goto out;
    mt_pump(&c, 2);
    host_pointer_motion(h, 80.0, 90.0);
    cs = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(mgr, src, pointer);
    if (cs == NULL) goto out;
    ext_image_copy_capture_cursor_session_v1_add_listener(cs, &mt_cursor_sess_listener, &cur);
    mt_pump(&c, 6);
    stage = 3;
    if (!c.alive || cur.enter < 1 || cur.position < 1) goto out;
    if (!mt_shm_create(&c, &bad_shm, 8, 8, WL_SHM_FORMAT_XRGB8888, 0u)) goto out;
    frame = ext_image_copy_capture_session_v1_create_frame(ses);
    if (frame == NULL) goto out;
    ext_image_copy_capture_frame_v1_add_listener(frame, &mt_frame_listener, &fs);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, bad_shm.buffer);
    ext_image_copy_capture_frame_v1_capture(frame);
    mt_pump(&c, 6);
    if (!c.alive || fs.failed != 1
        || fs.failure_reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS
        || ss.stopped != 0) {
        goto out;
    }
    rc = 1;
out:
    if (rc != 1)
        fprintf(stderr, "instantwm[test]: image capture source phase2 failed at stage %d\n", stage);
    if (frame != NULL) ext_image_copy_capture_frame_v1_destroy(frame);
    if (ses != NULL) ext_image_copy_capture_session_v1_destroy(ses);
    if (cs != NULL) ext_image_copy_capture_cursor_session_v1_destroy(cs);
    if (pointer != NULL) wl_pointer_destroy(pointer);
    if (src != NULL) ext_image_capture_source_v1_destroy(src);
    if (ftl != NULL) ext_foreign_toplevel_list_v1_destroy(ftl);
    if (fsrc_mgr != NULL) ext_foreign_toplevel_image_capture_source_manager_v1_destroy(fsrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    mt_top_destroy(&top);
    mt_shm_destroy(&bad_shm);
    mt_close(&c);
    return rc;
}

int32_t wmwl_test_image_capture_sources(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!mt_cap_sources_phase1(h, handle)) return 0;
    if (!mt_cap_sources_phase2(h, handle)) return 0;
    return 1;
}

static int mt_cap_error_open(WmwlHost *h, uint64_t handle, MtClient *c,
                             struct ext_image_copy_capture_manager_v1 **mgr,
                             struct ext_output_image_capture_source_manager_v1 **osrc_mgr,
                             struct ext_image_capture_source_v1 **src) {
    memset(c, 0, sizeof *c);
    *mgr = NULL;
    *osrc_mgr = NULL;
    *src = NULL;
    if (!mt_open(h, handle, c)) return 0;
    *mgr = mt_bind(c, "ext_image_copy_capture_manager_v1",
                   &ext_image_copy_capture_manager_v1_interface, 1);
    *osrc_mgr = mt_bind(c, "ext_output_image_capture_source_manager_v1",
                        &ext_output_image_capture_source_manager_v1_interface, 1);
    if (*mgr == NULL || *osrc_mgr == NULL || c->output == NULL) return 0;
    *src = ext_output_image_capture_source_manager_v1_create_source(*osrc_mgr, c->output);
    return *src != NULL;
}

/* Each protocol error disconnects the disposable client; verify the exact
 * interface error code and that failed captures still consume the frame. */
int32_t wmwl_test_image_capture_errors(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = 1;

    /* 1. Invalid manager option bitfield. */
    {
        MtClient c;
        struct ext_image_copy_capture_manager_v1 *mgr = NULL;
        struct ext_output_image_capture_source_manager_v1 *osrc = NULL;
        struct ext_image_capture_source_v1 *src = NULL;
        if (!mt_cap_error_open(h, handle, &c, &mgr, &osrc, &src)) ok = 0;
        else {
            (void)ext_image_copy_capture_manager_v1_create_session(mgr, src, 2u);
            if (!mt_td_error_seen(&c, &ext_image_copy_capture_manager_v1_interface,
                                  EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_ERROR_INVALID_OPTION))
                ok = 0;
        }
        mt_close(&c);
        if (!ok) return 0;
    }
    /* 2. A second live frame raises duplicate_frame. */
    {
        MtClient c;
        struct ext_image_copy_capture_manager_v1 *mgr = NULL;
        struct ext_output_image_capture_source_manager_v1 *osrc = NULL;
        struct ext_image_capture_source_v1 *src = NULL;
        if (!mt_cap_error_open(h, handle, &c, &mgr, &osrc, &src)) ok = 0;
        else {
            struct ext_image_copy_capture_session_v1 *ses =
                ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u);
            if (ses == NULL) ok = 0;
            else {
                (void)ext_image_copy_capture_session_v1_create_frame(ses);
                (void)ext_image_copy_capture_session_v1_create_frame(ses);
                if (!mt_td_error_seen(&c, &ext_image_copy_capture_session_v1_interface,
                                      EXT_IMAGE_COPY_CAPTURE_SESSION_V1_ERROR_DUPLICATE_FRAME))
                    ok = 0;
            }
        }
        mt_close(&c);
        if (!ok) return 0;
    }
    /* 3. Capture without attach_buffer raises no_buffer. */
    {
        MtClient c;
        struct ext_image_copy_capture_manager_v1 *mgr = NULL;
        struct ext_output_image_capture_source_manager_v1 *osrc = NULL;
        struct ext_image_capture_source_v1 *src = NULL;
        if (!mt_cap_error_open(h, handle, &c, &mgr, &osrc, &src)) ok = 0;
        else {
            struct ext_image_copy_capture_session_v1 *ses =
                ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u);
            if (ses == NULL) ok = 0;
            else {
                struct ext_image_copy_capture_frame_v1 *f =
                    ext_image_copy_capture_session_v1_create_frame(ses);
                if (f == NULL) ok = 0;
                else {
                    ext_image_copy_capture_frame_v1_capture(f);
                    if (!mt_td_error_seen(&c, &ext_image_copy_capture_frame_v1_interface,
                                          EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_NO_BUFFER))
                        ok = 0;
                }
            }
        }
        mt_close(&c);
        if (!ok) return 0;
    }
    /* 4. Negative damage raises invalid_buffer_damage. */
    {
        MtClient c;
        struct ext_image_copy_capture_manager_v1 *mgr = NULL;
        struct ext_output_image_capture_source_manager_v1 *osrc = NULL;
        struct ext_image_capture_source_v1 *src = NULL;
        if (!mt_cap_error_open(h, handle, &c, &mgr, &osrc, &src)) ok = 0;
        else {
            struct ext_image_copy_capture_session_v1 *ses =
                ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u);
            if (ses == NULL) ok = 0;
            else {
                struct ext_image_copy_capture_frame_v1 *f =
                    ext_image_copy_capture_session_v1_create_frame(ses);
                if (f == NULL) ok = 0;
                else {
                    ext_image_copy_capture_frame_v1_damage_buffer(f, -1, 0, 1, 1);
                    if (!mt_td_error_seen(&c, &ext_image_copy_capture_frame_v1_interface,
                                          EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_INVALID_BUFFER_DAMAGE))
                        ok = 0;
                }
            }
        }
        mt_close(&c);
        if (!ok) return 0;
    }
    /* 5. Destroying the attached buffer clears the attachment, so capture
     * raises no_buffer instead of attempting a use-after-free. */
    {
        MtClient c;
        struct ext_image_copy_capture_manager_v1 *mgr = NULL;
        struct ext_output_image_capture_source_manager_v1 *osrc = NULL;
        struct ext_image_capture_source_v1 *src = NULL;
        MtShm shm;
        memset(&shm, 0, sizeof shm);
        shm.fd = -1;
        if (!mt_cap_error_open(h, handle, &c, &mgr, &osrc, &src)) ok = 0;
        else {
            struct ext_image_copy_capture_session_v1 *ses =
                ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u);
            if (ses == NULL || !mt_shm_create(&c, &shm, 8, 8, WL_SHM_FORMAT_XRGB8888, 0u)) ok = 0;
            else {
                struct ext_image_copy_capture_frame_v1 *f =
                    ext_image_copy_capture_session_v1_create_frame(ses);
                if (f == NULL) ok = 0;
                else {
                    ext_image_copy_capture_frame_v1_attach_buffer(f, shm.buffer);
                    wl_buffer_destroy(shm.buffer);
                    shm.buffer = NULL;
                    mt_pump(&c, 2);
                    ext_image_copy_capture_frame_v1_capture(f);
                    if (!mt_td_error_seen(&c, &ext_image_copy_capture_frame_v1_interface,
                                          EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_NO_BUFFER))
                        ok = 0;
                }
            }
        }
        mt_shm_destroy(&shm);
        mt_close(&c);
        if (!ok) return 0;
    }
    /* 6. A failed capture still marks the frame captured; attach/repeat then
     * raise already_captured. */
    {
        MtClient c;
        struct ext_image_copy_capture_manager_v1 *mgr = NULL;
        struct ext_output_image_capture_source_manager_v1 *osrc = NULL;
        struct ext_image_capture_source_v1 *src = NULL;
        MtShm shm;
        memset(&shm, 0, sizeof shm);
        shm.fd = -1;
        if (!mt_cap_error_open(h, handle, &c, &mgr, &osrc, &src)) ok = 0;
        else {
            struct ext_image_copy_capture_session_v1 *ses =
                ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u);
            if (ses == NULL || !mt_shm_create(&c, &shm, 8, 8, WL_SHM_FORMAT_XRGB8888, 0u)) ok = 0;
            else {
                struct ext_image_copy_capture_frame_v1 *f =
                    ext_image_copy_capture_session_v1_create_frame(ses);
                MtFrame fs;
                memset(&fs, 0, sizeof fs);
                if (f == NULL) ok = 0;
                else {
                    ext_image_copy_capture_frame_v1_add_listener(f, &mt_frame_listener, &fs);
                    ext_image_copy_capture_frame_v1_attach_buffer(f, shm.buffer);
                    ext_image_copy_capture_frame_v1_capture(f);
                    mt_pump(&c, 6);
                    if (fs.failed != 1
                        || fs.failure_reason != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS)
                        ok = 0;
                    else {
                        ext_image_copy_capture_frame_v1_attach_buffer(f, shm.buffer);
                        if (!mt_td_error_seen(&c, &ext_image_copy_capture_frame_v1_interface,
                                              EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED))
                            ok = 0;
                    }
                }
            }
        }
        mt_shm_destroy(&shm);
        mt_close(&c);
        if (!ok) return 0;
    }
    /* 7. Repeating capture on the same failed frame raises already_captured. */
    {
        MtClient c;
        struct ext_image_copy_capture_manager_v1 *mgr = NULL;
        struct ext_output_image_capture_source_manager_v1 *osrc = NULL;
        struct ext_image_capture_source_v1 *src = NULL;
        MtShm shm;
        memset(&shm, 0, sizeof shm);
        shm.fd = -1;
        if (!mt_cap_error_open(h, handle, &c, &mgr, &osrc, &src)) ok = 0;
        else {
            struct ext_image_copy_capture_session_v1 *ses =
                ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u);
            if (ses == NULL || !mt_shm_create(&c, &shm, 8, 8, WL_SHM_FORMAT_XRGB8888, 0u)) ok = 0;
            else {
                struct ext_image_copy_capture_frame_v1 *f =
                    ext_image_copy_capture_session_v1_create_frame(ses);
                MtFrame fs;
                memset(&fs, 0, sizeof fs);
                if (f == NULL) ok = 0;
                else {
                    ext_image_copy_capture_frame_v1_add_listener(f, &mt_frame_listener, &fs);
                    ext_image_copy_capture_frame_v1_attach_buffer(f, shm.buffer);
                    ext_image_copy_capture_frame_v1_capture(f);
                    mt_pump(&c, 6);
                    if (fs.failed != 1) ok = 0;
                    else {
                        ext_image_copy_capture_frame_v1_capture(f);
                        if (!mt_td_error_seen(&c, &ext_image_copy_capture_frame_v1_interface,
                                              EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED))
                            ok = 0;
                    }
                }
            }
        }
        mt_shm_destroy(&shm);
        mt_close(&c);
        if (!ok) return 0;
    }
    /* 8. Second get_capture_session on a cursor session raises duplicate_session. */
    {
        MtClient c;
        struct ext_image_copy_capture_manager_v1 *mgr = NULL;
        struct ext_output_image_capture_source_manager_v1 *osrc = NULL;
        struct ext_image_capture_source_v1 *src = NULL;
        if (!mt_cap_error_open(h, handle, &c, &mgr, &osrc, &src)) ok = 0;
        else if (c.seat == NULL) ok = 0;
        else {
            struct wl_pointer *pointer = wl_seat_get_pointer(c.seat);
            mt_pump(&c, 2);
            if (pointer == NULL) ok = 0;
            else {
                struct ext_image_copy_capture_cursor_session_v1 *cs =
                    ext_image_copy_capture_manager_v1_create_pointer_cursor_session(mgr, src, pointer);
                if (cs == NULL) ok = 0;
                else {
                    (void)ext_image_copy_capture_cursor_session_v1_get_capture_session(cs);
                    (void)ext_image_copy_capture_cursor_session_v1_get_capture_session(cs);
                    if (!mt_td_error_seen(&c,
                            &ext_image_copy_capture_cursor_session_v1_interface,
                            EXT_IMAGE_COPY_CAPTURE_CURSOR_SESSION_V1_ERROR_DUPLICATE_SESSION))
                        ok = 0;
                }
            }
        }
        mt_close(&c);
        if (!ok) return 0;
    }
    return ok ? 1 : 0;
}
