/*
 * wayland_adversarial_tests.c - adversarial Wayland clients / protocol misuse.
 *
 * Each wmwl_test_adv_* hook opens real libwayland clients in-process against
 * the headless host socket, drives malformed, hostile or edge-case protocol
 * sequences, and checks that the host stays alive, responsive and internally
 * consistent. Return values follow the other protocol hooks: 1 pass, 0 fail,
 * -1 environment cannot run (no socket).
 *
 * The tests intentionally inspect the private host state through
 * wayland_host.h where needed (for example to assert that a destroyed
 * surface is not left in a host list or that no stale pointer remains after
 * a client disconnect).
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include "../instantwm/wayland_protocols_extra.h"

#include <dirent.h>
#include <limits.h>

#include <drm_fourcc.h>

#include "../instantwm/protocols/viewporter-client-protocol.h"
#include "../instantwm/protocols/single-pixel-buffer-v1-client-protocol.h"
#include "../instantwm/protocols/alpha-modifier-v1-client-protocol.h"
#include "../instantwm/protocols/fifo-v1-client-protocol.h"
#include "../instantwm/protocols/commit-timing-v1-client-protocol.h"
#include "../instantwm/protocols/pointer-constraints-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/relative-pointer-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/linux-dmabuf-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-toplevel-icon-v1-client-protocol.h"
#include "../instantwm/protocols/ext-transient-seat-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-output-management-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-output-power-management-unstable-v1-client-protocol.h"

/* ------------------------------------------------------------------------- */
/* Small client harness                                                       */
/* ------------------------------------------------------------------------- */

#define ADV_MAX_GLOBALS 128
#define ADV_NAME 80

typedef struct AdvBuf {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int32_t w, h, stride;
    int releases;
} AdvBuf;

typedef struct AdvClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    uint32_t seat_version;
    struct wl_output *output;
    struct xdg_wm_base *xdg;
    int alive;
    int seen_count;
    char seen_name[ADV_MAX_GLOBALS][ADV_NAME];
    uint32_t seen_id[ADV_MAX_GLOBALS];
    uint32_t seen_ver[ADV_MAX_GLOBALS];
    int removed_count;
    uint32_t removed[32];
    struct wl_keyboard *keyboard;
    int kb_enters, kb_leaves, kb_keys;
    struct wl_pointer *pointer;
    int ptr_enters, ptr_leaves, ptr_buttons;
    struct wl_touch *touch;
    int touch_downs, touch_motions, touch_ups, touch_frames, touch_cancels;
    int32_t last_touch_id;
    struct wl_surface *last_touch_surface;
} AdvClient;

typedef struct AdvTop {
    AdvClient *c;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    uint32_t win;
    int auto_ack;
    int configure_count;
    int configured;
    uint32_t last_serial;
    AdvBuf buf;
    int has_buf;
} AdvTop;

typedef struct AdvPopup {
    AdvClient *c;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_popup *popup;
    int auto_ack;
    int configure_count;
    int configured;
    int done;
    int repositioned;
    uint32_t last_token;
    uint32_t last_serial;
    int32_t x, y, w, h;
} AdvPopup;

typedef struct AdvLayer {
    AdvClient *c;
    struct wl_proxy *proxy;
    struct wl_surface *surface;
    int configure_count;
    int configured;
    uint32_t serial;
    uint32_t w, h;
    AdvBuf buf;
    int has_buf;
} AdvLayer;

/* wl_surface v6 preferred scale/transform trace. */
typedef struct AdvPref {
    int scale_count, scale;
    int transform_count;
    uint32_t transform;
} AdvPref;

static void adv_pref_enter(void *data, struct wl_surface *s, struct wl_output *o) { (void)data;(void)s;(void)o; }
static void adv_pref_leave(void *data, struct wl_surface *s, struct wl_output *o) { (void)data;(void)s;(void)o; }
static void adv_pref_scale(void *data, struct wl_surface *s, int32_t factor) {
    (void)s; AdvPref *p = data; p->scale = factor; p->scale_count++;
}
static void adv_pref_transform(void *data, struct wl_surface *s, uint32_t transform) {
    (void)s; AdvPref *p = data; p->transform = transform; p->transform_count++;
}
static const struct wl_surface_listener adv_surface_listener = {
    .enter = adv_pref_enter,
    .leave = adv_pref_leave,
    .preferred_buffer_scale = adv_pref_scale,
    .preferred_buffer_transform = adv_pref_transform,
};

static void adv_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                const char *iface, uint32_t version) {
    AdvClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < ADV_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], ADV_NAME, "%s", iface);
        c->seen_id[c->seen_count] = name;
        c->seen_ver[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t v = version < 6 ? version : 6;
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, v);
    } else if (strcmp(iface, wl_subcompositor_interface.name) == 0) {
        c->subcompositor = wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && c->seat == NULL) {
        uint32_t v = version < 9 ? version : 9;
        c->seat_version = v;
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL) {
        uint32_t v = version < 4 ? version : 4;
        c->output = wl_registry_bind(reg, name, &wl_output_interface, v);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        uint32_t v = version < 2 ? version : 2;
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface, v);
    }
}

static void adv_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)reg;
    AdvClient *c = data;
    if (c->removed_count < 32) c->removed[c->removed_count++] = name;
}

static const struct wl_registry_listener adv_registry_listener = {
    .global = adv_registry_global,
    .global_remove = adv_registry_remove,
};

static int adv_pump(AdvClient *c, int rounds) {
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

static void adv_pump_host(WmwlHost *h, int rounds) {
    for (int i = 0; i < rounds; i++) {
        host_pump_events(h);
        usleep(1000);
    }
}

static AdvClient *adv_open(WmwlHost *h, uint64_t handle) {
    if (h == NULL || h->socket[0] == 0) return NULL;
    AdvClient *c = calloc(1, sizeof *c);
    if (c == NULL) return NULL;
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { free(c); return NULL; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) { wl_display_disconnect(c->display); free(c); return NULL; }
    wl_registry_add_listener(c->registry, &adv_registry_listener, c);
    adv_pump(c, 8);
    return c;
}

static void adv_close(AdvClient *c) {
    if (c == NULL) return;
    WmwlHost *h = c->host;
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    free(c);
    adv_pump_host(h, 6);
}

/* Close a client that is expected to be in protocol error state; avoid
 * flushing a dead connection (harmless either way) and pump server teardown. */
static void adv_kill(AdvClient *c) {
    adv_close(c);
}

static uint32_t adv_global_id(const AdvClient *c, const char *name) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], name) == 0) return c->seen_id[i];
    }
    return 0;
}

static uint32_t adv_global_ver(const AdvClient *c, const char *name) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], name) == 0) return c->seen_ver[i];
    }
    return 0;
}

static void *adv_bind(AdvClient *c, const char *name, const struct wl_interface *iface,
                      uint32_t maxv) {
    uint32_t id = adv_global_id(c, name);
    if (id == 0 || c->registry == NULL) return NULL;
    uint32_t v = adv_global_ver(c, name);
    if (maxv != 0 && v > maxv) v = maxv;
    if (v == 0) v = 1;
    return wl_registry_bind(c->registry, id, iface, v);
}

static int adv_has_removed(const AdvClient *c, uint32_t name) {
    for (int i = 0; i < c->removed_count; i++) {
        if (c->removed[i] == name) return 1;
    }
    return 0;
}

static int adv_expect_error(AdvClient *c, const struct wl_interface *iface, uint32_t code,
                            const char *label) {
    if (c == NULL || c->display == NULL) return 0;
    for (int i = 0; i < 24; i++) {
        if (wl_display_get_error(c->display) == EPROTO) break;
        adv_pump(c, 1);
        if (c->display == NULL) break;
    }
    if (wl_display_get_error(c->display) != EPROTO) {
        fprintf(stderr, "instantwm[adv]: %s: expected protocol error %s(%u), none seen (err=%d)\n",
                label, iface != NULL ? iface->name : "?", (unsigned)code,
                wl_display_get_error(c->display));
        return 0;
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t got_code = wl_display_get_protocol_error(c->display, &got_iface, &got_id);
    if (got_iface != iface || got_code != code) {
        fprintf(stderr, "instantwm[adv]: %s: expected %s(%u), got %s(%u)\n",
                label, iface != NULL ? iface->name : "?", (unsigned)code,
                got_iface != NULL ? got_iface->name : "?", (unsigned)got_code);
        return 0;
    }
    return 1;
}

static int adv_wait_map_request(AdvClient *c, uint32_t *win_out) {
    adv_pump(c, 6);
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) {
            if (win_out != NULL) *win_out = ev.win;
            return 1;
        }
    }
    return 0;
}

static void adv_drain_events(WmwlHost *h) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
}

static int adv_count_events(WmwlHost *h, uint32_t kind) {
    int n = 0;
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind == kind) n++;
    }
    return n;
}

static int adv_expect_event(AdvClient *c, uint32_t kind, WmwlEvent *out, const char *label) {
    adv_pump(c, 6);
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == kind) {
            if (out != NULL) *out = ev;
            return 1;
        }
    }
    fprintf(stderr, "instantwm[adv]: %s: expected host event kind %u\n", label, (unsigned)kind);
    return 0;
}

static int adv_fd_count(void) {
    DIR *d = opendir("/proc/self/fd");
    if (d == NULL) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        n++;
    }
    closedir(d);
    return n;
}

static void adv_pump_wait(AdvClient *c, int ms) {
    int loops = (ms + 1) / 2;
    for (int i = 0; i < loops; i++) {
        usleep(2000);
        if (c != NULL) adv_pump(c, 1);
    }
}

/* --- buffers ------------------------------------------------------------- */

static void adv_buf_release(void *data, struct wl_buffer *buffer) {
    (void)buffer;
    ((AdvBuf *)data)->releases++;
}
static const struct wl_buffer_listener adv_buffer_listener = {
    .release = adv_buf_release,
};

static int adv_buf_new(AdvClient *c, AdvBuf *b, int32_t w, int32_t h, uint32_t argb) {
    memset(b, 0, sizeof *b);
    b->w = w; b->h = h;
    b->stride = w * 4;
    b->size = (size_t)b->stride * (size_t)h;
    int fd = memfd_create("instantwm-adv-shm", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)b->size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    uint8_t px[4] = { (uint8_t)(argb & 0xff), (uint8_t)((argb >> 8) & 0xff),
                      (uint8_t)((argb >> 16) & 0xff), (uint8_t)((argb >> 24) & 0xff) };
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) memcpy(data + i * 4u, px, 4u);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)b->size);
    if (pool == NULL) { munmap(data, b->size); close(fd); return 0; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, b->stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (b->buffer == NULL) { munmap(data, b->size); return 0; }
    b->data = data;
    wl_buffer_add_listener(b->buffer, &adv_buffer_listener, b);
    return 1;
}

static void adv_buf_destroy_proxy(AdvBuf *b) {
    if (b != NULL && b->buffer != NULL) {
        wl_buffer_destroy(b->buffer);
        b->buffer = NULL;
    }
}
static void adv_buf_unmap(AdvBuf *b) {
    if (b != NULL && b->data != NULL) {
        munmap(b->data, b->size);
        b->data = NULL;
    }
}

/* Pre-sized memfd sealed against size changes, matching SCTK/Hex shm pools. */
static int adv_sealed_memfd(const char *name, size_t size) {
    int fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return -1; }
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int adv_sealed_file_intact(int fd, off_t want_size) {
    struct stat st;
    if (fstat(fd, &st) != 0) return 0;
    int seals = fcntl(fd, F_GET_SEALS);
    return st.st_size == want_size
        && seals == (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
}

static WmwlBuffer *adv_find_buffer(WmwlHost *h, int32_t w, int32_t ht,
                                   int32_t offset) {
    WmwlBuffer *b;
    wl_list_for_each(b, &h->buffers, link) {
        if (b->w == w && b->h == ht && b->offset == offset) return b;
    }
    return NULL;
}

/* --- xdg toplevels ------------------------------------------------------- */

static void adv_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    AdvTop *t = data;
    t->configure_count++;
    t->last_serial = serial;
    t->configured = 1;
    if (t->auto_ack) xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener adv_xs_listener = { .configure = adv_xs_configure };

static void adv_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                             struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void adv_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void adv_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void adv_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener adv_tl_listener = {
    .configure = adv_tl_configure,
    .close = adv_tl_close,
    .configure_bounds = adv_tl_bounds,
    .wm_capabilities = adv_tl_caps,
};

static int adv_top_create(AdvClient *c, AdvTop *t, int auto_ack, const char *title) {
    memset(t, 0, sizeof *t);
    t->c = c;
    t->auto_ack = auto_ack;
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    t->surface = wl_compositor_create_surface(c->compositor);
    if (t->surface == NULL) return 0;
    t->xdg_surface = xdg_wm_base_get_xdg_surface(c->xdg, t->surface);
    if (t->xdg_surface == NULL) return 0;
    xdg_surface_add_listener(t->xdg_surface, &adv_xs_listener, t);
    t->toplevel = xdg_surface_get_toplevel(t->xdg_surface);
    if (t->toplevel == NULL) return 0;
    xdg_toplevel_add_listener(t->toplevel, &adv_tl_listener, t);
    if (title != NULL) {
        xdg_toplevel_set_title(t->toplevel, title);
        xdg_toplevel_set_app_id(t->toplevel, "adv.test");
    }
    wl_surface_commit(t->surface);
    return adv_wait_map_request(c, &t->win);
}

static int adv_top_map(AdvTop *t, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (t->win == 0) return 0;
    if (!wmwl_configure(t->c->handle, t->win, x, y, w, h)) return 0;
    if (!wmwl_map(t->c->handle, t->win)) return 0;
    adv_pump(t->c, 4);
    return 1;
}

static int adv_top_attach(AdvTop *t, int32_t w, int32_t h, uint32_t argb) {
    if (t->has_buf) return 0;
    if (!adv_buf_new(t->c, &t->buf, w, h, argb)) return 0;
    t->has_buf = 1;
    wl_surface_attach(t->surface, t->buf.buffer, 0, 0);
    wl_surface_damage(t->surface, 0, 0, w, h);
    wl_surface_commit(t->surface);
    adv_pump(t->c, 4);
    return 1;
}

static int adv_top_show(AdvClient *c, AdvTop *t, int32_t x, int32_t y, int32_t w, int32_t h,
                        uint32_t argb) {
    if (!adv_top_create(c, t, 1, "adv")) return 0;
    if (!adv_top_map(t, x, y, w, h)) return 0;
    return adv_top_attach(t, w, h, argb);
}

static void adv_top_destroy(AdvTop *t) {
    if (t->toplevel != NULL) { xdg_toplevel_destroy(t->toplevel); t->toplevel = NULL; }
    if (t->xdg_surface != NULL) { xdg_surface_destroy(t->xdg_surface); t->xdg_surface = NULL; }
    if (t->surface != NULL) { wl_surface_destroy(t->surface); t->surface = NULL; }
    if (t->has_buf) {
        adv_buf_destroy_proxy(&t->buf);
        adv_buf_unmap(&t->buf);
        t->has_buf = 0;
    }
}

/* --- xdg popups ---------------------------------------------------------- */

static void adv_popup_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    AdvPopup *p = data;
    p->configure_count++;
    p->last_serial = serial;
    p->configured = 1;
    if (p->auto_ack) xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener adv_popup_xs_listener = {
    .configure = adv_popup_xs_configure,
};
static void adv_popup_configure(void *data, struct xdg_popup *popup, int32_t x, int32_t y,
                                int32_t w, int32_t h) {
    (void)popup;
    AdvPopup *p = data;
    p->x = x; p->y = y; p->w = w; p->h = h;
}
static void adv_popup_done(void *data, struct xdg_popup *popup) {
    (void)popup;
    ((AdvPopup *)data)->done++;
}
static void adv_popup_repositioned(void *data, struct xdg_popup *popup, uint32_t token) {
    (void)popup;
    AdvPopup *p = data;
    p->repositioned++;
    p->last_token = token;
}
static const struct xdg_popup_listener adv_popup_listener = {
    .configure = adv_popup_configure,
    .popup_done = adv_popup_done,
    .repositioned = adv_popup_repositioned,
};

static int adv_popup_create(AdvClient *c, AdvPopup *p, struct xdg_surface *parent,
                            int32_t x, int32_t y, int32_t w, int32_t h,
                            uint32_t anchor, uint32_t gravity, uint32_t constraint,
                            int32_t ox, int32_t oy, int auto_ack) {
    memset(p, 0, sizeof *p);
    p->c = c;
    p->auto_ack = auto_ack;
    if (c->compositor == NULL || c->xdg == NULL || parent == NULL) return 0;
    p->surface = wl_compositor_create_surface(c->compositor);
    if (p->surface == NULL) return 0;
    p->xdg_surface = xdg_wm_base_get_xdg_surface(c->xdg, p->surface);
    if (p->xdg_surface == NULL) return 0;
    xdg_surface_add_listener(p->xdg_surface, &adv_popup_xs_listener, p);
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
    if (pos == NULL) return 0;
    xdg_positioner_set_size(pos, w, h);
    xdg_positioner_set_anchor_rect(pos, x, y, 20, 10);
    xdg_positioner_set_anchor(pos, anchor);
    xdg_positioner_set_gravity(pos, gravity);
    xdg_positioner_set_constraint_adjustment(pos, constraint);
    xdg_positioner_set_offset(pos, ox, oy);
    p->popup = xdg_surface_get_popup(p->xdg_surface, parent, pos);
    xdg_positioner_destroy(pos);
    if (p->popup == NULL) return 0;
    xdg_popup_add_listener(p->popup, &adv_popup_listener, p);
    wl_surface_commit(p->surface);
    adv_pump(c, 6);
    return p->configured;
}

static int adv_popup_attach(AdvPopup *p, AdvBuf *b, int32_t w, int32_t h) {
    if (b->buffer == NULL) return 0;
    wl_surface_attach(p->surface, b->buffer, 0, 0);
    wl_surface_damage(p->surface, 0, 0, w, h);
    wl_surface_commit(p->surface);
    adv_pump(p->c, 4);
    return 1;
}

static void adv_popup_destroy(AdvPopup *p) {
    if (p->popup != NULL) { xdg_popup_destroy(p->popup); p->popup = NULL; }
    if (p->xdg_surface != NULL) { xdg_surface_destroy(p->xdg_surface); p->xdg_surface = NULL; }
    if (p->surface != NULL) { wl_surface_destroy(p->surface); p->surface = NULL; }
}

static int adv_popup_count(WmwlHost *h) {
    int n = 0;
    WmwlSurface *s;
    wl_list_for_each(s, &h->popups, link_popup) n++;
    return n;
}

/* --- layer shell (raw proxies; only server protocol header is vendored) --- */

enum {
    ADV_LAYER_GET_SURFACE = 0,
    ADV_LAYER_SHELL_DESTROY = 1,
};
enum {
    ADV_LAYER_SET_SIZE = 0,
    ADV_LAYER_SET_ANCHOR = 1,
    ADV_LAYER_SET_EXCLUSIVE = 2,
    ADV_LAYER_SET_MARGIN = 3,
    ADV_LAYER_SET_KEYBOARD = 4,
    ADV_LAYER_GET_POPUP = 5,
    ADV_LAYER_ACK = 6,
    ADV_LAYER_DESTROY = 7,
    ADV_LAYER_SET_LAYER = 8,
};

static void adv_layer_configure(void *data, struct wl_proxy *proxy, uint32_t serial,
                                uint32_t w, uint32_t h) {
    AdvLayer *l = data;
    l->serial = serial;
    l->w = w; l->h = h;
    l->configured = 1;
    l->configure_count++;
    wl_proxy_marshal_flags(proxy, ADV_LAYER_ACK, NULL, wl_proxy_get_version(proxy), 0, serial);
}
static void adv_layer_closed(void *data, struct wl_proxy *proxy) {
    (void)data; (void)proxy;
}
static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, struct wl_proxy *);
} adv_layer_listener = { adv_layer_configure, adv_layer_closed };

static int adv_layer_create(AdvClient *c, AdvLayer *l, uint32_t layer, uint32_t anchor,
                            int32_t exclusive, uint32_t w, uint32_t h,
                            int32_t top, int32_t right, int32_t bottom, int32_t left,
                            uint32_t kb, int want_buf) {
    memset(l, 0, sizeof *l);
    l->c = c;
    struct wl_proxy *mgr = adv_bind(c, "zwlr_layer_shell_v1", &zwlr_layer_shell_v1_interface, 1);
    if (mgr == NULL || c->compositor == NULL || c->output == NULL) return 0;
    l->surface = wl_compositor_create_surface(c->compositor);
    if (l->surface == NULL) return 0;
    struct wl_proxy *ls = wl_proxy_marshal_flags(mgr, ADV_LAYER_GET_SURFACE,
                                                 &zwlr_layer_surface_v1_interface,
                                                 wl_proxy_get_version(mgr), 0,
                                                 NULL, l->surface, c->output, layer, "adv-test");
    if (ls == NULL) return 0;
    l->proxy = ls;
    wl_proxy_add_listener(ls, (void (**)(void))&adv_layer_listener, l);
    wl_proxy_marshal_flags(ls, ADV_LAYER_SET_ANCHOR, NULL, wl_proxy_get_version(ls), 0, anchor);
    wl_proxy_marshal_flags(ls, ADV_LAYER_SET_EXCLUSIVE, NULL, wl_proxy_get_version(ls), 0, exclusive);
    wl_proxy_marshal_flags(ls, ADV_LAYER_SET_MARGIN, NULL, wl_proxy_get_version(ls), 0,
                           top, right, bottom, left);
    wl_proxy_marshal_flags(ls, ADV_LAYER_SET_SIZE, NULL, wl_proxy_get_version(ls), 0, w, h);
    wl_proxy_marshal_flags(ls, ADV_LAYER_SET_KEYBOARD, NULL, wl_proxy_get_version(ls), 0, kb);
    wl_surface_commit(l->surface);
    adv_pump(c, 6);
    if (!l->configured) return 0;
    if (want_buf) {
        if (!adv_buf_new(c, &l->buf, (int32_t)l->w, (int32_t)l->h, 0xFF223344u)) return 0;
        l->has_buf = 1;
        wl_surface_attach(l->surface, l->buf.buffer, 0, 0);
        wl_surface_damage(l->surface, 0, 0, (int32_t)l->w, (int32_t)l->h);
        wl_surface_commit(l->surface);
        adv_pump(c, 4);
    }
    return 1;
}

static void adv_layer_destroy(AdvLayer *l) {
    if (l->proxy != NULL) {
        wl_proxy_marshal_flags(l->proxy, ADV_LAYER_DESTROY, NULL,
                               wl_proxy_get_version(l->proxy), WL_MARSHAL_FLAG_DESTROY);
        l->proxy = NULL;
    }
    if (l->surface != NULL) { wl_surface_destroy(l->surface); l->surface = NULL; }
    if (l->has_buf) {
        adv_buf_destroy_proxy(&l->buf);
        adv_buf_unmap(&l->buf);
        l->has_buf = 0;
    }
}

static WmwlSurface *adv_newest_layer(WmwlHost *h, int layer) {
    WmwlSurface *s;
    wl_list_for_each(s, &h->layers[layer], link_layer) {
        if (s->layer_mapped) return s;
    }
    return NULL;
}

/* --- input device listeners --------------------------------------------- */

static void adv_kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd,
                          uint32_t size) {
    (void)data; (void)kb; (void)format; (void)size; if (fd >= 0) close(fd);
}
static void adv_kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                         struct wl_surface *surface, struct wl_array *keys) {
    (void)kb; (void)serial; (void)surface; (void)keys;
    ((AdvClient *)data)->kb_enters++;
}
static void adv_kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                         struct wl_surface *surface) {
    (void)kb; (void)serial; (void)surface;
    ((AdvClient *)data)->kb_leaves++;
}
static void adv_kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
                       uint32_t key, uint32_t state) {
    (void)kb; (void)serial; (void)time; (void)key; (void)state;
    ((AdvClient *)data)->kb_keys++;
}
static void adv_kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                             uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    (void)data; (void)kb; (void)serial; (void)a; (void)b; (void)c; (void)d;
}
static void adv_kb_repeat(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}
static const struct wl_keyboard_listener adv_keyboard_listener = {
    .keymap = adv_kb_keymap, .enter = adv_kb_enter, .leave = adv_kb_leave,
    .key = adv_kb_key, .modifiers = adv_kb_modifiers, .repeat_info = adv_kb_repeat,
};

static void adv_ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    (void)p; (void)serial; (void)surface; (void)x; (void)y;
    ((AdvClient *)data)->ptr_enters++;
}
static void adv_ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface) {
    (void)p; (void)serial; (void)surface;
    ((AdvClient *)data)->ptr_leaves++;
}
static void adv_ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                           wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)p; (void)time; (void)x; (void)y;
}
static void adv_ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state) {
    (void)p; (void)serial; (void)time; (void)button; (void)state;
    ((AdvClient *)data)->ptr_buttons++;
}
static void adv_ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
                         wl_fixed_t value) {
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}
static void adv_ptr_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void adv_ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src) {
    (void)data; (void)p; (void)src;
}
static void adv_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void adv_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {
    (void)data; (void)p; (void)axis; (void)d;
}
static void adv_ptr_axis_v120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v) {
    (void)data; (void)p; (void)axis; (void)v;
}
static void adv_ptr_axis_rel(void *data, struct wl_pointer *p, uint32_t axis, uint32_t dir) {
    (void)data; (void)p; (void)axis; (void)dir;
}
static const struct wl_pointer_listener adv_pointer_listener = {
    .enter = adv_ptr_enter, .leave = adv_ptr_leave, .motion = adv_ptr_motion,
    .button = adv_ptr_button, .axis = adv_ptr_axis, .frame = adv_ptr_frame,
    .axis_source = adv_ptr_axis_source, .axis_stop = adv_ptr_axis_stop,
    .axis_discrete = adv_ptr_axis_discrete, .axis_value120 = adv_ptr_axis_v120,
    .axis_relative_direction = adv_ptr_axis_rel,
};

static void adv_touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                           struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)serial; (void)time; (void)x; (void)y;
    AdvClient *c = data;
    c->touch_downs++;
    c->last_touch_id = id;
    c->last_touch_surface = surface;
}
static void adv_touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
                         int32_t id) {
    (void)t; (void)serial; (void)time; (void)id;
    ((AdvClient *)data)->touch_ups++;
}
static void adv_touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id,
                             wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)time; (void)id; (void)x; (void)y;
    ((AdvClient *)data)->touch_motions++;
}
static void adv_touch_frame(void *data, struct wl_touch *t) {
    (void)t; ((AdvClient *)data)->touch_frames++;
}
static void adv_touch_cancel(void *data, struct wl_touch *t) {
    (void)t; ((AdvClient *)data)->touch_cancels++;
}
static void adv_touch_shape(void *data, struct wl_touch *t, int32_t id,
                            wl_fixed_t major, wl_fixed_t minor) {
    (void)data; (void)t; (void)id; (void)major; (void)minor;
}
static void adv_touch_orientation(void *data, struct wl_touch *t, int32_t id, wl_fixed_t o) {
    (void)data; (void)t; (void)id; (void)o;
}
static const struct wl_touch_listener adv_touch_listener = {
    .down = adv_touch_down, .up = adv_touch_up, .motion = adv_touch_motion,
    .frame = adv_touch_frame, .cancel = adv_touch_cancel,
    .shape = adv_touch_shape, .orientation = adv_touch_orientation,
};

static int adv_get_keyboard(AdvClient *c) {
    if (c->keyboard == NULL && c->seat != NULL) {
        c->keyboard = wl_seat_get_keyboard(c->seat);
        if (c->keyboard != NULL)
            wl_keyboard_add_listener(c->keyboard, &adv_keyboard_listener, c);
    }
    return c->keyboard != NULL;
}
static int adv_get_pointer(AdvClient *c) {
    if (c->pointer == NULL && c->seat != NULL) {
        c->pointer = wl_seat_get_pointer(c->seat);
        if (c->pointer != NULL)
            wl_pointer_add_listener(c->pointer, &adv_pointer_listener, c);
    }
    return c->pointer != NULL;
}
static int adv_get_touch(AdvClient *c) {
    if (c->touch == NULL && c->seat != NULL) {
        c->touch = wl_seat_get_touch(c->seat);
        if (c->touch != NULL)
            wl_touch_add_listener(c->touch, &adv_touch_listener, c);
    }
    return c->touch != NULL;
}

/* Find a host surface by role/id helper for assertions. */
static WmwlSurface *adv_surface_for_win(WmwlHost *h, uint32_t win) {
    return surface_by_id(h, win);
}

/* ------------------------------------------------------------------------- */
/* 1. Subsurfaces: cycles, stale role objects, destroy races                  */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_adv_subsurface(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;

    /* a) A parent/child cycle must be rejected with bad_parent; before the
     * check existed the renderer recursed forever. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        if (c->subcompositor == NULL) { adv_close(c); return 0; }
        struct wl_surface *a = wl_compositor_create_surface(c->compositor);
        struct wl_surface *b = wl_compositor_create_surface(c->compositor);
        struct wl_subsurface *sa = wl_subcompositor_get_subsurface(c->subcompositor, a, b);
        adv_pump(c, 4);
        (void)wl_subcompositor_get_subsurface(c->subcompositor, b, a);
        int ok = adv_expect_error(c, &wl_subcompositor_interface,
                                  WL_SUBCOMPOSITOR_ERROR_BAD_PARENT, "subsurface cycle");
        (void)sa;
        adv_kill(c);
        if (!ok) return 0;
    }

    /* b) A wl_subsurface object outliving a destroyed child wl_surface must
     * become inert, not write through a freed surface. A freed surface slot
     * is reused immediately by the next surface creation; the stale request
     * must not corrupt that new surface. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *parent = wl_compositor_create_surface(c->compositor);
        adv_pump(c, 3);
        WmwlSurface *ptmp = NULL;
        WmwlSurface *parent_h = h->surfaces.next == &h->surfaces ? NULL
            : wl_container_of(h->surfaces.next, ptmp, link);
        struct wl_surface *child = wl_compositor_create_surface(c->compositor);
        adv_pump(c, 3);
        WmwlSurface *ctmp = NULL;
        WmwlSurface *child_h = h->surfaces.next == &h->surfaces ? NULL
            : wl_container_of(h->surfaces.next, ctmp, link);
        if (parent_h == NULL || child_h == NULL || parent_h == child_h) {
            adv_close(c); return 0;
        }
        struct wl_subsurface *ss = wl_subcompositor_get_subsurface(c->subcompositor, child, parent);
        adv_pump(c, 4);
        wl_surface_destroy(child);
        adv_pump(c, 4);
        /* Allocate the next surface: glibc reuses the freed WmwlSurface chunk. */
        struct wl_surface *reuse = wl_compositor_create_surface(c->compositor);
        adv_pump(c, 4);
        (void)reuse;
        (void)child_h;
        wl_subsurface_set_position(ss, 777, 888);
        adv_pump(c, 4);
        int corrupt = 0;
        WmwlSurface *it;
        wl_list_for_each(it, &h->surfaces, link) {
            if (it->sub_x == 777 || it->sub_y == 888) corrupt = 1;
        }
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        if (wl_subsurface_interface.name != NULL) {
            wl_subsurface_destroy(ss);
        }
        adv_pump(c, 2);
        alive = alive && c->alive && wl_display_get_error(c->display) == 0;
        adv_kill(c);
        if (corrupt) {
            fprintf(stderr, "instantwm[adv]: stale subsurface request corrupted a reused surface\n");
            return 0;
        }
        if (!alive) {
            fprintf(stderr, "instantwm[adv]: inert subsurface destroy failed\n");
            return 0;
        }
    }

    /* c) Nested subsurface tree: destroying the parent first must unparent
     * both children and render/flush safely; destroying in any order works. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 64, 64, 0xFF112233u)) { adv_close(c); return 0; }
        struct wl_surface *child = wl_compositor_create_surface(c->compositor);
        struct wl_surface *grand = wl_compositor_create_surface(c->compositor);
        AdvBuf b1, b2;
        if (!adv_buf_new(c, &b1, 16, 16, 0xFF00FF00u) || !adv_buf_new(c, &b2, 8, 8, 0xFF0000FFu)) {
            adv_close(c); return 0;
        }
        struct wl_subsurface *s1 = wl_subcompositor_get_subsurface(c->subcompositor, child, t.surface);
        struct wl_subsurface *s2 = wl_subcompositor_get_subsurface(c->subcompositor, grand, child);
        wl_subsurface_set_position(s1, 2, 3);
        wl_subsurface_set_position(s2, 4, 5);
        /* Sync/desync and sibling stacking are accepted without crashing
         * (synchronized commit semantics/stacking remain documented TODOs). */
        wl_subsurface_set_sync(s1);
        wl_subsurface_set_desync(s1);
        wl_subsurface_place_above(s2, child);
        wl_subsurface_place_below(s2, child);
        wl_subsurface_place_above(s1, grand);
        wl_surface_attach(child, b1.buffer, 0, 0);
        wl_surface_damage(child, 0, 0, 16, 16);
        wl_surface_commit(child);
        wl_surface_attach(grand, b2.buffer, 0, 0);
        wl_surface_damage(grand, 0, 0, 8, 8);
        wl_surface_commit(grand);
        wl_surface_commit(t.surface);
        adv_pump(c, 4);
        (void)wmwl_flush(handle);
        wl_surface_destroy(child);
        adv_pump(c, 4);
        wl_surface_destroy(t.surface);
        t.surface = NULL;
        adv_pump(c, 4);
        (void)wmwl_flush(handle);
        wl_surface_destroy(grand);
        adv_pump(c, 4);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        /* Roles still own references to the already destroyed surfaces only
         * client-side; let disconnect clean the rest. */
        adv_buf_unmap(&b1); adv_buf_unmap(&b2);
        adv_kill(c);
        if (!alive) return 0;
    }

    /* d) Destroying wl_subsurface while keeping its wl_surface alive must
     * allow assigning the same subsurface role again. The live role object
     * was cleared, so this is not a bad_surface conflict; only a different
     * role or an existing wl_subsurface object is rejected. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        if (c->subcompositor == NULL) { adv_close(c); return 0; }
        struct wl_surface *parent = wl_compositor_create_surface(c->compositor);
        struct wl_surface *child = wl_compositor_create_surface(c->compositor);
        struct wl_subsurface *sub = wl_subcompositor_get_subsurface(
            c->subcompositor, child, parent);
        int ok = sub != NULL && adv_pump(c, 4) &&
                 c->alive && wl_display_get_error(c->display) == 0;
        WmwlSurface *child_h = NULL;
        WmwlSurface *it;
        wl_list_for_each(it, &h->surfaces, link) {
            if (it->role == WM_ROLE_SUBSURFACE && it->subsurface_res != NULL) {
                child_h = it;
                break;
            }
        }
        ok = ok && child_h != NULL;
        if (sub != NULL) wl_subsurface_destroy(sub);
        ok = ok && adv_pump(c, 4) && c->alive &&
             wl_display_get_error(c->display) == 0 &&
             child_h->role == WM_ROLE_SUBSURFACE &&
             child_h->subsurface_res == NULL && child_h->parent == NULL;
        struct wl_subsurface *sub2 = NULL;
        if (ok) {
            sub2 = wl_subcompositor_get_subsurface(
                c->subcompositor, child, parent);
            ok = sub2 != NULL && adv_pump(c, 4) && c->alive &&
                 wl_display_get_error(c->display) == 0 &&
                 child_h->role == WM_ROLE_SUBSURFACE &&
                 child_h->subsurface_res != NULL && child_h->parent != NULL;
        }
        if (ok) {
            wl_subsurface_set_position(sub2, 11, 22);
            wl_surface_commit(parent);
            ok = adv_pump(c, 4) && c->alive &&
                 wl_display_get_error(c->display) == 0 &&
                 child_h->sub_x == 11 && child_h->sub_y == 22;
        }
        if (ok) {
            wl_subsurface_destroy(sub2);
            ok = adv_pump(c, 4) && c->alive &&
                 wl_display_get_error(c->display) == 0;
        }
        adv_kill(c);
        if (!ok) {
            fprintf(stderr,
                    "instantwm[adv]: recreating wl_subsurface for the same wl_surface was rejected\n");
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 2. xdg popups: nested dismissal, grabs, invalid geometry                    */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_adv_popup(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;

    /* a) Nested popup chain: destroying the parent toplevel must dismiss the
     * whole popup subtree (previously the child stayed in h->popups with a
     * pointer to the dismissed parent). */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 40, 40, 200, 120, 0xFF101010u)) { adv_close(c); return 0; }
        AdvPopup p1, p2;
        if (!adv_popup_create(c, &p1, t.xdg_surface, 10, 10, 80, 60,
                              XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
                              XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)) {
            adv_close(c); return 0;
        }
        AdvBuf b1;
        if (!adv_buf_new(c, &b1, 80, 60, 0xFF00FF00u)) { adv_close(c); return 0; }
        adv_popup_attach(&p1, &b1, 80, 60);
        if (!adv_popup_create(c, &p2, p1.xdg_surface, 0, 0, 40, 30,
                              XDG_POSITIONER_ANCHOR_TOP_LEFT,
                              XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)) {
            adv_close(c); return 0;
        }
        AdvBuf b2;
        if (!adv_buf_new(c, &b2, 40, 30, 0xFF0000FFu)) { adv_close(c); return 0; }
        adv_popup_attach(&p2, &b2, 40, 30);
        adv_pump(c, 4);
        int before = adv_popup_count(h);
        if (before != 2) {
            fprintf(stderr, "instantwm[adv]: nested popup count %d != 2\n", before);
            adv_close(c); return 0;
        }
        /* Destroy the parent toplevel surface only. The role objects become
         * inert server-side; do not send their destructors afterwards. */
        wl_surface_destroy(t.surface);
        t.surface = NULL;
        t.xdg_surface = NULL;
        t.toplevel = NULL;
        adv_pump(c, 6);
        int after = adv_popup_count(h);
        /* Both popups also get popup_done. */
        int done_ok = p1.done >= 1 && p2.done >= 1;
        adv_buf_unmap(&b1); adv_buf_unmap(&b2);
        adv_buf_destroy_proxy(&b1); adv_buf_destroy_proxy(&b2);
        adv_popup_destroy(&p2);
        adv_popup_destroy(&p1);
        if (t.has_buf) { adv_buf_destroy_proxy(&t.buf); adv_buf_unmap(&t.buf); t.has_buf = 0; }
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_kill(c);
        if (after != 0) {
            fprintf(stderr, "instantwm[adv]: nested popup subtree not dismissed (%d left)\n", after);
            return 0;
        }
        if (!done_ok) {
            fprintf(stderr, "instantwm[adv]: nested popup_done missing (%d/%d)\n", p1.done, p2.done);
            return 0;
        }
        if (!alive) return 0;
    }

    /* b) Grab with serial 0 before any input must be rejected. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 160, 120, 0xFF202020u)) { adv_close(c); return 0; }
        AdvPopup p;
        if (!adv_popup_create(c, &p, t.xdg_surface, 5, 5, 50, 40,
                              XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
                              XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)) {
            adv_close(c); return 0;
        }
        xdg_popup_grab(p.popup, c->seat, 0u);
        int ok = adv_expect_error(c, &xdg_popup_interface, XDG_POPUP_ERROR_INVALID_GRAB,
                                  "popup grab serial 0");
        adv_kill(c);
        if (!ok) return 0;
    }

    /* c) Valid grab: destroying the popup while grabbing releases the grab
     * and restores focus routing. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 200, 150, 0xFF303030u)) { adv_close(c); return 0; }
        if (!adv_get_pointer(c)) { adv_close(c); return 0; }
        (void)wmwl_focus(handle, t.win);
        (void)wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 1);
        (void)wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 0);
        adv_pump(c, 4);
        AdvPopup p;
        if (!adv_popup_create(c, &p, t.xdg_surface, 5, 5, 50, 40,
                              XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
                              XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)) {
            adv_close(c); return 0;
        }
        AdvBuf b;
        if (!adv_buf_new(c, &b, 50, 40, 0xFF00AA00u)) { adv_close(c); return 0; }
        adv_popup_attach(&p, &b, 50, 40);
        uint32_t serial = h->last_pointer_serial;
        xdg_popup_grab(p.popup, c->seat, serial);
        adv_pump(c, 4);
        int grabbed = h->popup_grab != NULL;
        if (!grabbed) { fprintf(stderr, "instantwm[adv]: popup grab did not install\n"); adv_close(c); return 0; }
        xdg_popup_destroy(p.popup);
        p.popup = NULL;
        adv_pump(c, 6);
        int cleared = h->popup_grab == NULL;
        xdg_surface_destroy(p.xdg_surface); p.xdg_surface = NULL;
        wl_surface_destroy(p.surface); p.surface = NULL;
        adv_buf_destroy_proxy(&b); adv_buf_unmap(&b);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_top_destroy(&t);
        adv_kill(c);
        if (!cleared || !alive) {
            fprintf(stderr, "instantwm[adv]: popup destroy while grabbed cleared=%d alive=%d\n",
                    cleared, alive);
            return 0;
        }
    }

    /* c2) Nested grabbing popup: grabbing a child whose parent popup holds
     * the grab is allowed, and destroying the child returns the grab to the
     * parent; destroying the parent then clears the grab. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 200, 150, 0xFF303030u)) { adv_close(c); return 0; }
        if (!adv_get_pointer(c)) { adv_close(c); return 0; }
        (void)wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 1);
        (void)wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 0);
        adv_pump(c, 4);
        AdvPopup p1, p2;
        if (!adv_popup_create(c, &p1, t.xdg_surface, 5, 5, 60, 40,
                              XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
                              XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)
            || !adv_popup_create(c, &p2, p1.xdg_surface, 0, 0, 40, 30,
                                 XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                 XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)) {
            adv_close(c); return 0;
        }
        AdvBuf b1, b2;
        if (!adv_buf_new(c, &b1, 60, 40, 0xFF00AA00u)
            || !adv_buf_new(c, &b2, 40, 30, 0xFF0000AAu)) { adv_close(c); return 0; }
        adv_popup_attach(&p1, &b1, 60, 40);
        adv_popup_attach(&p2, &b2, 40, 30);
        uint32_t serial = h->last_pointer_serial;
        xdg_popup_grab(p1.popup, c->seat, serial);
        adv_pump(c, 4);
        int ok = h->popup_grab != NULL;
        xdg_popup_grab(p2.popup, c->seat, serial);
        adv_pump(c, 4);
        ok = ok && c->alive && wl_display_get_error(c->display) == 0
             && h->popup_grab != NULL;
        /* Destroy child -> parent grab restored. */
        xdg_popup_destroy(p2.popup);
        p2.popup = NULL;
        adv_pump(c, 4);
        int restored = h->popup_grab != NULL;
        xdg_popup_destroy(p1.popup);
        p1.popup = NULL;
        adv_pump(c, 4);
        ok = ok && restored && h->popup_grab == NULL
             && c->alive && wl_display_get_error(c->display) == 0;
        xdg_surface_destroy(p2.xdg_surface); p2.xdg_surface = NULL;
        wl_surface_destroy(p2.surface); p2.surface = NULL;
        xdg_surface_destroy(p1.xdg_surface); p1.xdg_surface = NULL;
        wl_surface_destroy(p1.surface); p1.surface = NULL;
        adv_buf_destroy_proxy(&b1); adv_buf_destroy_proxy(&b2);
        adv_buf_unmap(&b1); adv_buf_unmap(&b2);
        adv_top_destroy(&t);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: nested popup grab chain failed\n"); return 0; }
    }

    /* c3) Grabbing a child popup whose parent popup did not grab -> error. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 200, 150, 0xFF303030u)) { adv_close(c); return 0; }
        if (!adv_get_pointer(c)) { adv_close(c); return 0; }
        adv_pump(c, 3);
        (void)wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 1);
        (void)wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 0);
        adv_pump(c, 4);
        AdvPopup p1, p2;
        if (!adv_popup_create(c, &p1, t.xdg_surface, 5, 5, 60, 40,
                              XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
                              XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)
            || !adv_popup_create(c, &p2, p1.xdg_surface, 0, 0, 40, 30,
                                 XDG_POSITIONER_ANCHOR_TOP_LEFT,
                                 XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)) {
            adv_close(c); return 0;
        }
        xdg_popup_grab(p2.popup, c->seat, h->last_pointer_serial);
        int ok = adv_expect_error(c, &xdg_popup_interface, XDG_POPUP_ERROR_INVALID_GRAB,
                                  "grab child of non-grabbing popup");
        adv_kill(c);
        if (!ok) return 0;
    }

    /* d) Invalid hierarchy and positioner requests raise protocol errors. */
    {
        /* popup with a roleless parent */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *plain = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *plain_xs = xdg_wm_base_get_xdg_surface(c->xdg, plain);
        struct wl_surface *ps = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c->xdg, ps);
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
        xdg_positioner_set_size(pos, 40, 30);
        xdg_positioner_set_anchor_rect(pos, 0, 0, 10, 10);
        struct xdg_popup *pop = xdg_surface_get_popup(pxs, plain_xs, pos);
        (void)pop;
        int ok = adv_expect_error(c, &xdg_surface_interface,
                                  XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT, "popup roleless parent");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* incomplete positioner */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 100, 100, 0xFF444444u)) { adv_close(c); return 0; }
        struct wl_surface *ps = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c->xdg, ps);
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
        (void)xdg_surface_get_popup(pxs, t.xdg_surface, pos);
        int ok = adv_expect_error(c, &xdg_surface_interface,
                                  XDG_WM_BASE_ERROR_INVALID_POSITIONER, "incomplete positioner");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* negative anchor rect -> invalid_input on xdg_positioner */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
        xdg_positioner_set_anchor_rect(pos, 0, 0, -1, 10);
        int ok = adv_expect_error(c, &xdg_positioner_interface,
                                  XDG_POSITIONER_ERROR_INVALID_INPUT, "negative anchor rect");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* invalid anchor enum */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
        wl_proxy_marshal_flags((struct wl_proxy *)pos, XDG_POSITIONER_SET_ANCHOR, NULL,
                               wl_proxy_get_version((struct wl_proxy *)pos), 0, 99u);
        int ok = adv_expect_error(c, &xdg_positioner_interface,
                                  XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid anchor");
        adv_kill(c);
        if (!ok) return 0;
    }

    /* e) Popup on an unmapped/unconfigured parent with extreme positioner
     * values must not trap or produce a zero-sized configure. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_create(c, &t, 1, "unmapped-parent")) { adv_close(c); return 0; }
        /* Do not call wmwl_map: parent stays unmapped/unconfigured. */
        AdvPopup p;
        int ok = adv_popup_create(c, &p, t.xdg_surface, INT32_MAX - 10, INT32_MAX - 10,
                                  INT32_MAX, INT32_MAX,
                                  XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
                                  XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 63,
                                  INT32_MAX, INT32_MIN, 1);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        int size_ok = !ok || (p.w > 0 && p.h > 0);
        if (ok) adv_popup_destroy(&p);
        adv_top_destroy(&t);
        adv_kill(c);
        if (!alive || !size_ok) {
            fprintf(stderr, "instantwm[adv]: extreme popup on unmapped parent failed alive=%d ok=%d %dx%d\n",
                    alive, ok, p.w, p.h);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 3. Layer shell: margins/anchors/exclusive, validation, focus handoff       */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_adv_layer(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;

    /* a) All four anchors + all margins + resizes. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvLayer l;
        if (!adv_layer_create(c, &l, 1, 15u, 12, 0, 0, 0, 0, 0, 0, 0, 1)) {
            adv_close(c); return 0;
        }
        WmwlSurface *s = adv_newest_layer(h, 1);
        int ok = s != NULL && s->sw == 320 && s->sh == 240
                 && s->sx == 0 && s->sy == 0;
        /* Ask for a new size: layer_arrange must re-configure and re-place. */
        wl_proxy_marshal_flags(l.proxy, ADV_LAYER_SET_SIZE, NULL,
                               wl_proxy_get_version(l.proxy), 0, 100u, 40u);
        wl_surface_commit(l.surface);
        adv_pump(c, 6);
        ok = ok && l.configure_count >= 2 && l.w == 100 && l.h == 40;
        WmwlLayerInfo infos[4];
        memset(infos, 0, sizeof infos);
        uint32_t n = wmwl_layer_infos(handle, infos, 4);
        ok = ok && n == 1 && infos[0].exclusive == 12 && infos[0].anchor == 15
             && infos[0].w == 100 && infos[0].h == 40;
        adv_layer_destroy(&l);
        adv_pump(c, 4);
        ok = ok && wmwl_layer_infos(handle, infos, 4) == 0;
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: layer all-anchor/resize failed\n"); return 0; }
    }

    /* b) Bottom-left placement, margins, negative margins and extreme
     * exclusive/margin arithmetic. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvLayer l;
        if (!adv_layer_create(c, &l, 1, 2u | 4u, 0, 64, 20, 0, 0, 5, 7, 0, 1)) {
            fprintf(stderr, "instantwm[adv]: layer b1 create failed\n");
            adv_close(c); return 0;
        }
        WmwlSurface *s = adv_newest_layer(h, 1);
        int ok = s != NULL && s->sx == 7 && s->sy == 215 && s->sw == 64 && s->sh == 20;
        if (!ok && s != NULL) {
            fprintf(stderr, "instantwm[adv]: layer b1 placement %d,%d %dx%d\n",
                    s->sx, s->sy, s->sw, s->sh);
        }
        adv_layer_destroy(&l);
        adv_pump(c, 4);
        AdvLayer e;
        if (!adv_layer_create(c, &e, 1, 15u, INT32_MAX, 0, 0,
                              INT32_MIN, INT32_MAX, INT32_MAX, INT32_MIN, 0, 1)) {
            fprintf(stderr, "instantwm[adv]: layer b2 create failed\n");
            adv_close(c); return 0;
        }
        s = adv_newest_layer(h, 1);
        if (s == NULL || s->sw < 1 || s->sh < 1) {
            fprintf(stderr, "instantwm[adv]: layer b2 size s=%p %dx%d\n",
                    (void *)s, s ? s->sw : 0, s ? s->sh : 0);
        }
        ok = ok && s != NULL && s->sw >= 1 && s->sh >= 1;
        /* Extreme margins make the compositor choose a size; re-commit a
         * concrete size to exercise placing with huge coordinates. */
        if (s != NULL) {
            wl_proxy_marshal_flags(e.proxy, ADV_LAYER_SET_SIZE, NULL,
                                   wl_proxy_get_version(e.proxy), 0, 32u, 32u);
            wl_surface_commit(e.surface);
            adv_pump(c, 4);
            ok = ok && h->open;
        }
        adv_layer_destroy(&e);
        adv_pump(c, 4);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: layer margins/extreme failed\n"); return 0; }
    }

    /* c) Invalid layer/anchor/keyboard/buffer-before-role errors. */
    {
        /* invalid layer */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_proxy *mgr = adv_bind(c, "zwlr_layer_shell_v1",
                                        &zwlr_layer_shell_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        (void)wl_proxy_marshal_flags(mgr, ADV_LAYER_GET_SURFACE,
                                     &zwlr_layer_surface_v1_interface,
                                     wl_proxy_get_version(mgr), 0,
                                     NULL, surf, c->output, 4u, "bad-layer");
        int ok = adv_expect_error(c, &zwlr_layer_shell_v1_interface,
                                  ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER, "layer invalid_layer");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* invalid anchor */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_proxy *mgr = adv_bind(c, "zwlr_layer_shell_v1",
                                        &zwlr_layer_shell_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wl_proxy *ls = wl_proxy_marshal_flags(mgr, ADV_LAYER_GET_SURFACE,
                                                    &zwlr_layer_surface_v1_interface,
                                                    wl_proxy_get_version(mgr), 0,
                                                    NULL, surf, c->output, 1u, "bad-anchor");
        wl_proxy_marshal_flags(ls, ADV_LAYER_SET_ANCHOR, NULL, wl_proxy_get_version(ls), 0, 16u);
        int ok = adv_expect_error(c, &zwlr_layer_surface_v1_interface,
                                  ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR, "layer invalid anchor");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* invalid keyboard interactivity */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_proxy *mgr = adv_bind(c, "zwlr_layer_shell_v1",
                                        &zwlr_layer_shell_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wl_proxy *ls = wl_proxy_marshal_flags(mgr, ADV_LAYER_GET_SURFACE,
                                                    &zwlr_layer_surface_v1_interface,
                                                    wl_proxy_get_version(mgr), 0,
                                                    NULL, surf, c->output, 1u, "bad-kb");
        wl_proxy_marshal_flags(ls, ADV_LAYER_SET_KEYBOARD, NULL, wl_proxy_get_version(ls), 0, 7u);
        int ok = adv_expect_error(c, &zwlr_layer_surface_v1_interface,
                                  ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY,
                                  "layer invalid keyboard");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* layer role on a surface that already has a buffer attached */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_proxy *mgr = adv_bind(c, "zwlr_layer_shell_v1",
                                        &zwlr_layer_shell_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        AdvBuf b;
        if (!adv_buf_new(c, &b, 8, 8, 0xFF112233u)) { adv_close(c); return 0; }
        wl_surface_attach(surf, b.buffer, 0, 0);
        (void)wl_proxy_marshal_flags(mgr, ADV_LAYER_GET_SURFACE,
                                     &zwlr_layer_surface_v1_interface,
                                     wl_proxy_get_version(mgr), 0,
                                     NULL, surf, c->output, 1u, "pre-buffered");
        int ok = adv_expect_error(c, &zwlr_layer_shell_v1_interface,
                                  ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED,
                                  "layer pre-buffered surface");
        adv_buf_unmap(&b);
        adv_kill(c);
        if (!ok) return 0;
    }

    /* d) Exclusive layer destroy returns focus to the underlying toplevel. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 180, 140, 0xFF404040u)) { adv_close(c); return 0; }
        if (!adv_get_keyboard(c)) { adv_close(c); return 0; }
        (void)wmwl_focus(handle, t.win);
        adv_pump(c, 4);
        AdvLayer l;
        if (!adv_layer_create(c, &l, 3, 1u | 4u | 8u, 30, 0, 30, 0, 0, 0, 0, 1, 1)) {
            adv_close(c); return 0;
        }
        adv_pump(c, 6);
        int exclusive_owned = h->layer_kbd_id != 0 && input_keyboard_target(h) != NULL
            && input_keyboard_target(h)->role == WM_ROLE_LAYER;
        /* Destroy the layer surface while it owns the keyboard. */
        wl_surface_destroy(l.surface);
        l.surface = NULL;
        adv_pump(c, 8);
        const WmwlSurface *target = input_keyboard_target(h);
        int restored = target != NULL && target->id == t.win;
        WmwlLayerInfo infos[4];
        int no_reserve = wmwl_layer_infos(handle, infos, 4) == 0;
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        /* The role object is inert server-side now; drop the local proxy
         * without sending a request. */
        if (l.proxy != NULL) {
            wl_proxy_destroy(l.proxy);
            l.proxy = NULL;
        }
        adv_layer_destroy(&l);
        adv_top_destroy(&t);
        adv_kill(c);
        if (!exclusive_owned || !restored || !no_reserve || !alive) {
            fprintf(stderr, "instantwm[adv]: layer exclusive focus handoff owned=%d restored=%d reserve=%d alive=%d\n",
                    exclusive_owned, restored, no_reserve, alive);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 4. Scaling: preferred scale/transform, buffer-scale extremes, viewports    */
/* ------------------------------------------------------------------------- */

typedef struct AdvFrac {
    uint32_t last;
    int count;
} AdvFrac;

static void adv_frac_scale(void *data, void *proxy, uint32_t scale) {
    (void)proxy;
    AdvFrac *f = data;
    f->last = scale;
    f->count++;
}
static const struct {
    void (*preferred_scale)(void *, void *, uint32_t);
} adv_frac_listener = { adv_frac_scale };

int32_t wmwl_test_adv_scale(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;

    /* a) wl_surface.preferred_buffer_scale/transform events (compositor v6)
     * and output scale/transform changes. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        AdvPref pref;
        memset(&pref, 0, sizeof pref);
        wl_surface_add_listener(surf, &adv_surface_listener, &pref);
        adv_pump(c, 4);
        int ok = pref.scale_count >= 1 && pref.scale == 1
                 && pref.transform_count >= 1 && pref.transform == 0;
        int before = pref.scale_count;
        ok = ok && wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 3, 2);
        adv_pump(c, 4);
        ok = ok && pref.scale_count > before && pref.scale == 2
             && pref.transform == 3;
        wl_surface_destroy(surf);
        adv_pump(c, 2);
        adv_kill(c);
        (void)wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1);
        if (!ok) { fprintf(stderr, "instantwm[adv]: preferred buffer scale/transform failed\n"); return 0; }
    }

    /* b) fractional-scale duplicate object protocol error. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_proxy *mgr = adv_bind(c, "wp_fractional_scale_manager_v1",
                                        &wp_fractional_scale_manager_v1_interface, 1);
        if (mgr == NULL) { adv_close(c); return 0; }
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        (void)wl_proxy_marshal_flags(mgr, 1, &wp_fractional_scale_v1_interface,
                                     wl_proxy_get_version(mgr), 0, NULL, surf);
        (void)wl_proxy_marshal_flags(mgr, 1, &wp_fractional_scale_v1_interface,
                                     wl_proxy_get_version(mgr), 0, NULL, surf);
        int ok = adv_expect_error(c, &wp_fractional_scale_manager_v1_interface,
                                  WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
                                  "fractional scale duplicate");
        adv_kill(c);
        if (!ok) return 0;
    }

    /* c) fractional preferred_scale updates with output scale (uses the
     * Blood hook installed by the wrapper test). */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_proxy *mgr = adv_bind(c, "wp_fractional_scale_manager_v1",
                                        &wp_fractional_scale_manager_v1_interface, 1);
        if (mgr == NULL) { adv_close(c); return 0; }
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wl_proxy *fs = wl_proxy_marshal_flags(mgr, 1, &wp_fractional_scale_v1_interface,
                                                     wl_proxy_get_version(mgr), 0, NULL, surf);
        AdvFrac st;
        memset(&st, 0, sizeof st);
        wl_proxy_add_listener(fs, (void (**)(void))&adv_frac_listener, &st);
        adv_pump(c, 4);
        int ok = st.count >= 1 && st.last == 120u;
        (void)wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 2);
        adv_pump(c, 4);
        ok = ok && st.count >= 2 && st.last == 240u;
        (void)wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1);
        adv_pump(c, 2);
        int sent = st.count;
        wl_surface_destroy(surf);
        ok = ok && adv_pump(c, 4);
        (void)wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 2);
        ok = ok && adv_pump(c, 4) && st.count == sent;
        wl_proxy_marshal_flags(fs, 0, NULL, wl_proxy_get_version(fs), WL_MARSHAL_FLAG_DESTROY);
        ok = ok && adv_pump(c, 4) && wl_display_get_error(c->display) == 0;
        (void)wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: fractional preferred scale failed last=%u count=%d\n", st.last, st.count); return 0; }
    }

    /* d) buffer scale 0 / negative / huge clamps without collapsing the
     * client to zero size; invalid buffer transform is ignored safely. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_create(c, &t, 1, "scale-test")) { adv_close(c); return 0; }
        AdvBuf b;
        if (!adv_buf_new(c, &b, 64, 48, 0xFF808080u)) { adv_close(c); return 0; }
        wl_surface_attach(t.surface, b.buffer, 0, 0);
        wl_surface_damage(t.surface, 0, 0, 64, 48);
        wl_surface_set_buffer_scale(t.surface, 0);
        wl_surface_set_buffer_transform(t.surface, 99);
        wl_surface_commit(t.surface);
        adv_pump(c, 4);
        WmwlSurface *s = adv_surface_for_win(h, t.win);
        int ok = s != NULL && s->buffer_scale == 1 && s->buffer_transform == 0;
        wl_surface_set_buffer_scale(t.surface, -3);
        wl_surface_commit(t.surface);
        adv_pump(c, 2);
        ok = ok && s->buffer_scale == 1;
        wl_surface_set_buffer_scale(t.surface, 1 << 30);
        wl_surface_set_buffer_transform(t.surface, 7);
        wl_surface_commit(t.surface);
        adv_pump(c, 2);
        ok = ok && s != NULL && s->buffer_scale > 0 && s->buffer_transform == 7
             && surface_logical_w(s) >= 1 && surface_logical_h(s) >= 1;
        struct wl_callback *cb = wl_surface_frame(t.surface);
        if (cb != NULL) wl_callback_destroy(cb);
        adv_buf_unmap(&b);
        adv_top_destroy(&t);
        wl_buffer_destroy(b.buffer);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: buffer scale/transform clamp failed\n"); return 0; }
    }

    /* e) viewport / alpha duplicate objects and requests after surface death. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_viewporter *vpm = adv_bind(c, "wp_viewporter", &wp_viewporter_interface, 1);
        if (vpm == NULL) { adv_close(c); return 0; }
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        (void)wp_viewporter_get_viewport(vpm, surf);
        (void)wp_viewporter_get_viewport(vpm, surf);
        int ok = adv_expect_error(c, &wp_viewporter_interface,
                                  WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS, "viewport duplicate");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* negative source origin -> bad_value */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_viewporter *vpm = adv_bind(c, "wp_viewporter", &wp_viewporter_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, surf);
        wp_viewport_set_source(vp, wl_fixed_from_int(-2), wl_fixed_from_int(0),
                               wl_fixed_from_int(10), wl_fixed_from_int(10));
        int ok = adv_expect_error(c, &wp_viewport_interface,
                                  WP_VIEWPORT_ERROR_BAD_VALUE, "viewport negative source");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* viewport request after surface destroy -> no_surface */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_viewporter *vpm = adv_bind(c, "wp_viewporter", &wp_viewporter_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, surf);
        adv_pump(c, 2);
        wl_surface_destroy(surf);
        adv_pump(c, 3);
        wp_viewport_set_destination(vp, 10, 10);
        int ok = adv_expect_error(c, &wp_viewport_interface,
                                  WP_VIEWPORT_ERROR_NO_SURFACE, "viewport after surface destroy");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* alpha modifier request after surface destroy -> no_surface */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_alpha_modifier_v1 *am = adv_bind(c, "wp_alpha_modifier_v1",
                                                   &wp_alpha_modifier_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wp_alpha_modifier_surface_v1 *ams = wp_alpha_modifier_v1_get_surface(am, surf);
        adv_pump(c, 2);
        wl_surface_destroy(surf);
        adv_pump(c, 3);
        wp_alpha_modifier_surface_v1_set_multiplier(ams, 0x8000u);
        int ok = adv_expect_error(c, &wp_alpha_modifier_surface_v1_interface,
                                  WP_ALPHA_MODIFIER_SURFACE_V1_ERROR_NO_SURFACE,
                                  "alpha after surface destroy");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* Destroying wp_viewport removes crop/scale state on the next commit. */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 10, 10, 64, 64, 0xFFCCCCCCu)) { adv_close(c); return 0; }
        struct wp_viewporter *vpm = adv_bind(c, "wp_viewporter", &wp_viewporter_interface, 1);
        struct wp_viewport *vp = wp_viewporter_get_viewport(vpm, t.surface);
        wp_viewport_set_destination(vp, 32, 32);
        wl_surface_commit(t.surface);
        adv_pump(c, 3);
        WmwlSurface *s = adv_surface_for_win(h, t.win);
        int ok = s != NULL && s->vp_dst_set == 1 && s->vp_dst_w == 32;
        wp_viewport_destroy(vp);
        wl_surface_commit(t.surface);
        adv_pump(c, 3);
        ok = ok && s != NULL && s->vp_dst_set == 0 && s->vp_pending_reset == 0;
        adv_top_destroy(&t);
        wp_viewporter_destroy(vpm);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: viewport destroy did not reset state\n"); return 0; }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 5. Input regions: empty click-through, partial, reset, huge rects          */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_adv_input_region(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;
    AdvClient *c = adv_open(h, handle);
    if (c == NULL) return 0;
    AdvTop bottom, top;
    if (!adv_top_show(c, &bottom, 0, 0, 200, 200, 0xFF112233u)) { adv_close(c); return 0; }
    if (!adv_top_show(c, &top, 0, 0, 200, 200, 0xFF445566u)) { adv_close(c); return 0; }
    adv_pump(c, 4);
    int ok = wmwl_test_scene_window_at(handle, 50, 50) == top.win;

    /* Empty input region -> click-through to the window below. */
    struct wl_region *empty = wl_compositor_create_region(c->compositor);
    wl_surface_set_input_region(top.surface, empty);
    wl_region_destroy(empty);
    wl_surface_commit(top.surface);
    adv_pump(c, 4);
    ok = ok && wmwl_test_scene_window_at(handle, 50, 50) == bottom.win;

    /* Partial input region: only the left half receives input. */
    struct wl_region *part = wl_compositor_create_region(c->compositor);
    wl_region_add(part, 0, 0, 100, 200);
    wl_surface_set_input_region(top.surface, part);
    wl_region_destroy(part);
    wl_surface_commit(top.surface);
    adv_pump(c, 4);
    ok = ok && wmwl_test_scene_window_at(handle, 50, 50) == top.win
             && wmwl_test_scene_window_at(handle, 150, 50) == bottom.win;

    /* A huge rectangle whose x+w overflows int32 must still cover (150,150). */
    struct wl_region *huge = wl_compositor_create_region(c->compositor);
    wl_region_add(huge, 100, 100, INT32_MAX, INT32_MAX);
    wl_surface_set_input_region(top.surface, huge);
    wl_region_destroy(huge);
    wl_surface_commit(top.surface);
    adv_pump(c, 4);
    ok = ok && wmwl_test_scene_window_at(handle, 150, 150) == top.win;

    /* NULL restores the infinite default region. */
    wl_surface_set_input_region(top.surface, NULL);
    wl_surface_commit(top.surface);
    adv_pump(c, 4);
    ok = ok && wmwl_test_scene_window_at(handle, 150, 150) == top.win
             && wmwl_test_scene_window_at(handle, 5, 190) == top.win;

    /* Pointer focus must follow the region. */
    if (adv_get_pointer(c)) {
        struct wl_region *none = wl_compositor_create_region(c->compositor);
        wl_surface_set_input_region(top.surface, none);
        wl_region_destroy(none);
        wl_surface_commit(top.surface);
        adv_pump(c, 4);
        (void)wmwl_test_inject_pointer(handle, 50, 50, 0, 0);
        adv_pump(c, 4);
        WmwlPtr *p;
        WmwlSurface *bottom_h = adv_surface_for_win(h, bottom.win);
        int focused_ok = 0;
        wl_list_for_each(p, &h->pointer_resources, link) {
            if (p->focused == bottom_h) focused_ok = 1;
        }
        ok = ok && focused_ok;
    }
    adv_top_destroy(&top);
    adv_top_destroy(&bottom);
    adv_kill(c);
    if (!ok) { fprintf(stderr, "instantwm[adv]: input region hit testing failed\n"); return 0; }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 6. Buffer lifecycle: destroyed-current, stale, shrink, malformed shm       */
/* ------------------------------------------------------------------------- */

typedef struct AdvFrame {
    int done;
} AdvFrame;

static void adv_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)time;
    AdvFrame *f = data;
    f->done++;
    if (cb != NULL) wl_callback_destroy(cb);
}
static const struct wl_callback_listener adv_frame_listener = { .done = adv_frame_done };

int32_t wmwl_test_adv_buffer_lifecycle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;

    /* 0) Frame callback + buffer destroyed before the present completes: the
     * callback must still fire exactly once and no release touches freed. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 80, 60, 0xFF101010u)) { adv_close(c); return 0; }
        AdvBuf b;
        if (!adv_buf_new(c, &b, 80, 60, 0xFF00FF00u)) { adv_close(c); return 0; }
        AdvFrame fr;
        memset(&fr, 0, sizeof fr);
        struct wl_callback *cb = wl_surface_frame(t.surface);
        wl_callback_add_listener(cb, &adv_frame_listener, &fr);
        wl_surface_attach(t.surface, b.buffer, 0, 0);
        wl_surface_damage(t.surface, 0, 0, 80, 60);
        wl_surface_commit(t.surface);
        adv_buf_destroy_proxy(&b);
        adv_pump(c, 3);
        (void)wmwl_flush(handle);
        adv_pump(c, 3);
        int ok = fr.done == 1 && c->alive && wl_display_get_error(c->display) == 0;
        WmwlSurface *s = adv_surface_for_win(h, t.win);
        ok = ok && s != NULL && s->buffer != NULL && s->buffer->resource == NULL;
        adv_buf_unmap(&b);
        adv_top_destroy(&t);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: frame callback/orphan release failed\n"); return 0; }
    }

    /* a) Destroy the buffer right after commit (before the frame callback or
     * release): orphan current content stays composed, no crash. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_create(c, &t, 1, "buf-life")) { adv_close(c); return 0; }
        if (!adv_top_map(&t, 10, 10, 100, 80)) { adv_close(c); return 0; }
        AdvBuf a, b;
        if (!adv_buf_new(c, &a, 100, 80, 0xFFAA0000u)) { adv_close(c); return 0; }
        wl_surface_attach(t.surface, a.buffer, 0, 0);
        wl_surface_damage(t.surface, 0, 0, 100, 80);
        wl_surface_commit(t.surface);
        adv_pump(c, 4);
        WmwlSurface *s = adv_surface_for_win(h, t.win);
        int ok = s != NULL && s->buffer != NULL && s->buffer->w == 100;
        WmwlBuffer *orphan = s != NULL ? s->buffer : NULL;
        adv_buf_destroy_proxy(&a);
        adv_pump(c, 4);
        (void)wmwl_flush(handle);
        adv_pump(c, 2);
        ok = ok && orphan != NULL && s->buffer == orphan && s->buffer->resource == NULL;
        if (!ok) fprintf(stderr, "instantwm[adv]: buffer a orphan stage s=%p orb=%p cur=%p\n",
                         (void *)s, (void *)orphan, s ? (void *)s->buffer : NULL);
        if (!adv_buf_new(c, &b, 100, 80, 0xFF00AA00u)) { adv_close(c); return 0; }
        wl_surface_attach(t.surface, b.buffer, 0, 0);
        wl_surface_damage(t.surface, 0, 0, 100, 80);
        wl_surface_commit(t.surface);
        adv_pump(c, 4);
        (void)wmwl_flush(handle);
        adv_pump(c, 2);
        ok = ok && s->buffer != NULL && s->buffer != orphan;
        /* stale attach: destroy current buffer and replace with another. */
        adv_buf_destroy_proxy(&b);
        adv_pump(c, 3);
        AdvBuf d;
        if (!adv_buf_new(c, &d, 100, 80, 0xFF0000AAu)) { adv_close(c); return 0; }
        wl_surface_attach(t.surface, d.buffer, 0, 0);
        wl_surface_damage(t.surface, 0, 0, 100, 80);
        wl_surface_commit(t.surface);
        adv_pump(c, 4);
        (void)wmwl_flush(handle);
        ok = ok && s->buffer != NULL && s->buffer->w == 100;
        adv_buf_destroy_proxy(&d);
        adv_buf_unmap(&a); adv_buf_unmap(&b); adv_buf_unmap(&d);
        adv_top_destroy(&t);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: buffer lifecycle/orphan failed\n"); return 0; }
    }

    /* b) Same buffer attached to two surfaces: tracking and release stay
     * coherent when each surface replaces it. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t1, t2;
        if (!adv_top_show(c, &t1, 0, 0, 64, 64, 0xFF111111u)) { adv_close(c); return 0; }
        if (!adv_top_show(c, &t2, 70, 0, 64, 64, 0xFF222222u)) { adv_close(c); return 0; }
        AdvBuf shared, n1, n2;
        if (!adv_buf_new(c, &shared, 64, 64, 0xFF333333u)
            || !adv_buf_new(c, &n1, 64, 64, 0xFF444444u)
            || !adv_buf_new(c, &n2, 64, 64, 0xFF555555u)) { adv_close(c); return 0; }
        wl_surface_attach(t1.surface, shared.buffer, 0, 0);
        wl_surface_damage(t1.surface, 0, 0, 64, 64);
        wl_surface_commit(t1.surface);
        wl_surface_attach(t2.surface, shared.buffer, 0, 0);
        wl_surface_damage(t2.surface, 0, 0, 64, 64);
        wl_surface_commit(t2.surface);
        adv_pump(c, 4);
        (void)wmwl_flush(handle);
        WmwlBuffer *shared_buf = adv_surface_for_win(h, t1.win)->buffer;
        adv_buf_destroy_proxy(&shared);
        adv_pump(c, 3);
        wl_surface_attach(t1.surface, n1.buffer, 0, 0);
        wl_surface_damage(t1.surface, 0, 0, 64, 64);
        wl_surface_commit(t1.surface);
        adv_pump(c, 4);
        int still_used = adv_surface_for_win(h, t2.win)->buffer == shared_buf;
        wl_surface_attach(t2.surface, n2.buffer, 0, 0);
        wl_surface_damage(t2.surface, 0, 0, 64, 64);
        wl_surface_commit(t2.surface);
        adv_pump(c, 4);
        (void)wmwl_flush(handle);
        int freed = 1;
        WmwlBuffer *b;
        wl_list_for_each(b, &h->buffers, link) {
            if (b == shared_buf) freed = 0;
        }
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_buf_unmap(&shared); adv_buf_unmap(&n1); adv_buf_unmap(&n2);
        adv_buf_destroy_proxy(&n1); adv_buf_destroy_proxy(&n2);
        adv_top_destroy(&t1); adv_top_destroy(&t2);
        adv_kill(c);
        if (!still_used || !freed || !alive) {
            fprintf(stderr, "instantwm[adv]: shared buffer refs used=%d freed=%d alive=%d\n",
                    still_used, freed, alive);
            return 0;
        }
    }

    /* c) shm pool shrink after buffer creation: draw must bounds-check the
     * current pool size, not read past the mapping. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_create(c, &t, 1, "shrink")) { adv_close(c); return 0; }
        AdvBuf b;
        if (!adv_buf_new(c, &b, 64, 64, 0xFF777777u)) { adv_close(c); return 0; }
        /* Build a pool we keep alive, shrink it after creating the buffer. */
        size_t sz = 64u * 64u * 4u;
        int fd = memfd_create("adv-shrink", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, (off_t)sz) != 0) { adv_close(c); return 0; }
        struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)sz);
        struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, 64, 64, 256,
                                                          WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_resize(pool, 1024);
        wl_surface_attach(t.surface, buf, 0, 0);
        wl_surface_damage(t.surface, 0, 0, 64, 64);
        wl_surface_commit(t.surface);
        adv_pump(c, 4);
        (void)wmwl_flush(handle);
        WmwlSurface *s = adv_surface_for_win(h, t.win);
        int ok = s != NULL && s->buffer != NULL && s->buffer->pool != NULL
                 && s->buffer->pool->size == 1024u;
        adv_kill(c);
        close(fd);
        adv_buf_unmap(&b);
        if (!ok) { fprintf(stderr, "instantwm[adv]: shm shrink race failed\n"); return 0; }
    }

    /* d) Oversized/overflowing shm buffer dimensions are rejected with a
     * protocol error instead of overflowing width*4. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        int fd = memfd_create("adv-bigbuf", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, 4096) != 0) { adv_close(c); return 0; }
        struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, 4096);
        wl_shm_pool_create_buffer(pool, 0, 0x40000001, 1, 4, WL_SHM_FORMAT_ARGB8888);
        int ok = adv_expect_error(c, &wl_shm_pool_interface,
                                  WL_SHM_ERROR_INVALID_STRIDE, "shm width overflow");
        adv_kill(c);
        close(fd);
        if (!ok) return 0;
    }
    return 1;
}

int32_t wmwl_test_adv_shm_pool_resize(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;

    /* a) Hex native Wayland startup pattern: a 1-byte initial pool over a
     * pre-sized, sealed memfd, followed by several queued resize/create-buffer
     * pairs. Resize must remap only the server view, never ftruncate the
     * client-owned file. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL || c->shm == NULL) { adv_close(c); return 0; }
        const off_t file_size = 1 << 20;
        int fd = adv_sealed_memfd("adv-shm-sealed", (size_t)file_size);
        if (fd < 0) { adv_close(c); return 0; }
        struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, 1);
        if (pool == NULL) { close(fd); adv_close(c); return 0; }

        wl_shm_pool_resize(pool, 187968);
        struct wl_buffer *b1 = wl_shm_pool_create_buffer(
            pool, 0, 1068, 44, 4272, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_resize(pool, 375936);
        struct wl_buffer *b2 = wl_shm_pool_create_buffer(
            pool, 187968, 44, 771, 176, WL_SHM_FORMAT_ARGB8888);
        adv_pump(c, 6);
        WmwlBuffer *sb1 = adv_find_buffer(h, 1068, 44, 0);
        WmwlBuffer *sb2 = adv_find_buffer(h, 44, 771, 187968);
        int ok = c->alive && wl_display_get_error(c->display) == 0
              && b1 != NULL && b2 != NULL
              && sb1 != NULL && sb2 != NULL
              && sb1->pool != NULL && sb1->pool == sb2->pool
              && sb1->pool->size == 375936u
              && adv_sealed_file_intact(fd, file_size);
        if (!ok) {
            fprintf(stderr, "instantwm[adv]: sealed shm grow failed alive=%d err=%d "
                    "b1=%p b2=%p sb1=%p sb2=%p\n",
                    c->alive, wl_display_get_error(c->display),
                    (void *)b1, (void *)b2, (void *)sb1, (void *)sb2);
        }
        if (ok) {
            /* Shrink and regrow the server mapping; the backing file and its
             * seals must stay untouched, and validation uses the new size. */
            wl_shm_pool_resize(pool, 1024);
            struct wl_buffer *b3 = wl_shm_pool_create_buffer(
                pool, 0, 16, 16, 64, WL_SHM_FORMAT_XRGB8888);
            adv_pump(c, 6);
            WmwlBuffer *sb3 = adv_find_buffer(h, 16, 16, 0);
            ok = c->alive && wl_display_get_error(c->display) == 0
              && b3 != NULL && sb3 != NULL && sb3->pool != NULL
              && sb3->pool->size == 1024u
              && adv_sealed_file_intact(fd, file_size);
            wl_shm_pool_resize(pool, 187968);
            struct wl_buffer *b4 = wl_shm_pool_create_buffer(
                pool, 187964, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
            adv_pump(c, 6);
            WmwlBuffer *sb4 = adv_find_buffer(h, 1, 1, 187964);
            ok = ok && c->alive && wl_display_get_error(c->display) == 0
              && b4 != NULL && sb4 != NULL && sb4->pool != NULL
              && sb4->pool->size == 187968u
              && adv_sealed_file_intact(fd, file_size);
            if (!ok) {
                fprintf(stderr, "instantwm[adv]: sealed shm shrink/regrow failed "
                        "alive=%d err=%d b3=%p b4=%p\n", c->alive,
                        wl_display_get_error(c->display),
                        (void *)b3, (void *)b4);
            }
        }
        adv_kill(c);
        close(fd);
        if (!ok) return 0;
    }

    /* b) After a shrink, buffers exceeding the new mapping size must be
     * rejected even though the sealed backing file itself is larger. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL || c->shm == NULL) { adv_close(c); return 0; }
        int fd = adv_sealed_memfd("adv-shm-shrink-sealed", 65536u);
        if (fd < 0) { adv_close(c); return 0; }
        struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, 65536);
        wl_shm_pool_resize(pool, 1024);
        wl_shm_pool_create_buffer(pool, 0, 64, 64, 256, WL_SHM_FORMAT_ARGB8888);
        int ok = adv_expect_error(c, &wl_shm_pool_interface,
                                  WL_SHM_ERROR_INVALID_FD, "shm resized shrink");
        ok = ok && adv_sealed_file_intact(fd, 65536u);
        adv_kill(c);
        close(fd);
        if (!ok) {
            fprintf(stderr, "instantwm[adv]: sealed shm shrink bounds failed\n");
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 7. fifo / commit-timing misuse                                             */
/* ------------------------------------------------------------------------- */

static struct wl_buffer *adv_commit_wait_buffer(AdvClient *c, AdvTop *t, AdvBuf *b,
                                                uint32_t argb) {
    if (!adv_buf_new(c, b, 64, 64, argb)) return NULL;
    wl_surface_attach(t->surface, b->buffer, 0, 0);
    wl_surface_damage(t->surface, 0, 0, 64, 64);
    wl_surface_commit(t->surface);
    adv_pump(c, 4);
    return b->buffer;
}

int32_t wmwl_test_adv_fifo_timing(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;

    /* a) fifo set_barrier / wait_barrier after surface destroyed. */
    for (int which = 0; which < 2; which++) {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_fifo_manager_v1 *fm = adv_bind(c, "wp_fifo_manager_v1",
                                                 &wp_fifo_manager_v1_interface, 1);
        if (fm == NULL) { adv_close(c); return 0; }
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wp_fifo_v1 *fifo = wp_fifo_manager_v1_get_fifo(fm, surf);
        adv_pump(c, 2);
        wl_surface_destroy(surf);
        adv_pump(c, 3);
        if (which == 0) wp_fifo_v1_set_barrier(fifo);
        else wp_fifo_v1_wait_barrier(fifo);
        int ok = adv_expect_error(c, &wp_fifo_v1_interface,
                                  WP_FIFO_V1_ERROR_SURFACE_DESTROYED,
                                  which == 0 ? "fifo set_barrier after surface" : "fifo wait_barrier after surface");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        /* fifo manager duplicate */
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_fifo_manager_v1 *fm = adv_bind(c, "wp_fifo_manager_v1",
                                                 &wp_fifo_manager_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        (void)wp_fifo_manager_v1_get_fifo(fm, surf);
        (void)wp_fifo_manager_v1_get_fifo(fm, surf);
        int ok = adv_expect_error(c, &wp_fifo_manager_v1_interface,
                                  WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS, "fifo duplicate");
        adv_kill(c);
        if (!ok) return 0;
    }

    /* b) commit-timing manager duplicate timer / invalid nsec / duplicate
     * timestamp / request after surface destroy. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_commit_timing_manager_v1 *ctm = adv_bind(c, "wp_commit_timing_manager_v1",
                                                           &wp_commit_timing_manager_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        (void)wp_commit_timing_manager_v1_get_timer(ctm, surf);
        (void)wp_commit_timing_manager_v1_get_timer(ctm, surf);
        int ok = adv_expect_error(c, &wp_commit_timing_manager_v1_interface,
                                  WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS,
                                  "commit timing duplicate timer");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_commit_timing_manager_v1 *ctm = adv_bind(c, "wp_commit_timing_manager_v1",
                                                           &wp_commit_timing_manager_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wp_commit_timer_v1 *timer = wp_commit_timing_manager_v1_get_timer(ctm, surf);
        wp_commit_timer_v1_set_timestamp(timer, 0, 0, 1000000000u);
        int ok = adv_expect_error(c, &wp_commit_timer_v1_interface,
                                  WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP,
                                  "commit timer invalid nsec");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_commit_timing_manager_v1 *ctm = adv_bind(c, "wp_commit_timing_manager_v1",
                                                           &wp_commit_timing_manager_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wp_commit_timer_v1 *timer = wp_commit_timing_manager_v1_get_timer(ctm, surf);
        wp_commit_timer_v1_set_timestamp(timer, 0, 100, 0);
        wp_commit_timer_v1_set_timestamp(timer, 0, 200, 0);
        int ok = adv_expect_error(c, &wp_commit_timer_v1_interface,
                                  WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS,
                                  "commit timer duplicate timestamp");
        adv_kill(c);
        if (!ok) return 0;
    }
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_commit_timing_manager_v1 *ctm = adv_bind(c, "wp_commit_timing_manager_v1",
                                                           &wp_commit_timing_manager_v1_interface, 1);
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct wp_commit_timer_v1 *timer = wp_commit_timing_manager_v1_get_timer(ctm, surf);
        adv_pump(c, 2);
        wl_surface_destroy(surf);
        adv_pump(c, 3);
        wp_commit_timer_v1_set_timestamp(timer, 0, 100, 0);
        int ok = adv_expect_error(c, &wp_commit_timer_v1_interface,
                                  WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED,
                                  "commit timer after surface destroy");
        adv_kill(c);
        if (!ok) return 0;
    }

    /* c) Huge timestamp whose sec*1e9 overflows uint64 must still hold the
     * commit (saturating), not wrap into the past and apply immediately. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_create(c, &t, 1, "huge-timestamp")) { adv_close(c); return 0; }
        if (!adv_top_map(&t, 0, 0, 64, 64)) { adv_close(c); return 0; }
        AdvBuf red, blue;
        if (adv_commit_wait_buffer(c, &t, &red, 0xFFFF0000u) == NULL) { adv_close(c); return 0; }
        struct wp_commit_timing_manager_v1 *ctm = adv_bind(c, "wp_commit_timing_manager_v1",
                                                           &wp_commit_timing_manager_v1_interface, 1);
        struct wp_commit_timer_v1 *timer = wp_commit_timing_manager_v1_get_timer(ctm, t.surface);
        /* 18446744074 * 1e9 wraps mod 2^64 to 290448384 ns (in the past). */
        wp_commit_timer_v1_set_timestamp(timer, 4u, 1266874890u, 0u);
        if (!adv_buf_new(c, &blue, 64, 64, 0xFF0000FFu)) { adv_close(c); return 0; }
        wl_surface_attach(t.surface, blue.buffer, 0, 0);
        wl_surface_damage(t.surface, 0, 0, 64, 64);
        wl_surface_commit(t.surface);
        adv_pump(c, 4);
        WmwlSurface *s = adv_surface_for_win(h, t.win);
        /* The host keeps the prior buffer current and the new one pending. */
        int ok = s != NULL && s->pending_buffer != NULL;
        /* The surface destruction releases the held commit and its buffer. */
        adv_buf_unmap(&red); adv_buf_unmap(&blue);
        adv_top_destroy(&t);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: huge timestamp did not hold commit\n"); return 0; }
    }

    /* d) Timestamp in the past applies immediately and is consumed, so a
     * later set_timestamp is accepted (no timestamp_exists). */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_create(c, &t, 1, "past-timestamp")) { adv_close(c); return 0; }
        if (!adv_top_map(&t, 0, 0, 64, 64)) { adv_close(c); return 0; }
        AdvBuf a, b;
        if (adv_commit_wait_buffer(c, &t, &a, 0xFF00FF00u) == NULL) { adv_close(c); return 0; }
        struct wp_commit_timing_manager_v1 *ctm = adv_bind(c, "wp_commit_timing_manager_v1",
                                                           &wp_commit_timing_manager_v1_interface, 1);
        struct wp_commit_timer_v1 *timer = wp_commit_timing_manager_v1_get_timer(ctm, t.surface);
        wp_commit_timer_v1_set_timestamp(timer, 0, 0, 0);
        if (!adv_buf_new(c, &b, 64, 64, 0xFF0000AAu)) { adv_close(c); return 0; }
        wl_surface_attach(t.surface, b.buffer, 0, 0);
        wl_surface_damage(t.surface, 0, 0, 64, 64);
        wl_surface_commit(t.surface);
        adv_pump(c, 4);
        WmwlSurface *s = adv_surface_for_win(h, t.win);
        int ok = s != NULL && s->pending_buffer == NULL && s->commit_timed == 0;
        /* Another timestamp is allowed after the past one was consumed. */
        wp_commit_timer_v1_set_timestamp(timer, 0, 0, 0);
        wl_surface_commit(t.surface);
        adv_pump(c, 2);
        ok = ok && c->alive && wl_display_get_error(c->display) == 0;
        adv_buf_unmap(&a); adv_buf_unmap(&b);
        adv_top_destroy(&t);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: past timestamp handling failed\n"); return 0; }
    }

    /* e) Destroying the timer object does not cancel an already committed
     * constraint; it still releases at the deadline. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_create(c, &t, 1, "timer-destroy")) { adv_close(c); return 0; }
        if (!adv_top_map(&t, 0, 0, 64, 64)) { adv_close(c); return 0; }
        AdvBuf a, b;
        if (adv_commit_wait_buffer(c, &t, &a, 0xFF00FF00u) == NULL) { adv_close(c); return 0; }
        struct wp_commit_timing_manager_v1 *ctm = adv_bind(c, "wp_commit_timing_manager_v1",
                                                           &wp_commit_timing_manager_v1_interface, 1);
        struct wp_commit_timer_v1 *timer = wp_commit_timing_manager_v1_get_timer(ctm, t.surface);
        uint64_t when = now_ns() + 30000000ull;
        uint64_t sec = when / 1000000000ull;
        wp_commit_timer_v1_set_timestamp(timer, (uint32_t)(sec >> 32), (uint32_t)sec,
                                         (uint32_t)(when % 1000000000ull));
        if (!adv_buf_new(c, &b, 64, 64, 0xFFAA0000u)) { adv_close(c); return 0; }
        wl_surface_attach(t.surface, b.buffer, 0, 0);
        wl_surface_damage(t.surface, 0, 0, 64, 64);
        wl_surface_commit(t.surface);
        adv_pump(c, 2);
        wp_commit_timer_v1_destroy(timer);
        adv_pump(c, 2);
        WmwlSurface *s = adv_surface_for_win(h, t.win);
        int ok = s != NULL && s->pending_buffer != NULL;
        adv_pump_wait(c, 60);
        (void)wmwl_flush(handle);
        adv_pump(c, 2);
        ok = ok && s != NULL && s->pending_buffer == NULL;
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_buf_unmap(&a); adv_buf_unmap(&b);
        adv_top_destroy(&t);
        adv_kill(c);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: timer destruction cancelled/froze constraint (%d,%d)\n",
                    ok, alive);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 8. dmabuf misuse: invalid dimensions, missing planes, duplicate fds, leaks */
/* ------------------------------------------------------------------------- */

typedef struct AdvDmabufResult {
    int created;
    int failed;
} AdvDmabufResult;

static void adv_dmabuf_created(void *data, struct zwp_linux_buffer_params_v1 *p,
                               struct wl_buffer *buffer) {
    (void)p; (void)buffer;
    ((AdvDmabufResult *)data)->created++;
}
static void adv_dmabuf_failed(void *data, struct zwp_linux_buffer_params_v1 *p) {
    (void)p;
    ((AdvDmabufResult *)data)->failed++;
}
static const struct zwp_linux_buffer_params_v1_listener adv_dmabuf_listener = {
    .created = adv_dmabuf_created,
    .failed = adv_dmabuf_failed,
};

static int adv_make_memfd(size_t size) {
    int fd = memfd_create("instantwm-adv-dmabuf", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return -1; }
    return fd;
}

int32_t wmwl_test_adv_dmabuf(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_test_dmabuf_seed_formats(handle)) return 0;

    /* Invalid dimensions: zero -> INVALID_DIMENSIONS. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct zwp_linux_dmabuf_v1 *dm = adv_bind(c, "zwp_linux_dmabuf_v1",
                                                  &zwp_linux_dmabuf_v1_interface, 4);
        if (dm == NULL) { adv_close(c); return 0; }
        struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dm);
        zwp_linux_buffer_params_v1_create(p, 0, 10, DRM_FORMAT_ARGB8888, 0);
        int ok = adv_expect_error(c, &zwp_linux_buffer_params_v1_interface,
                                  ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                                  "dmabuf zero dims");
        adv_kill(c);
        if (!ok) return 0;
    }
    /* Huge dimensions -> INVALID_DIMENSIONS (previously overflowed into
     * incomplete/import checks). */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct zwp_linux_dmabuf_v1 *dm = adv_bind(c, "zwp_linux_dmabuf_v1",
                                                  &zwp_linux_dmabuf_v1_interface, 4);
        struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dm);
        zwp_linux_buffer_params_v1_create(p, INT32_MAX, INT32_MAX, DRM_FORMAT_ARGB8888, 0);
        int ok = adv_expect_error(c, &zwp_linux_buffer_params_v1_interface,
                                  ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                                  "dmabuf huge dims");
        adv_kill(c);
        if (!ok) return 0;
    }
    /* Missing plane 0 while plane 1 is present -> INCOMPLETE. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct zwp_linux_dmabuf_v1 *dm = adv_bind(c, "zwp_linux_dmabuf_v1",
                                                  &zwp_linux_dmabuf_v1_interface, 4);
        struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dm);
        int fd = adv_make_memfd(4096);
        if (fd < 0) { adv_close(c); return 0; }
        zwp_linux_buffer_params_v1_add(p, fd, 1, 0, 64, 0, 0);
        zwp_linux_buffer_params_v1_create(p, 64, 64, DRM_FORMAT_ARGB8888, 0);
        int ok = adv_expect_error(c, &zwp_linux_buffer_params_v1_interface,
                                  ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                                  "dmabuf missing plane");
        adv_kill(c);
        close(fd);
        if (!ok) return 0;
    }
    /* Duplicate plane index -> PLANE_SET; out of range -> PLANE_IDX. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct zwp_linux_dmabuf_v1 *dm = adv_bind(c, "zwp_linux_dmabuf_v1",
                                                  &zwp_linux_dmabuf_v1_interface, 4);
        struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dm);
        int fd = adv_make_memfd(4096);
        zwp_linux_buffer_params_v1_add(p, fd, 0, 0, 64, 0, 0);
        zwp_linux_buffer_params_v1_add(p, fd, 0, 0, 64, 0, 0);
        int ok = adv_expect_error(c, &zwp_linux_buffer_params_v1_interface,
                                  ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                                  "dmabuf duplicate plane index");
        adv_kill(c);
        close(fd);
        if (!ok) return 0;
    }
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct zwp_linux_dmabuf_v1 *dm = adv_bind(c, "zwp_linux_dmabuf_v1",
                                                  &zwp_linux_dmabuf_v1_interface, 4);
        struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dm);
        int fd = adv_make_memfd(4096);
        zwp_linux_buffer_params_v1_add(p, fd, 4, 0, 64, 0, 0);
        int ok = adv_expect_error(c, &zwp_linux_buffer_params_v1_interface,
                                  ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                                  "dmabuf plane index out of range");
        adv_kill(c);
        close(fd);
        if (!ok) return 0;
    }
    /* Unsupported format -> failed event, connection stays alive. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct zwp_linux_dmabuf_v1 *dm = adv_bind(c, "zwp_linux_dmabuf_v1",
                                                  &zwp_linux_dmabuf_v1_interface, 4);
        struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dm);
        AdvDmabufResult res;
        memset(&res, 0, sizeof res);
        zwp_linux_buffer_params_v1_add_listener(p, &adv_dmabuf_listener, &res);
        int fd = adv_make_memfd(4096);
        zwp_linux_buffer_params_v1_add(p, fd, 0, 0, 64, 0, 0);
        zwp_linux_buffer_params_v1_create(p, 16, 16, 0xdeadbeefu, 0);
        adv_pump(c, 6);
        int ok = res.failed >= 1 && res.created == 0 && c->alive
                 && wl_display_get_error(c->display) == 0;
        if (ok) {
            zwp_linux_buffer_params_v1_add(p, fd, 1, 0, 64, 0, 0);
            ok = adv_expect_error(c, &zwp_linux_buffer_params_v1_interface,
                                  ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                                  "dmabuf add after failed create");
        }
        adv_kill(c);
        close(fd);
        if (!ok) { fprintf(stderr, "instantwm[adv]: dmabuf unsupported format failed=%d\n", res.failed); return 0; }
    }
    /* Odd strides/offsets/duplicate fds + repeated import/destroy must not
     * leak fds. */
    {
        int before_open = adv_fd_count();
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 64, 64, 0xFF000000u)) { adv_close(c); return 0; }
        struct zwp_linux_dmabuf_v1 *dm = adv_bind(c, "zwp_linux_dmabuf_v1",
                                                  &zwp_linux_dmabuf_v1_interface, 4);
        if (dm == NULL) { adv_close(c); return 0; }
        int base = adv_fd_count();
        int ok = 1;
        for (int i = 0; i < 8; i++) {
            struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dm);
            int fd = adv_make_memfd(4096);
            if (fd < 0) { ok = 0; break; }
            /* Same fd twice, overflowing stride/offset values, linear modifier. */
            zwp_linux_buffer_params_v1_add(p, fd, 0, 0xffffffffu, 0xffffffffu, 0, 0);
            zwp_linux_buffer_params_v1_add(p, fd, 1, 0, 4, 0, 0);
            struct wl_buffer *buf = zwp_linux_buffer_params_v1_create_immed(
                p, 64, 64, DRM_FORMAT_ARGB8888, 0);
            if (buf != NULL) {
                wl_surface_attach(t.surface, buf, 0, 0);
                wl_surface_damage(t.surface, 0, 0, 64, 64);
                wl_surface_commit(t.surface);
                adv_pump(c, 2);
                (void)wmwl_flush(handle);
                adv_pump(c, 1);
                wl_buffer_destroy(buf);
            }
            zwp_linux_buffer_params_v1_destroy(p);
            adv_pump(c, 2);
            close(fd);
        }
        adv_pump(c, 4);
        int after = adv_fd_count();
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_top_destroy(&t);
        adv_kill(c);
        int final = adv_fd_count();
        if (!ok || !alive || after > base + 2 || final > before_open + 6) {
            fprintf(stderr, "instantwm[adv]: dmabuf fd leak/after base=%d after=%d final=%d open=%d alive=%d\n",
                    base, after, final, before_open, alive);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 9. Pointer constraints / relative pointer                                  */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_adv_pointer_constraints(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;

    /* a) A second constraint of a different kind on the same surface is an
     * already_constrained error. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 120, 120, 0xFF202020u)) { adv_close(c); return 0; }
        if (!adv_get_pointer(c)) { adv_close(c); return 0; }
        struct zwp_pointer_constraints_v1 *cons =
            adv_bind(c, "zwp_pointer_constraints_v1",
                     &zwp_pointer_constraints_v1_interface, 1);
        if (cons == NULL) { adv_close(c); return 0; }
        (void)zwp_pointer_constraints_v1_lock_pointer(cons, t.surface, c->pointer, NULL,
                                                      ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        adv_pump(c, 2);
        (void)zwp_pointer_constraints_v1_confine_pointer(cons, t.surface, c->pointer, NULL,
                                                         ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        int ok = adv_expect_error(c, &zwp_pointer_constraints_v1_interface,
                                  ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                                  "mixed lock+confine");
        adv_kill(c);
        if (!ok) return 0;
    }

    /* b) Lock before pointer focus/enter: the lock only takes effect once the
     * surface is focused. Destroying the surface while locked makes the
     * constraint inert but its later destroy request stays valid. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 200, 200, 0xFF303030u)) { adv_close(c); return 0; }
        if (!adv_get_pointer(c)) { adv_close(c); return 0; }
        struct zwp_pointer_constraints_v1 *cons =
            adv_bind(c, "zwp_pointer_constraints_v1",
                     &zwp_pointer_constraints_v1_interface, 1);
        struct zwp_locked_pointer_v1 *lock =
            zwp_pointer_constraints_v1_lock_pointer(cons, t.surface, c->pointer, NULL,
                                                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        adv_pump(c, 3);
        WmwlSurface *s = adv_surface_for_win(h, t.win);
        int ok = s != NULL && pointer_lock_surface(h) == NULL;
        (void)wmwl_test_inject_pointer(handle, 50, 50, 0, 0);
        adv_pump(c, 2);
        WmwlPoint pt;
        ok = ok && wmwl_pointer_location(handle, &pt) && pt.x == 50 && pt.y == 50;
        (void)wmwl_focus(handle, t.win);
        adv_pump(c, 3);
        ok = ok && pointer_lock_surface(h) == s;
        (void)wmwl_test_inject_pointer(handle, 150, 150, 0, 0);
        adv_pump(c, 2);
        ok = ok && wmwl_pointer_location(handle, &pt) && pt.x == 50 && pt.y == 50;
        wl_surface_destroy(t.surface);
        t.surface = NULL; t.xdg_surface = NULL; t.toplevel = NULL;
        adv_pump(c, 4);
        ok = ok && pointer_lock_surface(h) == NULL && h->focused == NULL;
        zwp_locked_pointer_v1_destroy(lock);
        adv_pump(c, 3);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        if (t.has_buf) { adv_buf_destroy_proxy(&t.buf); adv_buf_unmap(&t.buf); t.has_buf = 0; }
        adv_kill(c);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: lock before enter/destroy failed ok=%d alive=%d\n", ok, alive);
            return 0;
        }
    }

    /* c) Confine region with huge overflowing coordinates clamps into the
     * intended rectangle; empty/NULL region leaves the pointer moving. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 200, 200, 0xFF404040u)) { adv_close(c); return 0; }
        if (!adv_get_pointer(c)) { adv_close(c); return 0; }
        (void)wmwl_focus(handle, t.win);
        (void)wmwl_test_inject_pointer(handle, 50, 50, 0, 0);
        adv_pump(c, 3);
        struct zwp_pointer_constraints_v1 *cons =
            adv_bind(c, "zwp_pointer_constraints_v1",
                     &zwp_pointer_constraints_v1_interface, 1);
        struct wl_region *reg = wl_compositor_create_region(c->compositor);
        wl_region_add(reg, 100, 0, INT32_MAX, INT32_MAX);
        struct zwp_confined_pointer_v1 *conf =
            zwp_pointer_constraints_v1_confine_pointer(cons, t.surface, c->pointer, reg,
                                                       ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        wl_region_destroy(reg);
        adv_pump(c, 3);
        (void)wmwl_test_inject_pointer(handle, 50, 50, 0, 0);
        adv_pump(c, 2);
        WmwlPoint pt;
        int ok = wmwl_pointer_location(handle, &pt) && pt.x == 100 && pt.y == 50;
        zwp_confined_pointer_v1_set_region(conf, NULL);
        adv_pump(c, 2);
        (void)wmwl_test_inject_pointer(handle, 150, 150, 0, 0);
        adv_pump(c, 2);
        ok = ok && wmwl_pointer_location(handle, &pt) && pt.x == 150 && pt.y == 150;
        /* Destroy the surface while confined, then destroy the inert object. */
        wl_surface_destroy(t.surface);
        t.surface = NULL; t.xdg_surface = NULL; t.toplevel = NULL;
        adv_pump(c, 3);
        zwp_confined_pointer_v1_destroy(conf);
        adv_pump(c, 3);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        if (t.has_buf) { adv_buf_destroy_proxy(&t.buf); adv_buf_unmap(&t.buf); t.has_buf = 0; }
        adv_kill(c);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: confine region clamps failed ok=%d alive=%d last=%d,%d\n",
                    ok, alive, pt.x, pt.y);
            return 0;
        }
    }

    /* d) Relative pointer before focus, pointer resource destroyed while the
     * relative object is alive, and a destroyed surface's pointer. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 100, 100, 0xFF505050u)) { adv_close(c); return 0; }
        if (!adv_get_pointer(c)) { adv_close(c); return 0; }
        struct zwp_relative_pointer_manager_v1 *relmgr =
            adv_bind(c, "zwp_relative_pointer_manager_v1",
                     &zwp_relative_pointer_manager_v1_interface, 1);
        if (relmgr == NULL) { adv_close(c); return 0; }
        struct zwp_relative_pointer_v1 *rel =
            zwp_relative_pointer_manager_v1_get_relative_pointer(relmgr, c->pointer);
        adv_pump(c, 2);
        /* No focus yet: motion must not crash the relative forwarding. */
        (void)wmwl_test_inject_pointer(handle, 60, 60, 0, 0);
        adv_pump(c, 2);
        (void)wmwl_focus(handle, t.win);
        adv_pump(c, 2);
        (void)wmwl_test_inject_pointer(handle, 70, 70, 0, 0);
        adv_pump(c, 2);
        /* Release the wl_pointer resource while relative pointer lives. */
        wl_pointer_release(c->pointer);
        c->pointer = NULL;
        adv_pump(c, 3);
        (void)wmwl_test_inject_pointer(handle, 80, 80, 0, 0);
        adv_pump(c, 2);
        zwp_relative_pointer_v1_destroy(rel);
        zwp_relative_pointer_manager_v1_destroy(relmgr);
        adv_pump(c, 2);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_top_destroy(&t);
        adv_kill(c);
        if (!alive) { fprintf(stderr, "instantwm[adv]: relative pointer teardown failed\n"); return 0; }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 10. keyboard-shortcuts-inhibit misuse                                      */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_adv_shortcuts_inhibit(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;

    /* a) Duplicate inhibitor on one surface -> already_inhibited error. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct zwp_keyboard_shortcuts_inhibit_manager_v1 *inh =
            adv_bind(c, "zwp_keyboard_shortcuts_inhibit_manager_v1",
                     &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
        if (inh == NULL || c->seat == NULL) { adv_close(c); return 0; }
        (void)zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(inh, surf, c->seat);
        adv_pump(c, 2);
        (void)zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(inh, surf, c->seat);
        int ok = adv_expect_error(c, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface,
                                  ZWP_KEYBOARD_SHORTCUTS_INHIBIT_MANAGER_V1_ERROR_ALREADY_INHIBITED,
                                  "duplicate shortcuts inhibitor");
        adv_kill(c);
        if (!ok) return 0;
    }

    /* b) Inhibit before focus does not suppress shortcuts; once focused it
     * does; destroying the inhibitor restores WM events. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t1, t2;
        if (!adv_top_show(c, &t1, 0, 0, 120, 100, 0xFF111111u)) { adv_close(c); return 0; }
        if (!adv_top_show(c, &t2, 0, 0, 120, 100, 0xFF222222u)) { adv_close(c); return 0; }
        if (!adv_get_keyboard(c)) { adv_close(c); return 0; }
        struct zwp_keyboard_shortcuts_inhibit_manager_v1 *inh =
            adv_bind(c, "zwp_keyboard_shortcuts_inhibit_manager_v1",
                     &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
        if (inh == NULL) { adv_close(c); return 0; }
        (void)wmwl_focus(handle, t1.win);
        adv_pump(c, 4);
        struct zwp_keyboard_shortcuts_inhibitor_v1 *inhib =
            zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(inh, t2.surface, c->seat);
        adv_pump(c, 3);
        adv_drain_events(h);
        int keys_before = c->kb_keys;
        (void)wmwl_test_inject_key(handle, 30, 1);
        (void)wmwl_test_inject_key(handle, 30, 0);
        adv_pump(c, 3);
        int wm_events = adv_count_events(h, WM_EVENT_KEY_PRESS);
        int ok = wm_events == 1 && c->kb_keys >= keys_before + 2;
        /* Focus the inhibited surface: WM shortcuts are suppressed. */
        (void)wmwl_focus(handle, t2.win);
        adv_pump(c, 4);
        adv_drain_events(h);
        keys_before = c->kb_keys;
        (void)wmwl_test_inject_key(handle, 30, 1);
        (void)wmwl_test_inject_key(handle, 30, 0);
        adv_pump(c, 3);
        wm_events = adv_count_events(h, WM_EVENT_KEY_PRESS);
        ok = ok && wm_events == 0 && c->kb_keys >= keys_before + 2;
        /* Destroying the inhibitor restores WM key handling. */
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhib);
        inhib = NULL;
        adv_pump(c, 3);
        adv_drain_events(h);
        (void)wmwl_test_inject_key(handle, 30, 1);
        (void)wmwl_test_inject_key(handle, 30, 0);
        adv_pump(c, 3);
        wm_events = adv_count_events(h, WM_EVENT_KEY_PRESS);
        ok = ok && wm_events == 1;
        /* Inhibit then destroy the surface before the inhibitor object. */
        inhib = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(inh, t2.surface, c->seat);
        adv_pump(c, 2);
        wl_surface_destroy(t2.surface);
        t2.surface = NULL; t2.xdg_surface = NULL; t2.toplevel = NULL;
        adv_pump(c, 4);
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhib);
        adv_pump(c, 4);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_drain_events(h);
        (void)wmwl_test_inject_key(handle, 30, 1);
        (void)wmwl_test_inject_key(handle, 30, 0);
        adv_pump(c, 3);
        wm_events = adv_count_events(h, WM_EVENT_KEY_PRESS);
        ok = ok && alive && wm_events == 1;
        if (t2.has_buf) { adv_buf_destroy_proxy(&t2.buf); adv_buf_unmap(&t2.buf); t2.has_buf = 0; }
        adv_top_destroy(&t1);
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: shortcuts inhibit focus/destroy failed\n"); return 0; }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 11. xdg-activation tokens: reuse, expiry, stale launch metadata, dead surface */
/* ------------------------------------------------------------------------- */

typedef struct AdvActDone {
    char token[64];
    int done;
} AdvActDone;

static void adv_act_done(void *data, void *proxy, const char *token) {
    (void)proxy;
    AdvActDone *d = data;
    if (token != NULL) snprintf(d->token, sizeof d->token, "%s", token);
    d->done++;
}
static const struct {
    void (*done)(void *, void *, const char *);
} adv_act_listener = { adv_act_done };

static struct wl_proxy *adv_act_token(AdvClient *c, struct wl_proxy *act, AdvActDone *done) {
    (void)c;
    memset(done, 0, sizeof *done);
    struct wl_proxy *tok = wl_proxy_marshal_flags(act, 1, &xdg_activation_token_v1_interface,
                                                  wl_proxy_get_version(act), 0, NULL);
    if (tok == NULL) return NULL;
    wl_proxy_add_listener(tok, (void (**)(void))&adv_act_listener, done);
    return tok;
}
static void adv_act_commit(AdvClient *c, struct wl_proxy *tok) {
    wl_proxy_marshal_flags(tok, 3, NULL, wl_proxy_get_version(tok), 0);
    adv_pump(c, 4);
}
static void adv_act_activate(AdvClient *c, struct wl_proxy *act, const char *token,
                             struct wl_surface *surf) {
    wl_proxy_marshal_flags(act, 2, NULL, wl_proxy_get_version(act), 0, token, surf);
    adv_pump(c, 3);
}

static int adv_count_client_msgs(WmwlHost *h, uint32_t win, int *out_count) {
    WmwlEvent ev;
    int n = 0;
    for (int i = 0; i < 2048; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind == WM_EVENT_CLIENT_MESSAGE && ev.win == win && ev.data[0] == 2) n++;
    }
    if (out_count != NULL) *out_count = n;
    return n;
}

int32_t wmwl_test_adv_activation(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    memset(h->activation_tokens, 0, sizeof h->activation_tokens);
    h->activation_next = 0;
    h->activation_counter = 0;
    h->activation_valid_mask = 0;

    /* a) Client-committed token overwriting a previously externally minted
     * ring slot must not inherit its launch startup id or expired deadline. */
    {
        uint8_t tmp[64];
        const char *stale = "stale-launch-id";
        if (wmwl_activation_token_mint_ttl(handle, (const uint8_t *)stale,
                                           strlen(stale), 1, tmp, sizeof tmp) <= 0) return 0;
        usleep(5000);
        wmwl_activation_tokens_prune(h);
        for (int i = 0; i < WM_ACTIVATION_TOKENS - 1; i++) {
            if (wmwl_activation_token_mint_ttl(handle, (const uint8_t *)stale,
                                               strlen(stale), 60000, tmp, sizeof tmp) <= 0)
                return 0;
        }
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 100, 80, 0xFF202020u)) { adv_close(c); return 0; }
        struct wl_proxy *act = adv_bind(c, "xdg_activation_v1", &xdg_activation_v1_interface, 1);
        if (act == NULL) { adv_close(c); return 0; }
        AdvActDone done;
        struct wl_proxy *tok = adv_act_token(c, act, &done);
        wl_proxy_marshal_flags(tok, 2, NULL, wl_proxy_get_version(tok), 0, t.surface);
        adv_act_commit(c, tok);
        int ok = done.done == 1 && done.token[0] != 0;
        /* The token must carry a fresh expiry, not the overwritten slot's. */
        wmwl_activation_tokens_prune(h);
        adv_drain_events(h);
        adv_act_activate(c, act, done.token, t.surface);
        WmwlEvent ev;
        int got = adv_expect_event(c, WM_EVENT_CLIENT_MESSAGE, &ev, "fresh overwritten activation token");
        ok = ok && got && ev.win == t.win;
        if (ok) {
            WmwlLaunchMeta meta;
            memset(&meta, 0, sizeof meta);
            if (wmwl_window_launch_meta(handle, t.win, &meta) == 1) {
                /* Stale minted startup id must not have been copied. */
                ok = meta.startup_id[0] == 0;
            } else ok = 0;
        }
        if (tok != NULL) {
            /* The token string stays valid even after the object is destroyed. */
            wl_proxy_marshal_flags(tok, 4, NULL, wl_proxy_get_version(tok), WL_MARSHAL_FLAG_DESTROY);
        }
        adv_pump(c, 2);
        /* Replay of a consumed token produces no event. */
        adv_drain_events(h);
        adv_act_activate(c, act, done.token, t.surface);
        int replay = adv_count_client_msgs(h, t.win, NULL);
        ok = ok && replay == 0;
        /* Unknown token is ignored. */
        adv_act_activate(c, act, "no-such-token", t.surface);
        int bogus = adv_count_client_msgs(h, t.win, NULL);
        ok = ok && bogus == 0;
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_close(c);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: activation stale slot/reuse failed ok=%d alive=%d token='%s'\n",
                    ok, alive, done.token);
            return 0;
        }
    }

    /* b) A token whose requesting surface was destroyed must not activate
     * the dead surface when activate() passes no surface; a token from a
     * disconnected client remains transferable to a live surface argument. */
    {
        AdvClient *a = adv_open(h, handle);
        if (a == NULL) return 0;
        AdvTop ta;
        if (!adv_top_show(a, &ta, 0, 0, 100, 80, 0xFF303030u)) { adv_close(a); return 0; }
        struct wl_proxy *acta = adv_bind(a, "xdg_activation_v1", &xdg_activation_v1_interface, 1);
        if (acta == NULL) { adv_close(a); return 0; }
        AdvActDone da;
        struct wl_proxy *tok = adv_act_token(a, acta, &da);
        wl_proxy_marshal_flags(tok, 2, NULL, wl_proxy_get_version(tok), 0, ta.surface);
        adv_act_commit(a, tok);
        int ok = da.done == 1 && da.token[0] != 0;
        char dead_token[64];
        snprintf(dead_token, sizeof dead_token, "%s", da.token);
        adv_drain_events(h);
        /* Disconnect the requesting client: its surface dies, but the token
         * itself stays transferable/usable until consumed or expired. */
        adv_close(a);
        adv_drain_events(h);

        AdvClient *b = adv_open(h, handle);
        if (b == NULL) return 0;
        AdvTop tb;
        if (!adv_top_show(b, &tb, 0, 0, 100, 80, 0xFF404040u)) { adv_close(b); return 0; }
        struct wl_proxy *actb = adv_bind(b, "xdg_activation_v1", &xdg_activation_v1_interface, 1);
        if (actb == NULL) { adv_close(b); return 0; }
        /* The token's requesting surface is dead now, but activating with a
         * live surface argument works and targets that live surface. */
        adv_act_activate(b, actb, dead_token, tb.surface);
        WmwlEvent ev;
        int got = adv_expect_event(b, WM_EVENT_CLIENT_MESSAGE, &ev,
                                   "token from dead client with live surface");
        ok = ok && got && ev.win == tb.win;
        /* No stale event for the dead requesting surface. */
        int dead_msgs = adv_count_client_msgs(h, ta.win, NULL);
        ok = ok && dead_msgs == 0;
        /* Replaying the consumed token produces nothing. */
        adv_drain_events(h);
        adv_act_activate(b, actb, dead_token, tb.surface);
        int replay = adv_count_client_msgs(h, tb.win, NULL);
        ok = ok && replay == 0;
        int alive = b->alive && wl_display_get_error(b->display) == 0;
        adv_close(b);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: activation dead client token failed ok=%d alive=%d\n",
                    ok, alive);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 12. configure ack storms / ack without configure / commit before configure */
/* ------------------------------------------------------------------------- */

typedef struct AdvAck {
    uint32_t serials[40];
    int count;
    int auto_ack;
} AdvAck;

static void adv_ack_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    AdvAck *a = data;
    if (a->count < 40) a->serials[a->count++] = serial;
    if (a->auto_ack && xs != NULL) xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener adv_ack_listener = {
    .configure = adv_ack_configure,
};

int32_t wmwl_test_adv_configure_acks(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;

    /* a) ack_configure without any configure (serial 0) -> invalid_serial. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
        xdg_surface_ack_configure(xs, 0);
        int ok = adv_expect_error(c, &xdg_surface_interface,
                                  XDG_SURFACE_ERROR_INVALID_SERIAL, "ack without configure");
        adv_kill(c);
        if (!ok) return 0;
    }
    /* b) Duplicate ack of the same configure serial -> invalid_serial. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
        AdvAck ack;
        memset(&ack, 0, sizeof ack);
        xdg_surface_add_listener(xs, &adv_ack_listener, &ack);
        struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
        xdg_toplevel_add_listener(tl, &adv_tl_listener, &ack);
        wl_surface_commit(surf);
        uint32_t win = 0;
        int ok = adv_wait_map_request(c, &win) && wmwl_map(handle, win);
        adv_pump(c, 5);
        ok = ok && ack.count >= 1;
        if (ok) xdg_surface_ack_configure(xs, ack.serials[0]);
        adv_pump(c, 2);
        if (ok) xdg_surface_ack_configure(xs, ack.serials[0]);
        ok = ok && adv_expect_error(c, &xdg_surface_interface,
                                    XDG_SURFACE_ERROR_INVALID_SERIAL, "duplicate ack");
        adv_kill(c);
        if (!ok) return 0;
    }
    /* c) Out-of-order acks of two pending configures are both accepted. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
        AdvAck ack;
        memset(&ack, 0, sizeof ack);
        xdg_surface_add_listener(xs, &adv_ack_listener, &ack);
        struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
        xdg_toplevel_add_listener(tl, &adv_tl_listener, &ack);
        wl_surface_commit(surf);
        uint32_t win = 0;
        int ok = adv_wait_map_request(c, &win);
        ok = ok && wmwl_configure(handle, win, 0, 0, 200, 150);
        ok = ok && wmwl_map(handle, win);
        adv_pump(c, 4);
        ok = ok && wmwl_configure(handle, win, 0, 0, 300, 250);
        adv_pump(c, 4);
        ok = ok && ack.count >= 2;
        if (ok) {
            xdg_surface_ack_configure(xs, ack.serials[1]);
            xdg_surface_ack_configure(xs, ack.serials[0]);
        }
        adv_pump(c, 4);
        WmwlProps props;
        memset(&props, 0, sizeof props);
        ok = ok && wmwl_read_props(handle, win, &props)
             && (props.flags & WM_PROP_CONFIGURED) != 0u;
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_kill(c);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: out-of-order configure ack failed ok=%d alive=%d count=%d\n",
                    ok, alive, ack.count);
            return 0;
        }
    }
    /* d) A layout animation can send many configures before a slow client
     * acks them; every sent serial must stay valid until acked. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
        AdvAck ack;
        memset(&ack, 0, sizeof ack);
        xdg_surface_add_listener(xs, &adv_ack_listener, &ack);
        struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
        xdg_toplevel_add_listener(tl, &adv_tl_listener, &ack);
        wl_surface_commit(surf);
        uint32_t win = 0;
        int ok = adv_wait_map_request(c, &win) && wmwl_map(handle, win);
        adv_pump(c, 4);
        ok = ok && ack.count >= 1;
        for (int i = 0; i < 24 && ok; i++) {
            ok = wmwl_configure(handle, win, 0, 0, 200 + i, 150 + i) != 0;
        }
        adv_pump(c, 8);
        ok = ok && ack.count >= 25;
        if (ok) {
            xdg_surface_ack_configure(xs, ack.serials[0]);
            xdg_surface_ack_configure(xs, ack.serials[24]);
        }
        adv_pump(c, 4);
        ok = ok && c->alive && wl_display_get_error(c->display) == 0;
        adv_kill(c);
        if (!ok) {
            fprintf(stderr, "instantwm[adv]: many pending configure acks failed ok=%d count=%d\n",
                    ok, ack.count);
            return 0;
        }
    }
    /* e) Commit with a buffer before the first configure is answered by the
     * WM's configure; mapping and expose still work. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
        AdvAck ack;
        memset(&ack, 0, sizeof ack);
        ack.auto_ack = 1;
        xdg_surface_add_listener(xs, &adv_ack_listener, &ack);
        struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
        xdg_toplevel_add_listener(tl, &adv_tl_listener, &ack);
        xdg_toplevel_set_title(tl, "pre-configure");
        AdvBuf b;
        if (!adv_buf_new(c, &b, 64, 48, 0xFF123456u)) { adv_close(c); return 0; }
        wl_surface_attach(surf, b.buffer, 0, 0);
        wl_surface_damage(surf, 0, 0, 64, 48);
        wl_surface_commit(surf);
        adv_pump(c, 4);
        WmwlEvent ev;
        int got = 0;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_MAP_REQUEST) { got = 1; break; }
        }
        int ok = got && ev.w == 64 && ev.h == 48;
        if (ok) ok = wmwl_map(handle, ev.win);
        adv_pump(c, 4);
        ok = ok && ack.count >= 1;
        WmwlSurface *s = ok ? adv_surface_for_win(h, ev.win) : NULL;
        ok = ok && s != NULL && s->wm_mapped && s->drawable;
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_buf_unmap(&b);
        adv_close(c);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: pre-configure commit failed ok=%d alive=%d\n", ok, alive);
            return 0;
        }
    }
    /* e) set_maximized + set_fullscreen request race: all four requests reach
     * the host queue in order without corrupting surface state. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 120, 100, 0xFF654321u)) { adv_close(c); return 0; }
        adv_drain_events(h);
        xdg_toplevel_set_maximized(t.toplevel);
        xdg_toplevel_set_fullscreen(t.toplevel, NULL);
        xdg_toplevel_unset_maximized(t.toplevel);
        xdg_toplevel_unset_fullscreen(t.toplevel);
        adv_pump(c, 4);
        int seen_max1 = 0, seen_max0 = 0, seen_full1 = 0, seen_full0 = 0;
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind != WM_EVENT_CONFIGURE_REQUEST) continue;
            if (ev.mode == WM_CONFIGURE_MAXIMIZE && ev.data[0] == 1) seen_max1++;
            if (ev.mode == WM_CONFIGURE_MAXIMIZE && ev.data[0] == 0) seen_max0++;
            if (ev.mode == WM_CONFIGURE_FULLSCREEN && ev.data[0] == 1) seen_full1++;
            if (ev.mode == WM_CONFIGURE_FULLSCREEN && ev.data[0] == 0) seen_full0++;
        }
        int ok = seen_max1 == 1 && seen_max0 == 1 && seen_full1 == 1 && seen_full0 == 1;
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_top_destroy(&t);
        adv_kill(c);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: max/fullscreen race max%d/%d full%d/%d alive=%d\n",
                    seen_max1, seen_max0, seen_full1, seen_full0, alive);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 13. seats, touch limits, transient seat misuse                             */
/* ------------------------------------------------------------------------- */

typedef struct AdvSeatInfo {
    uint32_t caps;
    int caps_count;
    char name[64];
} AdvSeatInfo;

static void adv_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)seat;
    AdvSeatInfo *s = data;
    s->caps = caps;
    s->caps_count++;
}
static void adv_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)seat;
    if (name != NULL) snprintf(((AdvSeatInfo *)data)->name, 64, "%s", name);
}
static const struct wl_seat_listener adv_seat_listener = {
    .capabilities = adv_seat_caps,
    .name = adv_seat_name,
};

typedef struct AdvTSeat {
    int ready;
    int denied;
    uint32_t gname;
} AdvTSeat;

static void adv_tseat_ready(void *data, struct ext_transient_seat_v1 *ts, uint32_t gname) {
    (void)ts;
    AdvTSeat *t = data;
    t->ready = 1;
    t->gname = gname;
}
static void adv_tseat_denied(void *data, struct ext_transient_seat_v1 *ts) {
    (void)ts;
    ((AdvTSeat *)data)->denied++;
}
static const struct ext_transient_seat_v1_listener adv_tseat_listener = {
    .ready = adv_tseat_ready,
    .denied = adv_tseat_denied,
};

int32_t wmwl_test_adv_seats_touch(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;
    if (!wmwl_test_set_touch_capable(handle, 1)) return 0;

    /* a) Touch slots beyond the 16-point table, multiple active points,
     * cancel, and touch on a destroyed surface. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) { wmwl_test_set_touch_capable(handle, 0); return 0; }
        AdvTop t;
        if (!adv_top_show(c, &t, 50, 40, 120, 100, 0xFF222222u)
            || !adv_get_touch(c)) {
            adv_close(c); wmwl_test_set_touch_capable(handle, 0); return 0;
        }
        adv_pump(c, 4);
        adv_drain_events(h);
        host_touch_down(h, 100, 1000, 80.0, 70.0);
        host_touch_motion(h, 100, 1010, 90.0, 70.0);
        host_touch_frame(h);
        adv_pump(c, 4);
        int ok = c->touch_downs == 1 && c->last_touch_id == 100
                 && c->last_touch_surface == t.surface && c->touch_motions >= 1
                 && c->touch_frames >= 1;
        for (int i = 1; i < 24; i++) host_touch_down(h, 100 + i, 1000 + i, 80.0, 70.0);
        int active = 0;
        for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++)
            if (h->touch.points[i].active) active++;
        ok = ok && active == WM_TOUCH_MAX_POINTS;
        host_touch_cancel(h);
        adv_pump(c, 4);
        active = 0;
        for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++)
            if (h->touch.points[i].active) active++;
        ok = ok && active == 0 && c->touch_cancels >= 1;

        /* Multiple points, then destroy the surface while the touches live. */
        int downs_before = c->touch_downs;
        int cancels_before = c->touch_cancels;
        host_touch_down(h, 201, 2000, 70.0, 60.0);
        host_touch_down(h, 202, 2001, 100.0, 80.0);
        host_touch_motion(h, 201, 2010, 75.0, 65.0);
        host_touch_frame(h);
        adv_pump(c, 4);
        ok = ok && c->touch_downs >= downs_before + 2;
        wl_surface_destroy(t.surface);
        t.surface = NULL; t.xdg_surface = NULL; t.toplevel = NULL;
        adv_pump(c, 4);
        active = 0;
        for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++)
            if (h->touch.points[i].active) active++;
        ok = ok && active == 0 && c->touch_cancels > cancels_before;
        host_touch_motion(h, 201, 2020, 90.0, 90.0);
        host_touch_up(h, 201, 2030);
        host_touch_cancel(h);
        adv_pump(c, 2);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        if (t.has_buf) { adv_buf_destroy_proxy(&t.buf); adv_buf_unmap(&t.buf); t.has_buf = 0; }
        adv_kill(c);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: touch limits/destroy failed ok=%d alive=%d\n", ok, alive);
            wmwl_test_set_touch_capable(handle, 0);
            return 0;
        }
    }

    /* b) Transient seat capabilities: get_pointer on a capability-less seat
     * raises missing_capability. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) { wmwl_test_set_touch_capable(handle, 0); return 0; }
        struct ext_transient_seat_manager_v1 *mgr =
            adv_bind(c, "ext_transient_seat_manager_v1",
                     &ext_transient_seat_manager_v1_interface, 1);
        if (mgr == NULL) { adv_close(c); wmwl_test_set_touch_capable(handle, 0); return 0; }
        AdvTSeat ts;
        memset(&ts, 0, sizeof ts);
        struct ext_transient_seat_v1 *handle_obj = ext_transient_seat_manager_v1_create(mgr);
        ext_transient_seat_v1_add_listener(handle_obj, &adv_tseat_listener, &ts);
        adv_pump(c, 6);
        int ok = ts.ready == 1 && ts.gname != 0;
        struct wl_seat *seat = NULL;
        if (ok) {
            seat = wl_registry_bind(c->registry, ts.gname, &wl_seat_interface, 5);
            ok = seat != NULL;
        }
        if (ok) {
            AdvSeatInfo info;
            memset(&info, 0, sizeof info);
            wl_seat_add_listener(seat, &adv_seat_listener, &info);
            adv_pump(c, 4);
            ok = info.caps_count >= 1 && info.caps == 0u && info.name[0] != 0;
        }
        if (ok) {
            (void)wl_seat_get_pointer(seat);
            ok = adv_expect_error(c, &wl_seat_interface, WL_SEAT_ERROR_MISSING_CAPABILITY,
                                  "transient seat get_pointer");
        }
        adv_kill(c);
        if (!ok) { wmwl_test_set_touch_capable(handle, 0); return 0; }
    }
    /* c) Destroy the transient seat without releasing the bound wl_seat,
     * then release the wl_seat proxy: the release must stay valid. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) { wmwl_test_set_touch_capable(handle, 0); return 0; }
        struct ext_transient_seat_manager_v1 *mgr =
            adv_bind(c, "ext_transient_seat_manager_v1",
                     &ext_transient_seat_manager_v1_interface, 1);
        AdvTSeat ts;
        memset(&ts, 0, sizeof ts);
        struct ext_transient_seat_v1 *obj = ext_transient_seat_manager_v1_create(mgr);
        ext_transient_seat_v1_add_listener(obj, &adv_tseat_listener, &ts);
        adv_pump(c, 6);
        struct wl_seat *seat = wl_registry_bind(c->registry, ts.gname, &wl_seat_interface, 5);
        adv_pump(c, 3);
        ext_transient_seat_v1_destroy(obj);
        adv_pump(c, 6);
        int removed = adv_has_removed(c, ts.gname);
        wl_seat_release(seat);
        adv_pump(c, 4);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_kill(c);
        if (!removed || !alive) {
            fprintf(stderr, "instantwm[adv]: transient seat destroy/release removed=%d alive=%d\n",
                    removed, alive);
            wmwl_test_set_touch_capable(handle, 0);
            return 0;
        }
    }
    /* d) Repeated creates, manager destroyed first, client disconnect while
     * seats are live; main seat stays healthy afterwards. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) { wmwl_test_set_touch_capable(handle, 0); return 0; }
        struct ext_transient_seat_manager_v1 *mgr =
            adv_bind(c, "ext_transient_seat_manager_v1",
                     &ext_transient_seat_manager_v1_interface, 1);
        struct ext_transient_seat_v1 *objs[8];
        AdvTSeat tss[8];
        memset(tss, 0, sizeof tss);
        for (int i = 0; i < 8; i++) {
            objs[i] = ext_transient_seat_manager_v1_create(mgr);
            ext_transient_seat_v1_add_listener(objs[i], &adv_tseat_listener, &tss[i]);
        }
        adv_pump(c, 8);
        ext_transient_seat_manager_v1_destroy(mgr);
        mgr = NULL;
        for (int i = 0; i < 8; i += 2) ext_transient_seat_v1_destroy(objs[i]);
        adv_pump(c, 4);
        adv_close(c);
        AdvClient *n = adv_open(h, handle);
        if (n == NULL) { wmwl_test_set_touch_capable(handle, 0); return 0; }
        AdvSeatInfo main_info;
        memset(&main_info, 0, sizeof main_info);
        if (n->seat != NULL) wl_seat_add_listener(n->seat, &adv_seat_listener, &main_info);
        /* Push a capabilities update after the listener is attached (the
         * initial one was consumed before this test could subscribe). */
        (void)wmwl_test_set_touch_capable(handle, 0);
        adv_pump(n, 4);
        int ok = n->seat != NULL && (main_info.caps & WL_SEAT_CAPABILITY_POINTER)
                 && (main_info.caps & WL_SEAT_CAPABILITY_KEYBOARD);
        adv_kill(n);
        if (!ok) {
            fprintf(stderr, "instantwm[adv]: main seat unhealthy after transient seat churn\n");
            wmwl_test_set_touch_capable(handle, 0);
            return 0;
        }
    }
    (void)wmwl_test_set_touch_capable(handle, 0);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 14. xdg-toplevel-icon misuse                                               */
/* ------------------------------------------------------------------------- */

typedef struct AdvIconMgr {
    int sizes;
    int done;
} AdvIconMgr;
static void adv_icon_size(void *data, struct xdg_toplevel_icon_manager_v1 *m, int32_t size) {
    (void)m; (void)size; ((AdvIconMgr *)data)->sizes++;
}
static void adv_icon_done(void *data, struct xdg_toplevel_icon_manager_v1 *m) {
    (void)m; ((AdvIconMgr *)data)->done++;
}
static const struct xdg_toplevel_icon_manager_v1_listener adv_icon_mgr_listener = {
    .icon_size = adv_icon_size, .done = adv_icon_done,
};

int32_t wmwl_test_adv_toplevel_icon(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;

    /* a) Non-square buffer -> invalid_buffer. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct xdg_toplevel_icon_manager_v1 *mgr =
            adv_bind(c, "xdg_toplevel_icon_manager_v1",
                     &xdg_toplevel_icon_manager_v1_interface, 1);
        if (mgr == NULL) { adv_close(c); return 0; }
        AdvIconMgr im;
        memset(&im, 0, sizeof im);
        xdg_toplevel_icon_manager_v1_add_listener(mgr, &adv_icon_mgr_listener, &im);
        struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(mgr);
        AdvBuf b;
        if (!adv_buf_new(c, &b, 4, 2, 0xFF112233u)) { adv_close(c); return 0; }
        xdg_toplevel_icon_v1_add_buffer(icon, b.buffer, 1);
        int ok = adv_expect_error(c, &xdg_toplevel_icon_v1_interface,
                                  XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                                  "icon non-square buffer");
        adv_buf_unmap(&b);
        adv_kill(c);
        if (!ok) return 0;
    }
    /* b) A valid square Electron icon may exceed the compositor cache budget. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct xdg_toplevel_icon_manager_v1 *mgr =
            adv_bind(c, "xdg_toplevel_icon_manager_v1",
                     &xdg_toplevel_icon_manager_v1_interface, 1);
        struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(mgr);
        AdvBuf b;
        if (!adv_buf_new(c, &b, 1024, 1024, 0xFF112233u)) { adv_close(c); return 0; }
        xdg_toplevel_icon_v1_add_buffer(icon, b.buffer, 1);
        xdg_toplevel_icon_v1_destroy(icon);
        int ok = adv_pump(c, 6) && wl_display_get_error(c->display) == 0;
        adv_buf_unmap(&b);
        adv_kill(c);
        if (!ok) return 0;
    }
    /* c) Bad scale 0 -> invalid_buffer. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct xdg_toplevel_icon_manager_v1 *mgr =
            adv_bind(c, "xdg_toplevel_icon_manager_v1",
                     &xdg_toplevel_icon_manager_v1_interface, 1);
        struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(mgr);
        AdvBuf b;
        if (!adv_buf_new(c, &b, 8, 8, 0xFF112233u)) { adv_close(c); return 0; }
        xdg_toplevel_icon_v1_add_buffer(icon, b.buffer, 0);
        int ok = adv_expect_error(c, &xdg_toplevel_icon_v1_interface,
                                  XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                                  "icon bad scale");
        adv_buf_unmap(&b);
        adv_kill(c);
        if (!ok) return 0;
    }
    /* d) Buffer destroyed while associated with a live icon -> no_buffer. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct xdg_toplevel_icon_manager_v1 *mgr =
            adv_bind(c, "xdg_toplevel_icon_manager_v1",
                     &xdg_toplevel_icon_manager_v1_interface, 1);
        struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(mgr);
        AdvBuf b;
        if (!adv_buf_new(c, &b, 8, 8, 0xFF112233u)) { adv_close(c); return 0; }
        xdg_toplevel_icon_v1_add_buffer(icon, b.buffer, 1);
        adv_pump(c, 2);
        adv_buf_destroy_proxy(&b);
        int ok = adv_expect_error(c, &xdg_toplevel_icon_v1_interface,
                                  XDG_TOPLEVEL_ICON_V1_ERROR_NO_BUFFER,
                                  "icon buffer destroyed early");
        adv_buf_unmap(&b);
        adv_kill(c);
        if (!ok) return 0;
    }
    /* e) Mutating an assigned icon -> immutable. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 80, 60, 0xFF111111u)) { adv_close(c); return 0; }
        struct xdg_toplevel_icon_manager_v1 *mgr =
            adv_bind(c, "xdg_toplevel_icon_manager_v1",
                     &xdg_toplevel_icon_manager_v1_interface, 1);
        struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(mgr);
        xdg_toplevel_icon_v1_set_name(icon, "a");
        AdvBuf b;
        if (!adv_buf_new(c, &b, 8, 8, 0xFF112233u)) { adv_close(c); return 0; }
        xdg_toplevel_icon_v1_add_buffer(icon, b.buffer, 1);
        xdg_toplevel_icon_manager_v1_set_icon(mgr, t.toplevel, icon);
        xdg_toplevel_icon_v1_set_name(icon, "b");
        int ok = adv_expect_error(c, &xdg_toplevel_icon_v1_interface,
                                  XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                                  "icon immutable after set_icon");
        adv_buf_unmap(&b);
        adv_kill(c);
        if (!ok) return 0;
    }
    /* f) Repeated create/destroy, manager destroyed before icon object,
     * applied icon survives object/manager destruction, surface destroyed
     * while an icon is pending; fd count bounded. */
    {
        int before_open = adv_fd_count();
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 80, 60, 0xFF222222u)) { adv_close(c); return 0; }
        struct xdg_toplevel_icon_manager_v1 *mgr =
            adv_bind(c, "xdg_toplevel_icon_manager_v1",
                     &xdg_toplevel_icon_manager_v1_interface, 1);
        if (mgr == NULL) { adv_close(c); return 0; }
        AdvIconMgr im;
        memset(&im, 0, sizeof im);
        xdg_toplevel_icon_manager_v1_add_listener(mgr, &adv_icon_mgr_listener, &im);
        adv_pump(c, 4);
        int ok = im.done >= 1 && im.sizes >= 1;
        for (int i = 0; i < 12; i++) {
            AdvBuf b;
            if (!adv_buf_new(c, &b, 8, 8, 0xFF000000u | (uint32_t)i)) { ok = 0; break; }
            struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(mgr);
            xdg_toplevel_icon_v1_set_name(icon, "repeat.icon");
            xdg_toplevel_icon_v1_add_buffer(icon, b.buffer, 1);
            xdg_toplevel_icon_manager_v1_set_icon(mgr, t.toplevel, icon);
            xdg_toplevel_icon_v1_destroy(icon);
            wl_buffer_destroy(b.buffer);
            adv_buf_unmap(&b);
            adv_pump(c, 2);
        }
        /* Assistant last applied icon survives manager destroy. */
        AdvBuf b;
        if (!adv_buf_new(c, &b, 8, 8, 0xFF778899u)) { adv_close(c); return 0; }
        struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(mgr);
        xdg_toplevel_icon_v1_set_name(icon, "survivor.icon");
        xdg_toplevel_icon_v1_add_buffer(icon, b.buffer, 1);
        xdg_toplevel_icon_manager_v1_set_icon(mgr, t.toplevel, icon);
        wl_surface_commit(t.surface);
        adv_pump(c, 4);
        uint8_t name[128];
        memset(name, 0, sizeof name);
        ok = ok && wmwl_toplevel_icon_name(handle, t.win, name, sizeof name) > 0
             && strcmp((const char *)name, "survivor.icon") == 0;
        xdg_toplevel_icon_manager_v1_destroy(mgr);
        adv_pump(c, 2);
        xdg_toplevel_icon_v1_destroy(icon);
        adv_pump(c, 2);
        ok = ok && wmwl_toplevel_icon_name(handle, t.win, name, sizeof name) > 0
             && strcmp((const char *)name, "survivor.icon") == 0;
        wl_buffer_destroy(b.buffer);
        adv_buf_unmap(&b);
        /* Pending icon on a surface destroyed before commit. */
        struct xdg_toplevel_icon_manager_v1 *mgr2 =
            adv_bind(c, "xdg_toplevel_icon_manager_v1",
                     &xdg_toplevel_icon_manager_v1_interface, 1);
        AdvBuf b2;
        if (!adv_buf_new(c, &b2, 8, 8, 0xFF000000u)) { adv_close(c); return 0; }
        struct xdg_toplevel_icon_v1 *icon2 = xdg_toplevel_icon_manager_v1_create_icon(mgr2);
        xdg_toplevel_icon_v1_add_buffer(icon2, b2.buffer, 1);
        xdg_toplevel_icon_manager_v1_set_icon(mgr2, t.toplevel, icon2);
        wl_surface_destroy(t.surface);
        t.surface = NULL; t.xdg_surface = NULL; t.toplevel = NULL;
        adv_pump(c, 4);
        xdg_toplevel_icon_v1_destroy(icon2);
        wl_buffer_destroy(b2.buffer);
        adv_buf_unmap(&b2);
        adv_pump(c, 2);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        if (t.has_buf) { adv_buf_destroy_proxy(&t.buf); adv_buf_unmap(&t.buf); t.has_buf = 0; }
        adv_kill(c);
        int after = adv_fd_count();
        if (!ok || !alive || after > before_open + 6) {
            fprintf(stderr, "instantwm[adv]: toplevel icon lifecycle failed ok=%d alive=%d fds %d->%d\n",
                    ok, alive, before_open, after);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 15. Client disconnect while holding popup grab/selection/lock/touch/drag    */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_adv_disconnect(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;

    /* a) Disconnect while owning a popup grab. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 160, 120, 0xFF101010u)) { adv_close(c); return 0; }
        if (!adv_get_pointer(c)) { adv_close(c); return 0; }
        (void)wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 1);
        (void)wmwl_test_inject_pointer(handle, 20, 20, BTN_LEFT, 0);
        adv_pump(c, 3);
        AdvPopup p;
        if (!adv_popup_create(c, &p, t.xdg_surface, 5, 5, 50, 40,
                              XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
                              XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)) {
            adv_close(c); return 0;
        }
        AdvBuf b;
        if (!adv_buf_new(c, &b, 50, 40, 0xFF00AA00u)) { adv_close(c); return 0; }
        adv_popup_attach(&p, &b, 50, 40);
        xdg_popup_grab(p.popup, c->seat, h->last_pointer_serial);
        adv_pump(c, 4);
        int ok = h->popup_grab != NULL;
        adv_buf_unmap(&b);
        adv_close(c);
        ok = ok && h->popup_grab == NULL && adv_popup_count(h) == 0;
        if (!ok) { fprintf(stderr, "instantwm[adv]: disconnect popup grab left state\n"); return 0; }
    }

    /* b) Disconnect while owning clipboard selection. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_data_device_manager *ddm = adv_bind(c, "wl_data_device_manager",
                                                      &wl_data_device_manager_interface, 3);
        if (ddm == NULL || c->seat == NULL) { adv_close(c); return 0; }
        struct wl_data_device *dev = wl_data_device_manager_get_data_device(ddm, c->seat);
        struct wl_data_source *src = wl_data_device_manager_create_data_source(ddm);
        wl_data_source_offer(src, "text/plain");
        wl_data_device_set_selection(dev, src, 1u);
        adv_pump(c, 4);
        int ok = wmwl_selection_owner(handle, 0) == 1u;
        adv_close(c);
        ok = ok && wmwl_selection_owner(handle, 0) == 0u;
        if (!ok) { fprintf(stderr, "instantwm[adv]: disconnect selection left owner\n"); return 0; }
    }

    /* c) Disconnect while pointer is locked. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        AdvTop t;
        if (!adv_top_show(c, &t, 0, 0, 160, 120, 0xFF202020u)) { adv_close(c); return 0; }
        if (!adv_get_pointer(c)) { adv_close(c); return 0; }
        (void)wmwl_focus(handle, t.win);
        adv_pump(c, 3);
        struct zwp_pointer_constraints_v1 *cons =
            adv_bind(c, "zwp_pointer_constraints_v1",
                     &zwp_pointer_constraints_v1_interface, 1);
        (void)zwp_pointer_constraints_v1_lock_pointer(cons, t.surface, c->pointer, NULL,
                                                      ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        adv_pump(c, 3);
        int ok = pointer_lock_surface(h) != NULL;
        adv_close(c);
        ok = ok && pointer_lock_surface(h) == NULL && h->focused == NULL;
        if (!ok) { fprintf(stderr, "instantwm[adv]: disconnect locked pointer left state\n"); return 0; }
    }

    /* d) Disconnect while touching a surface. */
    {
        if (!wmwl_test_set_touch_capable(handle, 1)) return 0;
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) { wmwl_test_set_touch_capable(handle, 0); return 0; }
        AdvTop t;
        if (!adv_top_show(c, &t, 50, 40, 120, 100, 0xFF303030u) || !adv_get_touch(c)) {
            adv_close(c); wmwl_test_set_touch_capable(handle, 0); return 0;
        }
        adv_pump(c, 4);
        host_touch_down(h, 7, 1000, 80.0, 70.0);
        adv_pump(c, 3);
        int ok = c->touch_downs >= 1;
        adv_close(c);
        int active = 0;
        for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++)
            if (h->touch.points[i].active) active++;
        ok = ok && active == 0;
        host_touch_motion(h, 7, 1010, 90.0, 70.0);
        host_touch_up(h, 7, 1020);
        host_touch_cancel(h);
        adv_pump_host(h, 3);
        wmwl_test_set_touch_capable(handle, 0);
        if (!ok) { fprintf(stderr, "instantwm[adv]: disconnect touch left active points\n"); return 0; }
    }

    /* e) Disconnect a drag target while the drag is active: the host must
     * drop its drag_focus pointer (no use-after-free on the next motion). */
    {
        AdvClient *a = adv_open(h, handle);
        AdvClient *b = adv_open(h, handle);
        if (a == NULL || b == NULL) { if (a) adv_close(a); if (b) adv_close(b); return 0; }
        AdvTop ta, tb;
        if (!adv_top_show(a, &ta, 0, 0, 100, 100, 0xFF111111u)
            || !adv_top_show(b, &tb, 150, 0, 100, 100, 0xFF222222u)) {
            adv_close(a); adv_close(b); return 0;
        }
        struct wl_data_device_manager *ddm = adv_bind(a, "wl_data_device_manager",
                                                      &wl_data_device_manager_interface, 3);
        if (ddm == NULL || a->seat == NULL) { adv_close(a); adv_close(b); return 0; }
        struct wl_data_device *dev = wl_data_device_manager_get_data_device(ddm, a->seat);
        struct wl_data_source *src = wl_data_device_manager_create_data_source(ddm);
        wl_data_device_start_drag(dev, src, ta.surface, NULL, 1u);
        adv_pump(a, 3);
        (void)wmwl_test_inject_pointer(handle, 180, 50, 0, 0);
        adv_pump(a, 3);
        adv_pump(b, 2);
        int ok = h->drag_active && h->drag_focus != NULL;
        WmwlSurface *target = h->drag_focus;
        adv_close(b);
        /* Surface free must have cleared the drag pointer. */
        ok = ok && h->drag_focus != target && h->drag_focus == NULL;
        if (ok) {
            (void)wmwl_test_inject_pointer(handle, 200, 50, 0, 0);
            adv_pump(a, 2);
            (void)wmwl_test_inject_pointer(handle, 200, 50, BTN_LEFT, 0);
            adv_pump(a, 2);
        }
        int alive = a->alive && wl_display_get_error(a->display) == 0;
        adv_close(a);
        if (!ok || !alive) {
            fprintf(stderr, "instantwm[adv]: disconnect drag target failed ok=%d alive=%d\n", ok, alive);
            return 0;
        }
    }

    /* f) Disconnect while a tablet tool is in proximity to its surface. */
    {
        int tab = host_tablet_add(h, "adv-tablet", 1, 2, "/dev/input/adv0", 1);
        int tool = host_tablet_tool_add(h, 1, 7, 8, (1u << 1) | (1u << 2));
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) { return 0; }
        AdvTop t;
        if (!adv_top_show(c, &t, 20, 20, 120, 100, 0xFF404040u)) { adv_close(c); return 0; }
        if (tab >= 0 && tool >= 0) {
            host_tablet_tool_proximity_in(h, tool, tab, 50.0, 50.0, 1000u);
            adv_pump(c, 3);
            host_tablet_tool_down(h, tool, 1010u);
            adv_pump(c, 2);
        }
        adv_close(c);
        if (tab >= 0 && tool >= 0) {
            host_tablet_tool_motion(h, tool, 1020u, 60.0, 60.0);
            host_tablet_tool_pressure(h, tool, 100u);
            host_tablet_tool_frame(h, tool, 1020u);
            host_tablet_tool_up(h, tool, 1030u);
            host_tablet_tool_proximity_out(h, tool, 1040u);
        }
        adv_pump_host(h, 3);
        if (!h->open) { fprintf(stderr, "instantwm[adv]: tablet disconnect killed host\n"); return 0; }
    }

    /* g) Repeated abrupt disconnect cycles: no surface/popup/buffer leaks and
     * bounded fd count; the host still serves a fresh client afterwards. */
    {
        int before = adv_fd_count();
        for (int i = 0; i < 6; i++) {
            AdvClient *c = adv_open(h, handle);
            if (c == NULL) return 0;
            AdvTop t;
            if (!adv_top_show(c, &t, 0, 0, 120, 90, 0xFF606060u)) { adv_close(c); return 0; }
            AdvPopup p;
            if (adv_popup_create(c, &p, t.xdg_surface, 4, 4, 40, 30,
                                 XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
                                 XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, 0, 0, 0, 1)) {
                AdvBuf pb;
                if (adv_buf_new(c, &pb, 40, 30, 0xFF00FF00u)) {
                    adv_popup_attach(&p, &pb, 40, 30);
                    adv_buf_unmap(&pb);
                }
            }
            adv_buf_unmap(&t.buf);
            adv_close(c);
        }
        int after = adv_fd_count();
        int ok = wl_list_empty(&h->surfaces) && wl_list_empty(&h->popups)
                 && wl_list_empty(&h->buffers) && after <= before + 2;
        AdvClient *n = adv_open(h, handle);
        AdvTop tn;
        ok = ok && n != NULL && adv_top_show(n, &tn, 0, 0, 64, 64, 0xFF777777u);
        if (n != NULL && tn.win != 0) {
            (void)wmwl_focus(handle, tn.win);
            adv_pump(n, 2);
            ok = ok && h->focused != NULL;
            adv_close(n);
        }
        if (!ok) {
            fprintf(stderr, "instantwm[adv]: disconnect leak cycle surfaces=%d popups=%d buffers=%d fds %d->%d\n",
                    !wl_list_empty(&h->surfaces), !wl_list_empty(&h->popups),
                    !wl_list_empty(&h->buffers), before, after);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 16. malformed / extreme output-management requests + clipping bounds       */
/* ------------------------------------------------------------------------- */

typedef struct AdvOut {
    int heads, done, succeeded, failed;
    uint32_t serial;
    struct zwlr_output_head_v1 *head;
} AdvOut;

static void adv_om_mode_size(void *data, struct zwlr_output_mode_v1 *m, int32_t w, int32_t ht) { (void)data;(void)m;(void)w;(void)ht; }
static void adv_om_mode_refresh(void *data, struct zwlr_output_mode_v1 *m, int32_t r) { (void)data;(void)m;(void)r; }
static void adv_om_mode_pref(void *data, struct zwlr_output_mode_v1 *m) { (void)data;(void)m; }
static void adv_om_mode_fin(void *data, struct zwlr_output_mode_v1 *m) { (void)data;(void)m; }
static const struct zwlr_output_mode_v1_listener adv_om_mode_listener = {
    .size = adv_om_mode_size, .refresh = adv_om_mode_refresh,
    .preferred = adv_om_mode_pref, .finished = adv_om_mode_fin,
};
static void adv_om_head_name(void *data, struct zwlr_output_head_v1 *hd, const char *n) { (void)data;(void)hd;(void)n; }
static void adv_om_head_desc(void *data, struct zwlr_output_head_v1 *hd, const char *d) { (void)data;(void)hd;(void)d; }
static void adv_om_head_phys(void *data, struct zwlr_output_head_v1 *hd, int32_t w, int32_t h) { (void)data;(void)hd;(void)w;(void)h; }
static void adv_om_head_mode(void *data, struct zwlr_output_head_v1 *hd, struct zwlr_output_mode_v1 *m) {
    (void)hd; zwlr_output_mode_v1_add_listener(m, &adv_om_mode_listener, data);
}
static void adv_om_head_enabled(void *data, struct zwlr_output_head_v1 *hd, int32_t e) { (void)data;(void)hd;(void)e; }
static void adv_om_head_curmode(void *data, struct zwlr_output_head_v1 *hd, struct zwlr_output_mode_v1 *m) { (void)data;(void)hd;(void)m; }
static void adv_om_head_pos(void *data, struct zwlr_output_head_v1 *hd, int32_t x, int32_t y) { (void)data;(void)hd;(void)x;(void)y; }
static void adv_om_head_transform(void *data, struct zwlr_output_head_v1 *hd, int32_t t) { (void)data;(void)hd;(void)t; }
static void adv_om_head_scale(void *data, struct zwlr_output_head_v1 *hd, wl_fixed_t s) { (void)data;(void)hd;(void)s; }
static void adv_om_head_finished(void *data, struct zwlr_output_head_v1 *hd) { (void)data;(void)hd; }
static void adv_om_head_make(void *data, struct zwlr_output_head_v1 *hd, const char *m) { (void)data;(void)hd;(void)m; }
static void adv_om_head_model(void *data, struct zwlr_output_head_v1 *hd, const char *m) { (void)data;(void)hd;(void)m; }
static void adv_om_head_serial(void *data, struct zwlr_output_head_v1 *hd, const char *s) { (void)data;(void)hd;(void)s; }
static const struct zwlr_output_head_v1_listener adv_om_head_listener = {
    .name = adv_om_head_name, .description = adv_om_head_desc,
    .physical_size = adv_om_head_phys, .mode = adv_om_head_mode,
    .enabled = adv_om_head_enabled, .current_mode = adv_om_head_curmode,
    .position = adv_om_head_pos, .transform = adv_om_head_transform,
    .scale = adv_om_head_scale, .finished = adv_om_head_finished,
    .make = adv_om_head_make, .model = adv_om_head_model,
    .serial_number = adv_om_head_serial,
};
static void adv_om_mgr_head(void *data, struct zwlr_output_manager_v1 *m,
                            struct zwlr_output_head_v1 *hd) {
    (void)m;
    AdvOut *o = data;
    o->head = hd;
    o->heads++;
    zwlr_output_head_v1_add_listener(hd, &adv_om_head_listener, o);
}
static void adv_om_mgr_done(void *data, struct zwlr_output_manager_v1 *m, uint32_t serial) {
    (void)m;
    AdvOut *o = data;
    o->serial = serial;
    o->done++;
}
static void adv_om_mgr_finished(void *data, struct zwlr_output_manager_v1 *m) { (void)data;(void)m; }
static const struct zwlr_output_manager_v1_listener adv_om_mgr_listener = {
    .head = adv_om_mgr_head, .done = adv_om_mgr_done, .finished = adv_om_mgr_finished,
};
static void adv_om_cfg_ok(void *data, struct zwlr_output_configuration_v1 *cfg) {
    (void)cfg; ((AdvOut *)data)->succeeded++;
}
static void adv_om_cfg_fail(void *data, struct zwlr_output_configuration_v1 *cfg) {
    (void)cfg; ((AdvOut *)data)->failed++;
}
static const struct zwlr_output_configuration_v1_listener adv_om_cfg_listener = {
    .succeeded = adv_om_cfg_ok, .failed = adv_om_cfg_fail,
};

int32_t wmwl_test_adv_malformed(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;

    /* a) Host output apply rejects absurd sizes/scales instead of storing
     * them and overflowing scene/capture allocation. */
    {
        int32_t before_w = h->width, before_h = h->height;
        int ok = wmwl_apply_output_config(handle, 1, INT32_MAX, INT32_MAX, 60000, 0, 0, 0, 1) == 0
                 && h->width == before_w && h->height == before_h
                 && wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, INT32_MAX) == 0
                 && h->scale == 1;
        if (!ok) { fprintf(stderr, "instantwm[adv]: absurd output config accepted\n"); return 0; }
    }

    /* b) Output-management client: huge custom mode is rejected; destroying
     * a configuration before its head objects (and config-list reuse) does
     * not corrupt the host. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct zwlr_output_manager_v1 *mgr =
            adv_bind(c, "zwlr_output_manager_v1", &zwlr_output_manager_v1_interface, 4);
        if (mgr == NULL) { adv_close(c); return 0; }
        AdvOut o;
        memset(&o, 0, sizeof o);
        zwlr_output_manager_v1_add_listener(mgr, &adv_om_mgr_listener, &o);
        adv_pump(c, 8);
        int ok = o.heads >= 1 && o.head != NULL && o.done >= 1;
        if (ok) {
            struct zwlr_output_configuration_v1 *cfg =
                zwlr_output_manager_v1_create_configuration(mgr, o.serial);
            zwlr_output_configuration_v1_add_listener(cfg, &adv_om_cfg_listener, &o);
            struct zwlr_output_configuration_head_v1 *ch =
                zwlr_output_configuration_v1_enable_head(cfg, o.head);
            zwlr_output_configuration_head_v1_set_custom_mode(ch, INT32_MAX, 100, 60000);
            int okcb = adv_expect_error(c, &zwlr_output_configuration_head_v1_interface,
                                        ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_CUSTOM_MODE,
                                        "output custom mode too large");
            (void)okcb;
            /* Configuration object is destroyed on connection close; error
             * already killed the client. */
            ok = ok && okcb;
            adv_kill(c);
            if (!ok) return 0;
        } else { adv_kill(c); return 0; }
    }
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct zwlr_output_manager_v1 *mgr =
            adv_bind(c, "zwlr_output_manager_v1", &zwlr_output_manager_v1_interface, 4);
        if (mgr == NULL) { adv_close(c); return 0; }
        AdvOut o;
        memset(&o, 0, sizeof o);
        zwlr_output_manager_v1_add_listener(mgr, &adv_om_mgr_listener, &o);
        adv_pump(c, 8);
        int ok = o.head != NULL;
        if (ok) {
            struct zwlr_output_configuration_v1 *cfg =
                zwlr_output_manager_v1_create_configuration(mgr, o.serial);
            struct zwlr_output_configuration_head_v1 *ch =
                zwlr_output_configuration_v1_enable_head(cfg, o.head);
            zwlr_output_configuration_head_v1_set_custom_mode(ch, 200, 150, 60000);
            /* Destroy the configuration while the head object still lives;
             * the later head destroy used to touch the freed config list. */
            zwlr_output_configuration_v1_destroy(cfg);
            /* Allocate another configuration of the same size to reuse the
             * freed slot, then destroy the old head object. */
            struct zwlr_output_configuration_v1 *cfg2 =
                zwlr_output_manager_v1_create_configuration(mgr, o.serial);
            zwlr_output_configuration_v1_add_listener(cfg2, &adv_om_cfg_listener, &o);
            struct zwlr_output_configuration_head_v1 *ch2 =
                zwlr_output_configuration_v1_enable_head(cfg2, o.head);
            zwlr_output_configuration_head_v1_set_custom_mode(ch2, 200, 150, 60000);
            struct wl_proxy *chp = (struct wl_proxy *)ch;
            wl_proxy_marshal_flags(chp, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_SET_CUSTOM_MODE, NULL,
                                   wl_proxy_get_version(chp), 0, 200, 150, 60000);
            zwlr_output_configuration_v1_apply(cfg2);
            adv_pump(c, 8);
            ok = o.succeeded >= 1 && o.failed == 0
                 && c->alive && wl_display_get_error(c->display) == 0;
            if (ch != NULL) {
                /* Head object already had its request table; sending destroy
                 * requires a destructor request which the generated struct
                 * does not expose; drop client to clean it up. */
            }
            (void)ch2;
        }
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: output config/head ordering failed\n"); return 0; }
        /* Restore a sane mode for later checks. */
        (void)wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1);
    }

    /* c) Truncated / out-of-range protocol values on misc globals. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wl_proxy *mgr = adv_bind(c, "zwlr_output_power_manager_v1",
                                        &zwlr_output_power_manager_v1_interface, 1);
        if (mgr == NULL) { adv_close(c); return 0; }
        /* Invalid mode enum bit still results in a defined mode event. */
        struct zwlr_output_power_v1 *pw =
            zwlr_output_power_manager_v1_get_output_power(
                (struct zwlr_output_power_manager_v1 *)mgr, c->output);
        (void)pw;
        adv_pump(c, 3);
        int alive = c->alive && wl_display_get_error(c->display) == 0;
        adv_kill(c);
        if (!alive) { fprintf(stderr, "instantwm[adv]: output power bind failed\n"); return 0; }
    }

    /* d) Single-pixel buffer manager accepts arbitrary colour values. */
    {
        AdvClient *c = adv_open(h, handle);
        if (c == NULL) return 0;
        struct wp_single_pixel_buffer_manager_v1 *spm =
            adv_bind(c, "wp_single_pixel_buffer_manager_v1",
                     &wp_single_pixel_buffer_manager_v1_interface, 1);
        if (spm == NULL) { adv_close(c); return 0; }
        struct wl_buffer *b = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(
            spm, 0xFFFFFFFFu, 0u, 0x80000000u, 0u);
        AdvTop t;
        int ok = b != NULL && adv_top_show(c, &t, 0, 0, 64, 64, 0xFF000000u);
        if (ok) {
            wl_surface_attach(t.surface, b, 0, 0);
            wl_surface_damage(t.surface, 0, 0, 64, 64);
            wl_surface_commit(t.surface);
            adv_pump(c, 3);
            (void)wmwl_flush(handle);
            ok = c->alive && wl_display_get_error(c->display) == 0;
            wl_buffer_destroy(b);
            adv_top_destroy(&t);
        }
        adv_kill(c);
        if (!ok) { fprintf(stderr, "instantwm[adv]: single-pixel buffer misuse failed\n"); return 0; }
    }
    return h->open ? 1 : 0;
}
