/*
 * wayland_text_input_tests.c - native protocol regression client moved out of
 * the production text-input host translation unit.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include "../instantwm/protocols/input-method-unstable-v2-server-protocol.h"
#include "../instantwm/protocols/text-input-unstable-v3-client-protocol.h"
#include "../instantwm/protocols/input-method-unstable-v2-client-protocol.h"

/* --- native protocol regression hooks ------------------------------------ */

typedef struct TiTestClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    int alive;
    int seen_count;
    char seen[64][80];
    uint32_t seen_name[64];
    uint32_t seen_version[64];
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *xdg;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    uint32_t win;
    int configured;
    struct wl_buffer *buffer;
} TiTestClient;

static int ti_test_pump(TiTestClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive) return 0;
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

static void ti_test_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                    const char *iface, uint32_t version) {
    TiTestClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < 64) {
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
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 9 ? version : 9);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 2 ? version : 2);
    }
}

static void ti_test_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener ti_test_registry_listener = {
    .global = ti_test_registry_global,
    .global_remove = ti_test_registry_remove,
};

static int ti_test_open(WmwlHost *h, uint64_t handle, TiTestClient *c) {
    memset(c, 0, sizeof *c);
    if (h == NULL || h->socket[0] == 0) return 0;
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { c->alive = 0; return 0; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) return 0;
    wl_registry_add_listener(c->registry, &ti_test_registry_listener, c);
    ti_test_pump(c, 6);
    return 1;
}

static void ti_test_close(TiTestClient *c) {
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    c->alive = 0;
    if (c->host != NULL) {
        for (int i = 0; i < 6; i++) host_pump_events(c->host);
    }
}

static void *ti_test_bind(TiTestClient *c, const char *name,
                          const struct wl_interface *iface, uint32_t maxv) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen[i], name) != 0) continue;
        uint32_t v = c->seen_version[i];
        if (maxv != 0u && v > maxv) v = maxv;
        return wl_registry_bind(c->registry, c->seen_name[i], iface, v);
    }
    return NULL;
}

static void ti_test_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    TiTestClient *c = data;
    xdg_surface_ack_configure(xs, serial);
    c->configured = 1;
}
static const struct xdg_surface_listener ti_test_xs_listener = {
    .configure = ti_test_xs_configure,
};
static void ti_test_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                                 struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void ti_test_tl_close(void *data, struct xdg_toplevel *tl) {
    (void)data; (void)tl;
}
static void ti_test_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void ti_test_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener ti_test_tl_listener = {
    .configure = ti_test_tl_configure,
    .close = ti_test_tl_close,
    .configure_bounds = ti_test_tl_bounds,
    .wm_capabilities = ti_test_tl_caps,
};

static int ti_test_map_toplevel(TiTestClient *c, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    c->surface = wl_compositor_create_surface(c->compositor);
    c->xdg_surface = xdg_wm_base_get_xdg_surface(c->xdg, c->surface);
    xdg_surface_add_listener(c->xdg_surface, &ti_test_xs_listener, c);
    c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
    xdg_toplevel_add_listener(c->toplevel, &ti_test_tl_listener, c);
    wl_surface_commit(c->surface);
    ti_test_pump(c, 6);
    WmwlEvent ev;
    int found = 0;
    for (int i = 0; i < 2048; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { c->win = ev.win; found = 1; break; }
    }
    if (!found || c->win == 0u) return 0;
    if (!wmwl_configure(c->handle, c->win, x, y, w, h)) return 0;
    if (!wmwl_map(c->handle, c->win)) return 0;
    ti_test_pump(c, 6);
    if (c->shm != NULL) {
        size_t stride = (size_t)w * 4u;
        size_t size = stride * (size_t)h;
        int fd = memfd_create("instantwm-ti-test", MFD_CLOEXEC);
        if (fd >= 0 && ftruncate(fd, (off_t)size) == 0) {
            void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (p != MAP_FAILED) {
                memset(p, 0, size);
                munmap(p, size);
                struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
                if (pool != NULL) {
                    c->buffer = wl_shm_pool_create_buffer(
                        pool, 0, w, h, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
                    wl_shm_pool_destroy(pool);
                }
            }
            close(fd);
        }
        if (c->buffer != NULL) {
            wl_surface_attach(c->surface, c->buffer, 0, 0);
            wl_surface_damage(c->surface, 0, 0, w, h);
            wl_surface_commit(c->surface);
            ti_test_pump(c, 4);
        }
    }
    return 1;
}

typedef struct TiTestTiState {
    int enter;
    int leave;
    char preedit[128];
    int32_t preedit_begin;
    int32_t preedit_end;
    char commit[128];
    uint32_t delete_before;
    uint32_t delete_after;
    int delete_count;
    int done_count;
    uint32_t done_serial;
} TiTestTiState;

static void ti_test_ti_enter(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) {
    (void)ti; (void)s; ((TiTestTiState *)d)->enter++;
}
static void ti_test_ti_leave(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) {
    (void)ti; (void)s; ((TiTestTiState *)d)->leave++;
}
static void ti_test_ti_preedit(void *d, struct zwp_text_input_v3 *ti, const char *text,
                               int32_t begin, int32_t end) {
    (void)ti;
    TiTestTiState *st = d;
    if (text != NULL) snprintf(st->preedit, sizeof st->preedit, "%s", text);
    else st->preedit[0] = 0;
    st->preedit_begin = begin;
    st->preedit_end = end;
}
static void ti_test_ti_commit(void *d, struct zwp_text_input_v3 *ti, const char *text) {
    (void)ti;
    TiTestTiState *st = d;
    if (text != NULL) snprintf(st->commit, sizeof st->commit, "%s", text);
    else st->commit[0] = 0;
}
static void ti_test_ti_delete(void *d, struct zwp_text_input_v3 *ti, uint32_t before,
                              uint32_t after) {
    (void)ti;
    TiTestTiState *st = d;
    st->delete_count++;
    st->delete_before = before;
    st->delete_after = after;
}
static void ti_test_ti_done(void *d, struct zwp_text_input_v3 *ti, uint32_t serial) {
    (void)ti;
    TiTestTiState *st = d;
    st->done_count++;
    st->done_serial = serial;
}
static const struct zwp_text_input_v3_listener ti_test_ti_listener = {
    .enter = ti_test_ti_enter,
    .leave = ti_test_ti_leave,
    .preedit_string = ti_test_ti_preedit,
    .commit_string = ti_test_ti_commit,
    .delete_surrounding_text = ti_test_ti_delete,
    .done = ti_test_ti_done,
};

typedef struct TiTestImState {
    int activate;
    int deactivate;
    int unavailable;
    int done_count;
    char surrounding[128];
    uint32_t cursor;
    uint32_t anchor;
    uint32_t cause;
    uint32_t hint;
    uint32_t purpose;
    int rect_count;
    int32_t rx;
    int32_t ry;
    int32_t rw;
    int32_t rh;
} TiTestImState;

static void ti_test_im_activate(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((TiTestImState *)d)->activate++;
}
static void ti_test_im_deactivate(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((TiTestImState *)d)->deactivate++;
}
static void ti_test_im_surrounding(void *d, struct zwp_input_method_v2 *im,
                                   const char *text, uint32_t cursor, uint32_t anchor) {
    (void)im;
    TiTestImState *st = d;
    if (text != NULL) snprintf(st->surrounding, sizeof st->surrounding, "%s", text);
    else st->surrounding[0] = 0;
    st->cursor = cursor;
    st->anchor = anchor;
}
static void ti_test_im_cause(void *d, struct zwp_input_method_v2 *im, uint32_t cause) {
    (void)im; ((TiTestImState *)d)->cause = cause;
}
static void ti_test_im_content(void *d, struct zwp_input_method_v2 *im, uint32_t hint,
                               uint32_t purpose) {
    (void)im;
    TiTestImState *st = d;
    st->hint = hint;
    st->purpose = purpose;
}
static void ti_test_im_done(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((TiTestImState *)d)->done_count++;
}
static void ti_test_im_unavailable(void *d, struct zwp_input_method_v2 *im) {
    (void)im; ((TiTestImState *)d)->unavailable++;
}
static const struct zwp_input_method_v2_listener ti_test_im_listener = {
    .activate = ti_test_im_activate,
    .deactivate = ti_test_im_deactivate,
    .surrounding_text = ti_test_im_surrounding,
    .text_change_cause = ti_test_im_cause,
    .content_type = ti_test_im_content,
    .done = ti_test_im_done,
    .unavailable = ti_test_im_unavailable,
};

static void ti_test_popup_rect(void *d, struct zwp_input_popup_surface_v2 *p,
                               int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)p;
    TiTestImState *st = d;
    st->rect_count++;
    st->rx = x; st->ry = y; st->rw = w; st->rh = h;
}
static const struct zwp_input_popup_surface_v2_listener ti_test_popup_listener = {
    .text_input_rectangle = ti_test_popup_rect,
};

typedef struct TiTestGrabState {
    int keymap_count;
    int modifiers_count;
    int repeat_count;
    int key_count;
} TiTestGrabState;

static void ti_test_grab_keymap(void *d, struct zwp_input_method_keyboard_grab_v2 *g,
                                uint32_t format, int32_t fd, uint32_t size) {
    (void)g; (void)format; (void)size;
    if (fd >= 0) close(fd);
    ((TiTestGrabState *)d)->keymap_count++;
}
static void ti_test_grab_key(void *d, struct zwp_input_method_keyboard_grab_v2 *g,
                             uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
    (void)g; (void)serial; (void)time; (void)key; (void)state;
    ((TiTestGrabState *)d)->key_count++;
}
static void ti_test_grab_modifiers(void *d, struct zwp_input_method_keyboard_grab_v2 *g,
                                   uint32_t serial, uint32_t a, uint32_t b, uint32_t c,
                                   uint32_t group) {
    (void)g; (void)serial; (void)a; (void)b; (void)c; (void)group;
    ((TiTestGrabState *)d)->modifiers_count++;
}
static void ti_test_grab_repeat(void *d, struct zwp_input_method_keyboard_grab_v2 *g,
                                int32_t rate, int32_t delay) {
    (void)g; (void)rate; (void)delay;
    ((TiTestGrabState *)d)->repeat_count++;
}
static const struct zwp_input_method_keyboard_grab_v2_listener ti_test_grab_listener = {
    .keymap = ti_test_grab_keymap,
    .key = ti_test_grab_key,
    .modifiers = ti_test_grab_modifiers,
    .repeat_info = ti_test_grab_repeat,
};

int32_t wmwl_test_text_input_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TiTestClient c1, c2;
    memset(&c1, 0, sizeof c1);
    memset(&c2, 0, sizeof c2);
    TiTestTiState ta, tb;
    TiTestImState ims, ims2, dup;
    TiTestGrabState grab1s, grab2s;
    memset(&ta, 0, sizeof ta);
    memset(&tb, 0, sizeof tb);
    memset(&ims, 0, sizeof ims);
    memset(&ims2, 0, sizeof ims2);
    memset(&dup, 0, sizeof dup);
    memset(&grab1s, 0, sizeof grab1s);
    memset(&grab2s, 0, sizeof grab2s);
    struct zwp_text_input_manager_v3 *tim = NULL;
    struct zwp_text_input_v3 *ti_a = NULL;
    struct zwp_text_input_v3 *ti_b = NULL;
    struct zwp_input_method_manager_v2 *imm = NULL;
    struct zwp_input_method_v2 *im = NULL;
    struct zwp_input_method_v2 *im2 = NULL;
    struct zwp_input_popup_surface_v2 *popup = NULL;
    struct wl_surface *popup_surf = NULL;
    struct wl_surface *role_surf = NULL;
    struct xdg_surface *role_xs = NULL;
    struct xdg_toplevel *role_tl = NULL;
    struct zwp_input_method_keyboard_grab_v2 *grab1 = NULL;
    struct zwp_input_method_keyboard_grab_v2 *grab2 = NULL;
    int32_t rc = 0;
    int stage = 0;

    if (!ti_test_open(h, handle, &c1)) return -1;
    if (!ti_test_map_toplevel(&c1, 20, 20, 160, 120)) goto out;
    wmwl_focus(handle, 0u);
    tim = ti_test_bind(&c1, "zwp_text_input_manager_v3",
                       &zwp_text_input_manager_v3_interface, 1);
    stage = 1;
    if (tim == NULL || c1.seat == NULL) goto out;
    ti_a = zwp_text_input_manager_v3_get_text_input(tim, c1.seat);
    ti_b = zwp_text_input_manager_v3_get_text_input(tim, c1.seat);
    if (ti_a == NULL || ti_b == NULL) goto out;
    zwp_text_input_v3_add_listener(ti_a, &ti_test_ti_listener, &ta);
    zwp_text_input_v3_add_listener(ti_b, &ti_test_ti_listener, &tb);
    ti_test_pump(&c1, 4);
    if (ta.enter != 0 || tb.enter != 0) goto out;

    wmwl_focus(handle, c1.win);
    ti_test_pump(&c1, 4);
    stage = 2;
    if (ta.enter != 1 || tb.enter != 1) goto out;

    /* Disable before enable still consumes a text-input commit serial. */
    zwp_text_input_v3_disable(ti_a);
    zwp_text_input_v3_commit(ti_a);
    ti_test_pump(&c1, 4);
    stage = 3;
    if (ta.done_count != 1 || ta.done_serial != 1u) goto out;

    /* Pending state overwrite before commit latches only the last values. */
    zwp_text_input_v3_enable(ti_a);
    zwp_text_input_v3_set_surrounding_text(ti_a, "first", 1u, 1u);
    zwp_text_input_v3_set_text_change_cause(ti_a, 1u);
    zwp_text_input_v3_set_content_type(ti_a, 1u, 2u);
    zwp_text_input_v3_set_cursor_rectangle(ti_a, 1, 2, 3, 4);
    zwp_text_input_v3_set_surrounding_text(ti_a, "second", 12u, 4u);
    zwp_text_input_v3_set_text_change_cause(ti_a, 2u);
    zwp_text_input_v3_set_content_type(ti_a, 3u, 4u);
    zwp_text_input_v3_set_cursor_rectangle(ti_a, 10, 20, 30, 40);
    zwp_text_input_v3_commit(ti_a);
    ti_test_pump(&c1, 4);
    stage = 4;
    if (ta.done_count != 2 || ta.done_serial != 2u) goto out;

    /* A second focused text input cannot steal the active slot. */
    zwp_text_input_v3_enable(ti_b);
    zwp_text_input_v3_commit(ti_b);
    ti_test_pump(&c1, 4);
    stage = 5;
    if (tb.done_count != 1 || tb.done_serial != 1u) goto out;
    zwp_text_input_v3_disable(ti_b);
    zwp_text_input_v3_commit(ti_b);
    ti_test_pump(&c1, 4);
    stage = 6;
    if (tb.done_count != 2 || tb.done_serial != 2u) goto out;

    if (!ti_test_open(h, handle, &c2)) goto out;
    imm = ti_test_bind(&c2, "zwp_input_method_manager_v2",
                       &zwp_input_method_manager_v2_interface, 1);
    stage = 7;
    if (imm == NULL || c2.seat == NULL) goto out;
    im = zwp_input_method_manager_v2_get_input_method(imm, c2.seat);
    if (im == NULL) goto out;
    zwp_input_method_v2_add_listener(im, &ti_test_im_listener, &ims);
    ti_test_pump(&c2, 6);
    stage = 8;
    if (ims.activate != 1 || ims.done_count != 1
        || strcmp(ims.surrounding, "second") != 0 || ims.cursor != 12u
        || ims.anchor != 4u || ims.cause != 2u || ims.hint != 3u
        || ims.purpose != 4u) {
        fprintf(stderr, "instantwm[test]: ti policy IM state act=%d done=%d surr='%s' c=%u a=%u cause=%u hint=%u purpose=%u\n",
                ims.activate, ims.done_count, ims.surrounding, ims.cursor,
                ims.anchor, ims.cause, ims.hint, ims.purpose);
        goto out;
    }
    popup_surf = wl_compositor_create_surface(c2.compositor);
    if (popup_surf == NULL) goto out;
    popup = zwp_input_method_v2_get_input_popup_surface(im, popup_surf);
    if (popup == NULL) goto out;
    zwp_input_popup_surface_v2_add_listener(popup, &ti_test_popup_listener, &ims);
    ti_test_pump(&c2, 4);
    stage = 9;
    if (ims.rect_count < 1 || ims.rx != 10 || ims.ry != 20
        || ims.rw != 30 || ims.rh != 40) goto out;

    /* Latching a new rectangle updates the input method state and popup. */
    zwp_text_input_v3_set_cursor_rectangle(ti_a, 50, 60, 7, 8);
    zwp_text_input_v3_commit(ti_a);
    ti_test_pump(&c1, 6);
    ti_test_pump(&c2, 4);
    stage = 10;
    if (ta.done_count != 3 || ta.done_serial != 3u
        || ims.done_count != 2 || ims.rect_count < 2
        || ims.rx != 50 || ims.ry != 60 || ims.rw != 7 || ims.rh != 8) goto out;

    /* Stale input-method serial clears pending text without forwarding. */
    zwp_input_method_v2_commit_string(im, "old");
    zwp_input_method_v2_set_preedit_string(im, "xo", 0, 1);
    zwp_input_method_v2_delete_surrounding_text(im, 1u, 2u);
    zwp_input_method_v2_commit_string(im, "new");
    zwp_input_method_v2_set_preedit_string(im, "ni", 1, 2);
    zwp_input_method_v2_delete_surrounding_text(im, 3u, 4u);
    zwp_input_method_v2_commit(im, 1u);
    ti_test_pump(&c2, 4);
    ti_test_pump(&c1, 4);
    stage = 11;
    if (ta.commit[0] != 0 || ta.preedit[0] != 0 || ta.delete_count != 0
        || ta.done_count != 3) goto out;

    /* Matching serial forwards overwritten pending items then done. */
    zwp_input_method_v2_commit_string(im, "final");
    zwp_input_method_v2_set_preedit_string(im, "pre", 1, 2);
    zwp_input_method_v2_delete_surrounding_text(im, 5u, 6u);
    zwp_input_method_v2_commit(im, 2u);
    ti_test_pump(&c2, 4);
    ti_test_pump(&c1, 6);
    stage = 12;
    if (strcmp(ta.preedit, "pre") != 0 || ta.preedit_begin != 1
        || ta.preedit_end != 2 || strcmp(ta.commit, "final") != 0
        || ta.delete_count != 1 || ta.delete_before != 5u || ta.delete_after != 6u
        || ta.done_count != 4 || ta.done_serial != 3u) goto out;

    /* Focus leave clears enabled state and deactivates the input method. */
    wmwl_focus(handle, 0u);
    ti_test_pump(&c1, 6);
    ti_test_pump(&c2, 6);
    stage = 13;
    if (ta.leave != 1 || tb.leave != 1 || ims.deactivate != 1
        || ims.done_count != 3) goto out;

    /* Focus re-enter allows the previously rejected text input to activate. */
    wmwl_focus(handle, c1.win);
    ti_test_pump(&c1, 4);
    stage = 14;
    if (ta.enter != 2 || tb.enter != 2) goto out;
    zwp_text_input_v3_enable(ti_b);
    zwp_text_input_v3_set_surrounding_text(ti_b, "bee", 3u, 1u);
    zwp_text_input_v3_set_text_change_cause(ti_b, 5u);
    zwp_text_input_v3_set_content_type(ti_b, 6u, 7u);
    zwp_text_input_v3_set_cursor_rectangle(ti_b, 1, 1, 2, 2);
    zwp_text_input_v3_commit(ti_b);
    ti_test_pump(&c1, 6);
    ti_test_pump(&c2, 6);
    stage = 15;
    if (tb.done_count != 3 || tb.done_serial != 3u
        || ims.activate != 2 || ims.done_count != 4
        || strcmp(ims.surrounding, "bee") != 0 || ims.cursor != 3u
        || ims.anchor != 1u || ims.cause != 5u || ims.hint != 6u
        || ims.purpose != 7u || ims.rect_count < 3 || ims.rx != 1
        || ims.ry != 1 || ims.rw != 2 || ims.rh != 2) goto out;

    /* Destroying the input method keeps the active text input; reacquiring
     * activates the new input method with the latched text-input state. */
    zwp_input_method_v2_destroy(im);
    im = NULL;
    ti_test_pump(&c2, 4);
    im = zwp_input_method_manager_v2_get_input_method(imm, c2.seat);
    if (im == NULL) goto out;
    zwp_input_method_v2_add_listener(im, &ti_test_im_listener, &ims2);
    ti_test_pump(&c2, 6);
    stage = 16;
    if (ims2.activate != 1 || ims2.done_count != 1
        || strcmp(ims2.surrounding, "bee") != 0 || ims2.cursor != 3u
        || ims2.anchor != 1u || ims2.cause != 5u || ims2.hint != 6u
        || ims2.purpose != 7u) goto out;

    /* A competing input method is told unavailable. */
    im2 = zwp_input_method_manager_v2_get_input_method(imm, c2.seat);
    if (im2 == NULL) goto out;
    zwp_input_method_v2_add_listener(im2, &ti_test_im_listener, &dup);
    ti_test_pump(&c2, 4);
    stage = 17;
    if (dup.unavailable != 1 || dup.activate != 0) goto out;
    zwp_input_method_v2_destroy(im2);
    im2 = NULL;
    ti_test_pump(&c2, 2);

    /* A new grab replaces the old seat grab; keys only reach the new one. */
    grab1 = zwp_input_method_v2_grab_keyboard(im);
    grab2 = zwp_input_method_v2_grab_keyboard(im);
    if (grab1 == NULL || grab2 == NULL) goto out;
    zwp_input_method_keyboard_grab_v2_add_listener(grab1, &ti_test_grab_listener, &grab1s);
    zwp_input_method_keyboard_grab_v2_add_listener(grab2, &ti_test_grab_listener, &grab2s);
    ti_test_pump(&c2, 8);
    wmwl_test_inject_key(handle, 30u, 1);
    wmwl_test_inject_key(handle, 30u, 0);
    ti_test_pump(&c2, 6);
    stage = 18;
    if (grab2s.key_count < 2 || grab1s.key_count != 0) goto out;
    zwp_input_method_keyboard_grab_v2_release(grab2);
    grab2 = NULL;
    zwp_input_method_keyboard_grab_v2_destroy(grab1);
    grab1 = NULL;
    ti_test_pump(&c2, 4);

    /* Destroying the focused surface leaves both text inputs and deactivates
     * the input method. */
    xdg_toplevel_destroy(c1.toplevel);
    xdg_surface_destroy(c1.xdg_surface);
    wl_surface_destroy(c1.surface);
    c1.toplevel = NULL;
    c1.xdg_surface = NULL;
    c1.surface = NULL;
    ti_test_pump(&c1, 6);
    ti_test_pump(&c2, 6);
    stage = 19;
    if (ta.leave != 2 || tb.leave != 2 || ims2.deactivate != 1
        || ims2.done_count != 2) goto out;

    /* A surface that already has a role is rejected with a protocol error. */
    role_surf = wl_compositor_create_surface(c2.compositor);
    role_xs = xdg_wm_base_get_xdg_surface(c2.xdg, role_surf);
    role_tl = xdg_surface_get_toplevel(role_xs);
    if (role_surf == NULL || role_xs == NULL || role_tl == NULL) goto out;
    struct zwp_input_popup_surface_v2 *bad_popup =
        zwp_input_method_v2_get_input_popup_surface(im, role_surf);
    (void)bad_popup;
    ti_test_pump(&c2, 8);
    stage = 20;
    const struct wl_interface *err_iface = NULL;
    uint32_t err_id = 0;
    uint32_t err_code = wl_display_get_protocol_error(c2.display, &err_iface, &err_id);
    if (c2.alive || err_code != ZWP_INPUT_METHOD_V2_ERROR_ROLE
        || err_iface != &zwp_input_method_v2_interface) {
        fprintf(stderr, "instantwm[test]: ti policy popup role alive=%d code=%u iface=%p\n",
                c2.alive, err_code, (const void *)err_iface);
        goto out;
    }
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: text input policy failed at stage %d\n", stage);
    if (role_tl != NULL) xdg_toplevel_destroy(role_tl);
    if (role_xs != NULL) xdg_surface_destroy(role_xs);
    if (role_surf != NULL) wl_surface_destroy(role_surf);
    ti_test_close(&c2);
    ti_test_close(&c1);
    return rc;
}
