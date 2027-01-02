/*
 * wayland_tests.c - selftest and per-feature protocol tests (in-process clients).
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include <drm_fourcc.h>

#include <gbm.h>
#include <sys/eventfd.h>
#include <xf86drm.h>

#include "../instantwm/protocols/linux-dmabuf-v1-client-protocol.h"
#include "../instantwm/protocols/linux-drm-syncobj-v1-client-protocol.h"
#include "../instantwm/protocols/wayland-drm-client-protocol.h"
#include "../instantwm/protocols/text-input-unstable-v3-client-protocol.h"
#include "../instantwm/protocols/pointer-constraints-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/relative-pointer-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/pointer-warp-v1-client-protocol.h"
#include "../instantwm/protocols/keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/virtual-keyboard-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/presentation-time-client-protocol.h"
#include "../instantwm/protocols/viewporter-client-protocol.h"
#include "../instantwm/protocols/single-pixel-buffer-v1-client-protocol.h"
#include "../instantwm/protocols/alpha-modifier-v1-client-protocol.h"
#include "../instantwm/protocols/content-type-v1-client-protocol.h"
#include "../instantwm/protocols/fifo-v1-client-protocol.h"
#include "../instantwm/protocols/commit-timing-v1-client-protocol.h"
#include "../instantwm/protocols/tearing-control-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-output-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-dialog-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-foreign-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-foreign-unstable-v2-client-protocol.h"
#include "../instantwm/protocols/ext-data-control-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-data-control-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/ext-foreign-toplevel-list-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-output-management-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-output-power-management-unstable-v1-client-protocol.h"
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
    int configured, width, height, unexpected_size;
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
    (void)tl; (void)states;
    SelftestState *state = data;
    if (w != state->width || h != state->height) state->unexpected_size = 1;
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

    /* Map and activate before arrangement, as in the live WM. Every
     * configure must leave the size unspecified until layout arrives. */
    if (!wmwl_map(handle, win) || !wmwl_focus(handle, win)) { rc = -6; goto out_win; }
    if (!st_pump(h, c, 8) || !st.configured || st.unexpected_size) { rc = -7; goto out_win; }
    st.width = 200;
    st.height = 100;
    st.configured = 0;
    if (!wmwl_configure(handle, win, 10, 20, 200, 100)) { rc = -6; goto out_win; }
    if (!st_pump(h, c, 8) || !st.configured || st.unexpected_size) { rc = -7; goto out_win; }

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

/*
 * A client that submits a burst of requests and then stops reading must not
 * be disconnected by libwayland's per-connection buffer limit. OpenCode/Rune
 * can pause Wayland reads during startup; with the default 4 KiB limit the
 * server destroys the connection ("Data too big for buffer") and the app
 * crashes or falls back to a stuck X11 window.
 */
typedef struct SlowClientState {
    int sync_done;
} SlowClientState;

static void slow_client_sync_done(void *data, struct wl_callback *cb, uint32_t serial) {
    (void)cb;
    (void)serial;
    ((SlowClientState *)data)->sync_done = 1;
}

static const struct wl_callback_listener slow_client_sync_listener = {
    .done = slow_client_sync_done,
};

int32_t wmwl_test_slow_client(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    struct wl_display *c = wl_display_connect(h->socket);
    if (c == NULL) return 0;

    enum { SLOW_REGISTRIES = 300 };
    struct wl_registry *regs[SLOW_REGISTRIES];
    memset(regs, 0, sizeof regs);
    int32_t rc = 0;
    struct wl_callback *sync_cb = NULL;
    SlowClientState st = { 0 };

    /* Queue enough registry requests that the replies exceed both the 212 KiB
     * socket buffer and libwayland's tiny default connection buffer. */
    for (int i = 0; i < SLOW_REGISTRIES; i++) {
        regs[i] = wl_display_get_registry(c);
        if (regs[i] == NULL) goto out;
    }
    if (wl_display_flush(c) < 0) goto out;

    /* Let the server process the requests without draining the client. */
    for (int i = 0; i < 16; i++) {
        if (wl_event_loop_dispatch(h->loop, 0) < 0) goto out;
        wl_display_flush_clients(h->display);
    }

    sync_cb = wl_display_sync(c);
    if (sync_cb == NULL) goto out;
    wl_callback_add_listener(sync_cb, &slow_client_sync_listener, &st);
    if (wl_display_flush(c) < 0) goto out;

    /* Resume reading on both sides. If the server destroyed the client while
     * buffering its reply burst, the sync callback never completes. */
    for (int i = 0; i < 8000 && !st.sync_done; i++) {
        if (wl_event_loop_dispatch(h->loop, 0) < 0) break;
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(c) < 0) break;
        if (wl_display_prepare_read(c) != 0) {
            if (wl_display_get_error(c) != 0) break;
            continue;
        }
        struct pollfd p = { wl_display_get_fd(c), POLLIN, 0 };
        if (poll(&p, 1, 0) > 0) {
            if (wl_display_read_events(c) < 0) break;
            if (wl_display_dispatch_pending(c) < 0) break;
        } else {
            wl_display_cancel_read(c);
        }
    }
    if (st.sync_done) rc = 1;

out:
    if (sync_cb != NULL) wl_callback_destroy(sync_cb);
    for (int i = 0; i < SLOW_REGISTRIES; i++) {
        if (regs[i] != NULL) wl_registry_destroy(regs[i]);
    }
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
#define TC_KB_EVENT_MAX 128
#define TC_INPUT_TRACE_MAX 64

typedef struct TKbEvent {
    uint32_t kind; /* 1 = key, 2 = modifiers */
    uint32_t key;
    uint32_t state;
    uint32_t time;
    uint32_t depressed, latched, locked, group;
} TKbEvent;

typedef struct TClient {
    int pump_drm;
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct wl_output *output, *other_output;
    struct wl_proxy *scale_manager;
    int output_count;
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
    int kb_enter_count, kb_leave_count, kb_leave_null, kb_enter_alt;
    int ptr_enter_count, ptr_leave_count, ptr_leave_null;
    /* Surface of the last wl_pointer.enter: routing tests check which of two
     * same-client surfaces (menu vs shield) actually got the pointer. */
    struct wl_surface *last_ptr_surface;
    wl_fixed_t last_ptr_x, last_ptr_y;
    /* Every global the registry announced (name list for capability tests). */
    char seen[64][64];
    uint32_t seen_name[64];
    uint32_t seen_version[64];
    int seen_count;
    int kb_key_count;
    TKbEvent kb_events[TC_KB_EVENT_MAX];
    int kb_event_count;
    uint32_t kb_mods_depressed, kb_mods_latched, kb_mods_locked, kb_mods_group;
    int ptr_button_count;
    uint32_t want_seat_version; /* 0: legacy cap at v5 for existing tests */
    uint32_t seat_version;
    /* wl_pointer axis event trace for version-gating tests. */
    int axis_count;
    uint32_t axis_last_axis;
    uint32_t axis_last_time;
    wl_fixed_t axis_last_value;
    int axis_frame_count;
    int axis_source_count;
    uint32_t axis_source_last;
    int axis_stop_count;
    uint32_t axis_stop_last_axis;
    uint32_t axis_stop_last_time;
    int axis_discrete_count;
    uint32_t axis_discrete_last_axis;
    int32_t axis_discrete_last;
    int axis_value120_count;
    uint32_t axis_value120_last_axis;
    int32_t axis_value120_last;
    int axis_relative_count;
    uint32_t axis_relative_last_axis;
    uint32_t axis_relative_last_dir;
    uint32_t axis_order[64];
    int axis_order_count;
    /* Ordered trace of pointer/relative-pointer events for frame tests. */
    int input_trace[TC_INPUT_TRACE_MAX];
    int input_trace_count;
    int ptr_frame_count;
    int ptr_motion_count;
} TClient;

enum {
    TC_AXIS_EVENT_AXIS = 1,
    TC_AXIS_EVENT_FRAME = 2,
    TC_AXIS_EVENT_SOURCE = 3,
    TC_AXIS_EVENT_STOP = 4,
    TC_AXIS_EVENT_DISCRETE = 5,
    TC_AXIS_EVENT_VALUE120 = 6,
    TC_AXIS_EVENT_RELATIVE = 7,
};

enum {
    TC_INPUT_EVENT_REL_MOTION = 1,
    TC_INPUT_EVENT_PTR_MOTION = 2,
    TC_INPUT_EVENT_PTR_FRAME = 3,
};

static void tc_record_axis(TClient *tc, uint32_t code) {
    if (tc->axis_order_count < 64) tc->axis_order[tc->axis_order_count++] = code;
}

static void tc_record_input(TClient *tc, uint32_t code) {
    if (tc->input_trace_count < TC_INPUT_TRACE_MAX) {
        tc->input_trace[tc->input_trace_count++] = (int)code;
    }
}

static void tc_reset_input_trace(TClient *tc) {
    tc->input_trace_count = 0;
    tc->ptr_frame_count = 0;
    tc->ptr_motion_count = 0;
}

static void tc_reset_axis(TClient *tc) {
    tc->axis_count = 0;
    tc->axis_last_axis = 0;
    tc->axis_last_time = 0;
    tc->axis_last_value = 0;
    tc->axis_frame_count = 0;
    tc->axis_source_count = 0;
    tc->axis_source_last = 0;
    tc->axis_stop_count = 0;
    tc->axis_stop_last_axis = 0;
    tc->axis_stop_last_time = 0;
    tc->axis_discrete_count = 0;
    tc->axis_discrete_last_axis = 0;
    tc->axis_discrete_last = 0;
    tc->axis_value120_count = 0;
    tc->axis_value120_last_axis = 0;
    tc->axis_value120_last = 0;
    tc->axis_relative_count = 0;
    tc->axis_relative_last_axis = 0;
    tc->axis_relative_last_dir = 0;
    tc->axis_order_count = 0;
}

static void tc_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    TClient *tc = data;
    if (tc->seen_count < 64) {
        snprintf(tc->seen[tc->seen_count], sizeof tc->seen[0], "%s", iface);
        tc->seen_name[tc->seen_count] = name;
        tc->seen_version[tc->seen_count] = version;
        tc->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        tc->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, wl_subcompositor_interface.name) == 0) {
        tc->subcompositor = wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        tc->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        uint32_t sv = version;
        if (tc->want_seat_version != 0u) {
            if (sv > tc->want_seat_version) sv = tc->want_seat_version;
        } else if (sv > 5u) {
            sv = 5u;
        }
        tc->seat_version = sv;
        tc->seat = wl_registry_bind(reg, name, &wl_seat_interface, sv);
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        tc->scale_manager = wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        tc->output_count++;
        if (tc->output == NULL) tc->output = wl_registry_bind(reg, name, &wl_output_interface, version < 2 ? version : 2);
        else if (!tc->other_output) tc->other_output = wl_registry_bind(reg, name, &wl_output_interface, 1);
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

extern uint64_t wmwl_test_drm_touch_host_open(void);
extern void wmwl_test_drm_touch_host_close(void);
extern int32_t wmwl_drm_poll_event(uint64_t handle, WmwlEvent *ev);
extern int32_t wmwl_drm_flush(uint64_t handle);
extern int32_t wmwl_test_drm_render_delay(uint64_t handle, uint32_t delay_ms);
extern int32_t wmwl_test_drm_frame(uint64_t handle, int32_t active, int32_t dirty,
                                   int32_t accepted, int32_t blocked, int32_t *out);
extern uint64_t wmwl_test_drm_sync_frame(uint64_t handle, int32_t dirty,
                                         int32_t accepted);

static int tc_pump(TClient *tc, int rounds) {
    WmwlHost *h = tc->host;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(tc->display);
        if (tc->pump_drm) {
            WmwlEvent ignored;
            wmwl_drm_poll_event(host_handle(), &ignored);
        } else host_pump_events(h);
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

static TClient *tc_open_seat(WmwlHost *h, uint32_t seat_version) {
    if (h->socket[0] == 0) return NULL;
    TClient *tc = calloc(1, sizeof *tc);
    if (tc == NULL) return NULL;
    tc->host = h;
    tc->want_seat_version = seat_version;
    tc->display = wl_display_connect(h->socket);
    if (tc->display == NULL) { free(tc); return NULL; }
    tc->registry = wl_display_get_registry(tc->display);
    wl_registry_add_listener(tc->registry, &tc_registry_listener, tc);
    tc_pump(tc, 6);
    return tc;
}

static TClient *tc_open(WmwlHost *h) {
    return tc_open_seat(h, 0u);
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
    (void)offer;
    tc->selection_count++;
}
static const struct wl_data_device_listener tc_dd_listener = {
    .data_offer = tc_dd_data_offer,
    .enter = tc_dd_enter,
    .leave = tc_dd_leave,
    .motion = tc_dd_motion,
    .drop = tc_dd_drop,
    .selection = tc_dd_selection,
};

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
    (void)p; (void)serial;
    TClient *tc = data;
    tc->ptr_enter_count++;
    tc->last_ptr_surface = s;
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
    (void)p; (void)time; (void)x; (void)y;
    TClient *tc = data;
    tc->ptr_motion_count++;
    tc_record_input(tc, TC_INPUT_EVENT_PTR_MOTION);
}
static void tc_pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                              uint32_t button, uint32_t state) {
    (void)p; (void)time; (void)button;
    TClient *tc = data;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) tc->last_button_serial = serial;
    tc->ptr_button_count++;
}
static void tc_pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t v) {
    (void)p;
    TClient *tc = data;
    tc->axis_count++;
    tc->axis_last_axis = axis;
    tc->axis_last_time = time;
    tc->axis_last_value = v;
    tc_record_axis(tc, TC_AXIS_EVENT_AXIS);
}
static void tc_pointer_frame(void *data, struct wl_pointer *p) {
    (void)p;
    TClient *tc = data;
    tc->axis_frame_count++;
    tc_record_axis(tc, TC_AXIS_EVENT_FRAME);
    tc->ptr_frame_count++;
    tc_record_input(tc, TC_INPUT_EVENT_PTR_FRAME);
}
static void tc_pointer_axis_source(void *data, struct wl_pointer *p, uint32_t src) {
    (void)p;
    TClient *tc = data;
    tc->axis_source_count++;
    tc->axis_source_last = src;
    tc_record_axis(tc, TC_AXIS_EVENT_SOURCE);
}
static void tc_pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)p;
    TClient *tc = data;
    tc->axis_stop_count++;
    tc->axis_stop_last_axis = axis;
    tc->axis_stop_last_time = time;
    tc_record_axis(tc, TC_AXIS_EVENT_STOP);
}
static void tc_pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {
    (void)p;
    TClient *tc = data;
    tc->axis_discrete_count++;
    tc->axis_discrete_last_axis = axis;
    tc->axis_discrete_last = d;
    tc_record_axis(tc, TC_AXIS_EVENT_DISCRETE);
}
static void tc_pointer_axis_value120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v120) {
    (void)p;
    TClient *tc = data;
    tc->axis_value120_count++;
    tc->axis_value120_last_axis = axis;
    tc->axis_value120_last = v120;
    tc_record_axis(tc, TC_AXIS_EVENT_VALUE120);
}
static void tc_pointer_axis_relative_direction(void *data, struct wl_pointer *p, uint32_t axis, uint32_t dir) {
    (void)p;
    TClient *tc = data;
    tc->axis_relative_count++;
    tc->axis_relative_last_axis = axis;
    tc->axis_relative_last_dir = dir;
    tc_record_axis(tc, TC_AXIS_EVENT_RELATIVE);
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
    .axis_value120 = tc_pointer_axis_value120,
    .axis_relative_direction = tc_pointer_axis_relative_direction,
};

static void tc_kb_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) {
    (void)data; (void)k; (void)format; (void)size;
    close(fd);
}
static void tc_kb_enter(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
                        struct wl_array *keys) {
    (void)k; (void)serial; (void)s; (void)keys;
    ((TClient *)data)->kb_enter_count++;
    uint32_t *code;
    wl_array_for_each(code, keys)
        if (*code == 56u) ((TClient *)data)->kb_enter_alt++;
}
static void tc_kb_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
    (void)k; (void)serial;
    TClient *tc = data;
    tc->kb_leave_count++;
    if (s == NULL) tc->kb_leave_null++;
}
static void tc_kb_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time,
                      uint32_t key, uint32_t state) {
    TClient *tc = data;
    (void)k; (void)serial;
    tc->kb_key_count++;
    if (tc->kb_event_count < TC_KB_EVENT_MAX) {
        TKbEvent *e = &tc->kb_events[tc->kb_event_count++];
        memset(e, 0, sizeof *e);
        e->kind = 1u;
        e->key = key;
        e->state = state;
        e->time = time;
    }
}
static void tc_kb_modifiers(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t dep,
                            uint32_t lat, uint32_t lock, uint32_t group) {
    TClient *tc = data;
    (void)k; (void)serial;
    tc->kb_mods_depressed = dep;
    tc->kb_mods_latched = lat;
    tc->kb_mods_locked = lock;
    tc->kb_mods_group = group;
    if (tc->kb_event_count < TC_KB_EVENT_MAX) {
        TKbEvent *e = &tc->kb_events[tc->kb_event_count++];
        memset(e, 0, sizeof *e);
        e->kind = 2u;
        e->depressed = dep;
        e->latched = lat;
        e->locked = lock;
        e->group = group;
    }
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
    struct wl_buffer *parent_buf = tc_shm_buffer(c, 200, 100, NULL);
    if (parent_buf != NULL) {
        wl_surface_attach(surf, parent_buf, 0, 0);
        wl_surface_damage(surf, 0, 0, 200, 100);
        wl_surface_commit(surf);
    }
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
     * dismisses the popup. Click over the parent toplevel so the client
     * actually receives a wl_pointer.button serial before grabbing. */
    c->pointer = wl_seat_get_pointer(c->seat);
    wl_pointer_add_listener(c->pointer, &tc_pointer_listener, c);
    tc_pump(c, 4);
    (void)wmwl_test_inject_pointer(handle, 450, 320, 0x110u, 1);
    (void)wmwl_test_inject_pointer(handle, 450, 320, 0x110u, 0);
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

/* A client binding during Qt startup must see no selection, even null.
 * Replay once on entry, suppress repeated updates and replay on re-entry. */
static int tc_focus_selection_recipient(TClient *client, TMapWin *recipient) {
    if (client->selection_count || client->offer ||
        !tc_map_toplevel(client, 0, 0, 80, 60, recipient)) return 0;
    if (!wmwl_focus(host_handle(), recipient->win)) return 0;
    keyboard_focus_update(client->host);
    tc_pump(client, 8);
    if (client->selection_count != 1 || !client->offer) return 0;
    struct wl_data_offer *stale = client->offer;
    client->offer = NULL;
    if (!wmwl_focus(host_handle(), 0)) return 0;
    tc_pump(client, 4);
    if (client->selection_count != 1) return 0;
    if (!wmwl_focus(host_handle(), recipient->win)) return 0;
    tc_pump(client, 4);
    if (client->selection_count != 2 || !client->offer || client->offer == stale) return 0;

    /* Re-entry must not revive the old offer. EOF proves that the host
     * closed the fd instead of forwarding it to the (unpolled) source. */
    int fds[2];
    if (pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) return 0;
    wl_data_offer_receive(stale, "text/plain;charset=utf-8", fds[1]);
    close(fds[1]);
    wl_data_offer_destroy(stale);
    tc_pump(client, 4);
    char byte;
    ssize_t received = read(fds[0], &byte, 1);
    close(fds[0]);
    return received == 0;
}

int32_t wmwl_test_clipboard(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *a = tc_open(h);
    TClient *b = tc_open(h);
    int32_t rc = 0;
    TMapWin recipient = {0};
    if (a == NULL || b == NULL) goto out;
    if (a->ddm == NULL || b->ddm == NULL || a->seat == NULL || b->seat == NULL) goto out;

    a->data_device = wl_data_device_manager_get_data_device(a->ddm, a->seat);
    wl_data_device_add_listener(a->data_device, &tc_dd_listener, a);
    b->data_device = wl_data_device_manager_get_data_device(b->ddm, b->seat);
    wl_data_device_add_listener(b->data_device, &tc_dd_listener, b);
    tc_pump(a, 4);
    tc_pump(b, 4);

    TSource ts;
    snprintf(ts.text, sizeof ts.text, "hello nested clipboard");
    struct wl_data_source *src = wl_data_device_manager_create_data_source(a->ddm);
    wl_data_source_add_listener(src, &tc_source_listener, &ts);
    wl_data_source_offer(src, "text/plain;charset=utf-8");
    wl_data_source_offer(src, "UTF8_STRING");
    wl_data_device_set_selection(a->data_device, src, 1u);
    tc_pump(a, 8);
    tc_pump(b, 8);

    if (!tc_focus_selection_recipient(b, &recipient)) goto out;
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
    tc_map_win_destroy(&recipient);
    tc_close(a);
    tc_close(b);
    return rc;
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
    /* A right tile expands leftward. Withhold the replacement until
     * after the final frame, then commit it without another WM tick. */
    WmwlSurface *tile = surface_by_id(h, mw.win);
    if (!tile || !wmwl_configure(handle, mw.win, 100, 20, 100, 90)) goto out;
    uint32_t resize_serial = 0;
    for (int x = 80; x >= 0; x -= 20) {
        if (!wmwl_animate_surface(handle, mw.win, x, 20, 200 - x, 90, 200, 90, 1, 0)) goto out;
        if (tile->sx != 100 || tile->sw != 200) goto out;
        if (x == 80) resize_serial = tile->configure_serial;
        if (!resize_serial || tile->configure_serial != resize_serial) goto out;
        if (!capture_scene_rgba(h, 0, 0, 200, 150, px)) goto out;
        if (px[(60u * 200u + 190u) * 4u] <= 0x60u) goto out;
    }
    uint8_t *wide_data = NULL;
    struct wl_buffer *wide = tc_shm_buffer(c, 200, 80, &wide_data);
    if (!wide) goto out;
    memset(wide_data, 0xff, 200u * 80u * 4u);
    munmap(wide_data, 200u * 80u * 4u);
    xdg_surface_set_window_geometry(mw.xs, 0, -10, 200, 90);
    wl_surface_attach(mw.surf, wide, 0, 0);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    if (tile->sx != 0 || tile->resize_far_x) goto out_wide;
    /* Restore the right tile while the wide buffer is still committed.
     * Clip to the displayed frame, keeping the right edge interactive. */
    if (!wmwl_animate_surface(handle, mw.win, 60, 20, 140, 90, 100, 90, 1, 0)) goto out_wide;
    if (!capture_scene_rgba(h, 0, 0, 200, 150, px)) goto out_wide;
    if (px[(60u * 200u + 190u) * 4u] != 0xff || px[(60u * 200u + 30u) * 4u] == 0xff ||
        surface_at(h, 190, 60) != tile || surface_at(h, 30, 60) == tile) goto out_wide;
    /* A client rounds down the final configure. Its new logical frame
     * must be reported exactly once, preserving the stationary right edge. */
    if (!wmwl_animate_surface(handle, mw.win, 100, 20, 100, 90, 100, 90, 1, 0)) goto out_wide;
    tc_pump(c, 8);
    WmwlEvent event;
    while (pop_event(h, &event)) {}
    xdg_surface_set_window_geometry(mw.xs, 0, -10, 86, 74);
    wl_surface_commit(mw.surf);
    wl_surface_commit(mw.surf);
    tc_pump(c, 8);
    int observed = 0;
    while (pop_event(h, &event)) {
        if (event.kind != WM_EVENT_COMMITTED_SIZE) continue;
        if (event.win != mw.win || event.x != 100 || event.y != 90 ||
            event.w != 86 || event.h != 74 || event.mode != 1) goto out_wide;
        observed++;
    }
    if (observed != 1 || tile->sx != 114 || tile->resize_frame_w ||
        tile->resize_far_x || surface_at(h, 113, 60) == tile ||
        surface_at(h, 114, 60) != tile) goto out_wide;
    rc = 1;
out_wide:
    wl_buffer_destroy(wide);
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
    /* Every configure the compositor sent (a resize must produce another). */
    int configure_count;
    struct wl_proxy *proxy;
    struct wl_surface *surface;
} TLayer;

static void tc_layer_configure(void *data, struct wl_proxy *p, uint32_t serial, uint32_t w, uint32_t h) {
    TLayer *l = data;
    l->serial = serial;
    l->w = w;
    l->h = h;
    l->configured = 1;
    l->configure_count++;
    wl_proxy_marshal_flags(p, LAYER_ACK, NULL, wl_proxy_get_version(p), 0, serial);
}
static void tc_layer_closed(void *data, struct wl_proxy *p) { (void)data; (void)p; }
static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, struct wl_proxy *);
} tc_layer_listener = { tc_layer_configure, tc_layer_closed };

/* Map one layer surface; returns 1 when it reached the compositor.
 * `kb` is wlr-layer-shell keyboard interactivity (0 none, 1 exclusive,
 * 2 on-demand). */
static int tc_layer_map(TClient *c, uint32_t anchor, int32_t exclusive, int32_t size,
                        uint32_t layer, uint32_t kb, TLayer *out) {
    if (c->layer_shell == NULL || c->compositor == NULL || c->shm == NULL) return 0;
    struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
    struct wl_proxy *ls = wl_proxy_marshal_flags(c->layer_shell, LAYER_GET_SURFACE,
                                                &zwlr_layer_surface_v1_interface,
                                                wl_proxy_get_version(c->layer_shell), 0,
                                                NULL, surf, c->output, layer, "test");
    if (ls == NULL) return 0;
    wl_proxy_add_listener(ls, (void (**)(void))&tc_layer_listener, out);
    out->proxy = ls;
    out->surface = surf;
    wl_proxy_marshal_flags(ls, LAYER_SET_ANCHOR, NULL, wl_proxy_get_version(ls), 0, anchor);
    wl_proxy_marshal_flags(ls, LAYER_SET_EXCLUSIVE, NULL, wl_proxy_get_version(ls), 0, exclusive);
    wl_proxy_marshal_flags(ls, LAYER_SET_SIZE, NULL, wl_proxy_get_version(ls), 0, 0u, (uint32_t)size);
    wl_proxy_marshal_flags(ls, LAYER_SET_KEYBOARD, NULL, wl_proxy_get_version(ls), 0, kb);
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

/* Maps a top and a bottom exclusive layer surface from a real client, then
 * reports their raw reservation inputs; Blood computes the reserves and the
 * work area (layer_reserve/layer_work_area). Returns the info count, or -1
 * without a host socket. */
int32_t wmwl_test_layer_zone(uint64_t handle, WmwlLayerInfo *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0 || out == NULL || out_len == 0) return -1;
    TClient *c = tc_open(h);
    int32_t rc = 0;
    if (c == NULL) return 0;
    TLayer top = { 0 };
    TLayer bottom = { 0 };
    if (!tc_layer_map(c, 1u, 20, 20, 2u, 0u, &top)) goto out;      /* top edge, 20px */
    if (c->other_output) c->output = c->other_output;
    if (!tc_layer_map(c, 2u, 30, 30, 1u, 0u, &bottom)) goto out;   /* bottom edge, 30px */
    if (c->other_output) {
        if (top.w != 640 || bottom.w != 400) goto out;
        WmwlSurface *hit = surface_at(h, 840, 585);
        if (!hit || hit->role != WM_ROLE_LAYER || hit->sx != 640 || hit->sy != 570) goto out;
    }
    /* wvkbd supplies its layer parent between popup creation and commit. */
    struct wl_surface *child = wl_compositor_create_surface(c->compositor);
    struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, child);
    xdg_surface_add_listener(xs, &tc_xs_listener, NULL);
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
    xdg_positioner_set_size(pos, 20, 20);
    xdg_positioner_set_anchor_rect(pos, 0, 0, 8, 8);
    TPopup popup = {0};
    struct xdg_popup *pop = xdg_surface_get_popup(xs, NULL, pos);
    xdg_popup_add_listener(pop, &tc_popup_listener, &popup);
    wl_proxy_marshal_flags(bottom.proxy, LAYER_GET_POPUP, NULL, 1, 0, pop);
    wl_surface_commit(child);
    tc_pump(c, 6);
    if (!popup.configured || wl_display_get_error(c->display)) goto out;
    xdg_popup_destroy(pop);
    xdg_positioner_destroy(pos);
    xdg_surface_destroy(xs);
    wl_surface_destroy(child);
    tc_pump(c, 6);
    rc = (int32_t)wmwl_layer_infos(handle, out, out_len);
    if (rc == 0) fprintf(stderr, "instantwm[test]: layer infos empty\n");
out:
    tc_close(c);
    return rc;
}

/* --- layer-shell keyboard focus ----------------------------------------- */

int32_t wmwl_test_layer_focus_policy(uint32_t layer, uint32_t interactivity, int32_t mapped, int32_t user) {
    return (int32_t)layer_focus_policy(layer, interactivity, mapped != 0, user != 0);
}

static int tc_layer_submit(WmwlHost *host) {
    (void)host;
    return 1;
}

/* A menu-like layer surface with exclusive keyboard interactivity must get
 * wl_keyboard.enter as soon as it maps (and then keys); an on-demand surface
 * only after a click on it. */
int32_t wmwl_test_layer_focus(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int auto_enter = 0, got_key = 0, demand_idle = 0, demand_click = 0;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    tc_get_input(c);
    wmwl_test_drm_touch_host_open();
    c->pump_drm = 1;
    /* A delivered Alt is already held when the exclusive picker maps. */
    h->key_state[56] = 1;
    TLayer auto_layer = { 0, 0, 0, 0 };
    if (!tc_layer_map(c, 1u, -1, 32, 3u, 1u, &auto_layer)) goto out; /* overlay, exclusive */
    tc_pump(c, 8);
    c->pump_drm = 0;
    wmwl_test_drm_touch_host_close();
    auto_enter = c->kb_enter_count > 0 && c->kb_enter_alt > 0;
    WmwlEvent hover_event;
    while (pop_event(h, &hover_event)) {}
    host_pointer_motion_full(h, 99.0, 99.0, 1, 1, 1, 1, 1);
    while (pop_event(h, &hover_event)) {
        if (hover_event.kind == WM_EVENT_MOTION || hover_event.kind == WM_EVENT_ENTER) goto out;
    }
    /* The menu has submitted its real size while the bootstrap frame
     * is in flight. Its next read must include a live configure, even
     * when it has already destroyed the bootstrap buffer proxy. */
    int count = auto_layer.configure_count;
    wl_proxy_marshal_flags(auto_layer.proxy, LAYER_SET_SIZE, NULL,
                           wl_proxy_get_version(auto_layer.proxy), 0, 128u, 48u);
    wl_surface_commit(auto_layer.surface);
    if (wl_display_flush(c->display) < 0) goto out;
    h->dirty = 1;
    if (!host_flush(h, tc_layer_submit)) goto out;
    struct pollfd ready = {wl_display_get_fd(c->display), POLLIN, 0};
    if (poll(&ready, 1, 0) != 1 || wl_display_dispatch(c->display) < 0 ||
        auto_layer.configure_count <= count || auto_layer.h != 48u) goto out;
    host_key(h, 56, 0);
    if (h->key_state[56] != 0 || !tc_pump(c, 4)) goto out;
    c->kb_key_count = 0;
    /* An exclusive layer menu owns the keyboard: the key reaches it and the
     * WM shortcut queue stays quiet (Rust ShortcutSuppression::ExclusiveLayer). */
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
    wmwl_test_inject_key(handle, 30u, 1);
    tc_pump(c, 4);
    int wm_saw_key = 0;
    while (pop_event(h, &ev)) { if (ev.kind == WM_EVENT_KEY_PRESS) wm_saw_key = 1; }
    got_key = c->kb_key_count > 0 && !wm_saw_key;
    wmwl_test_inject_key(handle, 30u, 0);
    tc_pump(c, 4);
    /* Closing the client unmaps the surface: focus must fall back cleanly. */
    tc_close(c);
    c = tc_open(h);
    if (c == NULL) return 0;
    tc_get_input(c);
    /* The menu has disconnected. Super+Return must reach Blood again. */
    while (pop_event(h, &ev)) {}
    host_key(h, 125, 1);
    host_key(h, 28, 1);
    int shortcut = 0;
    while (pop_event(h, &ev))
        if (ev.kind == WM_EVENT_KEY_PRESS && ev.keysym == XKB_KEY_Return && (ev.mods & 64))
            shortcut = 1;
    host_key(h, 28, 0);
    host_key(h, 125, 0);
    if (!shortcut) goto out;
    TLayer demand_layer = { 0, 0, 0, 0 };
    if (!tc_layer_map(c, 1u, -1, 32, 3u, 2u, &demand_layer)) goto out; /* overlay, on-demand */
    tc_pump(c, 8);
    demand_idle = c->kb_enter_count == 0;
    /* The surface is anchored top-left, 640x32: click inside it. */
    wmwl_test_inject_pointer(handle, 10, 10, 1u, 1);
    tc_pump(c, 6);
    demand_click = c->kb_enter_count > 0;
    wmwl_test_inject_pointer(handle, 10, 10, 1u, 0);
    tc_pump(c, 2);
    rc = (auto_enter && got_key && demand_idle && demand_click) ? 1 : 0;
    if (rc == 0) fprintf(stderr, "instantwm[test]: layer focus auto=%d key=%d demand-idle=%d demand-click=%d\n",
                        auto_enter, got_key, demand_idle, demand_click);
out:
    if (c->pump_drm) {
        c->pump_drm = 0;
        wmwl_test_drm_touch_host_close();
    }
    tc_close(c);
    return rc;
}

/* --- layer menu pointer routing and arrangement ------------------------- */

/* Attach an opaque solid-colour buffer to a mapped layer surface: the capture
 * test needs pixels it can identify. Returns the buffer (never destroyed: the
 * compositor holds the committed state, and the test host dies right after). */
static struct wl_buffer *tc_layer_paint(TClient *c, TLayer *l, int32_t w, int32_t ht, uint32_t argb) {
    uint8_t *data = NULL;
    struct wl_buffer *buf = tc_shm_buffer(c, w, ht, &data);
    if (buf == NULL || data == NULL) return NULL;
    for (int32_t i = 0; i < w * ht; i++) memcpy(data + (size_t)i * 4u, &argb, 4u);
    wl_surface_attach(l->surface, buf, 0, 0);
    wl_surface_damage(l->surface, 0, 0, w, ht);
    wl_surface_commit(l->surface);
    return buf;
}

/* A menu layer surface with a fullscreen click shield mapped after it: the
 * pointer must reach the menu inside its rectangle (the shield is only the
 * outside-click catcher) and a press there must be delivered to the menu.
 * Regression: hit testing walked the layer list head first, so the
 * later-mapped shield swallowed every menu event; instantmenu saw an
 * "outside" press and closed instead of selecting. */
int32_t wmwl_test_layer_menu_pointer(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    tc_get_input(c);
    int32_t rc = 0;
    int shield_got = 0, menu_got = 0, clicked = 0;
    TLayer menu = { 0, 0, 0, 0, 0, NULL, NULL };
    TLayer shield = { 0, 0, 0, 0, 0, NULL, NULL };
    if (!tc_layer_map(c, 1u | 4u, -1, 200, 3u, 1u, &menu)) goto out;          /* overlay menu */
    if (!tc_layer_map(c, 1u | 2u | 4u | 8u, -1, h->height, 3u, 0u, &shield)) goto out; /* shield, later */
    tc_pump(c, 4);
    /* Below the menu the shield owns the pointer. */
    wmwl_test_inject_pointer(handle, 10, 300, 0u, 0);
    tc_pump(c, 4);
    shield_got = c->last_ptr_surface == shield.surface;
    /* Inside the menu the menu wins even though the shield mapped later. */
    wmwl_test_inject_pointer(handle, 10, 10, 0u, 0);
    tc_pump(c, 4);
    menu_got = c->last_ptr_surface == menu.surface;
    /* A press is delivered as wl_pointer.button (instantmenu's row select). */
    c->ptr_button_count = 0;
    wmwl_test_inject_pointer(handle, 10, 10, 1u, 1);
    tc_pump(c, 4);
    clicked = c->ptr_button_count >= 1;
    wmwl_test_inject_pointer(handle, 10, 10, 1u, 0);
    tc_pump(c, 2);
    rc = (shield_got && menu_got && clicked) ? 1 : 0;
    if (rc == 0) fprintf(stderr, "instantwm[test]: layer menu pointer shield=%d menu=%d click=%d\n",
                        shield_got, menu_got, clicked);
out:
    tc_close(c);
    return rc;
}

/* A mapped layer surface that asks for a new size (instantmenu's reflow after
 * the items stream in) must get a fresh configure. Regression: only the first
 * configure was ever sent, so the menu stayed clipped to its bootstrap
 * height. */
int32_t wmwl_test_layer_resize(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TLayer menu = { 0, 0, 0, 0, 0, NULL, NULL };
    if (!tc_layer_map(c, 1u | 4u, -1, 32, 3u, 1u, &menu)) goto out;
    int before = menu.configure_count;
    uint32_t before_h = menu.h;
    /* Same request sequence as instantmenu's resize_window + commit. */
    wl_proxy_marshal_flags(menu.proxy, LAYER_SET_SIZE, NULL,
                          wl_proxy_get_version(menu.proxy), 0, 0u, 64u);
    wl_surface_commit(menu.surface);
    tc_pump(c, 8);
    rc = (before_h == 32u && menu.configure_count > before && menu.h == 64u) ? 1 : 0;
    if (rc == 0) fprintf(stderr, "instantwm[test]: layer resize before=%u configures=%d->%d h=%u\n",
                        before_h, before, menu.configure_count, menu.h);
out:
    tc_close(c);
    return rc;
}

/* A shutdown-menu-style client (overlay layer, exclusive keyboard, top
 * anchored) maps and is actually composited: capture the scene and find its
 * opaque pixels under the bar. */
int32_t wmwl_test_layer_menu_capture(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    uint8_t *px = NULL;
    TClient *c = NULL;
    TLayer menu = { 0, 0, 0, 0, 0, NULL, NULL };
    uint32_t bar = wmwl_create_bar(handle, 0, 0, h->width, 10);
    if (bar == 0) return 0;
    wmwl_draw_begin(handle, bar, h->width, 10);
    wmwl_draw_rect(handle, 0, 0, h->width, 10, 0xFFFF0000u); /* opaque red */
    wmwl_draw_present(handle, bar);
    c = tc_open(h);
    if (c == NULL) goto out;
    if (!tc_layer_map(c, 1u | 4u, -1, 100, 3u, 1u, &menu)) goto out;
    if (tc_layer_paint(c, &menu, 64, 100, 0xFF00FF00u) == NULL) goto out; /* opaque green */
    tc_pump(c, 6);
    px = calloc(1, (size_t)h->width * (size_t)h->height * 4u);
    if (px == NULL) goto out;
    if (!capture_scene_rgba(h, 0, 0, h->width, h->height, px)) { rc = -1; goto out; } /* no GL: skip */
    size_t bar_px = (5u * (size_t)h->width + 100u) * 4u;
    size_t menu_px = (12u * (size_t)h->width + 5u) * 4u;
    /* The bar is visible outside the menu's x range; the menu is visible
     * where it maps. Both hold whichever of the two is stacked on top, so
     * this is a "the menu is composited" check, not an order check. */
    int bar_ok = px[bar_px] > 0xC0u && px[bar_px + 1u] < 0x40u && px[bar_px + 2u] < 0x40u;
    int menu_ok = px[menu_px + 1u] > 0xC0u && px[menu_px] < 0x40u && px[menu_px + 2u] < 0x40u;
    rc = (bar_ok && menu_ok) ? 1 : 0;
    if (rc == 0) fprintf(stderr, "instantwm[test]: layer capture bar=%d menu=%d\n", bar_ok, menu_ok);
out:
    free(px);
    tc_close(c);
    return rc;
}

/* wl_buffer.release bookkeeping: the single release token per buffer is the
 * lifecycle invariant the compositor must preserve. */
static void tc_buffer_release(void *data, struct wl_buffer *buf) {
    (void)buf;
    (*(int *)data)++;
}
static const struct wl_buffer_listener tc_buffer_listener = { tc_buffer_release };

/* wl_callback.frame bookkeeping: every request must be answered exactly once. */
static void tc_lifecycle_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)cb;
    (void)time;
    (*(int *)data)++;
}
static const struct wl_callback_listener tc_lifecycle_frame_listener = { tc_lifecycle_frame_done };

/* A client that redraws into the buffer it already attached and commits it
 * again must have the new pixels composited. Regression: the attach path keeps
 * the current buffer without invalidating its texture, so the renderer kept
 * sampling the old pixels (instantmenu's hover highlight never appeared).
 * Also checks the release lifecycle: every committed use of the buffer must
 * come back as exactly one wl_buffer.release, including a re-attach of the
 * buffer that is already current (busy was cleared by the last present and
 * must be re-armed, or single-buffered clients stall forever). */
/* Partial-damage pipeline regression: real shm layer commits exercise the
 * retained scene FBO, wl_surface.damage/damage_buffer, partial shm texture
 * uploads, and full-damage invalidation on detach. Pixels are read from an
 * output-sized presentation pbuffer, not from a fresh capture path. */
static int damage_px_near(const uint8_t *px, int32_t w, int32_t x, int32_t y,
                          int r, int g, int b) {
    const uint8_t *p = px + ((size_t)y * (size_t)w + (size_t)x) * 4u;
    return abs((int)p[0] - r) < 12 && abs((int)p[1] - g) < 12
        && abs((int)p[2] - b) < 12;
}

/* Model an aged back buffer with a sentinel outside the repair. Exercise
 * the same C ABI, GLES scissor and top-down conversion as direct DRM. */
static int damage_check_repair(WmwlHost *h) {
    const EGLint attrs[] = { EGL_WIDTH, 64, EGL_HEIGHT, 48, EGL_NONE };
    EGLSurface old = h->egl_surface;
    EGLSurface pb = eglCreatePbufferSurface(h->egl_display, h->egl_config, attrs);
    if (pb == EGL_NO_SURFACE) return 0;
    int ok = 0;
    if (eglMakeCurrent(h->egl_display, pb, pb, h->egl_context)) {
        h->egl_surface = pb;
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        render_output_scene(h, 64, 48, 0, 0, 0, 1.0, (WmwlMirror){0},
                            CURSOR_PASS_NONE, (WmwlRect){ 0, 4, 64, 13 });
        uint8_t px[48][4];
        glReadPixels(5, 0, 1, 48, GL_RGBA, GL_UNSIGNED_BYTE, px);
        ok = glGetError() == GL_NO_ERROR;
        for (int y = 0; y < 48; y++) {
            int inside = y >= 4 && y < 17;
            if (px[47-y][inside ? 0 : 2] < 240) ok = 0;
        }
        h->egl_surface = old;
        if (!eglMakeCurrent(h->egl_display, old, old, h->egl_context)) ok = 0;
    }
    eglDestroySurface(h->egl_display, pb);
    return ok;
}

int32_t wmwl_test_damage_partial(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    uint8_t *data = NULL;
    uint8_t *px = NULL;
    struct wl_buffer *buf = NULL;
    TLayer menu = { 0, 0, 0, 0, 0, NULL, NULL };
    if (!tc_layer_map(c, 1u | 4u, -1, 48, 3u, 0u, &menu)) goto out;
    buf = tc_shm_buffer(c, 64, 48, &data);
    if (buf == NULL || data == NULL) goto out;
    size_t len = (size_t)h->width * 4u * (size_t)h->height;
    px = calloc(1, len);
    if (px == NULL) goto out;

    uint32_t red = 0xFFFF0000u;
    for (int i = 0; i < 64 * 48; i++) memcpy(data + (size_t)i * 4u, &red, 4u);
    wl_surface_attach(menu.surface, buf, 0, 0);
    wl_surface_damage(menu.surface, 0, 0, 64, 48);
    wl_surface_commit(menu.surface);
    tc_pump(c, 6);
    if (wmwl_test_present_read(handle, px, len) != 1) goto out;
    tc_pump(c, 2);
    if (!damage_px_near(px, h->width, 5, 5, 255, 0, 0)) goto out;

    if (!damage_check_repair(h)) goto out;

    /* Small surface-local damage: retained FBO rebuilds once, then updates. */
    uint32_t green = 0xFF00FF00u;
    for (int y = 10; y < 20; y++) {
        for (int x = 10; x < 20; x++) {
            memcpy(data + ((size_t)y * 64u + (size_t)x) * 4u, &green, 4u);
        }
    }
    wl_surface_attach(menu.surface, buf, 0, 0);
    wl_surface_damage(menu.surface, 10, 10, 10, 10);
    wl_surface_commit(menu.surface);
    tc_pump(c, 6);
    int32_t dmg = wmwl_test_frame_damage(handle);
    if ((dmg & 0x10000) != 0 || (dmg & 0xffff) <= 0) goto out;
    if (wmwl_test_present_read(handle, px, len) != 1) goto out;
    tc_pump(c, 2);
    if (!damage_px_near(px, h->width, 15, 15, 0, 255, 0)) goto out;
    if (!damage_px_near(px, h->width, 40, 10, 255, 0, 0)) goto out;

    /* Second partial frame: slot is valid, only the damage rect is redrawn. */
    uint32_t blue = 0xFF0000FFu;
    for (int y = 30; y < 40; y++) {
        for (int x = 30; x < 40; x++) {
            memcpy(data + ((size_t)y * 64u + (size_t)x) * 4u, &blue, 4u);
        }
    }
    wl_surface_attach(menu.surface, buf, 0, 0);
    wl_surface_damage(menu.surface, 30, 30, 10, 10);
    wl_surface_commit(menu.surface);
    tc_pump(c, 6);
    dmg = wmwl_test_frame_damage(handle);
    if ((dmg & 0x10000) != 0 || (dmg & 0xffff) <= 0) goto out;
    if (wmwl_test_present_read(handle, px, len) != 1) goto out;
    tc_pump(c, 2);
    if (!damage_px_near(px, h->width, 35, 35, 0, 0, 255)) goto out;
    if (!damage_px_near(px, h->width, 15, 15, 0, 255, 0)) goto out;
    if (!damage_px_near(px, h->width, 5, 30, 255, 0, 0)) goto out;

    /* wl_surface.damage_buffer: buffer coordinates upload/redraw the rect. */
    uint32_t yellow = 0xFFFFFF00u;
    for (int y = 5; y < 10; y++) {
        for (int x = 5; x < 10; x++) {
            memcpy(data + ((size_t)y * 64u + (size_t)x) * 4u, &yellow, 4u);
        }
    }
    wl_surface_attach(menu.surface, buf, 0, 0);
    wl_surface_damage_buffer(menu.surface, 5, 5, 5, 5);
    wl_surface_commit(menu.surface);
    tc_pump(c, 6);
    dmg = wmwl_test_frame_damage(handle);
    if ((dmg & 0x10000) != 0 || (dmg & 0xffff) <= 0) goto out;
    if (wmwl_test_present_read(handle, px, len) != 1) goto out;
    tc_pump(c, 2);
    if (!damage_px_near(px, h->width, 7, 7, 255, 255, 0)) goto out;
    if (!damage_px_near(px, h->width, 15, 15, 0, 255, 0)) goto out;
    if (!damage_px_near(px, h->width, 35, 35, 0, 0, 255)) goto out;

    /* Alternating shm buffers: switching buffers must not reuse stale pixels
     * from the new buffer's previous texture contents outside the damage. */
    uint8_t *data2 = NULL;
    struct wl_buffer *buf2 = tc_shm_buffer(c, 64, 48, &data2);
    if (buf2 == NULL || data2 == NULL) goto out;
    for (int i = 0; i < 64 * 48; i++) memcpy(data2 + (size_t)i * 4u, &red, 4u);
    wl_surface_attach(menu.surface, buf2, 0, 0);
    wl_surface_damage(menu.surface, 0, 0, 64, 48);
    wl_surface_commit(menu.surface);
    tc_pump(c, 6);
    if (wmwl_test_present_read(handle, px, len) != 1) goto out;
    tc_pump(c, 2);
    if (!damage_px_near(px, h->width, 15, 15, 255, 0, 0)) goto out;
    WmwlSurface *overlay = wl_container_of(h->layers[3].next, overlay, link_layer);
    if (!overlay->buffer || !overlay->buffer->tex_valid) goto out;
    GLuint prior_texture = overlay->buffer->tex;
    for (int i = 0; i < 64 * 48; i++) memcpy(data + (size_t)i * 4u, &red, 4u);
    for (int y = 10; y < 20; y++) {
        for (int x = 10; x < 20; x++) {
            memcpy(data + ((size_t)y * 64u + (size_t)x) * 4u, &green, 4u);
        }
    }
    wl_surface_attach(menu.surface, buf, 0, 0);
    wl_surface_damage(menu.surface, 10, 10, 10, 10);
    wl_surface_commit(menu.surface);
    tc_pump(c, 6);
    dmg = wmwl_test_frame_damage(handle);
    if ((dmg & 0x10000) != 0 || (dmg & 0xffff) <= 0) goto out;
    if (wmwl_test_present_read(handle, px, len) != 1) goto out;
    tc_pump(c, 2);
    if (!damage_px_near(px, h->width, 15, 15, 0, 255, 0)) goto out;
    if (overlay->buffer->tex != prior_texture) goto out;
    if (!damage_px_near(px, h->width, 35, 35, 255, 0, 0)) goto out;
    if (!damage_px_near(px, h->width, 7, 7, 255, 0, 0)) goto out;

    /* Detach is structural: the old surface pixels must disappear. */
    wl_surface_attach(menu.surface, NULL, 0, 0);
    wl_surface_commit(menu.surface);
    tc_pump(c, 6);
    dmg = wmwl_test_frame_damage(handle);
    if ((dmg & 0x10000) == 0) goto out;
    if (wmwl_test_present_read(handle, px, len) != 1) goto out;
    tc_pump(c, 2);
    if (!damage_px_near(px, h->width, 15, 15, 23, 26, 33)) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: partial damage check failed\n");
    free(px);
    tc_close(c);
    return rc;
}

int32_t wmwl_test_reattach_redraw(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int releases = 0;
    uint8_t *data = NULL;
    uint8_t *px = NULL;
    struct wl_buffer *buf = NULL;
    TLayer menu = { 0, 0, 0, 0, 0, NULL, NULL };
    if (!tc_layer_map(c, 1u | 4u, -1, 48, 3u, 0u, &menu)) goto out;
    buf = tc_shm_buffer(c, 64, 48, &data);
    if (buf == NULL || data == NULL) goto out;
    wl_buffer_add_listener(buf, &tc_buffer_listener, &releases);
    uint32_t red = 0xFFFF0000u;
    for (int i = 0; i < 64 * 48; i++) memcpy(data + (size_t)i * 4u, &red, 4u);
    wl_surface_attach(menu.surface, buf, 0, 0);
    wl_surface_damage(menu.surface, 0, 0, 64, 48);
    wl_surface_commit(menu.surface);
    tc_pump(c, 6);
    wmwl_flush(handle); /* one present: the buffer must be released */
    tc_pump(c, 2);
    if (releases != 1) {
        fprintf(stderr, "instantwm[test]: first present releases=%d\n", releases);
        goto out;
    }
    px = calloc(1, 64u * 48u * 4u);
    if (px == NULL) goto out;
    /* Capture once so the red pixels really become the buffer's texture. */
    if (!capture_scene_rgba(h, 0, 0, 64, 48, px)) { rc = -1; goto out; }
    /* Redraw into the same buffer and re-attach it. */
    uint32_t green = 0xFF00FF00u;
    for (int i = 0; i < 64 * 48; i++) memcpy(data + (size_t)i * 4u, &green, 4u);
    wl_surface_attach(menu.surface, buf, 0, 0);
    wl_surface_damage(menu.surface, 0, 0, 64, 48);
    wl_surface_commit(menu.surface);
    tc_pump(c, 6);
    wmwl_flush(handle); /* the re-attach is a new use: release again */
    tc_pump(c, 2);
    if (releases != 2) {
        fprintf(stderr, "instantwm[test]: re-attach releases=%d (expected 2)\n", releases);
        goto out;
    }
    memset(px, 0, 64u * 48u * 4u);
    if (!capture_scene_rgba(h, 0, 0, 64, 48, px)) { rc = -1; goto out; } /* no GL: skip */
    size_t at = (5u * 64u + 5u) * 4u;
    int still_red = px[at] > 0xC0u && px[at + 1u] < 0x40u && px[at + 2u] < 0x40u;
    int now_green = px[at + 1u] > 0xC0u && px[at] < 0x40u && px[at + 2u] < 0x40u;
    rc = (now_green && !still_red) ? 1 : 0;
    if (rc == 0) fprintf(stderr, "instantwm[test]: reattach red=%d green=%d\n", still_red, now_green);
out:
    free(px);
    tc_close(c);
    return rc;
}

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
    TMapWin mw = {0};
    struct wl_buffer *buf = NULL;
    if (c == NULL) return 0;
    if (c->inhibit_manager == NULL || c->idle_notifier == NULL || c->compositor == NULL || c->seat == NULL) goto out;
    if (!tc_map_toplevel(c, 0, 0, 64, 64, &mw)) goto out;
    buf = tc_shm_buffer(c, 64, 64, NULL);
    if (!buf) goto out;
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    struct wl_proxy *inhibitor = wl_proxy_marshal_flags(c->inhibit_manager, IDLE_INHIBIT_CREATE,
                                                       &zwp_idle_inhibitor_v1_interface,
                                                       wl_proxy_get_version(c->inhibit_manager), 0,
                                                       NULL, mw.surf);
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
    /* Keep the same inhibitor alive across two tag changes. */
    if (!wmwl_set_presented(handle, mw.win, 0) || wmwl_idle_inhibited(handle)) goto out;
    tc_idle_pump(c, 80);
    if (!idle.idled) goto out;
    if (!wmwl_set_presented(handle, mw.win, 1) || !wmwl_idle_inhibited(handle)) goto out;
    (void)wmwl_test_inject_key(handle, 30, 1);
    (void)wmwl_test_inject_key(handle, 30, 0);
    tc_idle_pump(c, 40);
    if (!idle.resumed || idle.idled != 1) goto out;
    idle.idled = idle.resumed = 0;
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
out:
    if (buf) wl_buffer_destroy(buf);
    tc_map_win_destroy(&mw);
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

static void tc_preferred_scale(void *data, struct wl_proxy *proxy, uint32_t scale) {
    (void)proxy;
    *(uint32_t *)data = scale;
}
static const struct {
    void (*preferred)(void *, struct wl_proxy *, uint32_t);
} tc_preferred_listener = {tc_preferred_scale};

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
    if (!ls.configured) goto out_surface;
    if (h->connector_count == 2) {
        if (ls.w != 640 || ls.h != 480 || !c->other_output) goto out_surface;
        struct wl_surface *other = wl_compositor_create_surface(c->compositor);
        TLockSurface second = {0};
        struct wl_proxy *ls2 = wl_proxy_marshal_flags(lk, LOCK_GET_SURFACE,
            &ext_session_lock_surface_v1_interface, wl_proxy_get_version(lk), 0,
            NULL, other, c->other_output);
        wl_proxy_add_listener(ls2, (void (**)(void))&tc_lock_surface_listener, &second);
        tc_pump(c, 8);
        if (!second.configured || second.w != 400 || second.h != 600 ||
            wl_display_get_error(c->display)) goto out_surface;
        if (!c->scale_manager) goto out_surface;
        uint32_t preferred = 0;
        struct wl_proxy *fs = wl_proxy_marshal_flags(c->scale_manager, 1, &wp_fractional_scale_v1_interface,
                                                     1, 0, NULL, other);
        wl_proxy_add_listener(fs, (void (**)(void))&tc_preferred_listener, &preferred);
        tc_pump(c, 4);
        if (preferred != 180) goto out_surface;
        wl_proxy_marshal_flags(fs, 0, NULL, 1, WL_MARSHAL_FLAG_DESTROY);
        wl_surface_destroy(other);
        tc_pump(c, 4);
    } else {
        if (ls.w != (uint32_t)h->width || ls.h != (uint32_t)h->height) goto out_surface;
        uint32_t first = ls.serial;
        if (!wmwl_apply_output_config(handle, 1, 800, 600, 60000, 0, 0, 0, 2)) goto out_surface;
        tc_pump(c, 8);
        if (ls.serial == first || ls.w != 400 || ls.h != 300) goto out_surface;
    }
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
static void tc_frame_dmabuf(void *data, struct wl_proxy *p, uint32_t format, uint32_t w, uint32_t h) {
    (void)data; (void)p; (void)format; (void)w; (void)h;
}
static const struct {
    void (*buffer)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*flags)(void *, struct wl_proxy *, uint32_t);
    void (*ready)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*failed)(void *, struct wl_proxy *);
    void (*damage)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*linux_dmabuf)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*buffer_done)(void *, struct wl_proxy *);
} tc_frame_listener = {
    tc_frame_buffer, tc_frame_flags, tc_frame_ready, tc_frame_failed,
    tc_frame_damage, tc_frame_dmabuf, tc_frame_buffer_done,
};

/* Stand in for an already imported EGLImage. Exercise the real GPU copy
 * on software GL, including the region offset and top-down row order. */
static int tc_capture_texture(WmwlHost *h) {
    WmwlBuffer dst = { .kind = WM_BUF_DMABUF, .w = 16, .h = 16, .tex_valid = 1 };
    glGenTextures(1, &dst.tex);
    glBindTexture(GL_TEXTURE_2D, dst.tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    int ok = wmwl_capture_cache_to_dmabuf(h, &dst, 56, 4, 16, 16);
    if (ok) {
        GLuint fbo;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst.tex, 0);
        uint8_t px[16][16][4] = {0};
        glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, px);
        ok = px[2][2][0] > 200 && px[2][2][1] < 60 &&
             px[2][12][0] < 60 && px[12][2][0] < 60;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
    }
    glDeleteTextures(1, &dst.tex);
    return ok;
}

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
        rc = (inside && below && tc_capture_texture(h)) ? 1 : 0;
        if (rc == 0) fprintf(stderr, "instantwm[test]: screencopy pixels %02x%02x%02x / %02x%02x%02x\n",
                             fr.data[i], fr.data[i + 1], fr.data[i + 2],
                             fr.data[j], fr.data[j + 1], fr.data[j + 2]);
    }
    munmap(fr.data, (size_t)fr.stride * (size_t)fr.h);
    wl_buffer_destroy(fr.buffer);

    /* Zero width/height region captures to the output edge (0,0,0,0 = whole
     * output) per wlr-screencopy; check it produces the full framebuffer. */
    if (rc == 1) {
        memset(&fr, 0, sizeof fr);
        fr.client = c;
        frame = wl_proxy_marshal_flags(c->screencopy, 1 /* capture_output_region */,
                                       &zwlr_screencopy_frame_v1_interface,
                                       wl_proxy_get_version(c->screencopy), 0,
                                       NULL, 0, c->output, 0, 0, 0, 0);
        if (frame == NULL) { rc = 0; goto out; }
        wl_proxy_add_listener(frame, (void (**)(void))&tc_frame_listener, &fr);
        tc_pump(c, 6);
        if (!fr.have_buffer || !fr.buffer_done || fr.w != h->width || fr.h != h->height) {
            rc = 0;
        } else {
            wl_proxy_marshal_flags(frame, 0 /* copy */, NULL, wl_proxy_get_version(frame),
                                   0, fr.buffer);
            tc_pump(c, 8);
            if (fr.failed) rc = -1;
            else if (!fr.ready || fr.data == NULL) rc = 0;
            else {
                size_t i = (5u * (size_t)fr.stride) + 5u * 4u;
                rc = (fr.data[i + 2] > 200u && fr.data[i + 1] < 60u) ? 1 : 0;
            }
        }
        munmap(fr.data, (size_t)fr.stride * (size_t)fr.h);
        wl_buffer_destroy(fr.buffer);
    }
out:
    tc_close(c);
    return rc;
}


/* --- screencopy damage and event-loop yielding regression ---------------- */

#define TC_SC_MAX_DAMAGE 8
typedef struct TScFrame {
    TClient *client;
    struct wl_proxy *proxy;
    struct wl_buffer *buffer;
    uint8_t *data;
    uint32_t format, w, h, stride;
    int have_buffer, buffer_done, ready, failed;
    int damage_count;
    uint32_t damage[TC_SC_MAX_DAMAGE][4];
} TScFrame;

static void tc_sc_buffer(void *data, struct wl_proxy *p, uint32_t format,
                         uint32_t w, uint32_t h, uint32_t stride) {
    (void)p;
    TScFrame *f = data;
    f->format = format; f->w = w; f->h = h; f->stride = stride;
    f->buffer = tc_shm_buffer(f->client, (int32_t)w, (int32_t)h, &f->data);
    f->have_buffer = f->buffer != NULL;
}
static void tc_sc_flags(void *data, struct wl_proxy *p, uint32_t flags) {
    (void)data; (void)p; (void)flags;
}
static void tc_sc_ready(void *data, struct wl_proxy *p, uint32_t hi,
                        uint32_t lo, uint32_t nsec) {
    (void)p; (void)hi; (void)lo; (void)nsec;
    ((TScFrame *)data)->ready = 1;
}
static void tc_sc_failed(void *data, struct wl_proxy *p) {
    (void)p;
    ((TScFrame *)data)->failed = 1;
}
static void tc_sc_damage(void *data, struct wl_proxy *p, uint32_t x,
                         uint32_t y, uint32_t w, uint32_t h) {
    (void)p;
    TScFrame *f = data;
    if (f->damage_count < TC_SC_MAX_DAMAGE) {
        f->damage[f->damage_count][0] = x;
        f->damage[f->damage_count][1] = y;
        f->damage[f->damage_count][2] = w;
        f->damage[f->damage_count][3] = h;
    }
    f->damage_count++;
}
static void tc_sc_dmabuf(void *data, struct wl_proxy *p, uint32_t format,
                         uint32_t w, uint32_t h) {
    (void)data; (void)p; (void)format; (void)w; (void)h;
}
static void tc_sc_buffer_done(void *data, struct wl_proxy *p) {
    (void)p;
    ((TScFrame *)data)->buffer_done = 1;
}
static const struct {
    void (*buffer)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*flags)(void *, struct wl_proxy *, uint32_t);
    void (*ready)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*failed)(void *, struct wl_proxy *);
    void (*damage)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*linux_dmabuf)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*buffer_done)(void *, struct wl_proxy *);
} tc_sc_frame_listener = {
    tc_sc_buffer, tc_sc_flags, tc_sc_ready, tc_sc_failed,
    tc_sc_damage, tc_sc_dmabuf, tc_sc_buffer_done,
};

static int tc_sc_pump_until_done_rounds(TClient *c, TScFrame *f,
                                        int max_rounds, int *rounds_out) {
    int n = 0;
    while (n < max_rounds && !f->ready && !f->failed) {
        if (!tc_pump(c, 1)) break;
        n++;
    }
    if (rounds_out != NULL) *rounds_out = n;
    return f->ready || f->failed;
}

static int tc_sc_pump_until_done(TClient *c, TScFrame *f, int max_rounds) {
    return tc_sc_pump_until_done_rounds(c, f, max_rounds, NULL);
}

static void tc_sc_destroy_frame(TScFrame *f) {
    if (f->proxy != NULL) {
        wl_proxy_marshal_flags(f->proxy, 1 /* destroy */, NULL,
                               wl_proxy_get_version(f->proxy),
                               WL_MARSHAL_FLAG_DESTROY);
        f->proxy = NULL;
    }
    if (f->data != NULL) {
        munmap(f->data, (size_t)f->stride * (size_t)f->h);
        f->data = NULL;
    }
    if (f->buffer != NULL) {
        wl_buffer_destroy(f->buffer);
        f->buffer = NULL;
    }
}

static int tc_sc_start_frame(TClient *c, TScFrame *f) {
    memset(f, 0, sizeof *f);
    f->client = c;
    f->proxy = wl_proxy_marshal_flags(
        c->screencopy, 1 /* capture_output_region */,
        &zwlr_screencopy_frame_v1_interface,
        wl_proxy_get_version(c->screencopy), 0,
        NULL, 0, c->output, 0, 0, 0, 0);
    if (f->proxy == NULL) return 0;
    wl_proxy_add_listener(f->proxy, (void (**)(void))&tc_sc_frame_listener, f);
    if (!tc_pump(c, 4) || !f->have_buffer || !f->buffer_done) return 0;
    wl_proxy_marshal_flags(f->proxy, 2 /* copy_with_damage */, NULL,
                           wl_proxy_get_version(f->proxy), 0, f->buffer);
    return 1;
}

static void *tc_bind(TClient *, const char *, const struct wl_interface *, uint32_t);

int32_t wmwl_test_screencopy_damage(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    int32_t rc = 0;
    TLayer layer;
    memset(&layer, 0, sizeof layer);
    int stage = 0;
    struct wl_buffer *layer_buf = NULL;
    uint8_t *layer_data = NULL;
    struct wp_viewporter *vpm = NULL;
    struct wp_viewport *vp = NULL;
    TScFrame fr;
    memset(&fr, 0, sizeof fr);
    if (c == NULL) return 0;
    if (c->screencopy == NULL || c->output == NULL || c->compositor == NULL ||
        c->shm == NULL || c->layer_shell == NULL) goto out;

    /* A 200x100 top-left overlay layer with a uniform red buffer. */
    struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
    if (surf == NULL) goto out;
    struct wl_proxy *ls = wl_proxy_marshal_flags(
        c->layer_shell, LAYER_GET_SURFACE, &zwlr_layer_surface_v1_interface,
        wl_proxy_get_version(c->layer_shell), 0, NULL, surf, c->output,
        3u /* overlay */, "sc-damage");
    if (ls == NULL) goto out;
    wl_proxy_add_listener(ls, (void (**)(void))&tc_layer_listener, &layer);
    layer.proxy = ls;
    layer.surface = surf;
    wl_proxy_marshal_flags(ls, LAYER_SET_ANCHOR, NULL,
                           wl_proxy_get_version(ls), 0, 1u | 4u);
    wl_proxy_marshal_flags(ls, LAYER_SET_EXCLUSIVE, NULL,
                           wl_proxy_get_version(ls), 0, 0);
    wl_proxy_marshal_flags(ls, LAYER_SET_SIZE, NULL,
                           wl_proxy_get_version(ls), 0, 200u, 100u);
    wl_proxy_marshal_flags(ls, LAYER_SET_KEYBOARD, NULL,
                           wl_proxy_get_version(ls), 0, 0u);
    wl_surface_commit(surf);
    if (!tc_pump(c, 6) || !layer.configured) goto out;
    layer_buf = tc_shm_buffer(c, 200, 100, &layer_data);
    if (layer_buf == NULL || layer_data == NULL) goto out;
    vpm = tc_bind(c, "wp_viewporter", &wp_viewporter_interface, 1);
    if (!vpm || !(vp = wp_viewporter_get_viewport(vpm, surf))) goto out;
    wp_viewport_set_destination(vp, 200, 100);
    uint32_t red = 0xFFFF0000u;
    for (int i = 0; i < 200 * 100; i++)
        memcpy(layer_data + (size_t)i * 4u, &red, 4u);
    wl_surface_attach(surf, layer_buf, 0, 0);
    wl_surface_damage(surf, 0, 0, 200, 100);
    wl_surface_commit(surf);
    if (!tc_pump(c, 8)) goto out;
    /* Clear the initial map's full-damage flag so repeated-capture checks
     * observe only what the capture path itself changes. */
    h->frame_damage_full = 0;
    h->frame_damage_count = 0;

    stage = 1;
    /* First copy_with_damage reports damage covering the whole frame. It is
     * time-sliced across event-loop turns instead of blocking one dispatch. */
    int first_rounds = 0;
    if (!tc_sc_start_frame(c, &fr)) goto out;
    if (!tc_sc_pump_until_done_rounds(c, &fr, 600, &first_rounds) ||
        fr.failed || !fr.ready) goto out;
    if (first_rounds <= 1) goto out;
    if (fr.damage_count != 1 || fr.damage[0][0] != 0u ||
        fr.damage[0][1] != 0u || fr.damage[0][2] != (uint32_t)h->width ||
        fr.damage[0][3] != (uint32_t)h->height) goto out;
    tc_sc_destroy_frame(&fr);

    stage = 2;
    /* A waiting copy_with_damage must stay pending until a commit damages
     * the scene, then report only the changed rectangle (not full output). */
    if (!tc_sc_start_frame(c, &fr)) goto out;
    if (!tc_pump(c, 12) || fr.ready || fr.failed) goto out;
    uint32_t green = 0xFF00FF00u;
    for (int y = 20; y < 33; y++) {
        for (int x = 10; x < 22; x++) {
            memcpy(layer_data + ((size_t)y * 200u + (size_t)x) * 4u,
                   &green, 4u);
        }
    }
    wl_surface_attach(surf, layer_buf, 0, 0);
    wl_surface_damage(surf, 10, 20, 12, 13);
    wl_surface_commit(surf);
    if (!tc_sc_pump_until_done(c, &fr, 300) || fr.failed || !fr.ready) goto out;
    if (fr.damage_count != 1 || fr.damage[0][0] != 10u ||
        fr.damage[0][1] != 20u || fr.damage[0][2] != 12u ||
        fr.damage[0][3] != 13u) goto out;
    if (fr.data == NULL) goto out;
    {
        size_t inside = (25u * (size_t)fr.stride) + 15u * 4u;
        size_t outside = (25u * (size_t)fr.stride) + 150u * 4u;
        int iok = fr.data[inside + 1] > 200u && fr.data[inside + 2] < 60u;
        int ook = fr.data[outside + 2] > 200u && fr.data[outside + 1] < 60u;
        if (!iok || !ook) goto out;
    }
    tc_sc_destroy_frame(&fr);

    stage = 3;
    /* Repeated captures do not advertise full damage or mutate host frame
     * damage into a full invalidation. */
    if (!tc_sc_start_frame(c, &fr)) goto out;
    if (!tc_pump(c, 12) || fr.ready || fr.failed) goto out;
    if (h->frame_damage_full != 0 || h->copy_damage_full != 0) goto out;
    uint32_t blue = 0xFF0000FFu;
    for (int y = 40; y < 47; y++) {
        for (int x = 50; x < 58; x++) {
            memcpy(layer_data + ((size_t)y * 200u + (size_t)x) * 4u,
                   &blue, 4u);
        }
    }
    /* Foot repeats scale and destination on each damage_buffer commit. */
    wl_surface_damage_buffer(surf, 50, 40, 8, 7);
    wl_surface_set_buffer_scale(surf, 1);
    wp_viewport_set_destination(vp, 200, 100);
    wl_surface_attach(surf, layer_buf, 0, 0);
    wl_surface_commit(surf);
    if (!tc_sc_pump_until_done(c, &fr, 300) || fr.failed || !fr.ready) goto out;
    if (fr.damage_count != 1 || fr.damage[0][0] != 50u ||
        fr.damage[0][1] != 40u || fr.damage[0][2] != 8u ||
        fr.damage[0][3] != 7u) goto out;
    if (h->frame_damage_full != 0 || h->copy_damage_full != 0) goto out;
    tc_sc_destroy_frame(&fr);

    stage = 4;
    /* Copy work is deferred out of the copy request dispatch: one event-loop
     * pump after sending the request must not synchronously finish it (and
     * other event-loop sources get a turn before ready). */
    {
        memset(&fr, 0, sizeof fr);
        fr.client = c;
        fr.proxy = wl_proxy_marshal_flags(
            c->screencopy, 1, &zwlr_screencopy_frame_v1_interface,
            wl_proxy_get_version(c->screencopy), 0,
            NULL, 0, c->output, 0, 0, 0, 0);
        if (fr.proxy == NULL) goto out;
        wl_proxy_add_listener(fr.proxy, (void (**)(void))&tc_sc_frame_listener, &fr);
        if (!tc_pump(c, 4) || !fr.have_buffer || !fr.buffer_done) goto out;
        /* The previous damage was still pending before this request; trigger
         * another small commit so the copy has work to do. */
        uint32_t yellow = 0xFFFFFF00u;
        for (int y = 60; y < 63; y++)
            for (int x = 60; x < 65; x++)
                memcpy(layer_data + ((size_t)y * 200u + (size_t)x) * 4u,
                       &yellow, 4u);
        wl_surface_attach(surf, layer_buf, 0, 0);
        wl_surface_damage(surf, 60, 60, 5, 3);
        wl_surface_commit(surf);
        if (!tc_pump(c, 2)) goto out;
        wl_display_flush(c->display);
        wl_proxy_marshal_flags(fr.proxy, 2, NULL,
                               wl_proxy_get_version(fr.proxy), 0, fr.buffer);
        /* Dispatch only the client request; capture must run on later pump
         * turns via the event-loop source, not synchronously here. */
        wl_display_flush(c->display);
        host_pump_events(h);
        wl_display_dispatch_pending(c->display);
        if (fr.ready || fr.failed) goto out;
        if (!tc_sc_pump_until_done(c, &fr, 300) || fr.failed || !fr.ready) goto out;
        if (fr.damage_count != 1 || fr.damage[0][0] != 60u ||
            fr.damage[0][1] != 60u || fr.damage[0][2] != 5u ||
            fr.damage[0][3] != 3u) goto out;
        tc_sc_destroy_frame(&fr);
    }
    stage = 5;
    /* A status redraw must wake a waiter with just the bar strip. A new
     * destination must still contain pixels from earlier, untouched rows. */
    uint32_t bar = wmwl_create_bar(handle, 0, 700, 1280, 30);
    if (!bar || !tc_sc_start_frame(c, &fr) ||
        !tc_sc_pump_until_done(c, &fr, 600) || !fr.ready) goto out;
    tc_sc_destroy_frame(&fr);
    if (!tc_sc_start_frame(c, &fr) || !tc_pump(c, 4) || fr.ready ||
        !wmwl_draw_begin(handle, bar, 1280, 30) ||
        !wmwl_draw_present(handle, bar) ||
        !tc_sc_pump_until_done(c, &fr, 300) || !fr.ready ||
        fr.damage_count != 1 || fr.damage[0][0] != 0 ||
        fr.damage[0][1] != 700 || fr.damage[0][2] != 1280 ||
        fr.damage[0][3] != 30 || !fr.data ||
        fr.data[25u * fr.stride + 15u * 4u + 1u] < 200u) goto out;
    tc_sc_destroy_frame(&fr);

    stage = 6;
    /* Replace the entire scene between capture bands. No ready frame
     * may splice rows from the red and green versions together. */
    bar = wmwl_create_bar(handle, 0, 0, 1280, 800);
    if (!bar || !wmwl_draw_begin(handle, bar, 1280, 800) ||
        !wmwl_draw_rect(handle, 0, 0, 1280, 800, red) ||
        !wmwl_draw_present(handle, bar) || !tc_sc_start_frame(c, &fr) ||
        !tc_pump(c, 4) || fr.ready || fr.failed) goto out;
    if (!wmwl_draw_begin(handle, bar, 1280, 800) ||
        !wmwl_draw_rect(handle, 0, 0, 1280, 800, green) ||
        !wmwl_draw_present(handle, bar) ||
        !tc_sc_pump_until_done(c, &fr, 600) || !fr.ready || !fr.data) goto out;
    for (size_t y = 0; y < 800u; ++y) {
        uint8_t *pixel = fr.data + y * fr.stride + 500u * 4u;
        if (pixel[1] < 200u || pixel[2] > 60u) goto out;
    }
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: screencopy damage fail stage %d\n", stage);
    tc_sc_destroy_frame(&fr);
    if (vp) wp_viewport_destroy(vp);
    if (vpm) wp_viewporter_destroy(vpm);
    if (layer_buf != NULL) wl_buffer_destroy(layer_buf);
    if (layer.proxy != NULL)
        wl_proxy_marshal_flags(layer.proxy, LAYER_DESTROY, NULL,
                               wl_proxy_get_version(layer.proxy),
                               WL_MARSHAL_FLAG_DESTROY);
    if (surf != NULL) wl_surface_destroy(surf);
    if (layer_data != NULL) munmap(layer_data, (size_t)200u * 100u * 4u);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Registry helper for the newer protocol tests                               */
/* ------------------------------------------------------------------------- */

static void *tc_bind(TClient *c, const char *iface, const struct wl_interface *i, uint32_t maxv) {
    for (int k = 0; k < c->seen_count; k++) {
        if (strcmp(c->seen[k], iface) != 0) continue;
        uint32_t v = c->seen_version[k];
        if (maxv != 0 && v > maxv) v = maxv;
        return wl_registry_bind(c->registry, c->seen_name[k], i, v);
    }
    fprintf(stderr, "instantwm[test]: global %s not announced (seen %d)\n", iface, c->seen_count);
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* linux-dmabuf-v1: feedback and params state machine                         */
/* ------------------------------------------------------------------------- */

typedef struct TDmabuf {
    int feedback_done, tranche_done;
    int tranche_done_count;
    int have_main_device;
    dev_t main_device;
    int have_tranche_target;
    dev_t tranche_target;
    int have_tranche_flags;
    uint32_t tranche_flags;
    int tranche_formats, table_entries, have_table;
    int table_bad_size;
    uint32_t table_format;
    uint64_t table_modifier;
    int table_count;
    uint32_t formats[512];
    uint64_t modifiers[512];
    int tranche_index_count;
    uint16_t tranche_indices[512];
    int format_events;
    uint32_t first_format;
    uint64_t first_modifier;
    int created, failed;
    struct wl_buffer *buffer;
} TDmabuf;

static void tdm_format_table(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                             int32_t fd, uint32_t size) {
    (void)fb;
    TDmabuf *d = data;
    if ((size % 16u) != 0u) d->table_bad_size = 1;
    d->table_entries = (int)(size / 16u);
    uint8_t ent[16];
    int cap = (int)(sizeof d->formats / sizeof d->formats[0]);
    for (int i = 0; i < d->table_entries && d->table_count < cap; i++) {
        if (pread(fd, ent, sizeof ent, (off_t)i * 16) != (ssize_t)sizeof ent) break;
        uint32_t fmt;
        uint64_t mod;
        memcpy(&fmt, ent, 4);
        memcpy(&mod, ent + 8, 8);
        if (d->table_count == 0) {
            d->table_format = fmt;
            d->table_modifier = mod;
            d->have_table = 1;
        }
        d->formats[d->table_count] = fmt;
        d->modifiers[d->table_count] = mod;
        d->table_count++;
    }
    close(fd);
}

static void tdm_main_device(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb, struct wl_array *device) {
    (void)fb;
    TDmabuf *d = data;
    if (device->size == sizeof(dev_t)) {
        memcpy(&d->main_device, device->data, sizeof d->main_device);
        d->have_main_device = 1;
    }
}

static void tdm_tranche_target(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb, struct wl_array *device) {
    (void)fb;
    TDmabuf *d = data;
    if (device->size == sizeof(dev_t)) {
        memcpy(&d->tranche_target, device->data, sizeof d->tranche_target);
        d->have_tranche_target = 1;
    }
}

static void tdm_tranche_formats(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb, struct wl_array *indices) {
    (void)fb;
    TDmabuf *d = data;
    if ((indices->size % 2u) != 0u) return;
    uint16_t *ix = indices->data;
    int n = (int)(indices->size / 2u);
    int ok = 1;
    for (int i = 0; i < n; i++) {
        if ((int)ix[i] >= d->table_entries) ok = 0;
        if (i < (int)(sizeof d->tranche_indices / sizeof d->tranche_indices[0]))
            d->tranche_indices[d->tranche_index_count++] = ix[i];
    }
    if (n > 0 && ok) d->tranche_formats = n;
}

static void tdm_tranche_flags(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb, uint32_t flags) {
    (void)fb;
    TDmabuf *d = data;
    d->tranche_flags = flags;
    d->have_tranche_flags = 1;
}

static void tdm_tranche_done(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb) {
    (void)fb;
    TDmabuf *d = data;
    d->tranche_done = 1;
    d->tranche_done_count++;
}

static void tdm_done(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb) {
    (void)fb;
    ((TDmabuf *)data)->feedback_done = 1;
}

static const struct zwp_linux_dmabuf_feedback_v1_listener tdm_feedback_listener = {
    .format_table = tdm_format_table,
    .main_device = tdm_main_device,
    .tranche_target_device = tdm_tranche_target,
    .tranche_formats = tdm_tranche_formats,
    .tranche_flags = tdm_tranche_flags,
    .tranche_done = tdm_tranche_done,
    .done = tdm_done,
};

static void tdm_created(void *data, struct zwp_linux_buffer_params_v1 *p, struct wl_buffer *buf) {
    (void)p;
    TDmabuf *d = data;
    d->created = 1;
    d->buffer = buf;
}

static void tdm_failed(void *data, struct zwp_linux_buffer_params_v1 *p) {
    (void)p;
    ((TDmabuf *)data)->failed = 1;
}

static const struct zwp_linux_buffer_params_v1_listener tdm_params_listener = {
    .created = tdm_created,
    .failed = tdm_failed,
};

/* v1-v3 path: format/modifier are sent directly on the manager. */
static void tdm_v3_format(void *data, struct zwp_linux_dmabuf_v1 *dm, uint32_t format) {
    (void)dm;
    TDmabuf *d = data;
    if (d->format_events == 0) d->first_format = format;
    d->format_events++;
}

static void tdm_v3_modifier(void *data, struct zwp_linux_dmabuf_v1 *dm, uint32_t format,
                           uint32_t hi, uint32_t lo) {
    (void)dm;
    TDmabuf *d = data;
    if (d->format_events <= 1) {
        d->first_format = format;
        d->first_modifier = ((uint64_t)hi << 32) | lo;
    }
    d->format_events++;
}

static const struct zwp_linux_dmabuf_v1_listener tdm_v3_listener = {
    .format = tdm_v3_format,
    .modifier = tdm_v3_modifier,
};

int32_t wmwl_test_dmabuf(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TDmabuf d;
    memset(&d, 0, sizeof d);
    struct zwp_linux_dmabuf_v1 *dm = tc_bind(c, "zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, 4);
    if (dm == NULL) return -1; /* not advertised: nothing to test */
    uint32_t ver = wl_proxy_get_version((struct wl_proxy *)dm);
    struct zwp_linux_dmabuf_feedback_v1 *fb = NULL;
    uint32_t fmt = 0x34325241u; /* ARGB8888 */
    uint64_t mod = 0u;
    if (ver >= 4) {
        fb = zwp_linux_dmabuf_v1_get_default_feedback(dm);
        zwp_linux_dmabuf_feedback_v1_add_listener(fb, &tdm_feedback_listener, &d);
        tc_pump(c, 12);
        if (!d.feedback_done || d.tranche_done_count != 1) {
            fprintf(stderr, "instantwm[test]: dmabuf feedback incomplete done=%d tranches=%d\n",
                    d.feedback_done, d.tranche_done_count);
            goto out;
        }
        /* A v4 feedback must name a real main device: Mesa opens it for the
         * client's EGL init, and dev_t 0 breaks that (kitty's EGL failure). */
        if (!d.have_main_device || d.main_device == 0) {
            fprintf(stderr, "instantwm[test]: dmabuf main_device missing or zero\n");
            goto out;
        }
        if (d.main_device != h->dmabuf_main_device) {
            fprintf(stderr, "instantwm[test]: dmabuf main_device %llu != host %llu\n",
                    (unsigned long long)d.main_device, (unsigned long long)h->dmabuf_main_device);
            goto out;
        }
        if (!d.have_tranche_target || d.tranche_target != d.main_device) {
            fprintf(stderr, "instantwm[test]: dmabuf tranche_target_device mismatch\n");
            goto out;
        }
        if (!d.have_tranche_flags || d.tranche_flags != 0u) {
            fprintf(stderr, "instantwm[test]: dmabuf tranche_flags unexpected\n");
            goto out;
        }
        if (d.table_bad_size) {
            fprintf(stderr, "instantwm[test]: dmabuf format_table size not a multiple of 16\n");
            goto out;
        }
        int host_entries = 0;
        for (int i = 0; i < h->dmabuf_format_count; i++) host_entries += h->dmabuf_mod_counts[i];
        if (host_entries == 0) return -1; /* nothing advertised: skip */
        if (d.table_entries != host_entries || d.table_count != host_entries) {
            fprintf(stderr, "instantwm[test]: dmabuf table entries %d/%d want %d\n",
                    d.table_entries, d.table_count, host_entries);
            goto out;
        }
        for (int i = 0; i < d.table_count; i++) {
            if (!dmabuf_supported(h, d.formats[i], d.modifiers[i])) {
                fprintf(stderr, "instantwm[test]: dmabuf table advertises unsupported %08x/%llx\n",
                        d.formats[i], (unsigned long long)d.modifiers[i]);
                goto out;
            }
            for (int j = 0; j < i; j++) {
                if (d.formats[j] == d.formats[i] && d.modifiers[j] == d.modifiers[i]) {
                    fprintf(stderr, "instantwm[test]: duplicate dmabuf table entry\n");
                    goto out;
                }
            }
        }
        if (d.tranche_formats != d.table_entries || d.tranche_index_count != d.table_entries) {
            fprintf(stderr, "instantwm[test]: dmabuf tranche indices count %d/%d want %d\n",
                    d.tranche_formats, d.tranche_index_count, d.table_entries);
            goto out;
        }
        {
            uint8_t seen_indices[512];
            memset(seen_indices, 0, sizeof seen_indices);
            for (int i = 0; i < d.tranche_index_count; i++) {
                uint16_t ix = d.tranche_indices[i];
                if (ix >= (uint16_t)d.table_entries || seen_indices[ix]) {
                    fprintf(stderr, "instantwm[test]: bad/duplicate dmabuf tranche index %u\n", ix);
                    goto out;
                }
                seen_indices[ix] = 1;
            }
            for (int i = 0; i < d.table_entries; i++) {
                if (!seen_indices[i]) {
                    fprintf(stderr, "instantwm[test]: dmabuf table entry %d not indexed\n", i);
                    goto out;
                }
            }
        }
        if (d.have_table) { fmt = d.table_format; mod = d.table_modifier; }
    } else {
        zwp_linux_dmabuf_v1_add_listener(dm, &tdm_v3_listener, &d);
        tc_pump(c, 12);
        if (d.format_events <= 0) return -1; /* no formats: nothing to test */
        fmt = d.first_format;
        mod = d.first_modifier;
    }

    struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(dm);
    int fd = memfd_create("instantwm-dmabuf-test", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 64 * 64 * 4) != 0) {
        if (fd >= 0) close(fd);
        zwp_linux_buffer_params_v1_destroy(params);
        goto out;
    }
    zwp_linux_buffer_params_v1_add(params, fd, 0, 0, 64 * 4,
                                  (uint32_t)(mod >> 32), (uint32_t)mod);
    zwp_linux_buffer_params_v1_add_listener(params, &tdm_params_listener, &d);
    zwp_linux_buffer_params_v1_create(params, 64, 64, fmt, 0);
    tc_pump(c, 12);
    /* Exactly one outcome: created (lazy import) or failed (unsupported). */
    if (d.created != d.failed) rc = 1;
    if (d.buffer != NULL) wl_buffer_destroy(d.buffer);
    zwp_linux_buffer_params_v1_destroy(params);
out:
    if (fb != NULL) zwp_linux_dmabuf_feedback_v1_destroy(fb);
    zwp_linux_dmabuf_v1_destroy(dm);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* linux-dmabuf v4: per-surface feedback and scanout/render tranches          */
/* ------------------------------------------------------------------------- */

typedef struct TFeed {
    int done;
    int tranche_done_count;
    int have_main;
    dev_t main_device;
    dev_t targets[4];
    int target_count;
    uint32_t flags[4];
    int flag_count;
    int table_count;
    uint32_t formats[512];
    uint64_t modifiers[512];
    int tranche_indices[4];
    int bad_index;
} TFeed;

static void tf_format_table(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                            int32_t fd, uint32_t size) {
    (void)fb;
    TFeed *t = data;
    int entries = (int)(size / 16u);
    if (entries > (int)(sizeof t->formats / sizeof t->formats[0])) entries = (int)(sizeof t->formats / sizeof t->formats[0]);
    for (int i = 0; i < entries; i++) {
        uint8_t ent[16];
        if (pread(fd, ent, sizeof ent, (off_t)i * 16) != (ssize_t)sizeof ent) break;
        uint32_t fmt;
        uint64_t mod;
        memcpy(&fmt, ent, 4);
        memcpy(&mod, ent + 8, 8);
        t->formats[t->table_count] = fmt;
        t->modifiers[t->table_count] = mod;
        t->table_count++;
    }
    close(fd);
}

static void tf_main_device(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                           struct wl_array *device) {
    (void)fb;
    TFeed *t = data;
    if (device->size == sizeof(dev_t)) {
        memcpy(&t->main_device, device->data, sizeof t->main_device);
        t->have_main = 1;
    }
}

static void tf_tranche_target(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                              struct wl_array *device) {
    (void)fb;
    TFeed *t = data;
    if (t->target_count < 4 && device->size == sizeof(dev_t)) {
        memcpy(&t->targets[t->target_count], device->data, sizeof(dev_t));
        t->target_count++;
    }
}

static void tf_tranche_formats(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                               struct wl_array *indices) {
    (void)fb;
    TFeed *t = data;
    int n = (int)(indices->size / sizeof(uint16_t));
    int ti = t->tranche_done_count;
    if (ti >= 0 && ti < 4) t->tranche_indices[ti] += n;
    if ((indices->size % sizeof(uint16_t)) != 0u) t->bad_index = 1;
    uint16_t *ix = indices->data;
    for (int i = 0; i < n; i++) {
        if ((int)ix[i] >= t->table_count) t->bad_index = 1;
    }
}

static void tf_tranche_flags(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                             uint32_t flags) {
    (void)fb;
    TFeed *t = data;
    if (t->flag_count < 4) t->flags[t->flag_count++] = flags;
}

static void tf_tranche_done(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb) {
    (void)fb;
    ((TFeed *)data)->tranche_done_count++;
}

static void tf_done(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb) {
    (void)fb;
    ((TFeed *)data)->done = 1;
}

static const struct zwp_linux_dmabuf_feedback_v1_listener tf_listener = {
    .format_table = tf_format_table,
    .main_device = tf_main_device,
    .tranche_target_device = tf_tranche_target,
    .tranche_formats = tf_tranche_formats,
    .tranche_flags = tf_tranche_flags,
    .tranche_done = tf_tranche_done,
    .done = tf_done,
};

int32_t wmwl_test_dmabuf_feedback_v4(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_test_dmabuf_seed_formats(handle)) return 0;
    /* A GPU-free headless server advertises v3. This fixture owns the
     * display and has no clients yet. Give the synthetic format table a
     * synthetic device so we can exercise the real v4 feedback encoder. */
    if (!h->dmabuf_main_device) {
        if (h->dmabuf_global) wl_global_destroy(h->dmabuf_global);
        h->dmabuf_main_device = (dev_t)0x12345670u;
        h->dmabuf_global = wl_global_create(h->display, &zwp_linux_dmabuf_v1_interface,
                                            4, h, dmabuf_bind);
        if (!h->dmabuf_global) return 0;
    }
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    struct zwp_linux_dmabuf_v1 *dm = NULL;
    struct wl_surface *surf = NULL;
    struct zwp_linux_dmabuf_feedback_v1 *fb_def = NULL;
    struct zwp_linux_dmabuf_feedback_v1 *fb_surf = NULL;
    struct zwp_linux_dmabuf_feedback_v1 *fb_scan = NULL;
    dm = tc_bind(c, "zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, 4);
    if (dm == NULL || wl_proxy_get_version((struct wl_proxy *)dm) < 4) goto out;
    int host_entries = 0;
    for (int i = 0; i < h->dmabuf_format_count; i++) host_entries += h->dmabuf_mod_counts[i];
    if (host_entries <= 0 || h->dmabuf_main_device == 0) goto out;

    /* Default and per-surface feedback carry the same render/transfer
     * tranche in the nested/headless host (one import device, no scanout). */
    TFeed d1;
    TFeed d2;
    memset(&d1, 0, sizeof d1);
    memset(&d2, 0, sizeof d2);
    fb_def = zwp_linux_dmabuf_v1_get_default_feedback(dm);
    zwp_linux_dmabuf_feedback_v1_add_listener(fb_def, &tf_listener, &d1);
    surf = wl_compositor_create_surface(c->compositor);
    if (surf == NULL) goto out;
    fb_surf = zwp_linux_dmabuf_v1_get_surface_feedback(dm, surf);
    zwp_linux_dmabuf_feedback_v1_add_listener(fb_surf, &tf_listener, &d2);
    tc_pump(c, 12);
    if (!d1.done || !d2.done) goto out;
    if (d1.tranche_done_count != 1 || d2.tranche_done_count != 1) goto out;
    if (d1.flag_count != 1 || d1.flags[0] != 0u) goto out;
    if (d2.flag_count != 1 || d2.flags[0] != 0u) goto out;
    if (!d1.have_main || d1.main_device != h->dmabuf_main_device) goto out;
    if (!d2.have_main || d2.main_device != h->dmabuf_main_device) goto out;
    if (d1.target_count != 1 || d1.targets[0] != h->dmabuf_main_device) goto out;
    if (d2.target_count != 1 || d2.targets[0] != h->dmabuf_main_device) goto out;
    if (d1.table_count != host_entries || d2.table_count != host_entries) goto out;
    if (d1.bad_index || d2.bad_index) goto out;
    if (d1.tranche_indices[0] != host_entries) goto out;
    for (int i = 0; i < d1.table_count; i++) {
        if (!dmabuf_supported(h, d1.formats[i], d1.modifiers[i])) goto out;
    }
    /* The surface feedback object becomes inert (no further events, destroy is
     * safe) when the surface goes away first. */
    wl_surface_destroy(surf);
    surf = NULL;
    tc_pump(c, 4);
    zwp_linux_dmabuf_feedback_v1_destroy(fb_surf);
    fb_surf = NULL;
    tc_pump(c, 2);
    if (wl_display_get_error(c->display) != 0) goto out;

    /* With a scanout device present, the higher-preference SCANOUT tranche
     * comes first with the 32-bit RGB subset and the render/transfer tranche
     * still indexes every table entry. */
    uint64_t fake_scanout = 0x12345678u;
    if (!wmwl_test_dmabuf_set_scanout(handle, fake_scanout)) goto out;
    TFeed d3;
    memset(&d3, 0, sizeof d3);
    fb_scan = zwp_linux_dmabuf_v1_get_default_feedback(dm);
    zwp_linux_dmabuf_feedback_v1_add_listener(fb_scan, &tf_listener, &d3);
    tc_pump(c, 12);
    wmwl_test_dmabuf_set_scanout(handle, 0u);
    if (!d3.done || d3.tranche_done_count != 2) goto out;
    if (d3.flag_count != 2 || d3.flags[0] != ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT
        || d3.flags[1] != 0u) goto out;
    if (d3.target_count != 2 || d3.targets[0] != (dev_t)fake_scanout
        || d3.targets[1] != h->dmabuf_main_device) goto out;
    if (d3.table_count != host_entries || d3.bad_index) goto out;
    if (d3.tranche_indices[0] <= 0 || d3.tranche_indices[0] >= host_entries) goto out;
    if (d3.tranche_indices[1] != host_entries) goto out;
    rc = 1;
out:
    wmwl_test_dmabuf_set_scanout(handle, 0u);
    if (fb_scan != NULL) zwp_linux_dmabuf_feedback_v1_destroy(fb_scan);
    if (fb_surf != NULL) zwp_linux_dmabuf_feedback_v1_destroy(fb_surf);
    if (fb_def != NULL) zwp_linux_dmabuf_feedback_v1_destroy(fb_def);
    if (surf != NULL) wl_surface_destroy(surf);
    if (dm != NULL) zwp_linux_dmabuf_v1_destroy(dm);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Mesa wl_drm: device/formats/authenticate/create_prime_buffer               */
/* ------------------------------------------------------------------------- */

typedef struct TWlDrm {
    char device[128];
    uint32_t formats[64];
    int format_count;
    int authenticated;
    uint32_t caps;
    int have_caps;
} TWlDrm;

static void twd_device(void *data, struct wl_drm *drm, const char *name) {
    (void)drm;
    TWlDrm *d = data;
    if (name != NULL) snprintf(d->device, sizeof d->device, "%s", name);
}
static void twd_format(void *data, struct wl_drm *drm, uint32_t format) {
    (void)drm;
    TWlDrm *d = data;
    if (d->format_count < (int)(sizeof d->formats / sizeof d->formats[0])) {
        d->formats[d->format_count++] = format;
    }
}
static void twd_authenticated(void *data, struct wl_drm *drm) {
    (void)drm;
    ((TWlDrm *)data)->authenticated++;
}
static void twd_capabilities(void *data, struct wl_drm *drm, uint32_t value) {
    (void)drm;
    TWlDrm *d = data;
    d->caps = value;
    d->have_caps = 1;
}
static const struct wl_drm_listener twd_listener = {
    .device = twd_device,
    .format = twd_format,
    .authenticated = twd_authenticated,
    .capabilities = twd_capabilities,
};

int32_t wmwl_test_wl_drm(uint64_t handle) {
    /* Pin the Mesa wire contract independently of our paired headers. */
    if (strcmp(wl_drm_interface.methods[WL_DRM_CREATE_PRIME_BUFFER].signature,
               "2nhiiuiiiiii") != 0) return 0;
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    wmwl_test_dmabuf_seed_formats(handle);
    if (!wmwl_test_wl_drm_enable(handle)) return 0;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    struct wl_drm *drm = NULL;
    struct wl_buffer *buf = NULL;
    int fd = -1;
    drm = tc_bind(c, "wl_drm", &wl_drm_interface, 2);
    if (drm == NULL) goto out;
    TWlDrm d;
    memset(&d, 0, sizeof d);
    wl_drm_add_listener(drm, &twd_listener, &d);
    tc_pump(c, 10);
    if (strcmp(d.device, h->wl_drm_device) != 0) goto out;
    if (!d.have_caps || (d.caps & 1u) == 0u) goto out;
    /* The format event list carries each importable fourcc once. */
    int uniq = 0;
    for (int i = 0; i < h->dmabuf_format_count; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++) {
            if (h->dmabuf_formats[j] == h->dmabuf_formats[i]) { dup = 1; break; }
        }
        if (!dup) uniq++;
    }
    if (d.format_count != uniq) goto out;
    for (int i = 0; i < d.format_count; i++) {
        if (!dmabuf_supported(h, d.formats[i], 0u)) {
            int found = 0;
            for (int j = 0; j < h->dmabuf_format_count; j++) {
                if (h->dmabuf_formats[j] == d.formats[i] && h->dmabuf_mod_counts[j] > 0) found = 1;
            }
            if (!found) goto out;
        }
    }
    wl_drm_authenticate(drm, 0x1234u);
    tc_pump(c, 6);
    if (d.authenticated != 1) goto out;
    if (h->dmabuf_format_count > 0 && h->dmabuf_mod_counts[0] > 0 && h->dmabuf_import_ok) {
        fd = memfd_create("instantwm-wl-drm-test", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, 64 * 64 * 4) != 0) goto out;
        uint32_t fmt = h->dmabuf_formats[0];
        buf = wl_drm_create_prime_buffer(drm, fd, 64, 64, fmt, 0, 64 * 4, 0, 0, 0, 0);
        close(fd);
        fd = -1;
        if (buf == NULL) goto out;
        tc_pump(c, 6);
        if (wl_display_get_error(c->display) != 0) goto out;
        int found = 0;
        WmwlBuffer *imported;
        wl_list_for_each(imported, &h->buffers, link) {
            if (imported->resource && wl_resource_get_id(imported->resource) ==
                wl_proxy_get_id((struct wl_proxy *)buf)) {
                found = imported->modifier == DRM_FORMAT_MOD_INVALID && imported->format == fmt;
                break;
            }
        }
        if (!found) goto out;
    }
    rc = 1;
out:
    if (fd >= 0) close(fd);
    if (buf != NULL) wl_buffer_destroy(buf);
    if (drm != NULL) wl_drm_destroy(drm);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Colour fidelity: known client colours must composite unchanged.            */
/* ------------------------------------------------------------------------- */

static int pixel_near(const uint8_t *px, int r, int g, int b, int tol) {
    return abs((int)px[0] - r) <= tol && abs((int)px[1] - g) <= tol && abs((int)px[2] - b) <= tol;
}

/* Four opaque quadrants: TL red, TR green, BL blue, BR white. `layout` 0 =
 * ARGB8888 memory order (B,G,R,A), 1 = canonical RGBA. */
static void fill_color_quadrants(uint8_t *data, int32_t w, int32_t ht, size_t stride, int layout) {
    static const uint8_t rgb[4][3] = {
        {0xFF, 0x00, 0x00}, {0x00, 0xFF, 0x00}, {0x00, 0x00, 0xFF}, {0xFF, 0xFF, 0xFF},
    };
    for (int32_t y = 0; y < ht; y++) {
        for (int32_t x = 0; x < w; x++) {
            int q = (y >= ht / 2 ? 2 : 0) + (x >= w / 2 ? 1 : 0);
            uint8_t *p = data + (size_t)y * stride + (size_t)x * 4u;
            p[0] = layout == 0 ? rgb[q][2] : rgb[q][0];
            p[1] = rgb[q][1];
            p[2] = layout == 0 ? rgb[q][0] : rgb[q][2];
            p[3] = 0xFF;
        }
    }
}

static int check_color_quadrants(const uint8_t *px, int32_t w, int32_t ht) {
    static const char *const names[4] = {"red", "green", "blue", "white"};
    static const uint8_t rgb[4][3] = {
        {0xFF, 0x00, 0x00}, {0x00, 0xFF, 0x00}, {0x00, 0x00, 0xFF}, {0xFF, 0xFF, 0xFF},
    };
    int ok = 1;
    for (int q = 0; q < 4; q++) {
        int32_t x = (q & 1) ? w * 3 / 4 : w / 4;
        int32_t y = (q & 2) ? ht * 3 / 4 : ht / 4;
        const uint8_t *p = px + ((size_t)y * (size_t)w + (size_t)x) * 4u;
        if (!pixel_near(p, rgb[q][0], rgb[q][1], rgb[q][2], 4)) {
            fprintf(stderr, "instantwm[test]: %s quadrant captured as %02x%02x%02x\n",
                    names[q], p[0], p[1], p[2]);
            ok = 0;
        }
    }
    return ok;
}

int32_t wmwl_test_bar_lifecycle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    uint32_t bar = wmwl_create_bar(handle, 100, 50, 40, 10);
    if (bar == 0) return 0;
    if (window_at(h, 120, 55) != bar) goto out;
    if (window_at(h, 5, 5) != 0) goto out;
    /* The status clock maps an already visible bar before every paint.
     * Only the bar rectangle should need repair on either back buffer. */
    h->frame_damage_full = 0;
    h->frame_damage_count = 0;
    if (!wmwl_map(handle, bar) || !wmwl_draw_begin(handle, bar, 40, 10)
        || !wmwl_draw_rect(handle, 0, 0, 40, 10, 0xFF123456u)
        || !wmwl_draw_present(handle, bar)) goto out;
    if (h->frame_damage_full || h->frame_damage_count != 1) goto out;
    WmwlRect damage = h->frame_damage_rects[0];
    if (damage.x != 100 || damage.y != 50 || damage.w != 40 || damage.h != 10) goto out;
    /* Unmapped bars are neither drawn nor hit-testable. */
    if (!wmwl_unmap(handle, bar)) goto out;
    if (window_at(h, 120, 55) != 0) goto out;
    if (!wmwl_map(handle, bar)) goto out;
    if (window_at(h, 120, 55) != bar) goto out;
    /* Configure moves a bar (the insertion preview relies on this). */
    if (!wmwl_configure(handle, bar, 200, 60, 20, 5)) goto out;
    if (window_at(h, 210, 62) != bar) goto out;
    if (window_at(h, 120, 55) != 0) goto out;
    if (!wmwl_kill(handle, bar)) goto out;
    if (window_at(h, 210, 62) != 0) goto out;
    /* A preview-style overlay: created 1x1, configured to the slot edge
     * strips, mapped, painted, then unmapped again. */
    uint32_t pv = wmwl_create_bar(handle, 0, 0, 1, 1);
    if (pv == 0) goto out;
    if (!wmwl_unmap(handle, pv)) goto out;
    if (!wmwl_configure(handle, pv, 800, 33, 800, 2)) goto out;
    if (window_at(h, 810, 34) != 0) goto out;
    if (!wmwl_map(handle, pv)) goto out;
    if (window_at(h, 810, 34) != pv) goto out;
    if (!wmwl_draw_begin(handle, pv, 800, 2)) goto out;
    if (!wmwl_draw_rect(handle, 0, 0, 800, 2, 0xFFF9E2AFu)) goto out;
    if (!wmwl_draw_present(handle, pv)) goto out;
    if (!wmwl_unmap(handle, pv)) goto out;
    if (window_at(h, 810, 34) != 0) goto out;
    if (!wmwl_kill(handle, pv)) goto out;
    /* Dead slots are reused instead of exhausting WM_MAX_BARS. */
    uint32_t again = wmwl_create_bar(handle, 1, 1, 2, 2);
    if (again == 0) goto out;
    if (window_at(h, 1, 1) != again) goto out;
    wmwl_kill(handle, again);
    rc = 1;
out:
    if (rc == 0) fprintf(stderr, "instantwm[test]: bar lifecycle failed\n");
    return rc;
}

/* Capture the 200x150 scene around the bordered toplevel at (10,20,100,80)
 * with a 3 px ring: border pixels must stay red, content pixels green-ish and
 * the scene background outside must remain the dark clear color. Shared by
 * the before/after hover checks and the cached-buffer regression below. */
static int border_scene_ok(WmwlHost *h, const char *stage) {
    uint8_t px[200 * 150 * 4];
    if (!capture_scene_rgba(h, 0, 0, 200, 150, px)) return -1;
    const uint8_t *left = px + ((size_t)63 * 200u + 11u) * 4u;
    const uint8_t *right = px + ((size_t)63 * 200u + 114u) * 4u;
    const uint8_t *top = px + ((size_t)21 * 200u + 60u) * 4u;
    const uint8_t *bottom = px + ((size_t)104 * 200u + 60u) * 4u;
    const uint8_t *content = px + ((size_t)63 * 200u + 60u) * 4u;
    const uint8_t *outside = px + ((size_t)63 * 200u + 9u) * 4u;
    int ring_ok = pixel_near(left, 0xFF, 0, 0, 8)
        && pixel_near(right, 0xFF, 0, 0, 8)
        && pixel_near(top, 0xFF, 0, 0, 8)
        && pixel_near(bottom, 0xFF, 0, 0, 8);
    int content_ok = content[0] < 0x70 && content[1] > 0x90 && content[2] < 0x60;
    int outside_ok = !(outside[0] > 0xC0 && outside[1] < 0x40 && outside[2] < 0x40);
    if (ring_ok && content_ok && outside_ok) return 1;
    fprintf(stderr, "instantwm[test]: border scene %s ring=%d content=%d outside=%d\n",
            stage, ring_ok, content_ok, outside_ok);
    fprintf(stderr, "  left=%02x%02x%02x top=%02x%02x%02x right=%02x%02x%02x bottom=%02x%02x%02x content=%02x%02x%02x outside=%02x%02x%02x\n",
            left[0], left[1], left[2], top[0], top[1], top[2],
            right[0], right[1], right[2], bottom[0], bottom[1], bottom[2],
            content[0], content[1], content[2], outside[0], outside[1], outside[2]);
    return 0;
}

int32_t wmwl_test_border_layout(uint64_t handle) {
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
    wmwl_set_border(handle, mw.win, 3, 0xFFFF0000u);
    if (!wmwl_configure(handle, mw.win, 10, 20, 100, 80)) goto out;
    buf = tc_shm_buffer(c, 100, 80, &data);
    if (buf == NULL) goto out;
    for (size_t i = 0; i < (size_t)100 * 80; i++) {
        data[i * 4 + 0] = 0x20; /* B */
        data[i * 4 + 1] = 0xB0; /* G */
        data[i * 4 + 2] = 0x40; /* R */
        data[i * 4 + 3] = 0xFF; /* A */
    }
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 100, 80);
    wl_surface_commit(mw.surf);
    tc_pump(c, 8);
    int before = border_scene_ok(h, "initial");
    if (before < 0) { rc = -1; goto out; }
    rc = before;

    /* Hover across the top of the floating window: inside top content, the
     * top-middle move zone on the visible ring, both corners and the outer
     * band. The content and border must stay composited at every sample. */
    {
        static const int32_t hover_points[][2] = {
            { 60, 24 },  /* inside content, near the top edge */
            { 60, 21 },  /* ring N, top-middle move zone */
            { 11, 21 },  /* ring NW */
            { 114, 21 }, /* ring NE */
            { 60, 63 },  /* content centre */
            { 60, 18 },  /* just above the outer edge */
        };
        WmwlEvent dummy_ev;
        for (size_t k = 0; k < sizeof hover_points / sizeof hover_points[0] && rc == 1; k++) {
            (void)wmwl_test_inject_pointer(handle, hover_points[k][0], hover_points[k][1], 0, 0);
            tc_pump(c, 4);
            while (pop_event(h, &dummy_ev)) {}
            int ok = border_scene_ok(h, "hover");
            if (ok < 0) { rc = -1; break; }
            if (ok == 0) rc = 0;
        }
    }

    /* XWayland destroys a wl_buffer after wl_buffer.release even though the
     * compositor keeps showing its cached content until the next attach.
     * Destroying the resource while at least one surface references the
     * buffer must not wipe the window (border stays, content must not
     * vanish). Then hover the same top zones again. */
    if (rc == 1) {
        wl_buffer_destroy(buf);
        buf = NULL;
        tc_pump(c, 6);
        int kept = border_scene_ok(h, "after wl_buffer destroy");
        if (kept < 0) rc = -1;
        else if (kept == 0) rc = 0;
        static const int32_t top_hover[][2] = {
            { 60, 24 },
            { 60, 21 },
            { 60, 63 },
        };
        WmwlEvent dummy_ev;
        for (size_t k = 0; k < sizeof top_hover / sizeof top_hover[0] && rc == 1; k++) {
            (void)wmwl_test_inject_pointer(handle, top_hover[k][0], top_hover[k][1], 0, 0);
            tc_pump(c, 4);
            while (pop_event(h, &dummy_ev)) {}
            int ok = border_scene_ok(h, "after destroy hover");
            if (ok < 0) { rc = -1; break; }
            if (ok == 0) rc = 0;
        }
    }

    /* Border-ring click routing: the WM claims clicks on the visible ring
     * (even over a lower client surface underneath the ring) and content
     * clicks still reach the inner client. A larger lower client is mapped
     * under the bordered window so pointer focus would otherwise target it. */
    TClient *lower = NULL;
    TMapWin lw;
    memset(&lw, 0, sizeof lw);
    struct wl_buffer *lbuf = NULL;
    uint8_t *ldata = NULL;
    if (rc == 1) {
        lower = tc_open(h);
        if (lower == NULL) { rc = 0; goto out; }
        tc_get_input(c);
        tc_get_input(lower);
        if (!tc_map_toplevel(lower, 0, 0, 200, 200, &lw)) { rc = 0; goto out_lower; }
        lbuf = tc_shm_buffer(lower, 200, 200, &ldata);
        if (lbuf == NULL) { rc = 0; goto out_lower; }
        wl_surface_attach(lw.surf, lbuf, 0, 0);
        wl_surface_damage(lw.surf, 0, 0, 200, 200);
        wl_surface_commit(lw.surf);
        tc_pump(lower, 6);
        (void)wmwl_raise(handle, mw.win); /* bordered window stays on top */
        tc_pump(lower, 4);
        tc_pump(c, 4);
        WmwlEvent ev;
        while (pop_event(h, &ev)) {}
        c->ptr_button_count = 0;
        lower->ptr_button_count = 0;
        /* Right border ring is x=113..115, y=23..102; (114,63) also lies over
         * the lower client's content (0..199). */
        (void)wmwl_test_inject_pointer(handle, 114, 63, 0, 0);
        tc_pump(lower, 4);
        tc_pump(c, 4);
        int press_win = 0, release_win = 0;
        (void)wmwl_test_inject_pointer(handle, 114, 63, 0x110u, 1);
        (void)wmwl_test_inject_pointer(handle, 114, 63, 0x110u, 0);
        tc_pump(lower, 6);
        tc_pump(c, 6);
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_BUTTON_PRESS && ev.code == 0x110u) press_win = (int)ev.win;
            if (ev.kind == WM_EVENT_BUTTON_RELEASE && ev.code == 0x110u) release_win = (int)ev.win;
        }
        int border_ok = press_win == (int)mw.win && release_win == (int)mw.win
            && c->ptr_button_count == 0 && lower->ptr_button_count == 0;
        /* A content click at the window centre reaches the top client. */
        c->ptr_button_count = 0;
        lower->ptr_button_count = 0;
        (void)wmwl_test_inject_pointer(handle, 63, 63, 0, 0);
        tc_pump(c, 4);
        tc_pump(lower, 4);
        (void)wmwl_test_inject_pointer(handle, 63, 63, 0x110u, 1);
        (void)wmwl_test_inject_pointer(handle, 63, 63, 0x110u, 0);
        tc_pump(c, 6);
        tc_pump(lower, 6);
        int content_click_ok = c->ptr_button_count >= 2 && lower->ptr_button_count == 0;
        while (pop_event(h, &ev)) {}
        /* Cross onto the other client while holding two buttons. The
         * final release must precede the framed leave on the first client. */
        for (int buttons = 1; buttons <= 2; buttons++) {
            (void)wmwl_test_inject_pointer(handle, 63, 63, 0, 0);
            tc_pump(c, 4);
            tc_pump(lower, 4);
            int leaves = c->ptr_leave_count, enters = lower->ptr_enter_count;
            c->ptr_button_count = lower->ptr_button_count = 0;
            (void)wmwl_test_inject_pointer(handle, 63, 63, 0x110u, 1);
            if (buttons == 2) (void)wmwl_test_inject_pointer(handle, 63, 63, 0x111u, 1);
            (void)wmwl_test_inject_pointer(handle, 141, 63, 0, 0);
            if (buttons == 2) (void)wmwl_test_inject_pointer(handle, 141, 63, 0x111u, 0);
            tc_pump(c, 4);
            tc_pump(lower, 4);
            if (c->ptr_leave_count != leaves || lower->ptr_enter_count != enters ||
                c->ptr_button_count != 2 * buttons - 1) rc = 0;
            int frames = c->axis_frame_count;
            (void)wmwl_test_inject_pointer(handle, 141, 63, 0x110u, 0);
            tc_pump(c, 4);
            tc_pump(lower, 4);
            if (c->ptr_button_count != 2 * buttons || lower->ptr_button_count != 0 ||
                c->ptr_leave_count != leaves + 1 || lower->ptr_enter_count != enters + 1 ||
                c->axis_frame_count < frames + 2) rc = 0;
        }
        if (!border_ok || !content_click_ok) {
            fprintf(stderr, "instantwm[test]: border click press_win=%d release_win=%d want=%u counts top=%d lower=%d content_ok=%d\n",
                    press_win, release_win, (unsigned)mw.win,
                    c->ptr_button_count, lower->ptr_button_count, content_click_ok);
            rc = 0;
        }
    }
out_lower:
    if (lbuf != NULL) wl_buffer_destroy(lbuf);
    if (ldata != NULL) munmap(ldata, 200u * 200u * 4u);
    tc_map_win_destroy(&lw);
    if (lower != NULL) {
        tc_pump(lower, 4);
        tc_close(lower);
    }
out:
    if (buf != NULL) wl_buffer_destroy(buf);
    if (data != NULL) munmap(data, 100u * 80u * 4u);
    tc_map_win_destroy(&mw);
    tc_pump(c, 4);
    tc_close(c);
    return rc;
}

int32_t wmwl_test_border_get(uint64_t handle, uint32_t win, WmwlBorderInfo *out) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL) return 0;
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL && xw->surface != NULL) {
        out->width = xw->surface->border_w;
        out->argb = xw->surface->border_argb;
        return 1;
    }
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    out->width = s->border_w;
    out->argb = s->border_argb;
    return 1;
}

int32_t wmwl_test_color_capture(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct wl_buffer *buf = NULL;
    uint8_t *data = NULL;
    if (!tc_map_toplevel(c, 0, 0, 64, 64, &mw)) goto out;
    buf = tc_shm_buffer(c, 64, 64, &data);
    if (buf == NULL) goto out;
    fill_color_quadrants(data, 64, 64, 64 * 4, 0);
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 8);
    uint8_t px[64 * 64 * 4];
    if (!capture_scene_rgba(h, 0, 0, 64, 64, px)) { rc = -1; goto out; } /* no GL: skip */
    rc = check_color_quadrants(px, 64, 64) ? 1 : 0;
out:
    if (buf != NULL) wl_buffer_destroy(buf);
    if (data != NULL) munmap(data, 64u * 64u * 4u);
    tc_map_win_destroy(&mw);
    tc_pump(c, 4);
    tc_close(c);
    return rc;
}

int32_t wmwl_test_dmabuf_capture(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TDmabuf d;
    memset(&d, 0, sizeof d);
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct zwp_linux_dmabuf_v1 *dm = NULL;
    struct zwp_linux_dmabuf_feedback_v1 *fb = NULL;
    struct zwp_linux_buffer_params_v1 *params = NULL;
    int fd = -1;
    uint8_t *map = NULL;
    if (!tc_map_toplevel(c, 0, 0, 64, 64, &mw)) goto out;
    dm = tc_bind(c, "zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, 4);
    if (dm == NULL || wl_proxy_get_version((struct wl_proxy *)dm) < 4) {
        fprintf(stderr, "instantwm[test]: dmabuf capture: no v4 dmabuf global, skipping\n");
        rc = -1;
        goto out;
    }
    fb = zwp_linux_dmabuf_v1_get_default_feedback(dm);
    zwp_linux_dmabuf_feedback_v1_add_listener(fb, &tdm_feedback_listener, &d);
    tc_pump(c, 12);
    if (!d.feedback_done || !d.tranche_done) goto out;
    /* A linear ARGB8888 entry is what a memfd can honestly back. */
    uint32_t fmt = 0;
    uint64_t mod = 0;
    int found = 0;
    for (int i = 0; i < d.table_count; i++) {
        if (d.formats[i] == 0x34325241u /* ARGB8888 */ && d.modifiers[i] == 0u /* LINEAR */) {
            fmt = d.formats[i];
            mod = d.modifiers[i];
            found = 1;
            break;
        }
    }
    if (!found) { /* nothing linear RGBA advertised: skip */
        fprintf(stderr, "instantwm[test]: dmabuf capture: no linear ARGB8888 entry, skipping\n");
        rc = -1;
        goto out;
    }
    /* A memfd is not a real dma-buf; pure software EGL stacks refuse it.
     * Only claim a colour regression when the import path works at all. */
    if (!dmabuf_can_import(h, fmt, mod)) {
        fprintf(stderr, "instantwm[test]: dmabuf capture: EGL cannot import a memfd dma-buf, skipping\n");
        rc = -1;
        goto out;
    }
    fd = memfd_create("instantwm-dmabuf-color", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 64 * 64 * 4) != 0) goto out;
    map = mmap(NULL, 64 * 64 * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { map = NULL; goto out; }
    fill_color_quadrants(map, 64, 64, 64 * 4, 0);
    params = zwp_linux_dmabuf_v1_create_params(dm);
    zwp_linux_buffer_params_v1_add(params, fd, 0, 0, 64 * 4,
                                  (uint32_t)(mod >> 32), (uint32_t)mod);
    zwp_linux_buffer_params_v1_add_listener(params, &tdm_params_listener, &d);
    zwp_linux_buffer_params_v1_create(params, 64, 64, fmt, 0);
    tc_pump(c, 12);
    if (!d.created) {
        fprintf(stderr, "instantwm[test]: advertised dmabuf %08x/%llx not created (failed=%d)\n",
                fmt, (unsigned long long)mod, d.failed);
        goto out;
    }
    wl_surface_attach(mw.surf, d.buffer, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 8);
    uint8_t px[64 * 64 * 4];
    if (!capture_scene_rgba(h, 0, 0, 64, 64, px)) { rc = -1; goto out; } /* no GL: skip */
    rc = check_color_quadrants(px, 64, 64) ? 1 : 0;
out:
    if (d.buffer != NULL) wl_buffer_destroy(d.buffer);
    if (params != NULL) zwp_linux_buffer_params_v1_destroy(params);
    if (fb != NULL) zwp_linux_dmabuf_feedback_v1_destroy(fb);
    if (dm != NULL) zwp_linux_dmabuf_v1_destroy(dm);
    if (map != NULL) munmap(map, 64u * 64u * 4u);
    if (fd >= 0) close(fd);
    tc_map_win_destroy(&mw);
    tc_pump(c, 4);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Explicit sync: acquire point gates composition, release point is signalled */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_explicit_sync(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (h->drm_fd < 0) return -1; /* no render node: cannot create syncobjs */
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    TMapWin mw;
    struct wp_linux_drm_syncobj_manager_v1 *mgr = NULL;
    struct wp_linux_drm_syncobj_surface_v1 *ss = NULL;
    struct wp_linux_drm_syncobj_timeline_v1 *tl = NULL;
    uint32_t obj = 0;
    int obj_fd = -1;
    struct wl_buffer *buf = NULL;
    if (!tc_map_toplevel(c, 0, 0, 100, 100, &mw)) goto out;
    stage = 1;
    if (!wmwl_focus(handle, mw.win)) goto out;
    mgr = tc_bind(c, "wp_linux_drm_syncobj_manager_v1", &wp_linux_drm_syncobj_manager_v1_interface, 1);
    if (mgr == NULL) goto out;
    stage = 2;
    if (drmSyncobjCreate(h->drm_fd, 0, &obj) != 0) goto out;
    if (drmSyncobjHandleToFD(h->drm_fd, obj, &obj_fd) != 0) goto out;
    stage = 3;
    ss = wp_linux_drm_syncobj_manager_v1_get_surface(mgr, mw.surf);
    tl = wp_linux_drm_syncobj_manager_v1_import_timeline(mgr, obj_fd);
    obj_fd = -1; /* owned by the protocol object now */
    buf = tc_shm_buffer(c, 100, 100, NULL);
    if (buf == NULL) goto out;
    wl_surface_attach(mw.surf, buf, 0, 0);
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(ss, tl, 0, 1);
    wp_linux_drm_syncobj_surface_v1_set_release_point(ss, tl, 0, 2);
    wl_surface_commit(mw.surf);
    tc_pump(c, 8);
    wmwl_flush(handle);
    WmwlSurface *sync_s = NULL;
    WmwlSurface *it = NULL;
    wl_list_for_each(it, &h->surfaces, link) {
        if (it->sync.syncobj_res != NULL && it->sync.acquire_set) {
            sync_s = it;
            break;
        }
    }
    /* acquire point 1 not signalled yet: release point 2 must not be either */
    uint64_t p2 = 2;
    uint32_t hd = obj;
    if (drmSyncobjTimelineWait(h->drm_fd, &hd, &p2, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) != 0) {
        stage = 4;
        /* A blocked acquire point arms the event-loop retry timer so the
         * compositor can present on time without falling back to the idle
         * poll timeout. */
        if (sync_s == NULL || sync_s->sync.acquire_source == NULL) {
            stage = 8;
            goto out;
        }
        uint64_t p1 = 1;
        drmSyncobjTimelineSignal(h->drm_fd, &hd, &p1, 1);
        usleep(10000);
        tc_pump_wait(c, 50);
        if (sync_s->sync.acquire_blocked != 0u ||
            sync_s->sync.acquire_source != NULL) {
            stage = 9;
            goto out;
        }
        tc_pump(c, 8);
        wmwl_flush(handle);
        rc = drmSyncobjTimelineWait(h->drm_fd, &hd, &p2, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0 ? 1 : 0;
        if (rc != 1) stage = 5;
    }
    if (rc == 1) {
        /* A committed release point must be signalled when the surface is
         * destroyed, even if the acquire point never became ready: otherwise
         * the client's release timeline never advances and it can wait
         * forever before reusing the buffer. */
        stage = 6;
        struct wl_buffer *buf2 = tc_shm_buffer(c, 100, 100, NULL);
        if (buf2 == NULL) { rc = 0; goto out; }
        wl_surface_attach(mw.surf, buf2, 0, 0);
        wp_linux_drm_syncobj_surface_v1_set_acquire_point(ss, tl, 0, 10);
        wp_linux_drm_syncobj_surface_v1_set_release_point(ss, tl, 0, 20);
        wl_surface_commit(mw.surf);
        tc_pump(c, 8);
        wmwl_flush(handle);
        xdg_toplevel_destroy(mw.tl);
        mw.tl = NULL;
        xdg_surface_destroy(mw.xs);
        mw.xs = NULL;
        wl_surface_destroy(mw.surf);
        mw.surf = NULL;
        tc_pump(c, 8);
        uint64_t p20 = 20;
        uint32_t hd20 = obj;
        rc = drmSyncobjTimelineWait(h->drm_fd, &hd20, &p20, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0 ? 1 : 0;
        if (rc != 1) stage = 7;
        wl_buffer_destroy(buf2);
    }
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: explicit sync failed at stage %d\n", stage);
    if (buf != NULL) wl_buffer_destroy(buf);
    if (mgr != NULL) wp_linux_drm_syncobj_manager_v1_destroy(mgr);
    if (obj_fd >= 0) close(obj_fd);
    if (obj != 0) drmSyncobjDestroy(h->drm_fd, obj);
    tc_map_win_destroy(&mw);
    tc_close(c);
    return rc;
}

/* Regression for explicit-sync stalls (issue #34). While a visible surface's
 * acquire point is unsignalled, repeated DRM flushes must not run the scene
 * submit at all (a rejected/cleared submit exposes background pixels and, with
 * a software renderer, queues work that delays the eventual frame for seconds).
 * Once the retry timer sees the point ready, the next flush must submit one
 * frame promptly, complete its wl_callback, release the buffer and consume
 * both sync points. The blocked point is synthetic so this runs without a
 * real render node: a non-DRM fd makes the timeline wait fail, then an invalid
 * handle models the fallback-ready point exactly as dmabuf_sync_point_ready. */
int32_t wmwl_test_explicit_sync_stall(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct wl_buffer *buf = NULL;
    struct wl_callback *fcb = NULL;
    int frames = 0, releases = 0;
    int drm_opened = 0, fake_fd = -1;
    int saved_drm_fd = h->drm_fd;
    WmwlSurface *sync_s = NULL;
    WmwlSurface *it = NULL;
    const uint32_t render_delay_ms = 40u;
    const uint32_t prompt_ms = 250u;
    uint64_t obs = 0;
    if (!tc_map_toplevel(c, 0, 0, 100, 100, &mw)) { stage = 1; goto out; }
    if (!wmwl_focus(handle, mw.win)) { stage = 2; goto out; }
    buf = tc_shm_buffer(c, 100, 100, NULL);
    if (buf == NULL) { stage = 3; goto out; }
    wl_buffer_add_listener(buf, &tc_buffer_listener, &releases);
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 100, 100);
    fcb = wl_surface_frame(mw.surf);
    if (fcb != NULL) {
        wl_callback_add_listener(fcb, &tc_lifecycle_frame_listener, &frames);
    }
    wl_surface_commit(mw.surf);
    tc_pump(c, 8);
    wl_list_for_each(it, &h->surfaces, link) {
        if (it->wm_mapped && it->buffer != NULL) { sync_s = it; break; }
    }
    if (sync_s == NULL) { stage = 4; goto out; }
    fake_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (fake_fd < 0) { stage = 5; goto out; }
    h->drm_fd = fake_fd;
    sync_s->sync.acquire_set = 1u;
    sync_s->sync.acquire_blocked = 1u;
    sync_s->sync.acquire_handle = 1;
    sync_s->sync.acquire_point = 1u;
    sync_s->sync.release_set = 1u;
    sync_s->sync.release_handle = -1;
    sync_s->sync.release_point = 2u;
    if (wmwl_test_drm_touch_host_open() == 0) { stage = 6; goto out; }
    drm_opened = 1;
    if (wmwl_test_drm_render_delay(handle, render_delay_ms) != 1) {
        stage = 7; goto out;
    }
    /* A real readable eventfd with a still-blocked timeline must wake
     * the loop and retire its watch without permitting a presentation. */
    int wake = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake < 0) { stage = 18; goto out; }
    sync_s->sync.acquire_source = wl_event_loop_add_fd(
        h->loop, wake, WL_EVENT_READABLE, wmwl_sync_acquire_fd_cb, sync_s);
    if (!sync_s->sync.acquire_source) { close(wake); stage = 19; goto out; }
    sync_s->sync.acquire_fd_plus_one = (uint32_t)wake + 1u;
    tc_pump_wait(c, 5);
    if (sync_s->sync.acquire_source || sync_s->sync.acquire_fd_plus_one ||
        !sync_s->sync.acquire_blocked || fcntl(wake, F_GETFD) != -1) {
        stage = 20; goto out;
    }
    /* While blocked, repeated dirty flushes must not invoke the submit (the
     * injected submit would sleep render_delay_ms and present a cleared
     * frame). They stay cheap, preserve the prior scanout seq and dirty bit. */
    uint64_t blocked_start = (uint64_t)now_ms();
    for (int i = 0; i < 12; i++) {
        obs = wmwl_test_drm_sync_frame(handle, 1, 1);
        if ((obs & (1ull << 32)) != 0u) { stage = 8; goto out; }
        uint64_t calls = obs & 0xFFFFu;
        uint64_t delta = (obs >> 16u) & 0xFFFFu;
        uint64_t dirty_after = (obs >> 33u) & 1u;
        if (calls != 0u || delta != 0u || dirty_after != 1u) {
            stage = 9; goto out;
        }
    }
    uint64_t blocked_ms = (uint64_t)now_ms() - blocked_start;
    if (blocked_ms >= 240u) { stage = 10; goto out; }
    tc_pump(c, 4);
    if (frames != 0 || releases != 0) { stage = 11; goto out; }

    /* Mark the acquire point ready; the 1ms retry timer must notice and clear
     * the block promptly instead of waiting for a slow idle/poll cycle. */
    sync_s->sync.acquire_handle = -1;
    uint64_t ready_start = (uint64_t)now_ms();
    uint64_t deadline = ready_start + prompt_ms;
    while ((sync_s->sync.acquire_blocked != 0u ||
            sync_s->sync.acquire_source != NULL) &&
           (uint64_t)now_ms() < deadline) {
        tc_pump_wait(c, 5);
    }
    uint64_t ready_ms = (uint64_t)now_ms() - ready_start;
    if (sync_s->sync.acquire_blocked != 0u ||
        sync_s->sync.acquire_source != NULL || ready_ms > prompt_ms) {
        stage = 12; goto out;
    }

    /* Once ready, one flush submits exactly one frame (bounded by the modeled
     * render, not a long unpaced stall), and presentation completes the sync
     * points, callback and buffer release. */
    uint64_t present_start = (uint64_t)now_ms();
    obs = wmwl_test_drm_sync_frame(handle, 1, 1);
    uint64_t present_ms = (uint64_t)now_ms() - present_start;
    if ((obs & (1ull << 32)) != 0u) { stage = 13; goto out; }
    if ((obs & 0xFFFFu) != 1u || ((obs >> 16u) & 0xFFFFu) != 1u ||
        ((obs >> 33u) & 1u) != 0u) {
        stage = 14; goto out;
    }
    if (present_ms < render_delay_ms / 2u ||
        present_ms > render_delay_ms + prompt_ms) {
        stage = 15; goto out;
    }
    if (sync_s->sync.acquire_set != 0u || sync_s->sync.release_set != 0u) {
        stage = 16; goto out;
    }
    tc_pump(c, 8);
    if (frames != 1 || releases != 1) { stage = 17; goto out; }

    /* Compare two warm commits with identical damage and submit cost.
     * Only the second waits for an acquire. Neither may need another
     * submission or lose its callback or release. */
    for (int blocked = 0; blocked <= 1; ++blocked) {
        wl_surface_attach(mw.surf, buf, 0, 0);
        wl_surface_damage(mw.surf, 5, 5, 20, 10);
        fcb = wl_surface_frame(mw.surf);
        if (!fcb) { stage = 21; goto out; }
        wl_callback_add_listener(fcb, &tc_lifecycle_frame_listener, &frames);
        wl_surface_commit(mw.surf);
        tc_pump(c, 8);
        sync_s->sync.acquire_set = 1;
        sync_s->sync.acquire_blocked = blocked;
        sync_s->sync.acquire_handle = blocked ? 1 : -1;
        sync_s->sync.acquire_point = 3 + 2 * blocked;
        sync_s->sync.release_set = 1;
        sync_s->sync.release_handle = -1;
        sync_s->sync.release_point = 4 + 2 * blocked;
        if (blocked) {
            obs = wmwl_test_drm_sync_frame(handle, 1, 1);
            tc_pump(c, 4);
            if ((obs & 0xFFFFFFFFull) || frames != 2 || releases != 2 ||
                !sync_s->sync.release_set) { stage = 22; goto out; }
            sync_s->sync.acquire_handle = -1;
        }
        uint64_t start = (uint64_t)now_ms();
        obs = wmwl_test_drm_sync_frame(handle, 1, 1);
        tc_pump(c, 8);
        if (obs != 0x10001ull || frames != 2 + blocked || releases != 2 + blocked ||
            sync_s->sync.acquire_set || sync_s->sync.release_set ||
            (uint64_t)now_ms() - start > prompt_ms + render_delay_ms) {
            stage = 23 + blocked; goto out;
        }
    }
    rc = 1;
out:
    if (rc != 1) {
        fprintf(stderr, "instantwm[test]: explicit sync stall failed at stage %d\n",
                stage);
    }
    if (sync_s != NULL) {
        if (sync_s->sync.acquire_source != NULL) {
            wl_event_source_remove(sync_s->sync.acquire_source);
            sync_s->sync.acquire_source = NULL;
        }
        sync_s->sync.acquire_set = 0u;
        sync_s->sync.acquire_blocked = 0u;
        sync_s->sync.release_set = 0u;
        sync_s->sync.acquire_handle = -1;
        sync_s->sync.release_handle = -1;
    }
    if (fake_fd >= 0) {
        h->drm_fd = saved_drm_fd;
        close(fake_fd);
    }
    if (drm_opened) wmwl_test_drm_touch_host_close();
    if (buf != NULL) wl_buffer_destroy(buf);
    tc_map_win_destroy(&mw);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Input protocols: relative pointer, constraints, shortcuts inhibit,        */
/* virtual keyboard/pointer                                                  */
/* ------------------------------------------------------------------------- */

typedef struct TInput {
    TClient *tc;
    struct zwp_relative_pointer_v1 *rel;
    struct zwp_locked_pointer_v1 *lock;
    struct zwp_confined_pointer_v1 *confine;
    struct zwp_keyboard_shortcuts_inhibitor_v1 *inhibitor;
    struct zwp_virtual_keyboard_v1 *vkbd;
    struct zwlr_virtual_pointer_v1 *vptr;
    int rel_count;
    double rel_dx, rel_dy;
    double rel_dx_unaccel, rel_dy_unaccel;
    uint64_t rel_time;
    int locked_ev, confined_ev;
} TInput;

static void tin_rel_motion(void *data, struct zwp_relative_pointer_v1 *r,
                           uint32_t utime_hi, uint32_t utime_lo,
                           wl_fixed_t dx, wl_fixed_t dy,
                           wl_fixed_t dx_unaccel, wl_fixed_t dy_unaccel) {
    (void)r;
    TInput *t = data;
    t->rel_count++;
    tc_record_input(t->tc, TC_INPUT_EVENT_REL_MOTION);
    t->rel_dx = wl_fixed_to_double(dx);
    t->rel_dy = wl_fixed_to_double(dy);
    t->rel_dx_unaccel = wl_fixed_to_double(dx_unaccel);
    t->rel_dy_unaccel = wl_fixed_to_double(dy_unaccel);
    t->rel_time = ((uint64_t)utime_hi << 32) | (uint64_t)utime_lo;
}

static const struct zwp_relative_pointer_v1_listener tin_rel_listener = {
    .relative_motion = tin_rel_motion,
};

static void tin_locked(void *data, struct zwp_locked_pointer_v1 *p) { (void)p; ((TInput *)data)->locked_ev = 1; }
static void tin_unlocked(void *data, struct zwp_locked_pointer_v1 *p) { (void)p; ((TInput *)data)->locked_ev = 2; }
static const struct zwp_locked_pointer_v1_listener tin_lock_listener = {
    .locked = tin_locked,
    .unlocked = tin_unlocked,
};

static void tin_confined(void *data, struct zwp_confined_pointer_v1 *p) { (void)p; ((TInput *)data)->confined_ev = 1; }
static void tin_unconfined(void *data, struct zwp_confined_pointer_v1 *p) { (void)p; ((TInput *)data)->confined_ev = 2; }
static const struct zwp_confined_pointer_v1_listener tin_confine_listener = {
    .confined = tin_confined,
    .unconfined = tin_unconfined,
};

/* Drain the WM event queue and report whether a key press was seen. */
static int wm_saw_key(WmwlHost *h) {
    WmwlEvent ev;
    int seen = 0;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_KEY_PRESS) seen = 1;
    }
    return seen;
}

int32_t wmwl_test_input_protocols(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    TInput t;
    memset(&t, 0, sizeof t);
    t.tc = c;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct zwp_relative_pointer_manager_v1 *relmgr = NULL;
    struct zwp_pointer_constraints_v1 *cons = NULL;
    struct zwp_keyboard_shortcuts_inhibit_manager_v1 *inh = NULL;
    struct zwp_virtual_keyboard_manager_v1 *vkm = NULL;
    struct zwlr_virtual_pointer_manager_v1 *vpm = NULL;
    struct wl_region *region = NULL;
    if (c->seat == NULL || c->compositor == NULL || !tc_map_toplevel(c, 0, 0, 200, 200, &mw)) goto out;
    tc_get_input(c);
    if (c->pointer == NULL || c->keyboard == NULL) goto out;
    if (!wmwl_focus(handle, mw.win)) goto out;
    wl_surface_attach(mw.surf, tc_shm_buffer(c, 200, 200, NULL), 0, 0);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    wmwl_test_inject_pointer(handle, 100, 100, 0, 0);
    tc_pump(c, 4);
    WmwlPoint pt;

    /* relative pointer: deltas of absolute motion are forwarded */
    relmgr = tc_bind(c, "zwp_relative_pointer_manager_v1", &zwp_relative_pointer_manager_v1_interface, 1);
    stage = 1;
    if (relmgr == NULL) goto out;
    t.rel = zwp_relative_pointer_manager_v1_get_relative_pointer(relmgr, c->pointer);
    zwp_relative_pointer_v1_add_listener(t.rel, &tin_rel_listener, &t);
    tc_pump(c, 4);
    wmwl_test_inject_pointer(handle, 110, 125, 0, 0);
    tc_pump(c, 4);
    stage = 2;
    if (t.rel_count < 1 || t.rel_dx < 9.0 || t.rel_dx > 11.0 || t.rel_dy < 24.0 || t.rel_dy > 26.0) goto out;

    /* Absolute crossing must not replay the jump as relative motion. */
    host_pointer_absolute(h, 500, 300);
    tc_pump(c, 4);
    t.rel_count = 0;
    tc_reset_input_trace(c);
    host_pointer_absolute(h, 110, 125);
    tc_pump(c, 4);
    if (t.rel_count || c->ptr_frame_count != 1 ||
        !wmwl_pointer_location(handle, &pt) || pt.x != 110 || pt.y != 125) goto out;

    /* confine: the pointer is clamped into the region (surface at 0,0) */
    cons = tc_bind(c, "zwp_pointer_constraints_v1", &zwp_pointer_constraints_v1_interface, 1);
    stage = 3;
    if (cons == NULL) goto out;
    region = wl_compositor_create_region(c->compositor);
    wl_region_add(region, 0, 0, 100, 100);
    t.confine = zwp_pointer_constraints_v1_confine_pointer(cons, mw.surf, c->pointer, region,
                                                           ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    zwp_confined_pointer_v1_add_listener(t.confine, &tin_confine_listener, &t);
    tc_pump(c, 4);
    wmwl_test_inject_pointer(handle, 300, 300, 0, 0);
    tc_pump(c, 4);
    if (!wmwl_pointer_location(handle, &pt)) goto out;
    stage = 4;
    if (pt.x != 99 || pt.y != 99) goto out;
    /* At most one pointer constraint of any kind may exist per surface. */
    zwp_confined_pointer_v1_destroy(t.confine);
    t.confine = NULL;
    tc_pump(c, 2);

    /* lock: the position freezes, relative motion keeps flowing */
    t.lock = zwp_pointer_constraints_v1_lock_pointer(cons, mw.surf, c->pointer, NULL,
                                                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    zwp_locked_pointer_v1_add_listener(t.lock, &tin_lock_listener, &t);
    tc_pump(c, 4);
    int rel_before = t.rel_count;
    wmwl_test_inject_pointer(handle, 150, 150, 0, 0);
    tc_pump(c, 4);
    stage = 5;
    if (!wmwl_pointer_location(handle, &pt)) goto out;
    if (pt.x != 99 || pt.y != 99) goto out;
    if (t.rel_count <= rel_before) goto out;
    t.rel_count = 0;
    t.rel_dx = t.rel_dy = t.rel_dx_unaccel = t.rel_dy_unaccel = 0.0;
    t.rel_time = 0;
    tc_reset_input_trace(c);
    host_pointer_motion_full(h, 99.0, 99.0, 12.0, -3.0, 7.5, -1.5, UINT64_C(0x12345678abcdef01));
    tc_pump(c, 1);
    /* Pure locked relative motion: no absolute motion or focus change, but
     * relative_motion must still be followed by exactly one pointer frame. */
    if (t.rel_count != 1 || t.rel_dx < 11.9 || t.rel_dx > 12.1 ||
        t.rel_dy > -2.9 || t.rel_dy < -3.1 ||
        t.rel_dx_unaccel < 7.4 || t.rel_dx_unaccel > 7.6 ||
        t.rel_dy_unaccel > -1.4 || t.rel_dy_unaccel < -1.6 ||
        t.rel_time != UINT64_C(0x12345678abcdef01) ||
        c->ptr_motion_count != 0 || c->ptr_frame_count != 1 ||
        c->input_trace_count != 2 ||
        c->input_trace[0] != TC_INPUT_EVENT_REL_MOTION ||
        c->input_trace[1] != TC_INPUT_EVENT_PTR_FRAME) goto out;
    /* Each subsequent locked report flushes its own relative motion + frame
     * immediately, without waiting for a later button or focus event. */
    for (int i = 0; i < 3; i++) {
        uint64_t ts = UINT64_C(0x12345678abcdef02) + (uint64_t)i;
        t.rel_count = 0;
        t.rel_dx = t.rel_dy = t.rel_dx_unaccel = t.rel_dy_unaccel = 0.0;
        t.rel_time = 0;
        tc_reset_input_trace(c);
        host_pointer_motion_full(h, 99.0, 99.0,
                                 12.0 + (double)i, -3.0 - (double)i,
                                 7.5 + (double)i, -1.5 - (double)i, ts);
        tc_pump(c, 1);
        if (t.rel_count != 1 ||
            t.rel_dx < 11.9 + (double)i || t.rel_dx > 12.1 + (double)i ||
            t.rel_dy > -2.9 - (double)i || t.rel_dy < -3.1 - (double)i ||
            t.rel_dx_unaccel < 7.4 + (double)i ||
            t.rel_dx_unaccel > 7.6 + (double)i ||
            t.rel_dy_unaccel > -1.4 - (double)i ||
            t.rel_dy_unaccel < -1.6 - (double)i ||
            t.rel_time != ts ||
            c->ptr_motion_count != 0 || c->ptr_frame_count != 1 ||
            c->input_trace_count != 2 ||
            c->input_trace[0] != TC_INPUT_EVENT_REL_MOTION ||
            c->input_trace[1] != TC_INPUT_EVENT_PTR_FRAME) goto out;
    }
    stage = 6;
    if (t.locked_ev != 1 || t.confined_ev != 1) goto out;
    zwp_locked_pointer_v1_destroy(t.lock);
    t.lock = NULL;
    tc_pump(c, 4);

    /* Unlocked motion reports relative motion and pointer motion in one frame;
     * no frame may precede relative_motion and none is duplicated. */
    t.rel_count = 0;
    t.rel_dx = t.rel_dy = t.rel_dx_unaccel = t.rel_dy_unaccel = 0.0;
    t.rel_time = 0;
    tc_reset_input_trace(c);
    wmwl_test_inject_pointer(handle, 120, 110, 0, 0);
    tc_pump(c, 1);
    if (t.rel_count != 1 || c->ptr_motion_count < 1 ||
        c->ptr_frame_count != 1 || c->input_trace_count < 2) goto out;
    {
        int rel_idx = -1, frame_idx = -1, frames = 0;
        for (int i = 0; i < c->input_trace_count; i++) {
            if (c->input_trace[i] == TC_INPUT_EVENT_REL_MOTION) rel_idx = i;
            if (c->input_trace[i] == TC_INPUT_EVENT_PTR_FRAME) {
                frame_idx = i;
                frames++;
            }
        }
        if (rel_idx < 0 || frame_idx < 0 || rel_idx >= frame_idx ||
            frames != 1) goto out;
    }

    /* shortcuts inhibit: the WM stops seeing keys, the client still gets them */
    inh = tc_bind(c, "zwp_keyboard_shortcuts_inhibit_manager_v1",
                  &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
    stage = 7;
    if (inh == NULL) goto out;
    t.inhibitor = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(inh, mw.surf, c->seat);
    tc_pump(c, 4);
    wmwl_test_inject_key(handle, 30, 1);
    wmwl_test_inject_key(handle, 30, 0);
    tc_pump(c, 4);
    stage = 8;
    if (wm_saw_key(h)) goto out;
    stage = 9;
    if (c->kb_key_count < 2) goto out;
    zwp_keyboard_shortcuts_inhibitor_v1_destroy(t.inhibitor);
    t.inhibitor = NULL;

    /* virtual keyboard: injects through the same seat path */
    vkm = tc_bind(c, "zwp_virtual_keyboard_manager_v1", &zwp_virtual_keyboard_manager_v1_interface, 1);
    stage = 10;
    if (vkm == NULL) goto out;
    t.vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkm, c->seat);
    tc_pump(c, 4);
    zwp_virtual_keyboard_v1_key(t.vkbd, 0, 30, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(t.vkbd, 0, 30, WL_KEYBOARD_KEY_STATE_RELEASED);
    tc_pump(c, 4);
    stage = 11;
    if (!wm_saw_key(h)) goto out;

    /* virtual pointer: absolute motion maps onto the output */
    vpm = tc_bind(c, "zwlr_virtual_pointer_manager_v1", &zwlr_virtual_pointer_manager_v1_interface, 1);
    stage = 12;
    if (vpm == NULL) goto out;
    t.vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vpm, NULL);
    tc_pump(c, 4);
    zwlr_virtual_pointer_v1_motion_absolute(t.vptr, 0, 160, 120, 320, 240);
    zwlr_virtual_pointer_v1_frame(t.vptr);
    tc_pump(c, 4);
    if (!wmwl_pointer_location(handle, &pt)) goto out;
    stage = 13;
    if (pt.x != h->width / 2 || pt.y != h->height / 2) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: input protocols failed at stage %d\n", stage);
    if (t.vptr != NULL) zwlr_virtual_pointer_v1_destroy(t.vptr);
    if (t.vkbd != NULL) zwp_virtual_keyboard_v1_destroy(t.vkbd);
    if (t.inhibitor != NULL) zwp_keyboard_shortcuts_inhibitor_v1_destroy(t.inhibitor);
    if (t.lock != NULL) zwp_locked_pointer_v1_destroy(t.lock);
    if (t.confine != NULL) zwp_confined_pointer_v1_destroy(t.confine);
    if (t.rel != NULL) zwp_relative_pointer_v1_destroy(t.rel);
    if (region != NULL) wl_region_destroy(region);
    if (relmgr != NULL) zwp_relative_pointer_manager_v1_destroy(relmgr);
    if (cons != NULL) zwp_pointer_constraints_v1_destroy(cons);
    if (inh != NULL) zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(inh);
    if (vkm != NULL) zwp_virtual_keyboard_manager_v1_destroy(vkm);
    if (vpm != NULL) zwlr_virtual_pointer_manager_v1_destroy(vpm);
    tc_map_win_destroy(&mw);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* presentation-time, viewporter + single-pixel + alpha, xdg-output,          */
/* xdg-foreign, data-control, foreign-toplevel                                 */
/* ------------------------------------------------------------------------- */

typedef struct TPresent {
    int done, discarded;
    uint32_t clock, refresh, seq;
    uint64_t sec, nsec;
} TPresent;

static void tp_presented(void *data, struct wp_presentation_feedback *f, uint32_t tv_sec_hi,
                         uint32_t tv_sec_lo, uint32_t tv_nsec, uint32_t refresh,
                         uint32_t seq_hi, uint32_t seq_lo, uint32_t flags) {
    (void)f; (void)flags;
    TPresent *p = data;
    p->done = 1;
    p->sec = ((uint64_t)tv_sec_hi << 32) | tv_sec_lo;
    p->nsec = tv_nsec;
    p->refresh = refresh;
    p->seq = (seq_hi << 16) ^ seq_lo;
}

static void tp_discarded(void *data, struct wp_presentation_feedback *f) {
    (void)f;
    ((TPresent *)data)->discarded = 1;
}

static const struct wp_presentation_feedback_listener tp_listener = {
    .presented = tp_presented,
    .discarded = tp_discarded,
};

static void tp_clock_id(void *data, struct wp_presentation *p, uint32_t clk) {
    (void)p;
    ((TPresent *)data)->clock = clk;
}

static const struct wp_presentation_listener tp_clock_listener = {
    .clock_id = tp_clock_id,
};

static int32_t test_presentation_with_flush(uint64_t handle, int32_t (*flush)(uint64_t)) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    uint32_t saved_refresh = h->output_refresh;
    h->output_refresh = 75000u; /* 75 Hz -> 13,333,333 ns */
    int32_t rc = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    TPresent p;
    memset(&p, 0, sizeof p);
    struct wp_presentation *pres = tc_bind(c, "wp_presentation", &wp_presentation_interface, 1);
    if (pres == NULL) goto out;
    wp_presentation_add_listener(pres, &tp_clock_listener, &p);
    if (!tc_map_toplevel(c, 0, 0, 80, 60, &mw)) goto out;
    struct wl_buffer *buf = tc_shm_buffer(c, 80, 60, NULL);
    if (buf == NULL) goto out;
    struct wp_presentation_feedback *fb = wp_presentation_feedback(pres, mw.surf);
    wp_presentation_feedback_add_listener(fb, &tp_listener, &p);
    /* The feedback belongs to the next commit. An unrelated repaint and
     * the frame that lifts its FIFO barrier must both leave it pending. */
    tc_pump(c, 4);
    mark_dirty(h);
    flush(handle);
    tc_pump(c, 4);
    if (p.done || p.discarded) goto out;
    struct wp_fifo_manager_v1 *fm = tc_bind(c, "wp_fifo_manager_v1", &wp_fifo_manager_v1_interface, 1);
    if (!fm) goto out;
    struct wp_fifo_v1 *fifo = wp_fifo_manager_v1_get_fifo(fm, mw.surf);
    wp_fifo_v1_set_barrier(fifo);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_commit(mw.surf);
    /* A state-only commit must not supersede the held content. */
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    flush(handle);
    tc_pump(c, 6);
    if (p.done || p.discarded || !h->dirty) goto out;
    flush(handle);
    tc_pump(c, 6);
    if (!p.done || p.discarded) goto out;
    p.done = 0;
    fb = wp_presentation_feedback(pres, mw.surf);
    wp_presentation_feedback_add_listener(fb, &tp_listener, &p);
    wp_fifo_v1_set_barrier(fifo);
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_commit(mw.surf);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    flush(handle);
    tc_pump(c, 6);
    wp_fifo_v1_destroy(fifo);
    wp_fifo_manager_v1_destroy(fm);
    /* The protocol's clock id event uses CLOCK_MONOTONIC's value, and the
     * refresh interval follows the active output's refresh period. */
    if (p.done && !p.discarded && p.refresh == 13333333u
        && p.clock == (uint32_t)CLOCK_MONOTONIC) rc = 1;
    wl_buffer_destroy(buf);
out:
    if (pres != NULL) wp_presentation_destroy(pres);
    tc_map_win_destroy(&mw);
    tc_close(c);
    h->output_refresh = saved_refresh;
    return rc;
}

int32_t wmwl_test_presentation(uint64_t handle) {
    return test_presentation_with_flush(handle, wmwl_flush);
}

int32_t wmwl_test_viewport(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct wp_single_pixel_buffer_manager_v1 *spm = NULL;
    struct wp_viewporter *vpm = NULL;
    struct wp_viewport *vp = NULL;
    struct wp_alpha_modifier_v1 *am = NULL;
    struct wp_alpha_modifier_surface_v1 *ams = NULL;
    struct wp_content_type_manager_v1 *ctm = NULL;
    struct wp_content_type_v1 *ct = NULL;
    struct wp_tearing_control_manager_v1 *tcm = NULL;
    struct wp_tearing_control_v1 *tc = NULL;
    if (!tc_map_toplevel(c, 0, 0, 100, 100, &mw)) goto out;
    spm = tc_bind(c, "wp_single_pixel_buffer_manager_v1", &wp_single_pixel_buffer_manager_v1_interface, 1);
    vpm = tc_bind(c, "wp_viewporter", &wp_viewporter_interface, 1);
    am = tc_bind(c, "wp_alpha_modifier_v1", &wp_alpha_modifier_v1_interface, 1);
    ctm = tc_bind(c, "wp_content_type_manager_v1", &wp_content_type_manager_v1_interface, 1);
    tcm = tc_bind(c, "wp_tearing_control_manager_v1", &wp_tearing_control_manager_v1_interface, 1);
    if (spm == NULL || vpm == NULL || am == NULL || ctm == NULL || tcm == NULL) goto out;
    struct wl_buffer *solid = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(
        spm, 0xFFFFFFFFu, 0u, 0u, 0xFFFFFFFFu);
    if (solid == NULL) goto out;
    vp = wp_viewporter_get_viewport(vpm, mw.surf);
    ams = wp_alpha_modifier_v1_get_surface(am, mw.surf);
    ct = wp_content_type_manager_v1_get_surface_content_type(ctm, mw.surf);
    tc = wp_tearing_control_manager_v1_get_tearing_control(tcm, mw.surf);
    wp_viewport_set_destination(vp, 50, 50);
    wp_alpha_modifier_surface_v1_set_multiplier(ams, 0x8000u);
    wp_content_type_v1_set_content_type(ct, WP_CONTENT_TYPE_V1_TYPE_PHOTO);
    wp_tearing_control_v1_set_presentation_hint(tc, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
    wl_surface_attach(mw.surf, solid, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 100, 100);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    size_t len = (size_t)h->width * 4u * (size_t)h->height;
    uint8_t *px = malloc(len);
    if (px != NULL) {
        if (wmwl_capture_rgba(handle, 0, 0, h->width, h->height, px, len)) {
            size_t i = (25u * (size_t)h->width + 25u) * 4u;
            size_t j = (75u * (size_t)h->width + 75u) * 4u;
            /* inside the viewport: red at half alpha over the background;
             * outside: untouched background. */
            if (px[i] > 100u && px[i + 1] < 50u && px[j] < 60u && px[j + 1] < 60u) rc = 1;
        } else {
            rc = -1; /* no GL: skip */
        }
        free(px);
    }
    wl_buffer_destroy(solid);
out:
    if (vp != NULL) wp_viewport_destroy(vp);
    if (ams != NULL) wp_alpha_modifier_surface_v1_destroy(ams);
    if (ct != NULL) wp_content_type_v1_destroy(ct);
    if (tc != NULL) wp_tearing_control_v1_destroy(tc);
    if (spm != NULL) wp_single_pixel_buffer_manager_v1_destroy(spm);
    if (vpm != NULL) wp_viewporter_destroy(vpm);
    if (am != NULL) wp_alpha_modifier_v1_destroy(am);
    if (ctm != NULL) wp_content_type_manager_v1_destroy(ctm);
    if (tcm != NULL) wp_tearing_control_manager_v1_destroy(tcm);
    tc_map_win_destroy(&mw);
    tc_close(c);
    return rc;
}

typedef struct TXdgOutput {
    int32_t x, y, w, h;
    int done, sized;
    char name[64];
} TXdgOutput;

static void txo_position(void *data, struct zxdg_output_v1 *o, int32_t x, int32_t y) {
    (void)o;
    TXdgOutput *t = data;
    t->x = x; t->y = y;
}
static void txo_size(void *data, struct zxdg_output_v1 *o, int32_t w, int32_t h) {
    (void)o;
    TXdgOutput *t = data;
    t->w = w; t->h = h; t->sized = 1;
}
static void txo_done(void *data, struct zxdg_output_v1 *o) { (void)o; ((TXdgOutput *)data)->done = 1; }
static void txo_name(void *data, struct zxdg_output_v1 *o, const char *name) {
    (void)o;
    snprintf(((TXdgOutput *)data)->name, 64, "%s", name);
}
static void txo_desc(void *data, struct zxdg_output_v1 *o, const char *d) { (void)data; (void)o; (void)d; }
static const struct zxdg_output_v1_listener txo_listener = {
    .logical_position = txo_position,
    .logical_size = txo_size,
    .done = txo_done,
    .name = txo_name,
    .description = txo_desc,
};

int32_t wmwl_test_xdg_output(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TXdgOutput t;
    memset(&t, 0, sizeof t);
    struct zxdg_output_manager_v1 *mgr = tc_bind(c, "zxdg_output_manager_v1", &zxdg_output_manager_v1_interface, 3);
    if (mgr == NULL || c->output == NULL) goto out;
    struct zxdg_output_v1 *xo = zxdg_output_manager_v1_get_xdg_output(mgr, c->output);
    zxdg_output_v1_add_listener(xo, &txo_listener, &t);
    tc_pump(c, 6);
    if (t.sized && t.w == h->width && t.h == h->height && strcmp(t.name, "WL-1") == 0) rc = 1;
    zxdg_output_v1_destroy(xo);
out:
    if (mgr != NULL) zxdg_output_manager_v1_destroy(mgr);
    tc_close(c);
    return rc;
}

typedef struct TForeign {
    int exported;
    char handle[64];
    int imported_destroyed;
} TForeign;

static void tf_handle(void *data, struct zxdg_exported_v1 *e, const char *handle) {
    (void)e;
    TForeign *t = data;
    snprintf(t->handle, sizeof t->handle, "%s", handle);
    t->exported = 1;
}
static const struct zxdg_exported_v1_listener tf_exported_listener = { .handle = tf_handle };
static void tf_imported_destroyed(void *data, struct zxdg_imported_v1 *i) {
    (void)i;
    ((TForeign *)data)->imported_destroyed = 1;
}
static const struct zxdg_imported_v1_listener tf_imported_listener = { .destroyed = tf_imported_destroyed };

int32_t wmwl_test_xdg_foreign(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TForeign t;
    memset(&t, 0, sizeof t);
    TMapWin a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    struct zxdg_exporter_v1 *exp = NULL;
    struct zxdg_importer_v1 *imp = NULL;
    struct zxdg_exported_v1 *exported = NULL;
    struct zxdg_imported_v1 *imported = NULL;
    if (!tc_map_toplevel(c, 0, 0, 100, 100, &a)) goto out;
    if (!tc_map_toplevel(c, 200, 0, 100, 100, &b)) goto out;
    exp = tc_bind(c, "zxdg_exporter_v1", &zxdg_exporter_v1_interface, 1);
    imp = tc_bind(c, "zxdg_importer_v1", &zxdg_importer_v1_interface, 1);
    if (exp == NULL || imp == NULL) goto out;
    exported = zxdg_exporter_v1_export(exp, a.surf);
    zxdg_exported_v1_add_listener(exported, &tf_exported_listener, &t);
    tc_pump(c, 6);
    if (!t.exported || t.handle[0] == 0) goto out;
    imported = zxdg_importer_v1_import(imp, t.handle);
    zxdg_imported_v1_add_listener(imported, &tf_imported_listener, &t);
    zxdg_imported_v1_set_parent_of(imported, b.surf);
    tc_pump(c, 6);
    WmwlProps props;
    if (wmwl_read_props(handle, b.win, &props) && props.parent == a.win) rc = 1;
out:
    if (imported != NULL) zxdg_imported_v1_destroy(imported);
    if (exported != NULL) zxdg_exported_v1_destroy(exported);
    if (exp != NULL) zxdg_exporter_v1_destroy(exp);
    if (imp != NULL) zxdg_importer_v1_destroy(imp);
    tc_map_win_destroy(&a);
    tc_map_win_destroy(&b);
    tc_close(c);
    return rc;
}

typedef struct TDc {
    int offer_mimes;
    int got_data;
    char data[64];
} TDc;

static void tdc_source_send(void *data, struct ext_data_control_source_v1 *src, const char *mime, int32_t fd) {
    (void)src;
    TDc *t = data;
    const char *txt = "data-control-ok";
    if (mime != NULL && strncmp(mime, "text/plain", 10) == 0) {
        if (write(fd, txt, strlen(txt)) > 0) t->got_data = 1;
    }
    close(fd);
}
static void tdc_source_cancelled(void *data, struct ext_data_control_source_v1 *src) { (void)data; (void)src; }
static const struct ext_data_control_source_v1_listener tdc_source_listener = {
    .send = tdc_source_send,
    .cancelled = tdc_source_cancelled,
};

static void tdc_device_offer(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *offer) {
    (void)dev; (void)offer;
    ((TDc *)data)->offer_mimes++;
}
static void tdc_device_selection(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *offer) {
    (void)dev; (void)offer;
    ((TDc *)data)->offer_mimes++;
}
static void tdc_device_primary(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *offer) {
    (void)data; (void)dev; (void)offer;
}
static void tdc_device_finished(void *data, struct ext_data_control_device_v1 *dev) { (void)data; (void)dev; }
static const struct ext_data_control_device_v1_listener tdc_device_listener = {
    .data_offer = tdc_device_offer,
    .selection = tdc_device_selection,
    .primary_selection = tdc_device_primary,
    .finished = tdc_device_finished,
};

int32_t wmwl_test_data_control(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *a = tc_open(h);
    TClient *b = tc_open(h);
    if (a == NULL || b == NULL) { tc_close(a); tc_close(b); return 0; }
    int32_t rc = 0;
    TDc t;
    memset(&t, 0, sizeof t);
    struct ext_data_control_manager_v1 *mgr = NULL;
    struct ext_data_control_device_v1 *dev = NULL;
    struct ext_data_control_source_v1 *src = NULL;
    TMapWin recipient = {0};
    if (a->seat == NULL || b->ddm == NULL) goto out;
    mgr = tc_bind(a, "ext_data_control_manager_v1", &ext_data_control_manager_v1_interface, 1);
    if (mgr == NULL) goto out;
    dev = ext_data_control_manager_v1_get_data_device(mgr, a->seat);
    ext_data_control_device_v1_add_listener(dev, &tdc_device_listener, &t);
    b->data_device = wl_data_device_manager_get_data_device(b->ddm, b->seat);
    wl_data_device_add_listener(b->data_device, &tc_dd_listener, b);
    src = ext_data_control_manager_v1_create_data_source(mgr);
    ext_data_control_source_v1_add_listener(src, &tdc_source_listener, &t);
    ext_data_control_source_v1_offer(src, "text/plain;charset=utf-8");
    ext_data_control_device_v1_set_selection(dev, src);
    tc_pump(a, 8);
    tc_pump(b, 8);
    if (!tc_focus_selection_recipient(b, &recipient)) goto out;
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
            size_t got = 0;
            uint64_t deadline = (uint64_t)now_ms() + 2000u;
            char buf[64];
            while (got < sizeof buf - 1 && (uint64_t)now_ms() < deadline) {
                tc_pump(a, 2);
                tc_pump(b, 1);
                ssize_t n = read(fds[0], buf + got, sizeof buf - 1 - got);
                if (n > 0) got += (size_t)n;
                else if (n == 0) break;
                else if (errno != EAGAIN) break;
            }
            close(fds[0]);
            buf[got] = 0;
            if (strcmp(buf, "data-control-ok") == 0) rc = 1;
        }
    }
out:
    tc_map_win_destroy(&recipient);
    if (src != NULL) ext_data_control_source_v1_destroy(src);
    if (dev != NULL) ext_data_control_device_v1_destroy(dev);
    if (mgr != NULL) ext_data_control_manager_v1_destroy(mgr);
    tc_close(a);
    tc_close(b);
    return rc;
}

typedef struct TToplevel {
    int toplevels;
    int title_seen, app_id_seen, done, minimized;
    char title[128];
    struct zwlr_foreign_toplevel_handle_v1 *handle;
} TToplevel;

static const struct zwlr_foreign_toplevel_handle_v1_listener ttl_handle_listener;

static void ttl_manager_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *m,
                                 struct zwlr_foreign_toplevel_handle_v1 *h) {
    (void)m;
    TToplevel *t = data;
    t->toplevels++;
    t->handle = h;
    /* Events sent right after toplevel are dropped without a listener. */
    zwlr_foreign_toplevel_handle_v1_add_listener(h, &ttl_handle_listener, t);
}
static void ttl_manager_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *m) { (void)data; (void)m; }
static const struct zwlr_foreign_toplevel_manager_v1_listener ttl_manager_listener = {
    .toplevel = ttl_manager_toplevel,
    .finished = ttl_manager_finished,
};
static void ttl_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *title) {
    (void)h;
    TToplevel *t = data;
    snprintf(t->title, sizeof t->title, "%s", title);
    t->title_seen = 1;
}
static void ttl_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *app_id) {
    (void)h; (void)app_id;
    ((TToplevel *)data)->app_id_seen = 1;
}
static void ttl_output_enter(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *o) { (void)data; (void)h; (void)o; }
static void ttl_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *o) { (void)data; (void)h; (void)o; }
static void ttl_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_array *states) {
    (void)h;
    TToplevel *t = data;
    t->minimized = 0;
    uint32_t *state;
    wl_array_for_each(state, states)
        if (*state == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) t->minimized = 1;
}
static void ttl_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h) { (void)h; ((TToplevel *)data)->done = 1; }
static void ttl_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h) { (void)data; (void)h; }
static void ttl_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct zwlr_foreign_toplevel_handle_v1 *p) { (void)data; (void)h; (void)p; }
static const struct zwlr_foreign_toplevel_handle_v1_listener ttl_handle_listener = {
    .title = ttl_title,
    .app_id = ttl_app_id,
    .output_enter = ttl_output_enter,
    .output_leave = ttl_output_leave,
    .state = ttl_state,
    .done = ttl_done,
    .closed = ttl_closed,
    .parent = ttl_parent,
};

int32_t wmwl_test_foreign_toplevel(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TToplevel t;
    memset(&t, 0, sizeof t);
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct zwlr_foreign_toplevel_manager_v1 *mgr = NULL;
    struct ext_foreign_toplevel_list_v1 *list = NULL;
    if (!tc_map_toplevel(c, 0, 0, 120, 90, &mw)) goto out;
    xdg_toplevel_set_title(mw.tl, "foreign-test");
    xdg_toplevel_set_app_id(mw.tl, "test.foreign");
    tc_pump(c, 6);
    mgr = tc_bind(c, "zwlr_foreign_toplevel_manager_v1", &zwlr_foreign_toplevel_manager_v1_interface, 3);
    list = tc_bind(c, "ext_foreign_toplevel_list_v1", &ext_foreign_toplevel_list_v1_interface, 1);
    if (mgr == NULL || list == NULL) goto out;
    zwlr_foreign_toplevel_manager_v1_add_listener(mgr, &ttl_manager_listener, &t);
    tc_pump(c, 8);
    if (t.toplevels < 1 || t.handle == NULL) goto out;
    tc_pump(c, 8);
    if (!t.title_seen || !t.app_id_seen || !t.done) goto out;
    if (strcmp(t.title, "foreign-test") != 0) goto out;
    for (int minimized = 1; minimized >= 0; --minimized) {
        if (minimized) zwlr_foreign_toplevel_handle_v1_set_minimized(t.handle);
        else zwlr_foreign_toplevel_handle_v1_unset_minimized(t.handle);
        tc_pump(c, 6);
        WmwlEvent event;
        int found = 0;
        while (pop_event(h, &event)) {
            if (event.kind == WM_EVENT_CONFIGURE_REQUEST && event.win == mw.win &&
                event.mode == WM_CONFIGURE_MINIMIZE && event.data[0] == minimized) found++;
        }
        if (found != 1) goto out;
        if (minimized) wmwl_unmap(handle, mw.win);
        else wmwl_map(handle, mw.win);
        tc_pump(c, 6);
        if (t.minimized != minimized || t.toplevels != 1) goto out;
    }
    rc = 1;
out:
    if (mgr != NULL) zwlr_foreign_toplevel_manager_v1_destroy(mgr);
    if (list != NULL) ext_foreign_toplevel_list_v1_destroy(list);
    tc_map_win_destroy(&mw);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* fifo + commit-timing: a held commit keeps the old content until the        */
/* refresh/timestamp constraint clears                                          */
/* ------------------------------------------------------------------------- */

static uint8_t test_pixel_red(WmwlHost *h, int32_t x, int32_t y) {
    size_t len = (size_t)h->width * 4u * (size_t)h->height;
    uint8_t *px = malloc(len);
    uint8_t r = 0;
    if (px != NULL && wmwl_capture_rgba(host_handle(), 0, 0, h->width, h->height, px, len)) {
        r = px[((size_t)y * (size_t)h->width + (size_t)x) * 4u];
    }
    free(px);
    return r;
}

static uint8_t test_pixel_green(WmwlHost *h, int32_t x, int32_t y) {
    size_t len = (size_t)h->width * 4u * (size_t)h->height;
    uint8_t *px = malloc(len);
    uint8_t g = 0;
    if (px != NULL && wmwl_capture_rgba(host_handle(), 0, 0, h->width, h->height, px, len)) {
        g = px[((size_t)y * (size_t)h->width + (size_t)x) * 4u + 1u];
    }
    free(px);
    return g;
}

static uint8_t test_pixel_blue(WmwlHost *h, int32_t x, int32_t y) {
    size_t len = (size_t)h->width * 4u * (size_t)h->height;
    uint8_t *px = malloc(len);
    uint8_t b = 0;
    if (px != NULL && wmwl_capture_rgba(host_handle(), 0, 0, h->width, h->height, px, len)) {
        b = px[((size_t)y * (size_t)h->width + (size_t)x) * 4u + 2u];
    }
    free(px);
    return b;
}

static int32_t test_fifo_with_flush(uint64_t handle, int32_t (*flush)(uint64_t)) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    int frames = 0;
    int rel_a = 0, rel_b = 0, rel_d = 0, rel_e = 0, rel_f = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct wp_fifo_manager_v1 *fm = NULL;
    struct wp_commit_timing_manager_v1 *ctm = NULL;
    struct wp_fifo_v1 *fifo = NULL;
    struct wp_commit_timer_v1 *timer = NULL;
    uint8_t *adata = NULL, *bdata = NULL, *cdata = NULL, *edata = NULL, *fdata = NULL;
    if (!tc_map_toplevel(c, 0, 0, 64, 64, &mw)) goto out;
    fm = tc_bind(c, "wp_fifo_manager_v1", &wp_fifo_manager_v1_interface, 1);
    ctm = tc_bind(c, "wp_commit_timing_manager_v1", &wp_commit_timing_manager_v1_interface, 1);
    if (fm == NULL || ctm == NULL) goto out;
    fifo = wp_fifo_manager_v1_get_fifo(fm, mw.surf);
    timer = wp_commit_timing_manager_v1_get_timer(ctm, mw.surf);
    struct wl_buffer *a = tc_shm_buffer(c, 64, 64, &adata);
    struct wl_buffer *b = tc_shm_buffer(c, 64, 64, &bdata);
    struct wl_buffer *d = tc_shm_buffer(c, 64, 64, &cdata);
    struct wl_buffer *e = tc_shm_buffer(c, 64, 64, &edata);
    struct wl_buffer *f = tc_shm_buffer(c, 64, 64, &fdata);
    if (a == NULL || b == NULL || d == NULL || e == NULL || f == NULL) goto out;
    wl_buffer_add_listener(a, &tc_buffer_listener, &rel_a);
    wl_buffer_add_listener(b, &tc_buffer_listener, &rel_b);
    wl_buffer_add_listener(d, &tc_buffer_listener, &rel_d);
    wl_buffer_add_listener(e, &tc_buffer_listener, &rel_e);
    wl_buffer_add_listener(f, &tc_buffer_listener, &rel_f);
    /* memory is BGRA (the shader swaps r/b): red, green, blue */
    for (size_t i = 0; i < 64u * 64u; i++) {
        adata[i * 4 + 0] = 0; adata[i * 4 + 1] = 0; adata[i * 4 + 2] = 255; adata[i * 4 + 3] = 255;
        bdata[i * 4 + 0] = 0; bdata[i * 4 + 1] = 255; bdata[i * 4 + 2] = 0; bdata[i * 4 + 3] = 255;
        cdata[i * 4 + 0] = 255; cdata[i * 4 + 1] = 255; cdata[i * 4 + 2] = 255; cdata[i * 4 + 3] = 255;
    }
    /* The first attachment has no old content. FIFO must keep the
     * surface empty until presentation, then expose the first buffer. */
    wp_fifo_v1_set_barrier(fifo);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_attach(mw.surf, a, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    WmwlSurface *live = surface_by_id(h, mw.win);
    if (!live || live->buffer || live->drawable || !live->pending_buffer) goto out;
    flush(handle);
    /* Advancing the barrier installs the next frame, which still needs
     * submission and must retain its release token until that happens. */
    if (!h->dirty || rel_a != 0) goto out;
    if (!live->drawable || !live->buffer || live->pending_buffer) goto out;
    stage = 1;
    if (test_pixel_red(h, 10, 10) < 200) goto out;  /* red shown */
    /* fifo: set the barrier, then a commit that must wait for it */
    wp_fifo_v1_set_barrier(fifo);
    wl_surface_attach(mw.surf, b, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    stage = 2;
    if (test_pixel_red(h, 10, 10) < 200) goto out;  /* green still held: red */
    flush(handle);                             /* a present clears the barrier */
    tc_pump(c, 4);
    stage = 3;
    if (test_pixel_red(h, 10, 10) > 60) goto out;   /* green now shown */
    /* commit-timing: a future timestamp holds the commit until it expires */
    uint64_t when = now_ns() + 30000000ull;
    uint64_t sec = when / 1000000000ull;
    wp_commit_timer_v1_set_timestamp(timer, (uint32_t)(sec >> 32), (uint32_t)sec,
                                    (uint32_t)(when % 1000000000ull));
    /* A barrier without wait_barrier must not hold up the timer. The
     * intermediate null attach must not discard the displayed green. */
    wp_fifo_v1_set_barrier(fifo);
    wl_surface_attach(mw.surf, NULL, 0, 0);
    wl_surface_attach(mw.surf, d, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    stage = 4;
    if (test_pixel_red(h, 10, 10) > 60) goto out;   /* blue held: still green */
    /* A new uncommitted timestamp cannot affect the active timer. */
    wp_commit_timer_v1_set_timestamp(timer, 0, 0, 0);
    tc_pump(c, 3);
    for (int i = 0; i < 4 && live->pending_buffer; i++) tc_pump_wait(c, 80);
    if (!live->timestamp_pending || live->pending_buffer || !live->fifo_barrier) goto out;
    stage = 5;
    if (test_pixel_red(h, 10, 10) < 200) goto out;  /* blue now shown (R=255) */

    /* --- double buffering: every committed use is released exactly once --- */
    wl_surface_attach(mw.surf, a, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 4);
    flush(handle);
    tc_pump(c, 2);
    stage = 6;
    if (rel_a != 2) goto out;   /* released at its first present and now again */
    if (rel_d != 1) goto out;   /* superseded by the new attach */
    wl_surface_attach(mw.surf, b, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 4);
    flush(handle);
    tc_pump(c, 2);
    stage = 7;
    if (rel_b != 2) goto out;

    /* --- resize: a differently sized buffer replaces the current one --- */
    uint8_t *gdata = NULL;
    struct wl_buffer *g = tc_shm_buffer(c, 32, 24, &gdata);
    int rel_g = 0;
    if (g == NULL) goto out;
    wl_buffer_add_listener(g, &tc_buffer_listener, &rel_g);
    wl_surface_attach(mw.surf, g, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 32, 24);
    wl_surface_commit(mw.surf);
    tc_pump(c, 4);
    flush(handle);
    tc_pump(c, 2);
    stage = 8;
    if (rel_g != 1) goto out;

    /* --- the client destroys a buffer the compositor still holds --- */
    uint8_t *kdata = NULL;
    struct wl_buffer *k = tc_shm_buffer(c, 64, 64, &kdata);
    if (k == NULL) goto out;
    wl_surface_attach(mw.surf, k, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    wl_buffer_destroy(k);   /* resource gone while the surface still references it */
    tc_pump(c, 4);
    flush(handle);     /* must not touch the freed buffer */
    tc_pump(c, 2);
    wl_surface_attach(mw.surf, a, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 4);
    flush(handle);
    tc_pump(c, 2);
    stage = 9;
    if (rel_a != 3) goto out;

    /* --- frame callbacks are answered exactly once --- */
    struct wl_callback *fcb = wl_surface_frame(mw.surf);
    wl_callback_add_listener(fcb, &tc_lifecycle_frame_listener, &frames);
    /* No commit: the request alone must still be answered at the next present. */
    tc_pump(c, 2);
    flush(handle);
    tc_pump(c, 2);
    stage = 10;
    if (frames != 1) goto out;

    /* --- two timed commits in a row: the one-shot timer is re-armed --- */
    when = now_ns() + 20000000ull;
    sec = when / 1000000000ull;
    wp_commit_timer_v1_set_timestamp(timer, (uint32_t)(sec >> 32), (uint32_t)sec,
                                    (uint32_t)(when % 1000000000ull));
    wl_surface_attach(mw.surf, e, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 4);
    stage = 11;
    if (rel_e != 0) goto out;       /* held until the timestamp */
    tc_pump_wait(c, 80);
    flush(handle);
    tc_pump(c, 2);
    stage = 12;
    if (rel_e != 1) goto out;       /* timer fired and released it */
    when = now_ns() + 20000000ull;
    sec = when / 1000000000ull;
    wp_commit_timer_v1_set_timestamp(timer, (uint32_t)(sec >> 32), (uint32_t)sec,
                                    (uint32_t)(when % 1000000000ull));
    wl_surface_attach(mw.surf, f, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 4);
    stage = 13;
    if (rel_f != 0) goto out;       /* held again */
    tc_pump_wait(c, 80);
    flush(handle);
    tc_pump(c, 2);
    stage = 14;
    if (rel_f != 1) goto out;       /* the re-armed timer released it */

    /* --- a held commit is released when its surface is destroyed --- */
    wp_fifo_v1_set_barrier(fifo);
    wl_surface_attach(mw.surf, a, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_commit(mw.surf);
    tc_pump(c, 4);
    stage = 15;
    if (rel_a != 3) goto out;       /* held: no release yet */
    fcb = wl_surface_frame(mw.surf);
    wl_callback_add_listener(fcb, &tc_lifecycle_frame_listener, &frames);
    wl_surface_commit(mw.surf);
    tc_pump(c, 4);
    /* Destroy the surface while a commit is held and a frame callback is
     * pending: the teardown releases the buffer and answers the callback,
     * exactly once each, and the fifo/timer objects must not touch it. */
    xdg_toplevel_destroy(mw.tl);
    mw.tl = NULL;
    xdg_surface_destroy(mw.xs);
    mw.xs = NULL;
    wl_surface_destroy(mw.surf);
    mw.surf = NULL;
    tc_pump(c, 4);
    stage = 16;
    if (rel_a != 4) goto out;
    stage = 17;
    if (frames != 2) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: fifo failed at stage %d\n", stage);
    if (adata != NULL) munmap(adata, 64u * 64u * 4u);
    if (bdata != NULL) munmap(bdata, 64u * 64u * 4u);
    if (cdata != NULL) munmap(cdata, 64u * 64u * 4u);
    if (edata != NULL) munmap(edata, 64u * 64u * 4u);
    if (fdata != NULL) munmap(fdata, 64u * 64u * 4u);
    if (gdata != NULL) munmap(gdata, 32u * 24u * 4u);
    if (kdata != NULL) munmap(kdata, 64u * 64u * 4u);
    if (fifo != NULL) wp_fifo_v1_destroy(fifo);
    if (timer != NULL) wp_commit_timer_v1_destroy(timer);
    if (fm != NULL) wp_fifo_manager_v1_destroy(fm);
    if (ctm != NULL) wp_commit_timing_manager_v1_destroy(ctm);
    tc_map_win_destroy(&mw);
    tc_close(c);
    return rc;
}

int32_t wmwl_test_fifo(uint64_t handle) {
    return test_fifo_with_flush(handle, wmwl_flush);
}

/* A client may destroy its wl_buffer while it is still the surface's current
 * content (XWayland does this on focus changes, which blanked the window's
 * pixels while the WM border stayed). The compositor must keep composing the
 * cached pixels until a replacement buffer is attached, and free the orphan
 * afterwards without touching freed memory. */
int32_t wmwl_test_drm_protocol_frame(uint64_t handle, int32_t fifo) {
    return fifo ? test_fifo_with_flush(handle, wmwl_drm_flush)
                : test_presentation_with_flush(handle, wmwl_drm_flush);
}

int32_t wmwl_test_orphan_buffer(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    uint8_t *adata = NULL, *bdata = NULL, *cdata = NULL, *ddata = NULL;
    struct wl_buffer *a = NULL, *b = NULL, *cc = NULL, *d = NULL;
    if (!tc_map_toplevel(c, 0, 0, 64, 64, &mw)) goto out;
    a = tc_shm_buffer(c, 64, 64, &adata);
    b = tc_shm_buffer(c, 64, 64, &bdata);
    cc = tc_shm_buffer(c, 64, 64, &cdata);
    if (a == NULL || b == NULL || cc == NULL) goto out;
    /* memory is BGRA (the shader swaps r/b): red, green, blue */
    for (size_t i = 0; i < 64u * 64u; i++) {
        adata[i * 4 + 0] = 0; adata[i * 4 + 1] = 0; adata[i * 4 + 2] = 255; adata[i * 4 + 3] = 255;
        bdata[i * 4 + 0] = 0; bdata[i * 4 + 1] = 255; bdata[i * 4 + 2] = 0; bdata[i * 4 + 3] = 255;
        cdata[i * 4 + 0] = 255; cdata[i * 4 + 1] = 0; cdata[i * 4 + 2] = 0; cdata[i * 4 + 3] = 255;
    }
    /* Present red, let the compositor release it, then destroy the resource
     * while it is still the current content (what XWayland does). */
    wl_surface_attach(mw.surf, a, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    stage = 1;
    if (test_pixel_red(h, 10, 10) < 200) goto out;
    wl_buffer_destroy(a);
    a = NULL;
    tc_pump(c, 4);
    wmwl_flush(handle);
    tc_pump(c, 4);
    stage = 2;
    if (test_pixel_red(h, 10, 10) < 200) goto out;  /* orphan still composed */
    /* Replacement attach drops and frees the orphan; green must appear. */
    wl_surface_attach(mw.surf, b, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    stage = 3;
    if (test_pixel_red(h, 10, 10) > 60) goto out;
    if (test_pixel_green(h, 10, 10) < 200) goto out;
    /* Destroy before the first present of a buffer (still busy): the pixels
     * must survive too. */
    wl_surface_attach(mw.surf, cc, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    wl_buffer_destroy(cc);
    cc = NULL;
    tc_pump(c, 6);
    wmwl_flush(handle);
    tc_pump(c, 4);
    stage = 4;
    if (test_pixel_blue(h, 10, 10) < 200) goto out;
    if (test_pixel_green(h, 10, 10) > 60) goto out;
    /* Attach blue again and replace to prove nothing was freed twice. */
    d = tc_shm_buffer(c, 64, 64, &ddata);
    if (d == NULL) goto out;
    for (size_t i = 0; i < 64u * 64u; i++) {
        ddata[i * 4 + 0] = 255; ddata[i * 4 + 1] = 0; ddata[i * 4 + 2] = 0; ddata[i * 4 + 3] = 255;
    }
    wl_surface_attach(mw.surf, d, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 64, 64);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    wmwl_flush(handle);
    tc_pump(c, 4);
    stage = 5;
    if (test_pixel_blue(h, 10, 10) < 200) goto out;
    if (test_pixel_green(h, 10, 10) > 60) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: orphan buffer failed at stage %d\n", stage);
    if (a != NULL) wl_buffer_destroy(a);
    if (b != NULL) wl_buffer_destroy(b);
    if (cc != NULL) wl_buffer_destroy(cc);
    if (d != NULL) wl_buffer_destroy(d);
    if (adata != NULL) munmap(adata, 64u * 64u * 4u);
    if (bdata != NULL) munmap(bdata, 64u * 64u * 4u);
    if (cdata != NULL) munmap(cdata, 64u * 64u * 4u);
    if (ddata != NULL) munmap(ddata, 64u * 64u * 4u);
    tc_map_win_destroy(&mw);
    tc_close(c);
    return rc;
}

/* WM binding chords use the level-0 keysym plus the modifier mask: holding
 * Shift over '2' must still yield keysym 2 (MOD_SHIFT=1) so Super+Shift+2
 * reaches SetClientTag instead of leaking '@' to the focused client. */
int32_t wmwl_test_raw_keysym(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->xkb_state == NULL || h->xkb_keymap == NULL) return 0;
    xkb_keycode_t shift_kc = 50; /* evdev 42 (KEY_LEFTSHIFT) + 8 */
    xkb_keycode_t two_kc = 11;   /* evdev 3 (KEY_2) + 8 */
    xkb_state_update_key(h->xkb_state, shift_kc, XKB_KEY_DOWN);
    xkb_state_update_key(h->xkb_state, two_kc, XKB_KEY_DOWN);
    xkb_keysym_t raw = xkb_raw_keysym(h, two_kc);
    xkb_keysym_t modified = xkb_state_key_get_one_sym(h->xkb_state, two_kc);
    xkb_state_update_key(h->xkb_state, two_kc, XKB_KEY_UP);
    xkb_state_update_key(h->xkb_state, shift_kc, XKB_KEY_UP);
    if (modified != 0x40u) return 0; /* '@': Shift really is active */
    return raw == 0x32u ? 1 : 0;     /* '2': unshifted binding keysym */
}

/* CSD subsurfaces with negative offsets (foot's titlebar at y=-26 above its
 * content surface): the whole surface tree must be placed relative to the
 * window's geometry rect (the WM slot) and clipped to it. Before the fix the
 * titlebar was drawn 26 px too high (outside/above its own tile, leaving an
 * empty 26 px strip inside the tile) and nested subsurface buttons vanished. */
int32_t wmwl_test_csd_subsurface(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    struct wl_surface *bar_surf = NULL;
    struct wl_subsurface *bar_sub = NULL;
    struct wl_surface *btn_surf = NULL;
    struct wl_subsurface *btn_sub = NULL;
    uint8_t *gdata = NULL, *rdata = NULL, *bdata = NULL;
    struct wl_buffer *g = NULL, *r = NULL, *b = NULL;
    if (c->compositor == NULL || c->subcompositor == NULL) goto out;
    if (!tc_map_toplevel(c, 20, 30, 120, 100, &mw)) goto out;
    g = tc_shm_buffer(c, 120, 80, &gdata);
    r = tc_shm_buffer(c, 120, 20, &rdata);
    b = tc_shm_buffer(c, 10, 10, &bdata);
    if (g == NULL || r == NULL || b == NULL) goto out;
    for (size_t i = 0; i < 120u * 80u; i++) {
        gdata[i * 4 + 0] = 0; gdata[i * 4 + 1] = 255; gdata[i * 4 + 2] = 0; gdata[i * 4 + 3] = 255;
    }
    for (size_t i = 0; i < 120u * 20u; i++) {
        rdata[i * 4 + 0] = 0; rdata[i * 4 + 1] = 0; rdata[i * 4 + 2] = 255; rdata[i * 4 + 3] = 255;
    }
    for (size_t i = 0; i < 10u * 10u; i++) {
        bdata[i * 4 + 0] = 255; bdata[i * 4 + 1] = 0; bdata[i * 4 + 2] = 0; bdata[i * 4 + 3] = 255;
    }
    bar_surf = wl_compositor_create_surface(c->compositor);
    bar_sub = wl_subcompositor_get_subsurface(c->subcompositor, bar_surf, mw.surf);
    btn_surf = wl_compositor_create_surface(c->compositor);
    btn_sub = wl_subcompositor_get_subsurface(c->subcompositor, btn_surf, bar_surf);
    wl_subsurface_set_position(bar_sub, 0, -20);
    wl_subsurface_set_position(btn_sub, 5, 5);
    wl_surface_attach(btn_surf, b, 0, 0);
    wl_surface_damage(btn_surf, 0, 0, 10, 10);
    wl_surface_commit(btn_surf);
    wl_surface_attach(bar_surf, r, 0, 0);
    wl_surface_damage(bar_surf, 0, 0, 120, 20);
    wl_surface_commit(bar_surf);
    xdg_surface_set_window_geometry(mw.xs, 0, -20, 120, 100);
    wl_surface_attach(mw.surf, g, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 120, 80);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);
    wmwl_flush(handle);
    tc_pump(c, 4);
    stage = 1;
    /* Titlebar fills the top 20 px of the slot (30..49), not above it. */
    if (test_pixel_red(h, 60, 35) < 200) goto out;
    if (test_pixel_green(h, 60, 35) > 60) goto out;
    /* Nested button subsurface sits inside the titlebar. */
    if (test_pixel_blue(h, 28, 40) < 200) goto out;
    /* Main content starts below the titlebar. */
    if (test_pixel_green(h, 60, 80) < 200) goto out;
    if (test_pixel_red(h, 60, 80) > 60) goto out;
    /* Nothing leaks above the slot's top edge (y=29 is outside 30..129). */
    if (test_pixel_red(h, 60, 25) > 60) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: csd subsurface failed at stage %d\n", stage);
    if (btn_sub != NULL) wl_subsurface_destroy(btn_sub);
    if (bar_sub != NULL) wl_subsurface_destroy(bar_sub);
    if (btn_surf != NULL) wl_surface_destroy(btn_surf);
    if (bar_surf != NULL) wl_surface_destroy(bar_surf);
    if (b != NULL) wl_buffer_destroy(b);
    if (r != NULL) wl_buffer_destroy(r);
    if (g != NULL) wl_buffer_destroy(g);
    if (bdata != NULL) munmap(bdata, 10u * 10u * 4u);
    if (rdata != NULL) munmap(rdata, 120u * 20u * 4u);
    if (gdata != NULL) munmap(gdata, 120u * 80u * 4u);
    tc_map_win_destroy(&mw);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* wlr-output-management + wlr-output-power-management                        */
/* ------------------------------------------------------------------------- */

typedef struct TOutMgmt {
    int head_seen, name_seen, enabled_seen, mode_seen, done_seen;
    struct zwlr_output_head_v1 *first, *second;
    int first_enabled, second_enabled;
    int32_t mode_w, mode_h;
    uint32_t serial;
    struct zwlr_output_head_v1 *head;
    int succeeded, failed;
    int power_mode, power_seen;
} TOutMgmt;

static void tom_mode_size(void *data, struct zwlr_output_mode_v1 *m, int32_t w, int32_t h) {
    (void)m;
    TOutMgmt *t = data;
    t->mode_seen = 1;
    t->mode_w = w;
    t->mode_h = h;
}
static void tom_mode_refresh(void *data, struct zwlr_output_mode_v1 *m, int32_t r) { (void)data; (void)m; (void)r; }
static void tom_mode_preferred(void *data, struct zwlr_output_mode_v1 *m) { (void)data; (void)m; }
static void tom_mode_finished(void *data, struct zwlr_output_mode_v1 *m) { (void)data; (void)m; }
static const struct zwlr_output_mode_v1_listener tom_mode_listener = {
    .size = tom_mode_size, .refresh = tom_mode_refresh,
    .preferred = tom_mode_preferred, .finished = tom_mode_finished,
};

static void tom_head_name(void *data, struct zwlr_output_head_v1 *h, const char *name) {
    (void)h; (void)name;
    TOutMgmt *t = data;
    t->name_seen = 1;
    if (!strcmp(name, "Virtual-1")) t->first = h;
    if (!strcmp(name, "Virtual-2")) t->second = h;
}
static void tom_head_desc(void *data, struct zwlr_output_head_v1 *h, const char *d) { (void)data; (void)h; (void)d; }
static void tom_head_phys(void *data, struct zwlr_output_head_v1 *h, int32_t w, int32_t ht) { (void)data; (void)h; (void)w; (void)ht; }
static void tom_head_mode(void *data, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) {
    (void)h;
    zwlr_output_mode_v1_add_listener(m, &tom_mode_listener, data);
}
static void tom_head_enabled(void *data, struct zwlr_output_head_v1 *h, int32_t e) {
    (void)h; (void)e;
    TOutMgmt *t = data;
    t->enabled_seen = 1;
    if (t->first == h) t->first_enabled = e;
    if (t->second == h) t->second_enabled = e;
}
static void tom_head_current_mode(void *data, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) { (void)data; (void)h; (void)m; }
static void tom_head_position(void *data, struct zwlr_output_head_v1 *h, int32_t x, int32_t y) { (void)data; (void)h; (void)x; (void)y; }
static void tom_head_transform(void *data, struct zwlr_output_head_v1 *h, int32_t tr) { (void)data; (void)h; (void)tr; }
static void tom_head_scale(void *data, struct zwlr_output_head_v1 *h, wl_fixed_t sc) { (void)data; (void)h; (void)sc; }
static void tom_head_finished(void *data, struct zwlr_output_head_v1 *h) { (void)data; (void)h; }
static void tom_head_make(void *data, struct zwlr_output_head_v1 *h, const char *m) { (void)data; (void)h; (void)m; }
static void tom_head_model(void *data, struct zwlr_output_head_v1 *h, const char *m) { (void)data; (void)h; (void)m; }
static void tom_head_serial(void *data, struct zwlr_output_head_v1 *h, const char *sn) { (void)data; (void)h; (void)sn; }
static const struct zwlr_output_head_v1_listener tom_head_listener = {
    .name = tom_head_name, .description = tom_head_desc, .physical_size = tom_head_phys,
    .mode = tom_head_mode, .enabled = tom_head_enabled, .current_mode = tom_head_current_mode,
    .position = tom_head_position, .transform = tom_head_transform, .scale = tom_head_scale,
    .finished = tom_head_finished, .make = tom_head_make, .model = tom_head_model,
    .serial_number = tom_head_serial,
};

static void tom_manager_head(void *data, struct zwlr_output_manager_v1 *m, struct zwlr_output_head_v1 *h) {
    (void)m;
    TOutMgmt *t = data;
    t->head_seen++;
    t->head = h;
    /* Head events follow immediately: the listener must exist first. */
    zwlr_output_head_v1_add_listener(h, &tom_head_listener, t);
}
static void tom_manager_done(void *data, struct zwlr_output_manager_v1 *m, uint32_t serial) {
    (void)m;
    TOutMgmt *t = data;
    t->serial = serial;
    t->done_seen = 1;
}
static void tom_manager_finished(void *data, struct zwlr_output_manager_v1 *m) { (void)data; (void)m; }
static const struct zwlr_output_manager_v1_listener tom_manager_listener = {
    .head = tom_manager_head, .done = tom_manager_done, .finished = tom_manager_finished,
};

static void tom_cfg_succeeded(void *data, struct zwlr_output_configuration_v1 *cfg) { (void)cfg; ((TOutMgmt *)data)->succeeded = 1; }
static void tom_cfg_failed(void *data, struct zwlr_output_configuration_v1 *cfg) { (void)cfg; ((TOutMgmt *)data)->failed = 1; }
static const struct zwlr_output_configuration_v1_listener tom_config_listener = {
    .succeeded = tom_cfg_succeeded, .failed = tom_cfg_failed,
};

int32_t wmwl_test_output_management(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    int stage = 0;
    TOutMgmt t;
    memset(&t, 0, sizeof t);
    struct zwlr_output_manager_v1 *mgr = NULL;
    struct zwlr_output_configuration_v1 *cfg = NULL;
    struct zwlr_output_configuration_v1 *cfg2 = NULL;
    struct zwlr_output_configuration_v1 *cfg3 = NULL;
    stage = 1;
    if (c->output == NULL) goto out;
    mgr = tc_bind(c, "zwlr_output_manager_v1", &zwlr_output_manager_v1_interface, 4);
    stage = 2;
    if (mgr == NULL) goto out;
    zwlr_output_manager_v1_add_listener(mgr, &tom_manager_listener, &t);
    tc_pump(c, 8);
    stage = 3;
    if (!t.head_seen || !t.name_seen || !t.enabled_seen || !t.mode_seen || !t.done_seen) goto out;
    stage = 4;
    if (h->drm_output_active) {
        if (c->output_count != 2 || t.head_seen != 2 || !t.first || !t.second ||
            !t.first_enabled || !t.second_enabled || t.mode_w != 1024 || t.mode_h != 768) goto out;
        stage = 40;
        cfg = zwlr_output_manager_v1_create_configuration(mgr, t.serial);
        zwlr_output_configuration_v1_add_listener(cfg, &tom_config_listener, &t);
        struct zwlr_output_configuration_head_v1 *first =
            zwlr_output_configuration_v1_enable_head(cfg, t.first);
        zwlr_output_configuration_head_v1_set_scale(first, wl_fixed_from_int(2));
        zwlr_output_configuration_v1_disable_head(cfg, t.second);
        zwlr_output_configuration_v1_apply(cfg);
        tc_pump(c, 8);
        rc = t.succeeded && !t.failed && t.first_enabled && !t.second_enabled;
        goto out;
    }
    if (t.mode_w != h->width || t.mode_h != h->height) goto out;
    cfg = zwlr_output_manager_v1_create_configuration(mgr, t.serial);
    zwlr_output_configuration_v1_add_listener(cfg, &tom_config_listener, &t);
    struct zwlr_output_configuration_head_v1 *ch = zwlr_output_configuration_v1_enable_head(cfg, t.head);
    zwlr_output_configuration_head_v1_set_custom_mode(ch, 200, 150, 60000);
    zwlr_output_configuration_v1_apply(cfg);
    tc_pump(c, 8);
    stage = 5;
    if (!t.succeeded) goto out;
    WmwlScreen scr;
    stage = 6;
    if (!wmwl_screen(handle, &scr)) goto out;
    stage = 7;
    if (scr.width != 200 || scr.height != 150) goto out;

    /* A later invalid head must fail the whole configuration without
     * applying the earlier valid head. */
    stage = 8;
    t.succeeded = 0;
    t.failed = 0;
    cfg2 = zwlr_output_manager_v1_create_configuration(mgr, t.serial);
    zwlr_output_configuration_v1_add_listener(cfg2, &tom_config_listener, &t);
    struct zwlr_output_configuration_head_v1 *ch2a =
        zwlr_output_configuration_v1_enable_head(cfg2, t.head);
    zwlr_output_configuration_head_v1_set_custom_mode(ch2a, 400, 300, 60000);
    struct zwlr_output_configuration_head_v1 *ch2b =
        zwlr_output_configuration_v1_enable_head(cfg2, t.head);
    zwlr_output_configuration_head_v1_set_scale(ch2b, wl_fixed_from_int(0));
    zwlr_output_configuration_v1_apply(cfg2);
    tc_pump(c, 8);
    if (!t.failed || t.succeeded) goto out;
    if (h->width != 200 || h->height != 150) {
        fprintf(stderr, "instantwm[test]: failed output config changed size to %dx%d\n",
                h->width, h->height);
        goto out;
    }

    /* A test request validates without changing the output. */
    stage = 9;
    t.succeeded = 0;
    t.failed = 0;
    cfg3 = zwlr_output_manager_v1_create_configuration(mgr, t.serial);
    zwlr_output_configuration_v1_add_listener(cfg3, &tom_config_listener, &t);
    struct zwlr_output_configuration_head_v1 *ch3 =
        zwlr_output_configuration_v1_enable_head(cfg3, t.head);
    zwlr_output_configuration_head_v1_set_custom_mode(ch3, 500, 400, 60000);
    zwlr_output_configuration_v1_test(cfg3);
    tc_pump(c, 8);
    if (!t.succeeded || t.failed) goto out;
    if (h->width != 200 || h->height != 150) goto out;
    stage = 10;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: output management failed at stage %d (mode %dx%d, screen %dx%d, succ %d failed %d, disp err %d)\n", stage, t.mode_w, t.mode_h, h->width, h->height, t.succeeded, t.failed, wl_display_get_error(c->display));
    if (cfg3 != NULL) zwlr_output_configuration_v1_destroy(cfg3);
    if (cfg2 != NULL) zwlr_output_configuration_v1_destroy(cfg2);
    if (cfg != NULL) zwlr_output_configuration_v1_destroy(cfg);
    if (mgr != NULL) zwlr_output_manager_v1_destroy(mgr);
    tc_close(c);
    return rc;
}

static void top_mode(void *data, struct zwlr_output_power_v1 *p, uint32_t mode) {
    (void)p;
    TOutMgmt *t = data;
    t->power_mode = (int)mode;
    t->power_seen = 1;
}
static void top_failed(void *data, struct zwlr_output_power_v1 *p) { (void)data; (void)p; }
static const struct zwlr_output_power_v1_listener top_listener = {
    .mode = top_mode, .failed = top_failed,
};

int32_t wmwl_test_output_power(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TOutMgmt t;
    memset(&t, 0, sizeof t);
    struct zwlr_output_power_manager_v1 *pm = NULL;
    struct zwlr_output_power_v1 *pw = NULL;
    if (c->output == NULL) goto out;
    pm = tc_bind(c, "zwlr_output_power_manager_v1", &zwlr_output_power_manager_v1_interface, 1);
    if (pm == NULL) goto out;
    pw = zwlr_output_power_manager_v1_get_output_power(pm, c->output);
    zwlr_output_power_v1_add_listener(pw, &top_listener, &t);
    tc_pump(c, 6);
    if (!t.power_seen || t.power_mode != ZWLR_OUTPUT_POWER_V1_MODE_ON) goto out;
    zwlr_output_power_v1_set_mode(pw, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
    tc_pump(c, 6);
    if (t.power_mode != ZWLR_OUTPUT_POWER_V1_MODE_OFF) goto out;
    size_t len = (size_t)h->width * 4u * (size_t)h->height;
    uint8_t *px = malloc(len);
    if (px == NULL) goto out;
    if (!wmwl_capture_rgba(handle, 0, 0, h->width, h->height, px, len)) {
        free(px);
        rc = -1; /* no GL: skip */
        goto out;
    }
    int black = 1;
    for (size_t i = 0; i < len; i += 4) {
        if (px[i] != 0 || px[i + 1] != 0 || px[i + 2] != 0) { black = 0; break; }
    }
    free(px);
    if (!black) goto out;
    zwlr_output_power_v1_set_mode(pw, ZWLR_OUTPUT_POWER_V1_MODE_ON);
    tc_pump(c, 6);
    if (t.power_mode != ZWLR_OUTPUT_POWER_V1_MODE_ON) goto out;
    rc = 1;
out:
    if (pw != NULL) zwlr_output_power_v1_destroy(pw);
    if (pm != NULL) zwlr_output_power_manager_v1_destroy(pm);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Wave 5: scene hit-test fixture, commit trace and popup model hooks          */
/* ------------------------------------------------------------------------- */

/* The scene fixture keeps one in-process client connected so its surfaces
 * stay alive while the native test snapshots the scene and probes points. */
static TClient *g_scene_client = NULL;

void wmwl_test_scene_release(uint64_t handle) {
    (void)handle;
    if (g_scene_client != NULL) {
        tc_close(g_scene_client);
        g_scene_client = NULL;
    }
}

static int tc_attach_commit(TClient *c, struct wl_surface *surf, int32_t w, int32_t ht) {
    struct wl_buffer *buf = tc_shm_buffer(c, w, ht, NULL);
    if (buf == NULL) return 0;
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage(surf, 0, 0, w, ht);
    wl_surface_commit(surf);
    tc_pump(c, 4);
    return 1;
}

int32_t wmwl_test_scene_build(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    wmwl_test_scene_release(handle);
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    g_scene_client = c;
    if (c->compositor == NULL || c->xdg == NULL || c->layer_shell == NULL || c->shm == NULL) return 0;
    uint32_t bar = wmwl_create_bar(handle, 0, 0, h->width, 10);
    if (bar == 0) return 0;
    uint32_t upper_bar = wmwl_create_bar(handle, 0, 0, 8, 8);
    if (!upper_bar || window_at(h, 4, 4) != upper_bar || window_at(h, 8, 4) != bar) return 0;
    /* Background and bottom layers; top and overlay layers sit below the bar
     * after the per-tick arrangement, and a second overlay is mapped later so
     * the tail of that layer list is on top. */
    TLayer l0 = { 0 }, l1 = { 0 }, l2 = { 0 }, l3 = { 0 }, l4 = { 0 };
    if (!tc_layer_map(c, 1u | 4u, -1, 6, 0u, 0u, &l0)) return 0;
    if (!tc_layer_map(c, 2u | 4u, -1, 8, 1u, 0u, &l1)) return 0;
    if (!tc_layer_map(c, 1u | 4u, -1, 16, 2u, 0u, &l2)) return 0;
    if (!tc_layer_map(c, 1u | 4u, -1, 24, 3u, 0u, &l3)) return 0;
    if (!tc_layer_map(c, 1u | 4u, -1, 18, 3u, 0u, &l4)) return 0;
    /* Two overlapping toplevels with buffers, mapped in stack order A then B
     * (B becomes the topmost stack entry). */
    TMapWin a, b;
    if (!tc_map_toplevel(c, 8, 12, 32, 24, &a)) return 0;
    if (!tc_attach_commit(c, a.surf, 32, 24)) return 0;
    if (!tc_map_toplevel(c, 20, 18, 32, 24, &b)) return 0;
    if (!tc_attach_commit(c, b.surf, 32, 24)) return 0;
    /* One mapped popup over toplevel A. */
    struct wl_surface *psurf = wl_compositor_create_surface(c->compositor);
    struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c->xdg, psurf);
    TWin btw;
    memset(&btw, 0, sizeof btw);
    xdg_surface_add_listener(pxs, &tc_xs_listener, &btw);
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
    xdg_positioner_set_size(pos, 16, 16);
    xdg_positioner_set_anchor_rect(pos, 4, 4, 8, 8);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    TPopup pu;
    memset(&pu, 0, sizeof pu);
    struct xdg_popup *pop = xdg_surface_get_popup(pxs, a.xs, pos);
    xdg_popup_add_listener(pop, &tc_popup_listener, &pu);
    xdg_positioner_destroy(pos);
    wl_surface_commit(psurf);
    tc_pump(c, 12);
    /* A delayed first popup buffer must join the scene at release. */
    WmwlSurface *pending_popup = NULL, *candidate;
    wl_list_for_each(candidate, &h->surfaces, link) {
        if (candidate->role == WM_ROLE_POPUP) { pending_popup = candidate; break; }
    }
    if (!pending_popup) return 0;
    pending_popup->fifo_barrier = 1;
    pending_popup->fifo_wait_pending = 1;
    if (!tc_attach_commit(c, psurf, 16, 16)) return 0;
    if (!pending_popup->pending_buffer || pending_popup->buffer ||
        !wl_list_empty(&h->popups)) return 0;
    surface_ext_presented(pending_popup);
    if (wl_list_empty(&h->popups)) return 0;
    /* Put the live popup across B's left border below every upper layer.
     * Assert the actual receiver independently of the snapshot model. */
    WmwlSurface *popup = wl_container_of(h->popups.prev, popup, link_popup);
    WmwlSurface *top = surface_by_id(h, b.win);
    if (!top) return 0;
    popup->sx = 40;
    popup->sy = 30;
    xdg_surface_set_window_geometry(pxs, 0, 0, 32, 24);
    if (!tc_attach_commit(c, psurf, 32, 24) || surface_at(h, 66, 49) != popup) return 0;
    popup->popup_parent->wm_presentation_hidden = 1;
    if (surface_at(h, 66, 49) == popup) return 0;
    popup->popup_parent->wm_presentation_hidden = 0;
    if (surface_at(h, 66, 49) != popup) return 0;
    xdg_surface_set_window_geometry(pxs, 0, 0, 16, 16);
    if (!tc_attach_commit(c, psurf, 16, 16) || surface_at(h, 66, 49) == popup) return 0;
    top->border_w = 2;
    if (wmwl_border_ring_surface_at(h, 19, 38) != top || surface_at(h, 24, 38) != top) return 0;
    /* Rounded floating geometry moves the ring inward without changing
     * the requested configure. Tiling keeps the assigned frame. */
    popup->sx = 60;
    int geometry = top->has_geometry;
    top->has_geometry = 1;
    int gw = top->geo_w, gh = top->geo_h, tiled = top->state_tiled;
    top->state_tiled = 0;
    top->geo_w = 28;
    top->geo_h = 20;
    if (wmwl_border_ring_surface_at(h, 48, 37) != top ||
        wmwl_border_ring_surface_at(h, 30, 38) != top ||
        wmwl_border_ring_surface_at(h, 52, 37) == top) return 0;
    top->state_tiled = 1;
    if (wmwl_border_ring_surface_at(h, 52, 37) != top) return 0;
    top->has_geometry = geometry;
    top->geo_w = gw;
    top->geo_h = gh;
    top->state_tiled = tiled;
    popup->sx = 16;
    if (surface_at(h, 24, 38) != popup || drag_target_surface_at(h, 24, 38) != popup
        || wmwl_border_ring_surface_at(h, 19, 38) != NULL) return 0;
    return 1;
}

/* Presentation-only tag visibility: pixels really disappear and return while
 * protocol map state and minimized state stay untouched. */
int32_t wmwl_test_presentation_hide(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    TMapWin mw;
    memset(&mw, 0, sizeof mw);
    uint8_t *data = NULL;
    struct wl_buffer *buf = NULL;
    const size_t bytes = (size_t)80u * 60u * 4u;
    if (!tc_map_toplevel(c, 40, 30, 80, 60, &mw)) goto out;
    buf = tc_shm_buffer(c, 80, 60, &data);
    if (buf == NULL) goto out;
    memset(data, 0, bytes);
    for (size_t i = 0; i < bytes; i += 4u) {
        data[i + 0] = 0x20u;
        data[i + 1] = 0x30u;
        data[i + 2] = 0xE0u;
        data[i + 3] = 0xFFu;
    }
    wl_surface_attach(mw.surf, buf, 0, 0);
    wl_surface_damage(mw.surf, 0, 0, 80, 60);
    wl_surface_commit(mw.surf);
    tc_pump(c, 6);

    uint8_t shown[4], hidden_px[4], restored[4];
    if (!capture_scene_rgba(h, 60, 50, 1, 1, shown)) { rc = -1; goto out; } /* no GL */
    if (abs(shown[0] - 23) + abs(shown[1] - 26) + abs(shown[2] - 33) < 60) goto out;
    WmwlSurface *s = surface_by_id(h, mw.win);
    if (s == NULL || !s->wm_mapped || s->wm_minimized) goto out;
    if (!wmwl_set_presented(handle, mw.win, 0)) goto out;
    if (s->wm_mapped || !s->wm_presentation_hidden || s->wm_minimized) goto out;
    if (wmwl_test_scene_window_at(handle, 60, 50) == mw.win) goto out;
    if (!capture_scene_rgba(h, 60, 50, 1, 1, hidden_px)) goto out;
    if (abs(hidden_px[0] - 23) + abs(hidden_px[1] - 26) + abs(hidden_px[2] - 33) > 12) {
        fprintf(stderr, "instantwm[test]: presentation hide still draws %02x%02x%02x\n",
                hidden_px[0], hidden_px[1], hidden_px[2]);
        goto out;
    }
    if (!wmwl_set_presented(handle, mw.win, 1)) goto out;
    if (!s->wm_mapped || s->wm_presentation_hidden || s->wm_minimized) goto out;
    if (!capture_scene_rgba(h, 60, 50, 1, 1, restored)) goto out;
    if (abs(restored[0] - shown[0]) + abs(restored[1] - shown[1]) + abs(restored[2] - shown[2]) > 6) goto out;
    /* Simulate an XWayland window first associated while its tag is
     * hidden. Returning to the tag must link it exactly once. */
    if (h->xwl.win_count >= XWL_MAX_WINDOWS) goto out;
    XwlWindow *late = &h->xwl.wins[h->xwl.win_count++];
    *late = (XwlWindow){ .id = mw.win, .policy = { .managed = 1, .mapped = 1 } };
    int ok = wmwl_set_presented(handle, mw.win, 0) && late->policy.presentation_hidden;
    stack_remove(s);
    s->wm_mapped = 0;
    late->surface = s;
    late->policy.associated = 1u;
    ok = ok && wmwl_set_presented(handle, mw.win, 1) && s->in_stack &&
         wmwl_set_presented(handle, mw.win, 1) && !late->policy.presentation_hidden;
    h->xwl.win_count--;
    *late = (XwlWindow){0};
    if (!ok || wmwl_test_scene_window_at(handle, 60, 50) != mw.win) goto out;
    if (!wmwl_unmap(handle, mw.win) || !wmwl_set_presented(handle, mw.win, 0)) goto out;
    if (wmwl_set_presented(handle, mw.win, 1) || !s->wm_minimized || s->wm_mapped ||
        s->wm_presentation_hidden || s->in_stack) goto out;
    rc = 1;
out:
    if (buf != NULL) wl_buffer_destroy(buf);
    if (data != NULL) munmap(data, bytes);
    tc_map_win_destroy(&mw);
    tc_pump(c, 4);
    tc_close(c);
    return rc;
}

/* Snapshot one live surface in the shape the Blood commit model consumes. */
static uint32_t commit_token_of(WmwlBuffer *b, WmwlBuffer **tokens) {
    if (b == NULL) return 0u;
    for (uint32_t i = 1u; i <= 3u; i++) {
        if (tokens[i] == b) return i;
    }
    return 0u;
}

static void commit_fill_snapshot(WmwlSurface *s, WmwlBuffer **tokens, WmwlCommitSnapshot *out) {
    memset(out, 0, sizeof *out);
    out->role = (uint32_t)s->role;
    out->buffer = commit_token_of(s->buffer, tokens);
    out->held_prev = commit_token_of(s->held_prev, tokens);
    out->pending_buffer = commit_token_of(s->pending_buffer, tokens);
    out->attach_pending = s->attach_pending ? 1u : 0u;
    out->ever_committed = s->ever_committed ? 1u : 0u;
    out->map_requested = s->map_requested ? 1u : 0u;
    out->wm_mapped = s->wm_mapped ? 1u : 0u;
    out->drawable = s->drawable ? 1u : 0u;
    out->configured = s->configured ? 1u : 0u;
    out->popup_configured = s->popup_configured ? 1u : 0u;
    out->popup_listed = !wl_list_empty(&s->link_popup) ? 1u : 0u;
    out->layer_mapped = s->layer_mapped ? 1u : 0u;
    out->layer_configured = s->layer_configured ? 1u : 0u;
    out->xwl_serial_valid = s->xwl_assoc.valid ? 1u : 0u;
    out->xwl_serial_pending_valid = s->xwl_assoc.pending_valid ? 1u : 0u;
    out->has_geometry = s->has_geometry ? 1u : 0u;
    out->geo_x = s->geo_x;
    out->geo_y = s->geo_y;
    out->geo_w = s->geo_w;
    out->geo_h = s->geo_h;
    out->sx = s->sx;
    out->sy = s->sy;
    out->sw = s->sw;
    out->sh = s->sh;
    out->bw = s->bw;
    out->bh = s->bh;
}

static struct wl_buffer *trace_make_buffer(TClient *c, WmwlHost *h, int32_t w, int32_t ht,
                                           WmwlBuffer **slot) {
    struct wl_list *old_head = h->buffers.next;
    struct wl_buffer *proxy = tc_shm_buffer(c, w, ht, NULL);
    if (proxy == NULL) return NULL;
    tc_pump(c, 3);
    if (h->buffers.next == old_head) return NULL;
    WmwlBuffer *nb = NULL;
    nb = wl_container_of(h->buffers.next, nb, link);
    *slot = nb;
    return proxy;
}

static void trace_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    (void)data; (void)xs; (void)serial;
}
static const struct xdg_surface_listener trace_xs_listener = { .configure = trace_xs_configure };

int32_t wmwl_test_commit_trace(uint64_t handle, WmwlCommitSnapshot *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0 || out == NULL || out_len == 0) return -1;
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    size_t n = 0;
    struct wl_surface *surf = NULL;
    struct xdg_surface *xs = NULL;
    struct xdg_toplevel *tl = NULL;
    struct wl_buffer *a = NULL, *b = NULL, *cc = NULL;
    WmwlBuffer *tokens[4] = { NULL, NULL, NULL, NULL };
    struct wp_fifo_manager_v1 *fm = NULL;
    struct wp_fifo_v1 *fifo = NULL;
    if (c->compositor == NULL || c->xdg == NULL || c->shm == NULL) goto out;
    a = trace_make_buffer(c, h, 64, 48, &tokens[1]);
    b = trace_make_buffer(c, h, 48, 32, &tokens[2]);
    cc = trace_make_buffer(c, h, 80, 40, &tokens[3]);
    if (a == NULL || b == NULL || cc == NULL || tokens[1] == NULL || tokens[2] == NULL || tokens[3] == NULL) goto out;
    fm = tc_bind(c, "wp_fifo_manager_v1", &wp_fifo_manager_v1_interface, 1);
    if (fm == NULL) goto out;
    surf = wl_compositor_create_surface(c->compositor);
    xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
    TWin tw;
    memset(&tw, 0, sizeof tw);
    xdg_surface_add_listener(xs, &trace_xs_listener, &tw);
    tl = xdg_surface_get_toplevel(xs);
    xdg_toplevel_add_listener(tl, &tc_tl_listener, &tw);
    tc_pump(c, 4);
    WmwlSurface *ds = NULL;
    WmwlSurface *it;
    wl_list_for_each(it, &h->surfaces, link) {
        if (it->role == WM_ROLE_TOPLEVEL) { ds = it; break; }
    }
    if (ds == NULL) goto out;
    fifo = wp_fifo_manager_v1_get_fifo(fm, surf);
    tc_pump(c, 3);
#define TRACE_SNAP() do { \
        if (n < out_len) commit_fill_snapshot(ds, tokens, &out[n]); \
        n++; \
    } while (0)
    /* 1-2: attach A, first commit (MAP_REQUEST, sizes come from the buffer). */
    wl_surface_attach(surf, a, 0, 0);
    wl_surface_damage(surf, 0, 0, 64, 48);
    tc_pump(c, 3);
    TRACE_SNAP();
    wl_surface_commit(surf);
    tc_pump(c, 3);
    TRACE_SNAP();
    /* 3: WM configures and maps the toplevel. */
    wmwl_configure(handle, ds->id, 0, 0, 64, 48);
    wmwl_map(handle, ds->id);
    tc_pump(c, 3);
    TRACE_SNAP();
    /* 4-5: attach a different buffer, then commit it. */
    wl_surface_attach(surf, b, 0, 0);
    wl_surface_damage(surf, 0, 0, 48, 32);
    tc_pump(c, 3);
    TRACE_SNAP();
    wl_surface_commit(surf);
    tc_pump(c, 3);
    TRACE_SNAP();
    /* 6: attach C; 7: fifo hold keeps B current and puts C in pending_buffer. */
    wl_surface_attach(surf, cc, 0, 0);
    wl_surface_damage(surf, 0, 0, 80, 40);
    tc_pump(c, 3);
    TRACE_SNAP();
    wp_fifo_v1_set_barrier(fifo);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_commit(surf);
    tc_pump(c, 3);
    TRACE_SNAP();
    /* 8-9: re-attach the current buffer B and hold that commit too
     * (attach_same path: held_prev is B, pending_buffer becomes B). */
    wl_surface_attach(surf, b, 0, 0);
    wl_surface_damage(surf, 0, 0, 48, 32);
    tc_pump(c, 3);
    TRACE_SNAP();
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_commit(surf);
    tc_pump(c, 3);
    TRACE_SNAP();
    /* 10-11: attach NULL withdraws the buffer; the held buffer is released. */
    wl_surface_attach(surf, NULL, 0, 0);
    tc_pump(c, 3);
    TRACE_SNAP();
    wl_surface_commit(surf);
    tc_pump(c, 3);
    TRACE_SNAP();
    /* 12-13: a new attach after withdrawal requests a new map. */
    wl_surface_attach(surf, a, 0, 0);
    wl_surface_damage(surf, 0, 0, 64, 48);
    tc_pump(c, 3);
    TRACE_SNAP();
    wl_surface_commit(surf);
    tc_pump(c, 3);
    TRACE_SNAP();
    /* 14-16: WM unmap, a buffer commit while unmapped, then WM map again. */
    wmwl_unmap(handle, ds->id);
    tc_pump(c, 2);
    TRACE_SNAP();
    wl_surface_commit(surf);
    tc_pump(c, 2);
    TRACE_SNAP();
    wmwl_map(handle, ds->id);
    tc_pump(c, 2);
    TRACE_SNAP();
    /* 17-18: attach NULL, then cancel it by re-attaching the visible buffer.
     * The restored buffer stays drawable without waiting for a commit. */
    wl_surface_attach(surf, NULL, 0, 0);
    tc_pump(c, 3);
    TRACE_SNAP();
    wl_surface_attach(surf, a, 0, 0);
    wl_surface_damage(surf, 0, 0, 64, 48);
    tc_pump(c, 3);
    TRACE_SNAP();
    /* Simulate a completed upload. Layout alone must keep the texture. */
    if (ds->buffer == NULL) goto out;
    ds->buffer->tex_valid = 1;
    layer_arrange(h);
    if (!ds->buffer->tex_valid) goto out;
    /* Reattaching the same storage can change every pixel. */
    wl_surface_attach(surf, a, 0, 0);
    wl_surface_damage(surf, 0, 0, 64, 48);
    wl_surface_commit(surf);
    tc_pump(c, 3);
    if (ds->buffer != tokens[1]) goto out;
    if (ds->buffer->tex_valid && !ds->buffer->shm_damage_full
        && ds->buffer->shm_damage_count <= 0) goto out;
    /* A held NULL attach must withdraw exactly when the barrier clears. */
    ds->fifo_barrier = 1;
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_attach(surf, NULL, 0, 0);
    wl_surface_commit(surf);
    tc_pump(c, 3);
    if (!ds->pending_detach || !ds->wm_mapped || !ds->buffer) goto out;
    surface_ext_presented(ds);
    if (ds->pending_detach || ds->wm_mapped || ds->buffer || ds->map_requested || ds->in_stack)
        goto out;
    if (n <= out_len) rc = (int32_t)n;
    else rc = (int32_t)out_len;
#undef TRACE_SNAP
out:
    if (fifo != NULL) wp_fifo_v1_destroy(fifo);
    if (fm != NULL) wp_fifo_manager_v1_destroy(fm);
    if (tl != NULL) xdg_toplevel_destroy(tl);
    if (xs != NULL) xdg_surface_destroy(xs);
    if (surf != NULL) wl_surface_destroy(surf);
    tc_pump(c, 2);
    tc_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Pointer axis forwarding: parent batches + wlr virtual pointer             */
/* ------------------------------------------------------------------------- */

/* A second client of the host bound at a specific wl_seat version, focused on
 * a mapped surface and tracked through TClient's wl_pointer axis trace. */
typedef struct TAxisClient {
    TClient *tc;
    TMapWin mw;
    struct wl_buffer *buf;
    uint8_t *data;
    int32_t w, h;
} TAxisClient;

static int ta_open(WmwlHost *h, uint64_t handle, uint32_t seat_version,
                   int32_t x, int32_t y, int32_t w, int32_t ht, TAxisClient *out) {
    memset(out, 0, sizeof *out);
    TClient *tc = tc_open_seat(h, seat_version);
    if (tc == NULL) return 0;
    out->tc = tc;
    out->w = w; out->h = ht;
    if (tc->compositor == NULL || tc->xdg == NULL || tc->shm == NULL || tc->seat == NULL) {
        tc_close(tc); out->tc = NULL; return 0;
    }
    tc_get_input(tc);
    if (!tc_map_toplevel(tc, x, y, w, ht, &out->mw)) {
        tc_close(tc); out->tc = NULL; return 0;
    }
    out->buf = tc_shm_buffer(tc, w, ht, &out->data);
    if (out->buf == NULL) {
        tc_map_win_destroy(&out->mw);
        tc_close(tc); out->tc = NULL; return 0;
    }
    wl_surface_attach(out->mw.surf, out->buf, 0, 0);
    wl_surface_damage(out->mw.surf, 0, 0, w, ht);
    wl_surface_commit(out->mw.surf);
    tc_pump(tc, 6);
    (void)wmwl_focus(handle, out->mw.win);
    tc_pump(tc, 4);
    (void)wmwl_test_inject_pointer(handle, x + w / 2, y + ht / 2, 0, 0);
    tc_pump(tc, 6);
    return 1;
}

static void ta_close(TAxisClient *c) {
    if (c->buf != NULL) wl_buffer_destroy(c->buf);
    if (c->data != NULL) munmap(c->data, (size_t)c->w * (size_t)c->h * 4u);
    if (c->tc != NULL) {
        tc_map_win_destroy(&c->mw);
        tc_pump(c->tc, 4);
        tc_close(c->tc);
    }
    memset(c, 0, sizeof *c);
}

static void ta_drain_host(WmwlHost *h) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
}

static int ta_close_enough(double a, double b) {
    double d = a - b;
    return d > -0.01 && d < 0.01;
}

static int ta_order_is(TClient *tc, const uint32_t *want, int n) {
    if (tc->axis_order_count != n) return 0;
    for (int i = 0; i < n; i++) {
        if (tc->axis_order[i] != want[i]) return 0;
    }
    return 1;
}

int32_t wmwl_test_axis_forward(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int failed = 0;
    wmwl_set_scroll_factor(handle, 10000);
    const uint32_t versions[4] = { 1u, 5u, 8u, 9u };
    for (int vi = 0; vi < 4 && !failed; vi++) {
        uint32_t ver = versions[vi];
        TAxisClient ac;
        if (!ta_open(h, handle, ver, 0, 0, 120, 120, &ac)) { failed = 1; break; }
        TClient *tc = ac.tc;
        if (tc->seat_version != ver) {
            fprintf(stderr, "instantwm[test]: axis seat version %u != %u\n",
                    tc->seat_version, ver);
            failed = 1; ta_close(&ac); break;
        }
        if (tc->ptr_enter_count < 1) {
            fprintf(stderr, "instantwm[test]: axis v%u never got pointer enter\n", ver);
            failed = 1; ta_close(&ac); break;
        }

        /* Wheel batch: source, value120 (or adapted discrete pre-v8), relative
         * direction (v9), axis and frame in the protocol order. */
        tc_reset_axis(tc);
        ta_drain_host(h);
        drm_scroll_axis(h, WL_POINTER_AXIS_SOURCE_WHEEL, WL_POINTER_AXIS_VERTICAL_SCROLL,
                        1200u, -15.0, -120.0);
        host_axis_set_relative(h, WL_POINTER_AXIS_VERTICAL_SCROLL,
                               WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED);
        host_axis_frame(h);
        tc_pump(tc, 6);

        int ok = tc->axis_count == 1
              && tc->axis_last_axis == WL_POINTER_AXIS_VERTICAL_SCROLL
              && tc->axis_last_time == 1200u
              && ta_close_enough(wl_fixed_to_double(tc->axis_last_value), -15.0);
        if (ver == 1u) {
            const uint32_t want[] = { TC_AXIS_EVENT_AXIS };
            ok = ok && tc->axis_frame_count == 0 && tc->axis_source_count == 0
                 && tc->axis_stop_count == 0 && tc->axis_value120_count == 0
                 && tc->axis_discrete_count == 0 && tc->axis_relative_count == 0
                 && ta_order_is(tc, want, 1);
        } else if (ver < 8u) {
            const uint32_t want[] = { TC_AXIS_EVENT_SOURCE, TC_AXIS_EVENT_DISCRETE,
                                      TC_AXIS_EVENT_AXIS, TC_AXIS_EVENT_FRAME };
            ok = ok && tc->axis_frame_count == 1 && tc->axis_source_count == 1
                 && tc->axis_source_last == WL_POINTER_AXIS_SOURCE_WHEEL
                 && tc->axis_discrete_count == 1 && tc->axis_discrete_last == -1
                 && tc->axis_discrete_last_axis == WL_POINTER_AXIS_VERTICAL_SCROLL
                 && tc->axis_value120_count == 0 && tc->axis_relative_count == 0
                 && ta_order_is(tc, want, 4);
        } else if (ver < 9u) {
            const uint32_t want[] = { TC_AXIS_EVENT_SOURCE, TC_AXIS_EVENT_VALUE120,
                                      TC_AXIS_EVENT_AXIS, TC_AXIS_EVENT_FRAME };
            ok = ok && tc->axis_frame_count == 1 && tc->axis_source_count == 1
                 && tc->axis_source_last == WL_POINTER_AXIS_SOURCE_WHEEL
                 && tc->axis_value120_count == 1 && tc->axis_value120_last == -120
                 && tc->axis_value120_last_axis == WL_POINTER_AXIS_VERTICAL_SCROLL
                 && tc->axis_discrete_count == 0 && tc->axis_relative_count == 0
                 && ta_order_is(tc, want, 4);
        } else {
            const uint32_t want[] = { TC_AXIS_EVENT_SOURCE, TC_AXIS_EVENT_VALUE120,
                                      TC_AXIS_EVENT_RELATIVE, TC_AXIS_EVENT_AXIS,
                                      TC_AXIS_EVENT_FRAME };
            ok = ok && tc->axis_frame_count == 1 && tc->axis_source_count == 1
                 && tc->axis_source_last == WL_POINTER_AXIS_SOURCE_WHEEL
                 && tc->axis_value120_count == 1 && tc->axis_value120_last == -120
                 && tc->axis_relative_count == 1
                 && tc->axis_relative_last_dir == WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED
                 && tc->axis_discrete_count == 0 && ta_order_is(tc, want, 5);
        }
        if (!ok) {
            fprintf(stderr, "instantwm[test]: axis v%u wheel batch order=%d cnt(axis=%d frame=%d src=%d v120=%d disc=%d rel=%d) val=%.2f\n",
                    ver, tc->axis_order_count, tc->axis_count, tc->axis_frame_count,
                    tc->axis_source_count, tc->axis_value120_count, tc->axis_discrete_count,
                    tc->axis_relative_count, wl_fixed_to_double(tc->axis_last_value));
            failed = 1; ta_close(&ac); break;
        }

        /* Finger stop sequence: axis_stop (v5+), no axis event. */
        tc_reset_axis(tc);
        drm_scroll_axis(h, WL_POINTER_AXIS_SOURCE_FINGER, WL_POINTER_AXIS_VERTICAL_SCROLL,
                        1234u, 0.0, 0.0);
        host_axis_frame(h);
        tc_pump(tc, 6);
        ok = tc->axis_count == 0;
        if (ver == 1u) {
            ok = ok && tc->axis_order_count == 0;
        } else {
            const uint32_t want[] = { TC_AXIS_EVENT_SOURCE, TC_AXIS_EVENT_STOP, TC_AXIS_EVENT_FRAME };
            ok = ok && tc->axis_source_count == 1
                 && tc->axis_source_last == WL_POINTER_AXIS_SOURCE_FINGER
                 && tc->axis_stop_count == 1
                 && tc->axis_stop_last_axis == WL_POINTER_AXIS_VERTICAL_SCROLL
                 && tc->axis_stop_last_time == 1234u
                 && tc->axis_frame_count == 1 && ta_order_is(tc, want, 3);
        }
        if (!ok) {
            fprintf(stderr, "instantwm[test]: axis v%u stop batch order=%d cnt(axis=%d frame=%d src=%d stop=%d)\n",
                    ver, tc->axis_order_count, tc->axis_count, tc->axis_frame_count,
                    tc->axis_source_count, tc->axis_stop_count);
            failed = 1; ta_close(&ac); break;
        }

        /* wheel_tilt source exists since v6; older pointers see wheel. */
        tc_reset_axis(tc);
        host_axis_set_source(h, WL_POINTER_AXIS_SOURCE_WHEEL_TILT);
        host_axis_add(h, WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(-1.0));
        host_axis_frame(h);
        tc_pump(tc, 6);
        ok = tc->axis_count == 1 && tc->axis_last_axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL;
        if (ver >= 5u) {
            uint32_t expect_src = ver < 6u ? WL_POINTER_AXIS_SOURCE_WHEEL
                                           : WL_POINTER_AXIS_SOURCE_WHEEL_TILT;
            ok = ok && tc->axis_source_count == 1 && tc->axis_source_last == expect_src;
        } else {
            ok = ok && tc->axis_source_count == 0;
        }
        if (!ok) {
            fprintf(stderr, "instantwm[test]: axis v%u wheel_tilt source=%u count=%d\n",
                    ver, tc->axis_source_last, tc->axis_source_count);
            failed = 1; ta_close(&ac); break;
        }

        /* Legacy parent axis_discrete (parent pointer v5..7) converts to
         * axis_value120 for inner v8+ pointers, and stays discrete below 8. */
        tc_reset_axis(tc);
        host_axis_set_source(h, WL_POINTER_AXIS_SOURCE_WHEEL);
        host_axis_add(h, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(-10.0));
        host_axis_set_discrete(h, WL_POINTER_AXIS_VERTICAL_SCROLL, -2);
        host_axis_frame(h);
        tc_pump(tc, 6);
        ok = tc->axis_count == 1
             && ta_close_enough(wl_fixed_to_double(tc->axis_last_value), -10.0);
        if (ver >= 8u) {
            ok = ok && tc->axis_value120_count == 1 && tc->axis_value120_last == -240
                 && tc->axis_discrete_count == 0;
        } else if (ver >= 5u) {
            ok = ok && tc->axis_discrete_count == 1 && tc->axis_discrete_last == -2
                 && tc->axis_value120_count == 0;
        } else {
            ok = ok && tc->axis_discrete_count == 0 && tc->axis_value120_count == 0;
        }
        if (!ok) {
            fprintf(stderr, "instantwm[test]: axis v%u discrete bridge v120=%d disc=%d\n",
                    ver, tc->axis_value120_last, tc->axis_discrete_last);
            failed = 1; ta_close(&ac); break;
        }

        /* Scroll factor 2.0 scales both the continuous axis value and the
         * high-resolution/discrete steps. */
        wmwl_set_scroll_factor(handle, 20000);
        tc_reset_axis(tc);
        host_axis_set_source(h, WL_POINTER_AXIS_SOURCE_WHEEL);
        host_axis_add(h, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(-10.0));
        host_axis_set_value120(h, WL_POINTER_AXIS_VERTICAL_SCROLL, -60);
        host_axis_frame(h);
        tc_pump(tc, 6);
        ok = tc->axis_count == 1
             && ta_close_enough(wl_fixed_to_double(tc->axis_last_value), -20.0);
        if (ver >= 8u) {
            ok = ok && tc->axis_value120_count == 1 && tc->axis_value120_last == -120;
        } else if (ver >= 5u) {
            ok = ok && tc->axis_discrete_count == 1 && tc->axis_discrete_last == -1;
        }
        if (!ok) {
            fprintf(stderr, "instantwm[test]: axis v%u scroll factor val=%.2f v120=%d disc=%d\n",
                    ver, wl_fixed_to_double(tc->axis_last_value),
                    tc->axis_value120_last, tc->axis_discrete_last);
            failed = 1; ta_close(&ac); break;
        }
        wmwl_set_scroll_factor(handle, 10000);
        ta_close(&ac);
    }
    wmwl_set_scroll_factor(handle, 10000);
    ta_drain_host(h);
    if (!failed) rc = 1;
    return rc;
}

int32_t wmwl_test_axis_vptr(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int failed = 0;
    const uint32_t versions[4] = { 1u, 5u, 8u, 9u };
    for (int vi = 0; vi < 4 && !failed; vi++) {
        uint32_t ver = versions[vi];
        TAxisClient ac;
        if (!ta_open(h, handle, ver, 0, 0, 120, 120, &ac)) { failed = 1; break; }
        TClient *tc = ac.tc;
        TClient *vp = tc_open(h);
        if (vp == NULL) { failed = 1; ta_close(&ac); break; }
        struct zwlr_virtual_pointer_manager_v1 *vpm =
            tc_bind(vp, "zwlr_virtual_pointer_manager_v1",
                    &zwlr_virtual_pointer_manager_v1_interface, 1);
        if (vpm == NULL) {
            failed = 1; tc_close(vp); ta_close(&ac); break;
        }
        struct zwlr_virtual_pointer_v1 *vptr =
            zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vpm, NULL);
        tc_pump(vp, 4);

        tc_reset_axis(tc);
        zwlr_virtual_pointer_v1_axis_source(vptr, WL_POINTER_AXIS_SOURCE_WHEEL);
        zwlr_virtual_pointer_v1_axis(vptr, 100u, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                     wl_fixed_from_double(-15.0));
        zwlr_virtual_pointer_v1_axis_discrete(vptr, 100u, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                              wl_fixed_from_double(-15.0), -1);
        zwlr_virtual_pointer_v1_frame(vptr);
        tc_pump(vp, 4);
        tc_pump(tc, 6);

        int ok = tc->axis_count == 1
              && tc->axis_last_axis == WL_POINTER_AXIS_VERTICAL_SCROLL
              && tc->axis_last_time == 100u
              && ta_close_enough(wl_fixed_to_double(tc->axis_last_value), -15.0);
        if (ver == 1u) {
            const uint32_t want[] = { TC_AXIS_EVENT_AXIS };
            ok = ok && tc->axis_frame_count == 0 && tc->axis_source_count == 0
                 && tc->axis_discrete_count == 0 && tc->axis_value120_count == 0
                 && tc->axis_relative_count == 0 && ta_order_is(tc, want, 1);
        } else if (ver < 8u) {
            const uint32_t want[] = { TC_AXIS_EVENT_SOURCE, TC_AXIS_EVENT_DISCRETE,
                                      TC_AXIS_EVENT_AXIS, TC_AXIS_EVENT_FRAME };
            ok = ok && tc->axis_frame_count == 1 && tc->axis_source_count == 1
                 && tc->axis_source_last == WL_POINTER_AXIS_SOURCE_WHEEL
                 && tc->axis_discrete_count == 1 && tc->axis_discrete_last == -1
                 && tc->axis_value120_count == 0 && tc->axis_relative_count == 0
                 && ta_order_is(tc, want, 4);
        } else if (ver < 9u) {
            const uint32_t want[] = { TC_AXIS_EVENT_SOURCE, TC_AXIS_EVENT_VALUE120,
                                      TC_AXIS_EVENT_AXIS, TC_AXIS_EVENT_FRAME };
            ok = ok && tc->axis_frame_count == 1 && tc->axis_source_count == 1
                 && tc->axis_source_last == WL_POINTER_AXIS_SOURCE_WHEEL
                 && tc->axis_value120_count == 1 && tc->axis_value120_last == -120
                 && tc->axis_discrete_count == 0 && tc->axis_relative_count == 0
                 && ta_order_is(tc, want, 4);
        } else {
            const uint32_t want[] = { TC_AXIS_EVENT_SOURCE, TC_AXIS_EVENT_VALUE120,
                                      TC_AXIS_EVENT_RELATIVE, TC_AXIS_EVENT_AXIS,
                                      TC_AXIS_EVENT_FRAME };
            ok = ok && tc->axis_frame_count == 1 && tc->axis_source_count == 1
                 && tc->axis_source_last == WL_POINTER_AXIS_SOURCE_WHEEL
                 && tc->axis_value120_count == 1 && tc->axis_value120_last == -120
                 && tc->axis_relative_count == 1
                 && tc->axis_relative_last_dir == WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL
                 && tc->axis_discrete_count == 0 && ta_order_is(tc, want, 5);
        }
        if (!ok) {
            fprintf(stderr, "instantwm[test]: vptr axis v%u order=%d cnt(axis=%d frame=%d src=%d v120=%d disc=%d rel=%d) val=%.2f\n",
                    ver, tc->axis_order_count, tc->axis_count, tc->axis_frame_count,
                    tc->axis_source_count, tc->axis_value120_count, tc->axis_discrete_count,
                    tc->axis_relative_count, wl_fixed_to_double(tc->axis_last_value));
            failed = 1;
        }

        if (!failed) {
            /* One virtual-pointer frame produces one inner frame; stop only. */
            tc_reset_axis(tc);
            zwlr_virtual_pointer_v1_axis_source(vptr, WL_POINTER_AXIS_SOURCE_FINGER);
            zwlr_virtual_pointer_v1_axis_stop(vptr, 200u, WL_POINTER_AXIS_VERTICAL_SCROLL);
            zwlr_virtual_pointer_v1_frame(vptr);
            tc_pump(vp, 4);
            tc_pump(tc, 6);
            ok = tc->axis_count == 0;
            if (ver == 1u) {
                ok = ok && tc->axis_order_count == 0;
            } else {
                const uint32_t want[] = { TC_AXIS_EVENT_SOURCE, TC_AXIS_EVENT_STOP,
                                          TC_AXIS_EVENT_FRAME };
                ok = ok && tc->axis_source_count == 1
                     && tc->axis_source_last == WL_POINTER_AXIS_SOURCE_FINGER
                     && tc->axis_stop_count == 1
                     && tc->axis_stop_last_axis == WL_POINTER_AXIS_VERTICAL_SCROLL
                     && tc->axis_stop_last_time == 200u
                     && tc->axis_frame_count == 1 && ta_order_is(tc, want, 3);
            }
            if (!ok) {
                fprintf(stderr, "instantwm[test]: vptr axis v%u stop order=%d cnt(axis=%d frame=%d src=%d stop=%d)\n",
                        ver, tc->axis_order_count, tc->axis_count, tc->axis_frame_count,
                        tc->axis_source_count, tc->axis_stop_count);
                failed = 1;
            }
        }

        zwlr_virtual_pointer_v1_destroy(vptr);
        zwlr_virtual_pointer_manager_v1_destroy(vpm);
        tc_pump(vp, 2);
        tc_close(vp);
        ta_close(&ac);
    }
    ta_drain_host(h);
    if (!failed) rc = 1;
    return rc;
}

int32_t wmwl_test_axis_wheel_buttons(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    int failed = 0;
    wmwl_set_scroll_factor(handle, 10000);
    TAxisClient ac;
    if (!ta_open(h, handle, 9u, 40, 40, 100, 100, &ac)) {
        fprintf(stderr, "instantwm[test]: wheel button client open failed\n");
        return 0;
    }
    TClient *tc = ac.tc;
    WmwlSurface *under = surface_at(h, 90, 90);
    if (under == NULL) {
        fprintf(stderr, "instantwm[test]: wheel button client not under pointer\n");
        failed = 1;
    }

    /* Over a client surface: client gets axis, WM gets no synthetic wheel. */
    if (!failed) {
        tc_reset_axis(tc);
        ta_drain_host(h);
        host_axis_set_source(h, WL_POINTER_AXIS_SOURCE_WHEEL);
        host_axis_add(h, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(15.0));
        host_axis_frame(h);
        tc_pump(tc, 6);
        if (tc->axis_count != 1) {
            fprintf(stderr, "instantwm[test]: wheel client axis count=%d\n", tc->axis_count);
            failed = 1;
        }
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if ((ev.kind == WM_EVENT_BUTTON_PRESS || ev.kind == WM_EVENT_BUTTON_RELEASE)
                && (ev.code == 4u || ev.code == 5u)) {
                fprintf(stderr, "instantwm[test]: wheel over client leaked WM button %u\n",
                        ev.code);
                failed = 1;
            }
        }
    }

    /* Over the empty root: wheel up = button 4, down = button 5. */
    int32_t rx = h->width > 20 ? h->width - 10 : 10;
    int32_t ry = h->height > 20 ? h->height - 10 : 10;
    (void)wmwl_test_inject_pointer(handle, rx, ry, 0, 0);
    tc_pump(tc, 4);
    ta_drain_host(h);
    if (!failed) {
        host_axis_add(h, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(-15.0));
        host_axis_frame(h);
        int saw_press4 = 0, saw_release4 = 0, saw_press5 = 0, saw_release5 = 0;
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_BUTTON_PRESS && ev.code == 4u && ev.win == 0u) saw_press4 = 1;
            if (ev.kind == WM_EVENT_BUTTON_RELEASE && ev.code == 4u && ev.win == 0u) saw_release4 = 1;
        }
        host_axis_add(h, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(15.0));
        host_axis_frame(h);
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_BUTTON_PRESS && ev.code == 5u && ev.win == 0u) saw_press5 = 1;
            if (ev.kind == WM_EVENT_BUTTON_RELEASE && ev.code == 5u && ev.win == 0u) saw_release5 = 1;
        }
        if (!(saw_press4 && saw_release4 && saw_press5 && saw_release5)) {
            fprintf(stderr, "instantwm[test]: root wheel buttons 4=%d/%d 5=%d/%d\n",
                    saw_press4, saw_release4, saw_press5, saw_release5);
            failed = 1;
        }
    }

    /* Over a bar (compositor overlay): same buttons 4/5, target bar id. */
    uint32_t bar = wmwl_create_bar(handle, 0, 0, 64, 16);
    if (bar == 0u) {
        fprintf(stderr, "instantwm[test]: wheel bar create failed\n");
        failed = 1;
    } else if (!failed) {
        (void)wmwl_test_inject_pointer(handle, 8, 8, 0, 0);
        tc_pump(tc, 4);
        ta_drain_host(h);
        host_axis_add(h, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(-15.0));
        host_axis_frame(h);
        int saw_press4 = 0, saw_release4 = 0, saw_press5 = 0, saw_release5 = 0;
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_BUTTON_PRESS && ev.code == 4u && ev.win == bar) saw_press4 = 1;
            if (ev.kind == WM_EVENT_BUTTON_RELEASE && ev.code == 4u && ev.win == bar) saw_release4 = 1;
        }
        host_axis_add(h, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(15.0));
        host_axis_frame(h);
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_BUTTON_PRESS && ev.code == 5u && ev.win == bar) saw_press5 = 1;
            if (ev.kind == WM_EVENT_BUTTON_RELEASE && ev.code == 5u && ev.win == bar) saw_release5 = 1;
        }
        if (!(saw_press4 && saw_release4 && saw_press5 && saw_release5)) {
            fprintf(stderr, "instantwm[test]: bar %u wheel buttons 4=%d/%d 5=%d/%d\n",
                    bar, saw_press4, saw_release4, saw_press5, saw_release5);
            failed = 1;
        }
    }

    ta_close(&ac);
    ta_drain_host(h);
    if (!failed) rc = 1;
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Focused-keyboard client helpers for the Blood key policy tests             */
/* ------------------------------------------------------------------------- */

static TClient *g_key_client;
static TMapWin g_key_client_mw;
static struct zwp_keyboard_shortcuts_inhibit_manager_v1 *g_key_client_inh_mgr;
static struct zwp_keyboard_shortcuts_inhibitor_v1 *g_key_client_inhibitor;

void wmwl_test_key_client_close(uint64_t handle);

int32_t wmwl_test_key_client_open(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (g_key_client != NULL) wmwl_test_key_client_close(handle);
    TClient *c = tc_open(h);
    if (c == NULL) return 0;
    tc_get_input(c);
    if (c->keyboard == NULL || !tc_map_toplevel(c, 0, 0, 200, 200, &g_key_client_mw)) {
        tc_close(c);
        return 0;
    }
    if (!wmwl_focus(handle, g_key_client_mw.win)) {
        tc_map_win_destroy(&g_key_client_mw);
        tc_close(c);
        return 0;
    }
    struct wl_buffer *buf = tc_shm_buffer(c, 200, 200, NULL);
    if (buf != NULL) {
        wl_surface_attach(g_key_client_mw.surf, buf, 0, 0);
        wl_surface_commit(g_key_client_mw.surf);
    }
    tc_pump(c, 6);
    g_key_client = c;
    c->kb_key_count = 0;
    c->kb_event_count = 0;
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
    return (int32_t)g_key_client_mw.win;
}

int32_t wmwl_test_key_client_count(uint64_t handle) {
    if (host_of(handle) == NULL || g_key_client == NULL) return -1;
    tc_pump(g_key_client, 4);
    return (int32_t)g_key_client->kb_key_count;
}

int32_t wmwl_test_key_client_reset(uint64_t handle) {
    if (host_of(handle) == NULL || g_key_client == NULL) return -1;
    tc_pump(g_key_client, 2);
    g_key_client->kb_key_count = 0;
    g_key_client->kb_event_count = 0;
    return 1;
}

int32_t wmwl_test_key_client_inhibit(uint64_t handle, int32_t on) {
    if (host_of(handle) == NULL || g_key_client == NULL) return -1;
    if (on != 0) {
        if (g_key_client_inhibitor != NULL) return 1;
        if (g_key_client_inh_mgr == NULL) {
            g_key_client_inh_mgr = tc_bind(g_key_client,
                "zwp_keyboard_shortcuts_inhibit_manager_v1",
                &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
        }
        if (g_key_client_inh_mgr == NULL) return 0;
        g_key_client_inhibitor = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
            g_key_client_inh_mgr, g_key_client_mw.surf, g_key_client->seat);
        tc_pump(g_key_client, 4);
        return g_key_client_inhibitor != NULL ? 1 : 0;
    }
    if (g_key_client_inhibitor != NULL) {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(g_key_client_inhibitor);
        g_key_client_inhibitor = NULL;
    }
    if (g_key_client_inh_mgr != NULL) {
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(g_key_client_inh_mgr);
        g_key_client_inh_mgr = NULL;
    }
    tc_pump(g_key_client, 4);
    return 1;
}

void wmwl_test_key_client_close(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return;
    if (g_key_client != NULL) {
        (void)wmwl_test_key_client_inhibit(handle, 0);
        tc_map_win_destroy(&g_key_client_mw);
        tc_close(g_key_client);
        g_key_client = NULL;
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
    }
}

/* ------------------------------------------------------------------------- */
/* Regression: destroying a roleless surface must not poison other clients    */
/* ------------------------------------------------------------------------- */

typedef struct TTiState {
    int enter, leave;
} TTiState;

static void t_ti_enter(void *data, struct zwp_text_input_v3 *ti, struct wl_surface *s) {
    (void)ti; (void)s;
    ((TTiState *)data)->enter++;
}
static void t_ti_leave(void *data, struct zwp_text_input_v3 *ti, struct wl_surface *s) {
    (void)ti; (void)s;
    ((TTiState *)data)->leave++;
}
static const struct zwp_text_input_v3_listener t_ti_listener = {
    .enter = t_ti_enter, .leave = t_ti_leave,
};

typedef struct TSyncState { int done; } TSyncState;
static void t_sync_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)cb; (void)time;
    ((TSyncState *)data)->done = 1;
}
static const struct wl_callback_listener t_sync_listener = { .done = t_sync_done };

/* A roleless wl_surface has no WM id (surface->id == 0). Destroying one used
 * to make text_input_surface_gone() send wl_text_input_v3.leave with that
 * surface to every text-input object whose entered id was also 0 - i.e. every
 * other client. libwayland-server rejects an event carrying another client's
 * object, marks the target client's connection broken and closes it on its
 * next request ("compositor bug ... for a different client" then "error in
 * client communication (pid)"). kitty's Mesa eglInitialize roundtrip then
 * failed with EGL_NOT_INITIALIZED. This drives two clients through the exact
 * sequence and requires the idle text input client to stay alive and get no
 * spurious leave, for both a foreign and a same-client roleless surface. */
int32_t wmwl_test_text_input_isolation(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    TClient *idle = tc_open(h);
    TClient *other = tc_open(h);
    if (idle == NULL || other == NULL) {
        tc_close(idle);
        tc_close(other);
        return 0;
    }
    int32_t rc = 0;
    struct zwp_text_input_manager_v3 *tim = NULL;
    struct zwp_text_input_v3 *ti = NULL;
    struct wl_surface *roleless = NULL;
    TTiState ti_state;
    memset(&ti_state, 0, sizeof ti_state);
    if (idle->seat == NULL || idle->compositor == NULL || other->compositor == NULL) goto out;
    tim = tc_bind(idle, "zwp_text_input_manager_v3", &zwp_text_input_manager_v3_interface, 1);
    if (tim == NULL) goto out;
    ti = zwp_text_input_manager_v3_get_text_input(tim, idle->seat);
    if (ti == NULL) goto out;
    zwp_text_input_v3_add_listener(ti, &t_ti_listener, &ti_state);
    tc_pump(idle, 6);
    if (ti_state.enter != 0 || ti_state.leave != 0) goto out;

    /* Another client creates and destroys a roleless surface. */
    roleless = wl_compositor_create_surface(other->compositor);
    if (roleless == NULL) goto out;
    tc_pump(other, 4);
    wl_surface_destroy(roleless);
    roleless = NULL;
    tc_pump(other, 4);

    /* The idle client must still be able to complete a sync roundtrip and
     * must not have received a leave for a surface it never entered. */
    TSyncState sync;
    memset(&sync, 0, sizeof sync);
    struct wl_callback *cb = wl_display_sync(idle->display);
    if (cb == NULL) goto out;
    wl_callback_add_listener(cb, &t_sync_listener, &sync);
    if (!tc_pump(idle, 8)) {
        fprintf(stderr, "instantwm[test]: text input isolation killed idle client\n");
        goto out;
    }
    if (!sync.done) {
        fprintf(stderr, "instantwm[test]: text input isolation client sync unanswered\n");
        goto out;
    }
    if (ti_state.leave != 0) {
        fprintf(stderr, "instantwm[test]: text input isolation got spurious cross-client leave\n");
        goto out;
    }

    /* A same-client roleless surface destroy must not send a leave either. */
    struct wl_surface *own = wl_compositor_create_surface(idle->compositor);
    if (own == NULL) goto out;
    tc_pump(idle, 4);
    wl_surface_destroy(own);
    tc_pump(idle, 6);
    if (ti_state.leave != 0 || ti_state.enter != 0) {
        fprintf(stderr, "instantwm[test]: text input isolation spurious same-client event\n");
        goto out;
    }
    rc = 1;
out:
    if (roleless != NULL) wl_surface_destroy(roleless);
    if (ti != NULL) zwp_text_input_v3_destroy(ti);
    if (tim != NULL) zwp_text_input_manager_v3_destroy(tim);
    tc_close(other);
    tc_close(idle);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Real client-side EGL init against this host                                */
/* ------------------------------------------------------------------------- */

/* Drive the Wayland EGL client path (EGL_PLATFORM_WAYLAND_KHR +
 * eglInitialize) against our display in a child process while the parent
 * services the server event loop. This is the path Mesa/kitty takes; it
 * exercises the advertised globals and dmabuf feedback (v4 when a device is
 * available, v3 otherwise) through a real EGL implementation. Returns 1 on
 * success, 0 on failure, -1 when the platform lacks Wayland EGL. */
int32_t wmwl_test_egl_client_init(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (get_platform == NULL) return -1;
    const char *client_ext = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    if (client_ext == NULL || strstr(client_ext, "EGL_EXT_platform_wayland") == NULL) return -1;
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        struct wl_display *dpy = wl_display_connect(h->socket);
        if (dpy == NULL) _exit(2);
        EGLDisplay edpy = get_platform(EGL_PLATFORM_WAYLAND_KHR, dpy, NULL);
        if (edpy == EGL_NO_DISPLAY) _exit(3);
        EGLint major = 0, minor = 0;
        if (!eglInitialize(edpy, &major, &minor)) _exit(1);
        eglTerminate(edpy);
        wl_display_disconnect(dpy);
        _exit(0);
    }
    int status = 0;
    uint64_t deadline = (uint64_t)now_ms() + 8000u;
    for (;;) {
        wl_event_loop_dispatch(h->loop, 5);
        wl_display_flush_clients(h->display);
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0 || (uint64_t)now_ms() >= deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            return 0;
        }
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 1;
    if (WIFEXITED(status) && (WEXITSTATUS(status) == 2 || WEXITSTATUS(status) == 3)) return -1;
    return 0;
}

/* Independent XWayland policy oracles. Keep the historical fallback ABI
 * for differential tests. Production uses the Blood entry points. */
static uint8_t xwl_ascii_lower(uint8_t c) {
    return c >= 65u && c <= 90u ? (uint8_t)(c + 32u) : c;
}

static int xwl_override_focus_ref(const uint8_t *app_id, size_t len) {
    static const char *const launchers[] = {
        "dmenu", "instantmenu", "rofi", "bemenu", "xmessage",
    };
    if (app_id == NULL) return 0;
    for (size_t k = 0u; k < sizeof launchers / sizeof launchers[0]; k++) {
        size_t need = strlen(launchers[k]);
        if (len < need) continue;
        size_t i = 0u;
        while (i < need && xwl_ascii_lower(app_id[i]) == xwl_ascii_lower((uint8_t)launchers[k][i])) i++;
        if (i == need) return 1;
    }
    return 0;
}

static uint32_t xwl_net_wm_state_slot_ref(uint32_t atom, uint32_t modal,
                                           uint32_t max_v, uint32_t max_h,
                                           uint32_t fullscreen) {
    if (atom == 0u) return 0u;
    if (atom == modal) return 1u;
    if (atom == max_v) return 2u;
    if (atom == max_h) return 3u;
    if (atom == fullscreen) return 4u;
    return 0u;
}

static uint64_t xwl_net_wm_state_decode_ref(uint32_t action, uint32_t first, uint32_t second,
                                            uint32_t modal, uint32_t max_v,
                                            uint32_t max_h, uint32_t fullscreen) {
    if (action > 2u) return 0u;
    uint32_t f = xwl_net_wm_state_slot_ref(first, modal, max_v, max_h, fullscreen);
    uint32_t s = xwl_net_wm_state_slot_ref(second, modal, max_v, max_h, fullscreen);
    return ((uint64_t)1u << 16u) | ((uint64_t)action << 24u)
        | ((uint64_t)s << 8u) | (uint64_t)f;
}

static uint64_t xwl_wm_state_step_ref(uint32_t current, uint32_t ev) {
    uint32_t state = current;
    uint32_t notify = 0u;
    uint32_t unmanage = 0u;
    switch (ev) {
    case XWL_WM_STATE_EV_MAP:
        state = XWL_WM_STATE_NORMAL;
        notify = current != state;
        break;
    case XWL_WM_STATE_EV_HIDE:
    case XWL_WM_STATE_EV_ICONIFY:
        state = XWL_WM_STATE_ICONIC;
        notify = current != state;
        break;
    case XWL_WM_STATE_EV_UNMAP:
        state = XWL_WM_STATE_WITHDRAWN;
        notify = current != state;
        unmanage = 1u;
        break;
    case XWL_WM_STATE_EV_DESTROY:
        state = XWL_WM_STATE_WITHDRAWN;
        notify = 0u;
        unmanage = 1u;
        break;
    default:
        break;
    }
    return (uint64_t)state | ((uint64_t)notify << 32u) | ((uint64_t)unmanage << 33u);
}

static uint32_t xwl_props_flags_ref(uint32_t mapped, uint32_t configured,
                                    uint32_t fullscreen, uint32_t max_v,
                                    uint32_t max_h, uint32_t transient,
                                    uint32_t activated) {
    uint32_t flags = 0u;
    if (mapped != 0u) flags |= WM_PROP_MAPPED;
    if (configured != 0u) flags |= WM_PROP_CONFIGURED;
    if (fullscreen != 0u) flags |= WM_PROP_FULLSCREEN;
    if (max_v != 0u && max_h != 0u) flags |= WM_PROP_MAXIMIZED;
    if (transient != 0u) flags |= WM_PROP_TRANSIENT;
    if (activated != 0u) flags |= WM_PROP_ACTIVATED;
    return flags;
}

static uint64_t xwl_selection_step_ref(uint32_t owner, uint32_t ev) {
    if (owner > XWL_SEL_OWNER_WAYLAND) owner = XWL_SEL_OWNER_NONE;
    uint32_t next = owner;
    uint32_t action = XWL_SEL_ACT_NOTHING;
    switch (ev) {
    case XWL_SEL_EV_X11_CHANGED:
        if (owner == XWL_SEL_OWNER_X11) {
            next = XWL_SEL_OWNER_X11;
            action = XWL_SEL_ACT_IGNORE_ECHO;
        } else {
            next = XWL_SEL_OWNER_X11;
            action = XWL_SEL_ACT_READ_X11;
        }
        break;
    case XWL_SEL_EV_X11_CLEARED:
        if (owner == XWL_SEL_OWNER_X11) next = XWL_SEL_OWNER_NONE;
        action = XWL_SEL_ACT_NOTHING;
        break;
    case XWL_SEL_EV_WAYLAND_CHANGED:
        if (owner == XWL_SEL_OWNER_WAYLAND) {
            next = XWL_SEL_OWNER_WAYLAND;
            action = XWL_SEL_ACT_IGNORE_ECHO;
        } else {
            next = XWL_SEL_OWNER_WAYLAND;
            action = XWL_SEL_ACT_SERVE_X11;
        }
        break;
    case XWL_SEL_EV_WAYLAND_CLEARED:
        if (owner == XWL_SEL_OWNER_WAYLAND) {
            next = XWL_SEL_OWNER_NONE;
            action = XWL_SEL_ACT_CLEAR_BOTH;
        } else {
            next = owner;
            action = XWL_SEL_ACT_NOTHING;
        }
        break;
    default:
        break;
    }
    return (uint64_t)next | ((uint64_t)action << 8u);
}

int32_t wmwl_test_xwayland_launcher_focus_fallback(const uint8_t *app_id, size_t len) {
    return xwl_override_focus_ref(app_id, len);
}

uint64_t wmwl_test_xwayland_net_wm_state_fallback(uint32_t action, uint32_t first, uint32_t second,
    uint32_t modal_atom, uint32_t max_vert_atom, uint32_t max_horz_atom,
    uint32_t fullscreen_atom) {
    return xwl_net_wm_state_decode_ref(action, first, second,
        modal_atom, max_vert_atom, max_horz_atom, fullscreen_atom);
}

uint64_t wmwl_test_xwayland_wm_state_step_fallback(uint32_t current, uint32_t ev) {
    return xwl_wm_state_step_ref(current, ev);
}

uint32_t wmwl_test_xwayland_props_flags_fallback(uint32_t mapped, uint32_t configured,
    uint32_t fullscreen, uint32_t max_v, uint32_t max_h, uint32_t transient,
    uint32_t activated) {
    return xwl_props_flags_ref(mapped, configured, fullscreen, max_v,
                                 max_h, transient, activated);
}

uint64_t wmwl_test_xwayland_selection_step_fallback(uint32_t owner, uint32_t ev) {
    return xwl_selection_step_ref(owner, ev);
}

/* Force both rings to wrap at different positions before growing. Keep all
 * shortcut keys suppressed, then verify delivery through the live client. */
int32_t wmwl_test_key_burst(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (!h || !g_key_client || !wmwl_set_key_policy(handle, 1)) return 0;
    WmwlEvent ev;
    for (uint32_t i = 0; i < 700; i++) {
        push_event(h, event_new(WM_EVENT_MOTION, i));
        host_key(h, 30, !(i & 1u));
        if (!pop_event(h, &ev) || ev.kind != WM_EVENT_MOTION || ev.win != i) return 0;
        if (!pop_event(h, &ev) || ev.code != 30 || !wmwl_key_result(handle, 1)) return 0;
    }
    const uint32_t count = 2 * WM_EVENT_CAP + 20;
    for (uint32_t i = 0; i < count; i++) host_key(h, 30 + ((i / 2) % 4), !(i & 1u));
    push_event(h, event_new(WM_EVENT_BUTTON_RELEASE, 11));
    push_event(h, event_new(WM_EVENT_DESTROY_NOTIFY, 12));
    for (uint32_t i = 0; i < count; i++) {
        uint32_t kind = (i & 1u) ? WM_EVENT_KEY_RELEASE : WM_EVENT_KEY_PRESS;
        if (!pop_event(h, &ev) || ev.kind != kind || ev.code != 30 + ((i / 2) % 4)) return 0;
        if (h->pending_keys[h->pk_tail].code != ev.code || !wmwl_key_result(handle, 1)) return 0;
    }
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_BUTTON_RELEASE || ev.win != 11) return 0;
    if (!pop_event(h, &ev) || ev.kind != WM_EVENT_DESTROY_NOTIFY || ev.win != 12) return 0;
    if (pop_event(h, &ev) || wmwl_key_result(handle, 0) || h->dropped_events) return 0;
    if (wmwl_test_key_client_count(handle) != 0) return 0;

    /* Only the first press decides whether the client needs a release. */
    const int consumed[] = {0, 1, 0, 1, 0, 0};
    const int expected[] = {1, 1, 2, 2, 2, 2};
    for (int i = 0; i < 6; i++) {
        host_key(h, 46, i % 3 != 2);
        if (!pop_event(h, &ev) || ev.code != 46 || !wmwl_key_result(handle, consumed[i])) return 0;
        if (wmwl_test_key_client_count(handle) != expected[i]) return 0;
    }
    /* Drive the actual DRM repeat timer with no physical input device. */
    h->shortcut_timer = wl_event_loop_add_timer(h->loop, shortcut_repeat, h);
    if (!h->shortcut_timer) return 0;
    h->repeat_delay = 1;
    host_key(h, 105, 1);
    int ok = pop_event(h, &ev) && ev.code == 105 && wmwl_key_result(handle, 1);
    int repeated = 0;
    for (int i = 0; ok && i < 10; i++) {
        wl_event_loop_dispatch(h->loop, 10);
        if (!pop_event(h, &ev)) continue;
        repeated = ev.kind == WM_EVENT_KEY_PRESS && ev.code == 105 && wmwl_key_result(handle, 1);
        break;
    }
    host_key(h, 105, 0);
    ok = ok && repeated && pop_event(h, &ev) && ev.kind == WM_EVENT_KEY_RELEASE && wmwl_key_result(handle, 0);
    shortcut_repeat(h);
    ok = ok && !pop_event(h, &ev) && wmwl_test_key_client_count(handle) == 2;
    host_key(h, 106, 1);
    ok = ok && pop_event(h, &ev) && wmwl_key_result(handle, 0) && !h->shortcut.code;
    host_key(h, 106, 0);
    ok = ok && pop_event(h, &ev) && wmwl_key_result(handle, 0);
    /* Release Super before the consumed arrow, then type into the client. */
    host_key(h, 125, 1);
    ok = ok && pop_event(h, &ev) && wmwl_key_result(handle, 1);
    host_key(h, 106, 1);
    ok = ok && pop_event(h, &ev) && wmwl_key_result(handle, 1) && h->shortcut.code == 106;
    host_key(h, 125, 0);
    ok = ok && pop_event(h, &ev) && wmwl_key_result(handle, 1);
    shortcut_repeat(h);
    ok = ok && !pop_event(h, &ev) && !h->shortcut.code;
    host_key(h, 106, 0);
    ok = ok && pop_event(h, &ev) && wmwl_key_result(handle, 0);
    int before = wmwl_test_key_client_count(handle);
    for (int down = 1; down >= 0; --down) {
        host_key(h, 30, down);
        ok = ok && pop_event(h, &ev) && wmwl_key_result(handle, 0);
    }
    ok = ok && wmwl_test_key_client_count(handle) == before + 2;
    wl_event_source_remove(h->shortcut_timer);
    h->shortcut_timer = NULL;
    if (!ok) return 0;
    return 1;
}

/* Queue complete modifier chords while key policy withholds their verdicts,
 * then drain the verdicts and inspect the real client event stream. Modifier
 * updates must be restored around the forwarded keys, and consumed shortcuts
 * must not leak key or modifier events. With a DRM test state open the keys
 * are fed through drm_keyboard_event (the native DRM path); otherwise through
 * host_key (nested/parent path). */
typedef struct KeyModStep {
    uint32_t code;
    int pressed;
    int consumed;
} KeyModStep;

static int key_mod_feed(WmwlHost *h, uint64_t handle,
                        const KeyModStep *steps, int n) {
    int drm_ok = -1;
    for (int i = 0; i < n; i++) {
        if (drm_ok != 0) {
            int rc = wmwl_test_drm_key_input(handle, steps[i].code, steps[i].pressed);
            if (rc == 1) {
                drm_ok = 1;
                continue;
            }
            if (i != 0) return 0;
            drm_ok = 0;
        }
        host_key(h, steps[i].code, steps[i].pressed);
    }
    WmwlEvent ev;
    for (int i = 0; i < n; i++) {
        if (!pop_event(h, &ev)) return 0;
        uint32_t want_kind = steps[i].pressed ? WM_EVENT_KEY_PRESS : WM_EVENT_KEY_RELEASE;
        if (ev.kind != want_kind || ev.code != steps[i].code) return 0;
        if (wmwl_key_result(handle, steps[i].consumed ? 1 : 0) != 1) return 0;
    }
    if (pop_event(h, &ev)) return 0;
    if (!tc_pump(g_key_client, 6)) return 0;
    return 1;
}

static int key_mod_reset_log(TClient *c) {
    if (!tc_pump(c, 2)) return 0;
    c->kb_event_count = 0;
    c->kb_key_count = 0;
    return 1;
}

/* Feed one key through the native DRM path when a DRM test state is open,
 * else through the nested host_key_at path, preserving the caller's source
 * event timestamp. */
static int key_source_feed(WmwlHost *h, uint64_t handle, uint32_t code,
                           int pressed, uint32_t time, int *mode) {
    if (*mode > 0) {
        return wmwl_test_drm_key_input_at(handle, code, pressed, time) == 1;
    }
    if (*mode < 0) {
        host_key_at(h, code, pressed, time);
        return 1;
    }
    int rc = wmwl_test_drm_key_input_at(handle, code, pressed, time);
    if (rc == 1) {
        *mode = 1;
        return 1;
    }
    if (rc != 0) return 0;
    *mode = -1;
    host_key_at(h, code, pressed, time);
    return 1;
}

static int key_source_pop_verdict(WmwlHost *h, uint64_t handle, uint32_t code,
                                  int pressed, int consumed) {
    WmwlEvent ev;
    if (!pop_event(h, &ev)) return 0;
    uint32_t want_kind = pressed ? WM_EVENT_KEY_PRESS : WM_EVENT_KEY_RELEASE;
    if (ev.kind != want_kind || ev.code != code) return 0;
    return wmwl_key_result(handle, consumed ? 1 : 0) == 1;
}

static int key_source_expect(TClient *c, const uint32_t *codes,
                             const int *pressed, const uint32_t *times, int n,
                             const char *label) {
    if (!tc_pump(c, 6)) return 0;
    int key_idx = 0;
    for (int i = 0; i < c->kb_event_count; i++) {
        TKbEvent *e = &c->kb_events[i];
        if (e->kind != 1u) continue;
        if (key_idx >= n || e->key != codes[key_idx] ||
            e->state != (pressed[key_idx] ? 1u : 0u) ||
            e->time != times[key_idx]) {
            fprintf(stderr,
                    "instantwm[test]: key timing mismatch %s at %d "
                    "(key=%u state=%u time=%u want key=%u state=%d time=%u)\n",
                    label, key_idx, e->key, e->state, e->time,
                    key_idx < n ? codes[key_idx] : 0u,
                    key_idx < n ? (pressed[key_idx] ? 1 : 0) : 0,
                    key_idx < n ? times[key_idx] : 0u);
            return 0;
        }
        key_idx++;
    }
    if (key_idx != n) {
        fprintf(stderr, "instantwm[test]: key timing count %s got=%d want=%d\n",
                label, key_idx, n);
        return 0;
    }
    return 1;
}

/* Short press/release pairs with distinct source timestamps must reach the
 * client with those timestamps, not the delivery-time clock. Verdict queues
 * and focus changes must keep pairs ordered and correctly targeted. */
int32_t wmwl_test_key_source_timestamps(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    TClient *c = g_key_client;
    if (h == NULL || c == NULL) return 0;
    if (wmwl_set_key_policy(handle, 1) != 1) return 0;
    if (h->dropped_events != 0u) return 0;
    if (!key_mod_reset_log(c)) return 0;

    int mode = 0;
    const uint32_t base = now_ms() + 1000000u;
    const uint32_t t0 = base + 100u;
    const uint32_t t1 = base + 200u;

    /* Queue two complete short taps before draining any policy verdict.
     * Their source times are far from now_ms so now-stamping is visible. */
    int dirty_before = h->dirty;
    if (!key_source_feed(h, handle, 30u, 1, t0, &mode) ||
        !key_source_feed(h, handle, 30u, 0, t0 + 8u, &mode) ||
        !key_source_feed(h, handle, 31u, 1, t1, &mode) ||
        !key_source_feed(h, handle, 31u, 0, t1 + 8u, &mode))
        return 0;
    if (h->dirty != dirty_before) {
        fprintf(stderr, "instantwm[test]: key input marked host dirty\n");
        return 0;
    }
    const uint32_t codes1[] = { 30u, 30u, 31u, 31u };
    const int pressed1[] = { 1, 0, 1, 0 };
    const uint32_t times1[] = { t0, t0 + 8u, t1, t1 + 8u };
    for (int i = 0; i < 4; i++) {
        if (!key_source_pop_verdict(h, handle, codes1[i], pressed1[i], 0))
            return 0;
    }
    WmwlEvent ev;
    if (pop_event(h, &ev)) return 0;
    if (!key_source_expect(c, codes1, pressed1, times1, 4, "queued pairs"))
        return 0;

    /* A consumed press withholds its pair; the next forwarded pair keeps its
     * exact order and timestamps. */
    if (!key_mod_reset_log(c)) return 0;
    const uint32_t t2 = base + 300u;
    const uint32_t t3 = base + 400u;
    if (!key_source_feed(h, handle, 32u, 1, t2, &mode) ||
        !key_source_feed(h, handle, 32u, 0, t2 + 8u, &mode) ||
        !key_source_feed(h, handle, 33u, 1, t3, &mode) ||
        !key_source_feed(h, handle, 33u, 0, t3 + 8u, &mode))
        return 0;
    if (!key_source_pop_verdict(h, handle, 32u, 1, 1) ||
        !key_source_pop_verdict(h, handle, 32u, 0, 0) ||
        !key_source_pop_verdict(h, handle, 33u, 1, 0) ||
        !key_source_pop_verdict(h, handle, 33u, 0, 0))
        return 0;
    if (pop_event(h, &ev)) return 0;
    const uint32_t codes2[] = { 33u, 33u };
    const int pressed2[] = { 1, 0 };
    const uint32_t times2[] = { t3, t3 + 8u };
    if (!key_source_expect(c, codes2, pressed2, times2, 2,
                           "mixed verdicts"))
        return 0;

    /* Focus away and back while a pair waits for its verdicts: the pair is
     * still delivered to the same client with its original timestamps. */
    if (!key_mod_reset_log(c)) return 0;
    const uint32_t t4 = base + 500u;
    if (!key_source_feed(h, handle, 34u, 1, t4, &mode) ||
        !key_source_feed(h, handle, 34u, 0, t4 + 8u, &mode))
        return 0;
    if (!wmwl_focus(handle, 0u) || !tc_pump(c, 4)) return 0;
    if (!wmwl_focus(handle, g_key_client_mw.win) || !tc_pump(c, 4)) return 0;
    if (!key_mod_reset_log(c)) return 0;
    if (!key_source_pop_verdict(h, handle, 34u, 1, 0) ||
        !key_source_pop_verdict(h, handle, 34u, 0, 0))
        return 0;
    if (pop_event(h, &ev)) return 0;
    const uint32_t codes3[] = { 34u, 34u };
    const int pressed3[] = { 1, 0 };
    const uint32_t times3[] = { t4, t4 + 8u };
    if (!key_source_expect(c, codes3, pressed3, times3, 2,
                           "focus roundtrip"))
        return 0;

    /* Losing focus before the verdict withholds the whole pair rather than
     * leaking a stray press or release to another target. */
    if (!key_mod_reset_log(c)) return 0;
    const uint32_t t5 = base + 600u;
    if (!key_source_feed(h, handle, 35u, 1, t5, &mode) ||
        !key_source_feed(h, handle, 35u, 0, t5 + 8u, &mode))
        return 0;
    if (!wmwl_focus(handle, 0u) || !tc_pump(c, 4)) return 0;
    if (!key_mod_reset_log(c)) return 0;
    if (!key_source_pop_verdict(h, handle, 35u, 1, 0) ||
        !key_source_pop_verdict(h, handle, 35u, 0, 0))
        return 0;
    if (pop_event(h, &ev)) return 0;
    if (!key_source_expect(c, codes3, pressed3, times3, 0,
                           "focus loss"))
        return 0;
    if (h->pk_head != h->pk_tail || h->dropped_events != 0u) return 0;
    if (!wmwl_focus(handle, g_key_client_mw.win)) return 0;
    if (!tc_pump(c, 4)) return 0;
    if (wmwl_set_key_policy(handle, 0) != 1) return 0;
    return 1;
}

static int key_delivery_count(const TClient *c) {
    int n = 0;
    for (int i = 0; i < c->kb_event_count; i++) {
        if (c->kb_events[i].kind == 1u) n++;
    }
    return n;
}

/* A short physical tap must reach the focused client while an expensive
 * synchronous software render is pending. Dirtying the scene (the terminal
 * redrawing after a key) used to start a slow render ahead of the key release
 * and before clients were flushed, stretching the tap past the repeat delay.
 * The injected submit sleeps to model a constrained software DRM render:
 * input must keep flowing, and the deferred frame must still present once the
 * keyboard has been quiet for the render grace period. */
int32_t wmwl_test_key_delivery(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    TClient *c = g_key_client;
    int stage = 0;
    if (h == NULL || c == NULL) { stage = 1; goto fail; }
    const uint32_t render_delay_ms = 160u;
    const uint32_t prompt_limit_ms = render_delay_ms * 3u / 4u;
    if (wmwl_test_drm_render_delay(handle, render_delay_ms) != 1) { stage = 2; goto fail; }
    if (wmwl_set_key_policy(handle, 1) != 1) { stage = 3; goto fail; }
    if (!key_mod_reset_log(c)) { stage = 4; goto fail; }
    h->dirty = 0;
    h->sync_blocked = 0;

    /* Measure one expensive render with no keyboard activity. The baseline
     * also activates the DRM test seat so presentation attempts are live. */
    int32_t probe[3] = { 0, 0, 0 };
    uint64_t started = (uint64_t)now_ms();
    if (wmwl_test_drm_frame(handle, 1, 1, 1, 0, probe) != 1) { stage = 5; goto fail; }
    uint64_t baseline_ms = (uint64_t)now_ms() - started;
    if (probe[0] != 1 || probe[2] != 0 || h->dirty) { stage = 6; goto fail; }
    if (baseline_ms < render_delay_ms / 2u) { stage = 7; goto fail; }

    int mode = 0;
    /* A slow previous frame must not swallow a tag slide. Super is a
     * modifier, and the WM consumes Right. Exercise both the held chord
     * and the first frame after release before testing client typing. */
    const uint32_t chord = now_ms();
    if (!key_source_feed(h, handle, 125u, 1, chord, &mode) || mode != 1 ||
        !key_source_pop_verdict(h, handle, 125u, 1, 0) ||
        !key_source_feed(h, handle, 106u, 1, chord + 1u, &mode) ||
        !key_source_pop_verdict(h, handle, 106u, 1, 1)) { stage = 40; goto fail; }
    h->dirty = 1;
    if (wmwl_drm_flush(handle) != 1 || h->dirty) { stage = 41; goto fail; }
    if (!key_source_feed(h, handle, 106u, 0, chord + 2u, &mode) ||
        !key_source_pop_verdict(h, handle, 106u, 0, 0) ||
        !key_source_feed(h, handle, 125u, 0, chord + 3u, &mode) ||
        !key_source_pop_verdict(h, handle, 125u, 0, 0)) { stage = 42; goto fail; }
    h->dirty = 1;
    if (wmwl_drm_flush(handle) != 1 || h->dirty) { stage = 43; goto fail; }
    if (!tc_pump(c, 4) || !key_mod_reset_log(c)) { stage = 44; goto fail; }

    /* A quick deferred flip between the slow frame and the tap must not
     * replace the last presentation cost. Restore the accepting submit
     * hook without presenting another frame. */
    if (!wmwl_test_drm_render_delay(handle, 0) ||
        !wmwl_test_drm_frame(handle, 1, 1, 0, 0, probe) ||
        probe[0] != 1 || probe[1] != 0 || !probe[2] ||
        !wmwl_test_drm_frame(handle, 1, 0, 1, 0, probe) ||
        !wmwl_test_drm_render_delay(handle, render_delay_ms)) { stage = 45; goto fail; }

    const uint32_t t0 = now_ms() + 2000000u;
    if (!key_source_feed(h, handle, 30u, 1, t0, &mode)) { stage = 8; goto fail; }
    if (!key_source_pop_verdict(h, handle, 30u, 1, 0)) { stage = 9; goto fail; }
    if (!tc_pump(c, 4)) { stage = 10; goto fail; }
    if (key_delivery_count(c) != 1) { stage = 11; goto fail; }
    uint64_t press_arrival = (uint64_t)now_ms();

    /* An independent recorder has work queued while the key is held.
     * Drain enough turns to finish a complete capture without the guard. */
    TScFrame recording = {0};
    if (!tc_sc_start_frame(c, &recording) || !tc_pump(c, 200) ||
        recording.ready || recording.failed) { stage = 31; goto fail; }

    /* The client redraw after the press marks the scene dirty while the
     * physical key is still held. Flushing must not start the slow render. */
    h->dirty = 1;
    started = (uint64_t)now_ms();
    if (wmwl_drm_flush(handle) != 1) { stage = 12; goto fail; }
    uint64_t blocked_ms = (uint64_t)now_ms() - started;
    if (blocked_ms >= prompt_limit_ms) { stage = 13; goto fail; }
    if (!h->dirty) { stage = 14; goto fail; }

    /* Release the key ~8 ms later, matching the short kernel hold. */
    usleep(8000u);
    if (!key_source_feed(h, handle, 30u, 0, t0 + 8u, &mode)) { stage = 15; goto fail; }
    if (!key_source_pop_verdict(h, handle, 30u, 0, 0)) { stage = 16; goto fail; }
    uint64_t deadline = (uint64_t)now_ms() + 100u;
    while (key_delivery_count(c) < 2 && (uint64_t)now_ms() < deadline) {
        if (!tc_pump(c, 1)) { stage = 17; goto fail; }
        if (key_delivery_count(c) < 2) usleep(1000u);
    }
    uint64_t release_arrival = (uint64_t)now_ms();
    if (key_delivery_count(c) != 2 || c->kb_key_count != 2) { stage = 18; goto fail; }
    if (release_arrival - press_arrival >= prompt_limit_ms) { stage = 19; goto fail; }

    const TKbEvent *first = NULL;
    const TKbEvent *second = NULL;
    for (int i = 0; i < c->kb_event_count; i++) {
        if (c->kb_events[i].kind != 1u) continue;
        if (first == NULL) first = &c->kb_events[i];
        else if (second == NULL) second = &c->kb_events[i];
    }
    if (first == NULL || second == NULL) { stage = 20; goto fail; }
    if (first->key != 30u || first->state != 1u || first->time != t0) { stage = 21; goto fail; }
    if (second->key != 30u || second->state != 0u ||
        second->time != t0 + 8u) { stage = 22; goto fail; }
    if (second->time - first->time != 8u) { stage = 23; goto fail; }

    /* A release that just arrived still defers the expensive render. */
    started = (uint64_t)now_ms();
    if (wmwl_drm_flush(handle) != 1) { stage = 24; goto fail; }
    blocked_ms = (uint64_t)now_ms() - started;
    if (blocked_ms >= prompt_limit_ms) { stage = 25; goto fail; }
    if (!h->dirty) { stage = 26; goto fail; }

    /* The timer must wake the original job even without fresh damage. */
    usleep(12000u);
    if (!tc_sc_pump_until_done(c, &recording, 400) ||
        !recording.ready || recording.failed) { stage = 32; goto fail; }
    tc_sc_destroy_frame(&recording);

    /* After the keyboard goes quiet the deferred frame presents normally. */
    usleep(220000u);
    started = (uint64_t)now_ms();
    if (wmwl_drm_flush(handle) != 1) { stage = 27; goto fail; }
    uint64_t render_ms = (uint64_t)now_ms() - started;
    if (h->dirty) { stage = 28; goto fail; }
    if (render_ms < render_delay_ms / 2u) { stage = 29; goto fail; }

    if (wmwl_set_key_policy(handle, 0) != 1) { stage = 30; goto fail; }
    return 1;
fail:
    fprintf(stderr, "instantwm[test]: key delivery failed at stage %d\n", stage);
    return 0;
}

int32_t wmwl_test_key_modifier_order(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || g_key_client == NULL) return 0;
    if (wmwl_set_key_policy(handle, 1) != 1) return 0;
    if (h->dropped_events != 0u) return 0;
    TClient *c = g_key_client;
    if (!key_mod_reset_log(c)) return 0;

    /* Ctrl+A, Ctrl+S, Shift+A queued completely before any verdict drains. */
    const KeyModStep chords[] = {
        { 29u, 1, 0 }, { 30u, 1, 0 }, { 30u, 0, 0 }, { 29u, 0, 0 },
        { 29u, 1, 0 }, { 31u, 1, 0 }, { 31u, 0, 0 }, { 29u, 0, 0 },
        { 42u, 1, 0 }, { 30u, 1, 0 }, { 30u, 0, 0 }, { 42u, 0, 0 },
    };
    if (!key_mod_feed(h, handle, chords, (int)(sizeof chords / sizeof chords[0])))
        return 0;
    const uint32_t want_code[] = { 29u, 30u, 30u, 29u, 29u, 31u, 31u, 29u,
                                   42u, 30u, 30u, 42u };
    const uint32_t want_state[] = { 1u, 1u, 0u, 0u, 1u, 1u, 0u, 0u,
                                    1u, 1u, 0u, 0u };
    uint32_t cur_mods = 0u;
    int key_idx = 0;
    int mod_events = 0;
    for (int i = 0; i < c->kb_event_count; i++) {
        TKbEvent *e = &c->kb_events[i];
        if (e->kind == 2u) {
            cur_mods = e->depressed;
            mod_events++;
            continue;
        }
        if (e->kind != 1u || key_idx >= (int)(sizeof want_code / sizeof want_code[0]) ||
            e->key != want_code[key_idx] || e->state != want_state[key_idx]) {
            fprintf(stderr, "instantwm[test]: key modifier order mismatch at key %d\n",
                    key_idx);
            return 0;
        }
        /* Shift = 1, Control = 4 in the default XKB evdev modifier mask. */
        if ((key_idx == 1 || key_idx == 5) &&
            ((cur_mods & 4u) == 0u || (cur_mods & 1u) != 0u)) {
            fprintf(stderr, "instantwm[test]: ctrl chord key %d mods=0x%x\n",
                    key_idx, cur_mods);
            return 0;
        }
        if (key_idx == 9 && ((cur_mods & 1u) == 0u || (cur_mods & 4u) != 0u)) {
            fprintf(stderr, "instantwm[test]: shift chord key %d mods=0x%x\n",
                    key_idx, cur_mods);
            return 0;
        }
        key_idx++;
    }
    if (key_idx != 12 || mod_events == 0 || mod_events > 12 ||
        c->kb_mods_depressed != 0u || cur_mods != 0u) {
        fprintf(stderr, "instantwm[test]: key modifier trace keys=%d mods=%d final=0x%x\n",
                key_idx, mod_events, c->kb_mods_depressed);
        return 0;
    }

    /* A WM-consumed shortcut key is withheld while its modifier key survives. */
    if (!key_mod_reset_log(c)) return 0;
    const KeyModStep consumed_key[] = {
        { 29u, 1, 0 }, { 48u, 1, 1 }, { 48u, 0, 0 }, { 29u, 0, 0 },
    };
    if (!key_mod_feed(h, handle, consumed_key,
                      (int)(sizeof consumed_key / sizeof consumed_key[0])))
        return 0;
    cur_mods = 0u;
    key_idx = 0;
    for (int i = 0; i < c->kb_event_count; i++) {
        TKbEvent *e = &c->kb_events[i];
        if (e->kind == 2u) { cur_mods = e->depressed; continue; }
        if (e->kind != 1u || e->key != 29u || e->state != (key_idx == 0 ? 1u : 0u)) {
            fprintf(stderr, "instantwm[test]: consumed shortcut leaked event %u\n",
                    e->kind == 1u ? e->key : 0u);
            return 0;
        }
        if (key_idx == 0 && (cur_mods & 4u) == 0u) return 0;
        key_idx++;
    }
    if (key_idx != 2 || c->kb_mods_depressed != 0u) return 0;

    /* Consuming the modifier keys too must leak neither keys nor modifiers. */
    if (!key_mod_reset_log(c)) return 0;
    const KeyModStep consumed_all[] = {
        { 29u, 1, 1 }, { 30u, 1, 1 }, { 30u, 0, 0 }, { 29u, 0, 0 },
    };
    if (!key_mod_feed(h, handle, consumed_all,
                      (int)(sizeof consumed_all / sizeof consumed_all[0])))
        return 0;
    if (c->kb_event_count != 0 || c->kb_key_count != 0) {
        fprintf(stderr, "instantwm[test]: consumed chord leaked %d events\n",
                c->kb_event_count);
        return 0;
    }

    /* Focus changes send the current modifier state to the new focus and a
     * later modifier release clears it even across the enter/leave pair. */
    if (!key_mod_reset_log(c)) return 0;
    const KeyModStep shift_down[] = { { 42u, 1, 0 } };
    if (!key_mod_feed(h, handle, shift_down, 1)) return 0;
    if ((c->kb_mods_depressed & 1u) == 0u) return 0;
    if (!key_mod_reset_log(c)) return 0;
    if (!wmwl_focus(handle, 0u)) return 0;
    if (!tc_pump(c, 4)) return 0;
    if (!wmwl_focus(handle, g_key_client_mw.win)) return 0;
    if (!tc_pump(c, 4)) return 0;
    if ((c->kb_mods_depressed & 1u) == 0u || c->kb_key_count != 0) {
        fprintf(stderr, "instantwm[test]: focus enter mods=0x%x keys=%d\n",
                c->kb_mods_depressed, c->kb_key_count);
        return 0;
    }
    if (!key_mod_reset_log(c)) return 0;
    const KeyModStep shift_up[] = { { 42u, 0, 0 } };
    if (!key_mod_feed(h, handle, shift_up, 1)) return 0;
    if (c->kb_mods_depressed != 0u || c->kb_key_count != 1) return 0;
    if (h->dropped_events != 0u) return 0;
    return 1;
}

/* Independent selection and drag policy oracles. */
static uint64_t selection_owner_step_ref(uint32_t owner, uint32_t ev, uint32_t primary) {
    uint32_t cur = owner <= WLSEL_OWNER_WM ? owner : WLSEL_OWNER_NONE;
    uint32_t next = cur;
    uint32_t flags = WLSEL_ACT_NONE;
    switch (ev) {
    case WLSEL_EV_CLIENT_SET:
        next = WLSEL_OWNER_CLIENT;
        flags = WLSEL_ACT_BROADCAST;
        if (primary == 0u) flags |= WLSEL_ACT_CLEAR_WM | WLSEL_ACT_PUSH_XWL;
        if (cur == WLSEL_OWNER_CLIENT) flags |= WLSEL_ACT_CANCEL_OLD;
        break;
    case WLSEL_EV_CLIENT_SET_SAME:
        next = WLSEL_OWNER_CLIENT;
        flags = WLSEL_ACT_BROADCAST;
        if (primary == 0u) flags |= WLSEL_ACT_CLEAR_WM | WLSEL_ACT_PUSH_XWL;
        break;
    case WLSEL_EV_CLIENT_CLEAR:
        next = WLSEL_OWNER_NONE;
        flags = WLSEL_ACT_BROADCAST;
        if (primary == 0u) flags |= WLSEL_ACT_CLEAR_WM | WLSEL_ACT_PUSH_XWL;
        if (cur == WLSEL_OWNER_CLIENT) flags |= WLSEL_ACT_CANCEL_OLD;
        break;
    case WLSEL_EV_WM_SET:
        if (primary != 0u) {
            next = cur;
            flags = WLSEL_ACT_NONE;
        } else {
            next = WLSEL_OWNER_WM;
            flags = WLSEL_ACT_BROADCAST | WLSEL_ACT_CLEAR_WM | WLSEL_ACT_PUSH_XWL;
            if (cur == WLSEL_OWNER_CLIENT) flags |= WLSEL_ACT_CANCEL_OLD;
        }
        break;
    case WLSEL_EV_SOURCE_GONE:
        if (cur == WLSEL_OWNER_CLIENT) {
            next = WLSEL_OWNER_NONE;
            flags = WLSEL_ACT_BROADCAST;
        }
        break;
    default:
        break;
    }
    return (uint64_t)next | ((uint64_t)flags << 8u);
}

uint64_t wmwl_test_selection_owner_step_fallback(uint32_t owner, uint32_t ev, uint32_t primary) {
    return selection_owner_step_ref(owner, ev, primary);
}

static uint32_t selection_device_receives_ref(uint32_t primary, uint32_t kind) {
    return kind == WM_DATA_EXT_CONTROL || kind == WM_DATA_WLR_CONTROL ||
           kind == (primary ? WM_DATA_PRIMARY : WM_DATA_WL);
}

uint32_t wmwl_test_selection_device_receives_fallback(uint32_t primary, uint32_t kind) {
    return selection_device_receives_ref(primary, kind);
}

static int mime_matches_ref(const uint8_t *offered, size_t offered_len,
                            const uint8_t *requested, size_t requested_len) {
    if (offered == NULL || requested == NULL) return 0;
    size_t ol = 0;
    while (ol < offered_len && offered[ol] != ';') ol++;
    size_t rl = 0;
    while (rl < requested_len && requested[rl] != ';') rl++;
    if (ol != rl) return 0;
    for (size_t i = 0; i < ol; i++) {
        if (offered[i] != requested[i]) return 0;
    }
    return 1;
}

int32_t wmwl_test_selection_mime_match_fallback(const uint8_t *offered, size_t offered_len,
                                                const uint8_t *requested, size_t requested_len) {
    return mime_matches_ref(offered, offered_len, requested, requested_len);
}

static uint64_t dnd_focus_step_ref(uint32_t current, uint32_t target) {
    uint32_t next = target;
    uint32_t acts = DND_ACT_NONE;
    if (current == target) {
        next = current;
        acts = current != 0u ? DND_ACT_MOTION : DND_ACT_NONE;
    } else {
        if (current != 0u) acts |= DND_ACT_LEAVE;
        if (target != 0u) acts |= DND_ACT_ENTER;
    }
    return (uint64_t)next | ((uint64_t)acts << 32u);
}

uint64_t wmwl_test_dnd_focus_step_fallback(uint32_t current, uint32_t target) {
    return dnd_focus_step_ref(current, target);
}

static uint32_t dnd_drop_actions_ref(uint32_t has_target, uint32_t has_source) {
    uint32_t flags = 0u;
    if (has_target != 0u) flags |= DND_DROP_SEND_DROP | DND_DROP_LEAVE;
    if (has_source != 0u) {
        if (has_target != 0u) {
            flags |= DND_DROP_PERFORMED | DND_DROP_FINISHED;
        } else {
            flags |= DND_DROP_CANCELLED;
        }
    }
    return flags;
}

uint32_t wmwl_test_dnd_drop_step_fallback(uint32_t has_target, uint32_t has_source) {
    return dnd_drop_actions_ref(has_target, has_source);
}
