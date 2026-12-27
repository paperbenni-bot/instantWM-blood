/*
 * wayland_hostwin.c - parent (outer compositor) window side: registry, seat, pointer/keyboard, EGL host surface, cursor.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"
#include <drm_fourcc.h>

#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "tablet-v2-client-protocol.h"

/* Event-ring motion coalescing policy (backend/wayland_core_policy.blood). */
extern uint32_t wmwl_core_event_last_index(uint32_t head, uint32_t cap);
extern uint32_t wmwl_core_event_coalesces(uint32_t last_kind, uint32_t new_kind);

/* ------------------------------------------------------------------------- */
/* Extra protocol globals                                                     */
/* ------------------------------------------------------------------------- */
/*
 * Protocol surface that toolkits (foot, GTK, Qt) probe for and warn about
 * when absent. Each global is a small server-side implementation:
 *
 * - xdg-decoration-unstable-v1: decoration negotiation. The WM draws its own
 *   borders (no SSD), so every request is answered with CLIENT_SIDE.
 * - xdg-activation-v1: activation tokens. A committed token is remembered
 *   with its target surface; `activate` turns it into a NetActiveWindow event
 *   for the WM, which decides whether to focus.
 * - cursor-shape-v1: shape names mapped onto this host's small cursor set
 *   (arrow/crosshair/move/hand/v-arrows/h-arrows).
 * - fractional-scale-v1: preferred_scale = output scale * 120 (the protocol's
 *   fixed-point unit), refreshed when the parent output scale changes.
 * - text-input-v3 + input-method-v2: real enable/commit state machine and
 *   input-method flow (wayland_text_input.c); popup surfaces get role and
 *   text_input_rectangle but are not composited/positioned yet.
 * - xdg-toplevel-icon-v1: accepted (icon name/buffers) but icons are not
 *   displayed anywhere yet.
 *
 * The Rust original gets these from Smithay delegates
 * (src/backend/wayland/compositor/state.rs): XdgDecorationState (answered by
 * xdg_shell.rs::apply_xdg_decoration_mode), XdgActivationState
 * (XdgActivationHandler in xdg_shell.rs), CursorShapeManagerState,
 * FractionalScaleManagerState (handlers.rs) and TextInputManagerState
 * (TextInputActivation). xdg-toplevel-icon has no Rust counterpart yet.
 */

/* Defined below (parent-side cursor image update). */
void host_ensure_cursor(WmwlHost *h);

/* Render geometry helpers (wayland_core.c). */
void wmwl_output_raw_to_logical(const WmwlHost *h, double rx, double ry,
                                double *lx, double *ly);

/* ------------------------------------------------------------------------- */
/* Blood hostwin policy (backend/hostwin_policy.blood)                        */
/* ------------------------------------------------------------------------- */
/* Keep these enums/constants in sync with hostwin_policy.blood. The C side
 * keeps live wl_* objects, lists, XKB/EGL state and all wire sends; Blood
 * owns the routing/scale/style/eligibility decisions. */

typedef struct HostWinSizePlanC {
    int32_t width;
    int32_t height;
    uint32_t changed;
} HostWinSizePlanC;

typedef struct HostCursorStylePlanC {
    uint32_t theme_kind;
    int32_t size;
} HostCursorStylePlanC;

_Static_assert(sizeof(HostWinSizePlanC) == 12u, "HostWinSizePlan layout");
_Static_assert(sizeof(HostCursorStylePlanC) == 8u, "HostCursorStylePlan layout");
_Static_assert(WM_MAX_OUTPUT_SCALE == 1024, "hostwin max scale constant");

extern uint32_t wmwl_hostwin_scale_valid(int32_t factor);
extern uint64_t wmwl_hostwin_scale_admit(uint32_t has_surface, uint32_t seen,
                                         uint32_t entered, int32_t scale,
                                         int32_t factor);
extern uint64_t wmwl_hostwin_scale_commit(int32_t current_milli, int32_t factor);
extern void wmwl_hostwin_size_plan(int32_t current_w, int32_t current_h,
                                   int32_t want_w, int32_t want_h,
                                   HostWinSizePlanC *out);
extern uint32_t wmwl_hostwin_close_step(uint32_t closed);
extern uint32_t wmwl_hostwin_window_protocol(uint32_t host_present,
                                             uint32_t win_nonzero,
                                             uint32_t xwl_match,
                                             uint32_t surface_match,
                                             uint32_t surface_toplevel);
extern uint32_t wmwl_hostwin_seat_plan(uint32_t caps, uint32_t has_keyboard,
                                       uint32_t has_pointer, uint32_t has_touch);
extern uint32_t wmwl_hostwin_key_pre_route(uint32_t flags);
extern uint32_t wmwl_hostwin_key_post_route(uint32_t key_policy, uint32_t reserve_ok);
extern uint32_t wmwl_hostwin_shortcut_repeat_ready(uint32_t flags);
extern uint32_t wmwl_hostwin_shortcut_repeat_action(uint32_t ready, uint32_t reserve_ok);
extern uint32_t wmwl_hostwin_pointer_motion_route(uint32_t flags);
extern uint32_t wmwl_hostwin_pointer_button_route(uint32_t flags);
extern void wmwl_hostwin_cursor_config_style(uint32_t primary_theme, int32_t primary_size,
                                             uint32_t fallback_theme, int32_t fallback_size,
                                             HostCursorStylePlanC *out);
extern void wmwl_hostwin_cursor_effective_style(uint32_t primary_theme, int32_t primary_size,
                                                uint32_t fallback_theme, int32_t fallback_size,
                                                HostCursorStylePlanC *out);
extern uint32_t wmwl_hostwin_cursor_cache_matches(uint32_t valid, uint32_t img_kind,
                                                  uint32_t kind, uint32_t img_shape,
                                                  uint32_t shape, int32_t img_size,
                                                  int32_t size, uint32_t theme_same);
extern uint32_t wmwl_hostwin_cursor_export_supported(uint32_t kind, int32_t width,
                                                     int32_t height, uint32_t has_pool,
                                                     uint32_t has_pool_data, uint32_t format,
                                                     int32_t stride, int64_t pool_size,
                                                     int32_t offset, uint32_t has_host,
                                                     uint32_t modifier_invalid,
                                                     uint32_t format_supported,
                                                     uint32_t dmabuf_supported);

#define HOSTWIN_KEY_IN_HAS_XKB 1u
#define HOSTWIN_KEY_IN_PRESSED 2u
#define HOSTWIN_KEY_IN_ESCAPE 4u
#define HOSTWIN_KEY_IN_IM_GRAB 8u
#define HOSTWIN_KEY_IN_SESSION_LOCK 16u
#define HOSTWIN_KEY_IN_POPUP_GRAB 32u
#define HOSTWIN_KEY_IN_SHORTCUTS_INHIBITED 64u
#define HOSTWIN_KEY_IN_LAYER_EXCLUSIVE 128u
#define HOSTWIN_KEY_PRE_IM_GRAB 1u
#define HOSTWIN_KEY_PRE_SEND_FOCUS 2u
#define HOSTWIN_KEY_PRE_POPUP_DISMISS 4u
#define HOSTWIN_KEY_PRE_DROP 8u
#define HOSTWIN_KEY_PRE_RESERVE 16u
#define HOSTWIN_KEY_POST_DROP 1u
#define HOSTWIN_KEY_POST_PUBLISH 2u
#define HOSTWIN_KEY_POST_DEFER 4u
#define HOSTWIN_KEY_POST_FORWARD 8u

#define HOSTWIN_REPEAT_IN_CODE 1u
#define HOSTWIN_REPEAT_IN_KEY_POLICY 2u
#define HOSTWIN_REPEAT_IN_HAS_XKB 4u
#define HOSTWIN_REPEAT_IN_REPEAT_RATE 8u
#define HOSTWIN_REPEAT_IN_SESSION_LOCK 16u
#define HOSTWIN_REPEAT_IN_POPUP_GRAB 32u
#define HOSTWIN_REPEAT_IN_IM_GRAB 64u
#define HOSTWIN_REPEAT_IN_LAYER_EXCLUSIVE 128u
#define HOSTWIN_REPEAT_IN_SHORTCUTS_INHIBITED 256u
#define HOSTWIN_REPEAT_IN_MODS_MATCH 512u
#define HOSTWIN_REPEAT_IN_KEYSYM_MATCH 1024u
#define HOSTWIN_REPEAT_ACT_CANCEL 1u
#define HOSTWIN_REPEAT_ACT_REQUEUE 2u
#define HOSTWIN_REPEAT_ACT_DEFER 4u

#define HOSTWIN_MOTION_IN_LOCKED 1u
#define HOSTWIN_MOTION_IN_SESSION_LOCK 2u
#define HOSTWIN_MOTION_IN_QUEUE_EMPTY 4u
#define HOSTWIN_MOTION_IN_LAST_MOTION 8u
#define HOSTWIN_MOTION_IN_CURSOR_PRESENTED 16u
#define HOSTWIN_MOTION_IN_DRAG_ACTIVE 32u
#define HOSTWIN_MOTION_IN_HOVER_NONZERO 64u
#define HOSTWIN_MOTION_IN_WIN_NONZERO 128u
#define HOSTWIN_MOTION_IN_WIN_CHANGED 256u
#define HOSTWIN_MOTION_ACT_UPDATE_POINTER 1u
#define HOSTWIN_MOTION_ACT_IMAGE 2u
#define HOSTWIN_MOTION_ACT_IDLE 4u
#define HOSTWIN_MOTION_ACT_PUSH_MOTION 8u
#define HOSTWIN_MOTION_ACT_COALESCE_MOTION 16u
#define HOSTWIN_MOTION_ACT_LEAVE 32u
#define HOSTWIN_MOTION_ACT_ENTER 64u
#define HOSTWIN_MOTION_ACT_UPDATE_HOVER 128u
#define HOSTWIN_MOTION_ACT_FOCUS_MOVE 256u
#define HOSTWIN_MOTION_ACT_MARK_DIRTY 512u
#define HOSTWIN_MOTION_ACT_RELATIVE 1024u
#define HOSTWIN_MOTION_ACT_DRAG 2048u

#define HOSTWIN_BUTTON_IN_PRESSED 1u
#define HOSTWIN_BUTTON_IN_DRAG_ACTIVE 2u
#define HOSTWIN_BUTTON_IN_POPUP_GRAB 4u
#define HOSTWIN_BUTTON_IN_WITHIN_GRAB 8u
#define HOSTWIN_BUTTON_IN_SESSION_LOCK 16u
#define HOSTWIN_BUTTON_ACT_IDLE 1u
#define HOSTWIN_BUTTON_ACT_DRAG_DROP 2u
#define HOSTWIN_BUTTON_ACT_POPUP_DISMISS 4u
#define HOSTWIN_BUTTON_ACT_POINTER_SEND 8u
#define HOSTWIN_BUTTON_ACT_WM_EVENT 16u

#define HOSTWIN_SEAT_CAP_POINTER 1u
#define HOSTWIN_SEAT_CAP_KEYBOARD 2u
#define HOSTWIN_SEAT_CAP_TOUCH 4u
#define HOSTWIN_SEAT_ACT_TOUCH 1u
#define HOSTWIN_SEAT_ACT_CREATE_KEYBOARD 2u
#define HOSTWIN_SEAT_ACT_CREATE_POINTER 4u
#define HOSTWIN_SEAT_ACT_CREATE_TOUCH 8u
#define HOSTWIN_SEAT_ACT_UPDATE_SEAT 16u
#define HOSTWIN_SEAT_ACT_ATTACH_GESTURES 32u
#define HOSTWIN_SEAT_ACT_ATTACH_TABLET 64u

#define HOSTWIN_CURSOR_THEME_PRIMARY 1u
#define HOSTWIN_CURSOR_THEME_FALLBACK 2u

/* ------------------------------------------------------------------------- */
/* Parent (host window) side                                                  */
/* ------------------------------------------------------------------------- */

static void host_pump_once(WmwlHost *h, int timeout_ms) {
    if (h->host_display == NULL) return;
    wl_display_flush(h->host_display);
    if (wl_display_prepare_read(h->host_display) == 0) {
        struct pollfd pfd = { wl_display_get_fd(h->host_display), POLLIN, 0 };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr > 0) {
            wl_display_read_events(h->host_display);
            wl_display_dispatch_pending(h->host_display);
        } else {
            wl_display_cancel_read(h->host_display);
        }
    } else {
        wl_display_dispatch_pending(h->host_display);
    }
}

/* Defined with the parent input listeners below; installed at bind time. */
static const struct wl_seat_listener host_seat_listener;
static const struct wl_output_listener host_output_listener;

static void parent_output_destroy(WmwlParentOutput *output) {
    wl_list_remove(&output->link);
    wl_output_destroy(output->proxy);
    free(output);
}

void host_outputs_disconnect(WmwlHost *h) {
    WmwlParentOutput *output, *tmp;
    wl_list_for_each_safe(output, tmp, &h->host_outputs, link)
        parent_output_destroy(output);
}

static void host_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                 const char *iface, uint32_t version) {
    WmwlHost *h = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        h->host_compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        h->host_xdg_wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 2 ? version : 2);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        h->host_shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        /* wl_seat v9 carries wl_pointer v9: axis_source wheel_tilt (v6),
         * axis_value120 high-resolution scroll (v8) and
         * axis_relative_direction (v9). Bind as high as the parent offers. */
        h->host_seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 9 ? version : 9);
        /* The parent sends wl_seat.capabilities right after the bind. Install
         * the listener NOW: an event dispatched without an implementation is
         * dropped by libwayland and never replayed, which would leave the
         * nested session with no pointer and no keyboard at all. */
        wl_seat_add_listener(h->host_seat, &host_seat_listener, h);
    } else if (strcmp(iface, zwp_pointer_gestures_v1_interface.name) == 0) {
        gestures_host_global(h, reg, name, version, h->host_pointer);
    } else if (strcmp(iface, zwp_tablet_manager_v2_interface.name) == 0) {
        tablet_host_global(h, reg, name, version);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        WmwlParentOutput *output = calloc(1, sizeof *output);
        if (!output) return;
        output->host = h;
        output->name = name;
        output->scale = 1;
        output->proxy = wl_registry_bind(reg, name, &wl_output_interface, version < 2 ? version : 2);
        if (!output->proxy) { free(output); return; }
        wl_list_insert(h->host_outputs.prev, &output->link);
        wl_output_add_listener(output->proxy, &host_output_listener, output);
    }
}

static void host_registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)reg;
    WmwlHost *h = data;
    WmwlParentOutput *output;
    wl_list_for_each(output, &h->host_outputs, link) {
        if (output->name != name) continue;
        parent_output_destroy(output);
        host_refresh_scale(h);
        return;
    }
}

static const struct wl_registry_listener host_registry_listener = {
    .global = host_registry_global,
    .global_remove = host_registry_global_remove,
};

static void cursor_put(uint32_t *px, int sz, int x, int y, uint32_t color) {
    if (x >= 0 && x < sz && y >= 0 && y < sz) px[y * sz + x] = color;
}

static void cursor_line(uint32_t *px, int sz, int x0, int y0, int x1, int y1, uint32_t color) {
    int dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int sx = x0 < x1 ? 1 : -1;
    int sy = y0 < y1 ? 1 : -1;
    int err = dx - dy;
    for (;;) {
        cursor_put(px, sz, x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx) { err += dx; y0 += sy; }
    }
}

/* Paint the built-in fallback cursor set. The shapes mirror the WM cursor
 * vocabulary (CURSOR_* in runtime/backend.blood): 0 arrow, 1 crosshair,
 * 2 move/fleur, 3 hand, 4 vertical double arrow, 5 horizontal double arrow,
 * 6 grabbing, 7..10 side arrows (N,S,E,W), 11..14 corner arrows (NW,NE,SE,SW).
 * Every directional shape has a distinct bitmap so a theme-less session still
 * shows nine distinct hover cursors around a floating window. */
static void make_cursor_pixels(uint32_t *px, int sz, uint32_t shape) {
    for (int i = 0; i < sz * sz; i++) px[i] = 0;
    uint32_t fg = 0xFFFFFFFFu, outline = 0xFF000000u;
    int c = sz / 2;
    if (shape == 1u) { /* crosshair */
        for (int i = 2; i < sz - 2; i++) { px[c * sz + i] = outline; px[i * sz + c] = outline; }
        for (int i = 3; i < sz - 3; i++) { px[c * sz + i] = fg; px[i * sz + c] = fg; }
        return;
    }
    if (shape == 2u || shape == 4u || shape == 5u) { /* fleur / v / h double arrows */
        for (int i = 1; i < sz - 1; i++) { px[c * sz + i] = fg; px[i * sz + c] = fg; }
        for (int i = 0; i < 5; i++) {
            if (shape != 5u) { px[(c - i) * sz + c - 4 + i] = fg; px[(c - i) * sz + c + 4 - i] = fg; }
            if (shape != 4u) { px[(c - 4 + i) * sz + c - i] = fg; px[(c + 4 - i) * sz + c - i] = fg; }
        }
        return;
    }
    if (shape == 3u) { /* pointing hand */
        cursor_line(px, sz, c, 2, c, sz - 6, outline);
        cursor_line(px, sz, c - 1, 3, c - 1, sz - 7, fg);
        cursor_line(px, sz, c, sz - 6, c + 3, sz - 5, outline);
        cursor_line(px, sz, c - 3, sz - 7, c + 3, sz - 7, outline);
        cursor_line(px, sz, c - 3, sz - 6, c + 3, sz - 6, fg);
        cursor_line(px, sz, c - 2, sz - 4, c + 2, sz - 4, fg);
        return;
    }
    if (shape == 6u) { /* closed hand / grabbing */
        for (int y = sz - 10; y <= sz - 4; y++) {
            for (int x = c - 4; x <= c + 4; x++) {
                px[y * sz + x] = (y == sz - 10 || y == sz - 4 || x == c - 4 || x == c + 4) ? outline : fg;
            }
        }
        for (int i = 0; i < 3; i++) {
            cursor_line(px, sz, c - 3 + i * 3, sz - 9, c - 3 + i * 3, sz - 4, outline);
        }
        return;
    }
    if (shape >= 7u && shape <= 10u) { /* one-sided side arrows: N, S, E, W */
        int a = 2, b = sz - 3, d = 5;
        if (shape == 7u) { /* N */
            cursor_line(px, sz, c, b, c, a, fg);
            cursor_line(px, sz, c, a, c - d, a + d, fg);
            cursor_line(px, sz, c, a, c + d, a + d, fg);
        } else if (shape == 8u) { /* S */
            cursor_line(px, sz, c, a, c, b, fg);
            cursor_line(px, sz, c, b, c - d, b - d, fg);
            cursor_line(px, sz, c, b, c + d, b - d, fg);
        } else if (shape == 9u) { /* E */
            cursor_line(px, sz, a, c, b, c, fg);
            cursor_line(px, sz, b, c, b - d, c - d, fg);
            cursor_line(px, sz, b, c, b - d, c + d, fg);
        } else { /* W */
            cursor_line(px, sz, b, c, a, c, fg);
            cursor_line(px, sz, a, c, a + d, c - d, fg);
            cursor_line(px, sz, a, c, a + d, c + d, fg);
        }
        return;
    }
    if (shape >= 11u && shape <= 14u) { /* corner arrows: NW, NE, SE, SW */
        int a = 2, b = sz - 3, d = 5;
        if (shape == 11u) { /* NW */
            cursor_line(px, sz, b, b, a, a, fg);
            cursor_line(px, sz, a, a, a + d, a, fg);
            cursor_line(px, sz, a, a, a, a + d, fg);
        } else if (shape == 12u) { /* NE */
            cursor_line(px, sz, a, b, b, a, fg);
            cursor_line(px, sz, b, a, b - d, a, fg);
            cursor_line(px, sz, b, a, b, a + d, fg);
        } else if (shape == 13u) { /* SE */
            cursor_line(px, sz, a, a, b, b, fg);
            cursor_line(px, sz, b, b, b - d, b, fg);
            cursor_line(px, sz, b, b, b, b - d, fg);
        } else { /* SW */
            cursor_line(px, sz, b, a, a, b, fg);
            cursor_line(px, sz, a, b, a + d, b, fg);
            cursor_line(px, sz, a, b, a, b - d, fg);
        }
        return;
    }
    /* default arrow */
    for (int y = 0; y < sz - 2; y++) {
        int width = y / 2 + 1;
        for (int x = 0; x < width && x < sz; x++) px[y * sz + x] = (x == 0 || x == width - 1) ? outline : fg;
    }
}

/* Test hook (wayland_tests.blood): paint the fallback cursor bitmap for
 * `shape` into `out` (16x16 RGBA words). Returns 1 when written. */
int32_t wmwl_test_cursor_pixels(uint32_t shape, uint32_t *out, size_t out_len) {
    if (out == NULL || out_len < 256u) return 0;
    make_cursor_pixels(out, 16, shape);
    return 1;
}

/* Built-in fallback cursor bitmap as RGBA8 (16x16), used by the image-copy
 * capture pointer-cursor session when no theme image is readable. */
int32_t host_cursor_bitmap_rgba(WmwlHost *h, uint8_t *out, size_t cap) {
    if (h == NULL || out == NULL || cap < 16u * 16u * 4u) return 0;
    uint32_t px[256];
    make_cursor_pixels(px, 16, h->cursor_shape);
    for (int i = 0; i < 256; i++) {
        uint32_t argb = px[i];
        out[i * 4 + 0] = (uint8_t)((argb >> 16) & 0xFFu);
        out[i * 4 + 1] = (uint8_t)((argb >> 8) & 0xFFu);
        out[i * 4 + 2] = (uint8_t)(argb & 0xFFu);
        out[i * 4 + 3] = (uint8_t)((argb >> 24) & 0xFFu);
    }
    return 1;
}

/* --- xcursor theme image reader ------------------------------------------ *
 * libwayland-cursor keeps the shm mapping private, so the capture path reads
 * the same xcursor file directly (Xcur header/TOC/image chunks) and caches
 * the decoded RGBA pixels alongside the host cursor. The selection rule
 * matches libXcursor: pick the smallest nominal size >= requested, or the
 * largest when none is big enough. */

#define XCUR_MAGIC 0x72756358u
#define XCUR_IMAGE_TYPE 0xfffd0002u
#define XCUR_MAX_FILE (4u * 1024u * 1024u)
#define XCUR_MAX_DIM 256
#define XCUR_THEME_MAX 8
#define XCUR_ROOT_MAX 16

static uint32_t xcur_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

/* Parse one Xcursor file. When match_w/h/hot are non-zero, prefer the chunk
 * whose image matches the wl_cursor_image libwayland-cursor picked. */
static int xcursor_parse_file(const char *path, int32_t want_size,
                              int32_t match_w, int32_t match_h,
                              int32_t match_hx, int32_t match_hy,
                              uint8_t **out_rgba, int32_t *out_w, int32_t *out_h,
                              int32_t *out_hx, int32_t *out_hy, int32_t *out_subtype) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 16 || (uint64_t)st.st_size > XCUR_MAX_FILE) {
        close(fd);
        return 0;
    }
    size_t size = (size_t)st.st_size;
    uint8_t *data = malloc(size);
    if (data == NULL) { close(fd); return 0; }
    size_t got = 0;
    while (got < size) {
        ssize_t n = read(fd, data + got, size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got != size) { free(data); return 0; }
    if (xcur_u32(data) != XCUR_MAGIC) { free(data); return 0; }
    uint32_t header_len = xcur_u32(data + 4);
    uint32_t ntoc = xcur_u32(data + 12);
    if (header_len < 16u || header_len > size || ntoc > 4096u
        || (uint64_t)header_len + (uint64_t)ntoc * 12u > size) {
        free(data);
        return 0;
    }
    uint32_t target_subtype = 0;
    uint32_t best_ge = 0, largest = 0;
    for (uint32_t i = 0; i < ntoc; i++) {
        const uint8_t *e = data + header_len + (size_t)i * 12u;
        if (xcur_u32(e) != XCUR_IMAGE_TYPE) continue;
        uint32_t sub = xcur_u32(e + 4);
        if (sub == 0u) continue;
        if (sub >= (uint32_t)want_size) {
            if (best_ge == 0u || sub < best_ge) best_ge = sub;
        }
        if (sub > largest) largest = sub;
    }
    target_subtype = best_ge != 0u ? best_ge : largest;
    int chosen = -1;
    uint32_t chosen_w = 0, chosen_h = 0, chosen_hx = 0, chosen_hy = 0;
    size_t chosen_data = 0;
    int exact = 0;
    for (uint32_t i = 0; i < ntoc; i++) {
        const uint8_t *e = data + header_len + (size_t)i * 12u;
        if (xcur_u32(e) != XCUR_IMAGE_TYPE) continue;
        uint32_t sub = xcur_u32(e + 4);
        uint32_t pos = xcur_u32(e + 8);
        if (pos > size || (size_t)size - pos < 36u) continue;
        uint32_t chunk_hdr = xcur_u32(data + pos);
        uint32_t ctype = xcur_u32(data + pos + 4);
        uint32_t csub = xcur_u32(data + pos + 8);
        if (ctype != XCUR_IMAGE_TYPE || chunk_hdr < 36u || pos + chunk_hdr > size) continue;
        uint32_t w = xcur_u32(data + pos + 16);
        uint32_t h = xcur_u32(data + pos + 20);
        uint32_t hx = xcur_u32(data + pos + 24);
        uint32_t hy = xcur_u32(data + pos + 28);
        if (w == 0u || h == 0u || w > XCUR_MAX_DIM || h > XCUR_MAX_DIM) continue;
        if (hx >= w) hx = w - 1u;
        if (hy >= h) hy = h - 1u;
        size_t data_off = (size_t)pos + chunk_hdr;
        uint64_t need = (uint64_t)w * (uint64_t)h * 4u;
        if (data_off > size || need > (uint64_t)(size - data_off)) continue;
        int is_exact = match_w > 0 && (int32_t)w == match_w && (int32_t)h == match_h
                    && (int32_t)hx == match_hx && (int32_t)hy == match_hy;
        int sub_ok = (target_subtype == 0u) || sub == target_subtype || csub == target_subtype;
        if (match_w > 0 && is_exact) {
            chosen = (int)i; chosen_w = w; chosen_h = h; chosen_hx = hx; chosen_hy = hy;
            chosen_data = data_off; exact = 1; break;
        }
        if (!sub_ok) continue;
        if (chosen < 0) {
            chosen = (int)i; chosen_w = w; chosen_h = h; chosen_hx = hx; chosen_hy = hy;
            chosen_data = data_off;
        }
    }
    if (chosen < 0 || (match_w > 0 && !exact)) {
        free(data);
        return 0;
    }
    size_t len = (size_t)chosen_w * (size_t)chosen_h * 4u;
    uint8_t *rgba = malloc(len);
    if (rgba == NULL) { free(data); return 0; }
    const uint8_t *src = data + chosen_data;
    for (size_t i = 0; i < (size_t)chosen_w * (size_t)chosen_h; i++) {
        /* Xcursor pixels are little-endian ARGB words: B,G,R,A in memory. */
        rgba[i * 4 + 0] = src[i * 4 + 2];
        rgba[i * 4 + 1] = src[i * 4 + 1];
        rgba[i * 4 + 2] = src[i * 4 + 0];
        rgba[i * 4 + 3] = src[i * 4 + 3];
    }
    free(data);
    *out_rgba = rgba;
    *out_w = (int32_t)chosen_w;
    *out_h = (int32_t)chosen_h;
    *out_hx = (int32_t)chosen_hx;
    *out_hy = (int32_t)chosen_hy;
    if (out_subtype != NULL) *out_subtype = (int32_t)target_subtype;
    return 1;
}

static int xcursor_root_list(char roots[][256], int max) {
    int n = 0;
    const char *env = getenv("XCURSOR_PATH");
    if (env != NULL && env[0] != 0) {
        const char *p = env;
        while (*p != 0 && n < max) {
            const char *colon = strchr(p, ':');
            size_t len = colon != NULL ? (size_t)(colon - p) : strlen(p);
            if (len > 0 && len < 255u) {
                memcpy(roots[n], p, len);
                roots[n][len] = 0;
                n++;
            }
            if (colon == NULL) break;
            p = colon + 1;
        }
        if (n > 0) return n;
    }
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg != NULL && xdg[0] != 0 && n < max)
        snprintf(roots[n++], 256, "%s/icons", xdg);
    if (home != NULL && home[0] != 0) {
        if (n < max) snprintf(roots[n++], 256, "%s/.icons", home);
        if (n < max) snprintf(roots[n++], 256, "%s/.local/share/icons", home);
    }
    static const char *const defaults[] = {
        "/usr/local/share/icons", "/usr/share/icons", "/usr/share/pixmaps",
    };
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0] && n < max; i++)
        snprintf(roots[n++], 256, "%s", defaults[i]);
    return n;
}

static void xcursor_add_theme(char themes[][64], int *count, int max, const char *name) {
    if (name == NULL || name[0] == 0 || *count >= max) return;
    for (int i = 0; i < *count; i++) {
        if (strcmp(themes[i], name) == 0) return;
    }
    snprintf(themes[*count], 64, "%s", name);
    (*count)++;
}

static void xcursor_add_inherits(char themes[][64], int *count, int max,
                                 const char *root, const char *theme) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s/index.theme", root, theme);
    FILE *f = fopen(path, "r");
    if (f == NULL) return;
    char line[512];
    while (fgets(line, sizeof line, f) != NULL) {
        if (strncmp(line, "Inherits=", 9) != 0) continue;
        char *v = line + 9;
        char *nl = strpbrk(v, "\r\n");
        if (nl != NULL) *nl = 0;
        char *save = NULL;
        char *tok = strtok_r(v, ",", &save);
        while (tok != NULL) {
            while (*tok == ' ' || *tok == '\t') tok++;
            xcursor_add_theme(themes, count, max, tok);
            tok = strtok_r(NULL, ",", &save);
        }
        break;
    }
    fclose(f);
}

static void xcursor_build_themes(char themes[][64], int *count, int max, const char *wanted) {
    *count = 0;
    xcursor_add_theme(themes, count, max, wanted);
    for (int pass = 0; pass < 2; pass++) {
        char roots[XCUR_ROOT_MAX][256];
        int nr = xcursor_root_list(roots, XCUR_ROOT_MAX);
        int existing = *count;
        for (int t = 0; t < existing && *count < max; t++) {
            for (int r = 0; r < nr; r++) xcursor_add_inherits(themes, count, max, roots[r], themes[t]);
        }
        if (pass == 0) xcursor_add_theme(themes, count, max, "default");
    }
}

static int xcursor_lookup(const char *wanted_theme, int32_t size, const char *alias,
                          int32_t match_w, int32_t match_h, int32_t match_hx, int32_t match_hy,
                          uint8_t **out_rgba, int32_t *out_w, int32_t *out_h,
                          int32_t *out_hx, int32_t *out_hy) {
    char roots[XCUR_ROOT_MAX][256];
    int nr = xcursor_root_list(roots, XCUR_ROOT_MAX);
    char themes[XCUR_THEME_MAX][64];
    int nt = 0;
    xcursor_build_themes(themes, &nt, XCUR_THEME_MAX, wanted_theme);
    for (int t = 0; t < nt; t++) {
        for (int r = 0; r < nr; r++) {
            char path[768];
            snprintf(path, sizeof path, "%s/%s/cursors/%s", roots[r], themes[t], alias);
            if (xcursor_parse_file(path, size, match_w, match_h, match_hx, match_hy,
                                   out_rgba, out_w, out_h, out_hx, out_hy, NULL))
                return 1;
        }
    }
    return 0;
}

static void cursor_cache_store(WmwlHost *h, int32_t w, int32_t ht, int32_t hx, int32_t hy,
                               uint8_t *rgba, int from_theme) {
    free(h->cursor_img_rgba);
    h->cursor_img_rgba = rgba;
    h->cursor_texture_valid = 0;
    h->cursor_img_w = w;
    h->cursor_img_h = ht;
    h->cursor_img_hot_x = hx;
    h->cursor_img_hot_y = hy;
    h->cursor_img_valid = rgba != NULL;
    h->cursor_img_from_theme = from_theme;
}

static void cursor_effective_style(WmwlHost *h, char *theme, size_t cap, int32_t *size) {
    const char *env_name = getenv("XCURSOR_THEME");
    int32_t env_size = 0;
    const char *env_sz = getenv("XCURSOR_SIZE");
    if (env_sz != NULL) {
        int parsed = atoi(env_sz);
        if (parsed > 0) env_size = parsed;
    }
    HostCursorStylePlanC style;
    wmwl_hostwin_cursor_effective_style(
        h->cursor_theme_name[0] != 0 ? 1u : 0u, h->cursor_theme_size,
        (env_name != NULL && env_name[0] != 0) ? 1u : 0u, env_size, &style);
    if (style.theme_kind == HOSTWIN_CURSOR_THEME_PRIMARY && h->cursor_theme_name[0] != 0)
        snprintf(theme, cap, "%s", h->cursor_theme_name);
    else if (style.theme_kind == HOSTWIN_CURSOR_THEME_FALLBACK &&
             env_name != NULL && env_name[0] != 0)
        snprintf(theme, cap, "%s", env_name);
    else
        snprintf(theme, cap, "%s", "Adwaita");
    *size = style.size;
}

static void host_cursor_cache_refresh(WmwlHost *h) {
    if (h == NULL) return;
    char theme[64];
    int32_t size = 24;
    cursor_effective_style(h, theme, sizeof theme, &size);
    if (wmwl_hostwin_cursor_cache_matches(
            h->cursor_img_valid != 0 ? 1u : 0u, h->cursor_img_kind, h->cursor_kind,
            h->cursor_img_shape, h->cursor_shape, h->cursor_img_size, size,
            strcmp(h->cursor_img_theme, theme) == 0 ? 1u : 0u) != 0u)
        return;
    uint8_t *rgba = NULL;
    int32_t w = 0, ht = 0, hx = 0, hy = 0;
    int found = 0;
    if (g_wmwl_cursor_name != NULL) {
        char alias[64];
        for (uint32_t i = 0; ; i++) {
            int32_t n = g_wmwl_cursor_name(h->cursor_kind, i, (uint8_t *)alias, sizeof alias - 1u);
            if (n <= 0) break;
            alias[n < (int32_t)sizeof alias ? n : (int32_t)sizeof alias - 1] = 0;
            if (xcursor_lookup(theme, size, alias, 0, 0, 0, 0, &rgba, &w, &ht, &hx, &hy)) {
                found = 1;
                break;
            }
        }
    }
    if (!found) {
        int32_t sz = 16;
        rgba = malloc((size_t)sz * (size_t)sz * 4u);
        if (rgba != NULL) {
            uint32_t px[256];
            make_cursor_pixels(px, sz, h->cursor_shape);
            for (int i = 0; i < sz * sz; i++) {
                uint32_t argb = px[i];
                rgba[i * 4 + 0] = (uint8_t)((argb >> 16) & 0xFFu);
                rgba[i * 4 + 1] = (uint8_t)((argb >> 8) & 0xFFu);
                rgba[i * 4 + 2] = (uint8_t)(argb & 0xFFu);
                rgba[i * 4 + 3] = (uint8_t)((argb >> 24) & 0xFFu);
            }
            w = ht = sz;
            hx = hy = 0;
        }
    }
    cursor_cache_store(h, w, ht, hx, hy, rgba, found);
    h->cursor_img_kind = h->cursor_kind;
    h->cursor_img_shape = h->cursor_shape;
    h->cursor_img_size = size;
    snprintf(h->cursor_img_theme, sizeof h->cursor_img_theme, "%s", theme);
}

/* Whether a client cursor buffer can be exported as an RGBA capture image
 * (shm ARGB/XRGB, single-pixel and importable dmabuf buffers). */
static int client_cursor_export_supported(WmwlHost *h, WmwlBuffer *b) {
    if (b == NULL) return 0;
    uint32_t format_ok = 0u;
    uint32_t modifier_ok = 0u;
    uint32_t modifier_invalid = 0u;
    if (b->kind == WM_BUF_DMABUF) {
        modifier_invalid = b->modifier == DRM_FORMAT_MOD_INVALID ? 1u : 0u;
        if (h != NULL) {
            format_ok = dmabuf_format_supported(h, b->format) ? 1u : 0u;
            modifier_ok = dmabuf_supported(h, b->format, b->modifier) ? 1u : 0u;
        }
    }
    return (int)wmwl_hostwin_cursor_export_supported(
        (uint32_t)b->kind, b->w, b->h,
        b->pool != NULL ? 1u : 0u,
        (b->pool != NULL && b->pool->data != NULL) ? 1u : 0u,
        b->format, b->stride,
        b->pool != NULL ? (int64_t)b->pool->size : 0,
        b->offset, h != NULL ? 1u : 0u,
        modifier_invalid, format_ok, modifier_ok);
}

/* Read one RGBA pixel (premultiplied) from a client cursor buffer. */
static void client_cursor_buffer_pixel(WmwlBuffer *b, int32_t bx, int32_t by, uint8_t out[4]) {
    if (b->kind == WM_BUF_SOLID) {
        uint32_t c = b->solid_argb;
        uint32_t a = (c >> 24) & 0xFFu;
        uint32_t r = (c >> 16) & 0xFFu;
        uint32_t g = (c >> 8) & 0xFFu;
        uint32_t bl = c & 0xFFu;
        out[0] = (uint8_t)((r * a + 127u) / 255u);
        out[1] = (uint8_t)((g * a + 127u) / 255u);
        out[2] = (uint8_t)((bl * a + 127u) / 255u);
        out[3] = (uint8_t)a;
        return;
    }
    const uint8_t *base = (const uint8_t *)b->pool->data + b->offset;
    const uint8_t *p = base + (size_t)by * (size_t)b->stride + (size_t)bx * 4u;
    out[0] = p[2];
    out[1] = p[1];
    out[2] = p[0];
    out[3] = b->format == WL_SHM_FORMAT_XRGB8888 ? 0xFFu : p[3];
}

/* Sample one logical pixel of a committed client cursor buffer, applying
 * wl_surface.buffer_scale, buffer_transform and viewporter source (same
 * mapping as the scene renderer). Returns premultiplied RGBA. */
static void client_cursor_sampled_pixel(WmwlSurface *s, WmwlBuffer *b,
                                        int32_t lw, int32_t lh,
                                        int32_t x, int32_t y, uint8_t out[4]) {
    int32_t bw = b->w, bh = b->h;
    int32_t Tb = s->buffer_transform >= 0 && s->buffer_transform <= 7
        ? s->buffer_transform : 0;
    int swaps = wmwl_transform_swaps(Tb);
    double tw = (double)(swaps ? bh : bw);
    double th = (double)(swaps ? bw : bh);
    int32_t sc = surface_scale(s);
    if (sc < 1) sc = 1;
    double nx = ((double)x + 0.5) / (double)lw;
    double ny = ((double)y + 0.5) / (double)lh;
    double sx_px, sy_px;
    if (s->vp_src_set) {
        sx_px = (s->vp_src_x + nx * s->vp_src_w) * (double)sc;
        sy_px = (s->vp_src_y + ny * s->vp_src_h) * (double)sc;
    } else {
        sx_px = nx * tw;
        sy_px = ny * th;
    }
    double bx = 0.0, by = 0.0;
    wmwl_transform_point(wmwl_transform_invert(Tb), tw, th,
                         sx_px, sy_px, &bx, &by);
    int32_t ix = (int32_t)bx;
    int32_t iy = (int32_t)by;
    if (ix < 0) ix = 0;
    if (iy < 0) iy = 0;
    if (ix >= bw) ix = bw - 1;
    if (iy >= bh) iy = bh - 1;
    client_cursor_buffer_pixel(b, ix, iy, out);
}

/* Bounding box of the cursor surface tree in main-surface logical
 * coordinates. A NULL-buffer child (and its descendants) is hidden and
 * skipped; an unsupported buffer makes the export fall back. */
static int client_cursor_tree_bounds(WmwlHost *h, WmwlSurface *s, int32_t ox, int32_t oy,
                                     int32_t *min_x, int32_t *min_y,
                                     int32_t *max_x, int32_t *max_y,
                                     int is_root) {
    WmwlBuffer *b = cursor_surface_committed_buffer(s);
    if (b == NULL) return is_root ? 0 : 1;
    if (!client_cursor_export_supported(h, b)) return 0;
    int32_t w = 1, ht = 1;
    cursor_surface_logical_size(s, b, &w, &ht);
    int32_t x1 = layer_clamp_coord((int64_t)ox + (int64_t)w);
    int32_t y1 = layer_clamp_coord((int64_t)oy + (int64_t)ht);
    if (ox < *min_x) *min_x = ox;
    if (oy < *min_y) *min_y = oy;
    if (x1 > *max_x) *max_x = x1;
    if (y1 > *max_y) *max_y = y1;
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) {
        int32_t cx = layer_clamp_coord((int64_t)ox + (int64_t)child->sub_x);
        int32_t cy = layer_clamp_coord((int64_t)oy + (int64_t)child->sub_y);
        if (!client_cursor_tree_bounds(h, child, cx, cy, min_x, min_y, max_x, max_y, 0))
            return 0;
    }
    return 1;
}

/* Whether any visible node of the cursor tree needs the GL readback path. */
static int client_cursor_tree_has_dmabuf(WmwlSurface *s) {
    if (s == NULL) return 0;
    WmwlBuffer *b = cursor_surface_committed_buffer(s);
    if (b == NULL) return 0; /* hidden subtree */
    if (b->kind == WM_BUF_DMABUF) return 1;
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) {
        if (client_cursor_tree_has_dmabuf(child)) return 1;
    }
    return 0;
}

static WmwlSurface *cursor_child_at(WmwlSurface *parent, int index) {
    int i = 0;
    WmwlSurface *child;
    wl_list_for_each(child, &parent->subsurfaces, link_sub) {
        if (i == index) return child;
        i++;
    }
    return NULL;
}

static void client_cursor_draw_node(WmwlSurface *s, int32_t ox, int32_t oy,
                                    int32_t box_x, int32_t box_y,
                                    uint8_t *rgba, int32_t cw, int32_t ch) {
    WmwlBuffer *b = cursor_surface_committed_buffer(s);
    if (b == NULL) return; /* hidden subtree */
    int count = 0;
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) count++;
    int below = s->sub_parent_below;
    if (below < 0) below = 0;
    if (below > count) below = count;
    for (int i = 0; i < below; i++) {
        child = cursor_child_at(s, i);
        if (child != NULL)
            client_cursor_draw_node(child,
                                    layer_clamp_coord((int64_t)ox + child->sub_x),
                                    layer_clamp_coord((int64_t)oy + child->sub_y),
                                    box_x, box_y, rgba, cw, ch);
    }
    int32_t lw = 1, lh = 1;
    cursor_surface_logical_size(s, b, &lw, &lh);
    int32_t dx0 = ox - box_x;
    int32_t dy0 = oy - box_y;
    for (int32_t y = 0; y < lh; y++) {
        int32_t dy = dy0 + y;
        if (dy < 0 || dy >= ch) continue;
        for (int32_t x = 0; x < lw; x++) {
            int32_t dx = dx0 + x;
            if (dx < 0 || dx >= cw) continue;
            uint8_t src[4];
            client_cursor_sampled_pixel(s, b, lw, lh, x, y, src);
            uint8_t *dst = rgba + ((size_t)dy * (size_t)cw + (size_t)dx) * 4u;
            uint32_t a = src[3];
            if (a == 0u) continue;
            if (a == 255u) {
                dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 255u;
                continue;
            }
            uint32_t inv = 255u - a;
            dst[0] = (uint8_t)(src[0] + (dst[0] * inv + 127u) / 255u);
            dst[1] = (uint8_t)(src[1] + (dst[1] * inv + 127u) / 255u);
            dst[2] = (uint8_t)(src[2] + (dst[2] * inv + 127u) / 255u);
            dst[3] = (uint8_t)(a + (dst[3] * inv + 127u) / 255u);
        }
    }
    for (int i = below; i < count; i++) {
        child = cursor_child_at(s, i);
        if (child != NULL)
            client_cursor_draw_node(child,
                                    layer_clamp_coord((int64_t)ox + child->sub_x),
                                    layer_clamp_coord((int64_t)oy + child->sub_y),
                                    box_x, box_y, rgba, cw, ch);
    }
}

/* Export the effective client cursor (when active) as RGBA; returns 1 when
 * the cursor is a client surface tree with a usable committed image. The
 * exported image is the tree's bounding box relative to the main surface,
 * with children composited in their stacking order. */
static int host_cursor_rgba_client(WmwlHost *h, uint8_t *out, size_t cap,
                                   int32_t *width, int32_t *height,
                                   int32_t *hot_x, int32_t *hot_y) {
    WmwlSurface *s = h->client_cursor_surface;
    if (s == NULL) return 0;
    cursor_surface_sync(h, 0);
    WmwlBuffer *b = cursor_surface_committed_buffer(s);
    if (!client_cursor_export_supported(h, b)) return 0;
    int32_t min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    int32_t lw = 1, lh = 1;
    cursor_surface_logical_size(s, b, &lw, &lh);
    max_x = lw;
    max_y = lh;
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) {
        if (!client_cursor_tree_bounds(h, child, child->sub_x, child->sub_y,
                                       &min_x, &min_y, &max_x, &max_y, 0))
            return 0;
    }
    int64_t cw64 = (int64_t)max_x - (int64_t)min_x;
    int64_t ch64 = (int64_t)max_y - (int64_t)min_y;
    if (cw64 <= 0 || ch64 <= 0 || cw64 > WM_MAX_BUFFER_DIM || ch64 > WM_MAX_BUFFER_DIM)
        return 0;
    int32_t cw = (int32_t)cw64, ch = (int32_t)ch64;
    int32_t hx = cursor_clamp_hotspot(layer_clamp_coord((int64_t)h->client_cursor_hot_x - min_x), cw);
    int32_t hy = cursor_clamp_hotspot(layer_clamp_coord((int64_t)h->client_cursor_hot_y - min_y), ch);
    if (width != NULL) *width = cw;
    if (height != NULL) *height = ch;
    if (hot_x != NULL) *hot_x = hx;
    if (hot_y != NULL) *hot_y = hy;
    if (out != NULL) {
        size_t need = (size_t)cw * (size_t)ch * 4u;
        if (cap < need) return 0;
        if (client_cursor_tree_has_dmabuf(s)) {
            /* dmabuf nodes have no CPU mapping: render the whole tree through
             * the same GL cursor path as the scene so mixed shm/solid/dmabuf
             * trees composite identically. */
            if (!capture_cursor_tree_rgba(h, s, min_x, min_y, cw, ch, out)) return 0;
        } else {
            memset(out, 0, need);
            client_cursor_draw_node(s, 0, 0, min_x, min_y, out, cw, ch);
        }
    }
    return 1;
}

int32_t host_cursor_rgba(WmwlHost *h, uint8_t *out, size_t cap,
                         int32_t *width, int32_t *height,
                         int32_t *hot_x, int32_t *hot_y) {
    if (h == NULL) return 0;
    int presentation = client_cursor_presentation(h);
    if (presentation == 2) return 0;
    if (presentation == 1) return host_cursor_rgba_client(h, out, cap, width, height, hot_x, hot_y);
    host_cursor_cache_refresh(h);
    if (!h->cursor_img_valid || h->cursor_img_rgba == NULL
        || h->cursor_img_w <= 0 || h->cursor_img_h <= 0)
        return 0;
    if (width != NULL) *width = h->cursor_img_w;
    if (height != NULL) *height = h->cursor_img_h;
    if (hot_x != NULL) *hot_x = h->cursor_img_hot_x;
    if (hot_y != NULL) *hot_y = h->cursor_img_hot_y;
    if (out != NULL) {
        size_t need = (size_t)h->cursor_img_w * (size_t)h->cursor_img_h * 4u;
        if (cap < need) return 0;
        memcpy(out, h->cursor_img_rgba, need);
    }
    return 1;
}

/* Attach `buf` to the host cursor surface and set it on the parent pointer at
 * the given hotspot. */
static void host_cursor_apply(WmwlHost *h, struct wl_buffer *buf, int32_t hot_x, int32_t hot_y,
                              int32_t w, int32_t ht) {
    wl_surface_attach(h->host_cursor_surface, buf, 0, 0);
    wl_surface_damage(h->host_cursor_surface, 0, 0, w, ht);
    wl_surface_commit(h->host_cursor_surface);
    if (h->host_pointer != NULL && h->host_pointer_enter_serial != 0u) {
        wl_pointer_set_cursor(h->host_pointer, h->host_pointer_enter_serial,
                              h->host_cursor_surface, hot_x, hot_y);
    }
    h->host_cursor_hidden = 0;
}

/* Hide the parent compositor's cursor while a client cursor surface (drawn by
 * render_scene) or an explicit client hide request is active. */
static void host_cursor_hide_parent(WmwlHost *h) {
    if (h->host_pointer == NULL || h->host_pointer_enter_serial == 0u) return;
    if (h->host_cursor_hidden) return;
    wl_pointer_set_cursor(h->host_pointer, h->host_pointer_enter_serial, NULL, 0, 0);
    h->host_cursor_hidden = 1;
}

void host_ensure_cursor(WmwlHost *h) {
    if (h == NULL) return;
    int presentation = client_cursor_presentation(h);
    if (h->host_shm == NULL || h->host_compositor == NULL || h->host_pointer == NULL) {
        if (presentation == 0) host_cursor_cache_refresh(h);
        image_capture_cursor_changed(h);
        return;
    }
    if (presentation != 0) {
        /* Client cursor wins while its client owns pointer focus; hide the
         * outer system cursor so it is not composited twice and keep the
         * theme cache lazy for the fallback when focus leaves. */
        host_cursor_hide_parent(h);
        image_capture_cursor_changed(h);
        return;
    }
    if (h->host_cursor_surface == NULL) {
        h->host_cursor_surface = wl_compositor_create_surface(h->host_compositor);
    }
    /* The user's xcursor theme first ($XCURSOR_THEME/$XCURSOR_SIZE, Adwaita
     * at 24 by default). The WM used to draw a fixed six-shape set, so a text
     * cursor looked like a crosshair and the arrow did not match the desktop. */
    if (!h->cursor_theme_tried) {
        h->cursor_theme_tried = 1;
        const char *name = h->cursor_theme_name[0] != 0 ? h->cursor_theme_name : getenv("XCURSOR_THEME");
        if (name == NULL || name[0] == 0) name = "Adwaita";
        snprintf(h->cursor_theme_name, sizeof h->cursor_theme_name, "%s", name);
        int32_t size = 24;
        if (h->cursor_theme_size > 0) {
            size = h->cursor_theme_size;
        } else {
            const char *sz = getenv("XCURSOR_SIZE");
            if (sz != NULL && atoi(sz) > 0) size = atoi(sz);
        }
        if (size < 1) size = 1;
        h->cursor_theme_size = size;
        h->cursor_theme = wl_cursor_theme_load(h->cursor_theme_name, (int)size, h->host_shm);
        NESTED_DEBUG("cursor theme %s@%d -> %p\n", h->cursor_theme_name, (int)size,
                     (void *)h->cursor_theme);
    }
    if (h->cursor_theme != NULL && g_wmwl_cursor_name != NULL) {
        /* The fallback chains are Blood's (cursor_kind_aliases); ask for one
         * name at a time until there is none. */
        char name[64];
        for (uint32_t i = 0; ; i++) {
            int32_t n = g_wmwl_cursor_name(h->cursor_kind, i, (uint8_t *)name, sizeof name - 1u);
            if (n <= 0) break;
            name[n < (int32_t)sizeof name ? n : (int32_t)sizeof name - 1] = 0;
            struct wl_cursor *cur = wl_cursor_theme_get_cursor(h->cursor_theme, name);
            if (cur == NULL || cur->image_count == 0) continue;
            struct wl_cursor_image *img = cur->images[0];
            struct wl_buffer *buf = wl_cursor_image_get_buffer(img);
            if (buf == NULL) continue;
            if (h->host_cursor_buffer != NULL && h->cursor_buffer_owned) {
                wl_buffer_destroy(h->host_cursor_buffer);
            }
            h->host_cursor_buffer = buf;
            h->cursor_buffer_owned = 0;
            host_cursor_apply(h, buf, (int32_t)img->hotspot_x, (int32_t)img->hotspot_y,
                              (int32_t)img->width, (int32_t)img->height);
            host_cursor_cache_refresh(h);
            image_capture_cursor_changed(h);
            return;
        }
    }

    /* Fallback: the built-in hand-drawn set (kept for systems without any
     * cursor theme installed). */
    int sz = 16;
    size_t stride = (size_t)sz * 4u, size = stride * (size_t)sz;
    int fd = memfd_create("instantwm-cursor", MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)size) != 0) { close(fd); fd = -1; }
    }
    uint32_t *px = fd >= 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (px != MAP_FAILED) {
        make_cursor_pixels(px, sz, h->cursor_shape);
        struct wl_shm_pool *pool = wl_shm_create_pool(h->host_shm, fd, (int32_t)size);
        if (pool != NULL) {
            if (h->host_cursor_buffer != NULL && h->cursor_buffer_owned) {
                wl_buffer_destroy(h->host_cursor_buffer);
            }
            h->host_cursor_buffer = wl_shm_pool_create_buffer(pool, 0, sz, sz, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
            h->cursor_buffer_owned = 1;
            wl_shm_pool_destroy(pool);
            if (h->host_cursor_buffer != NULL)
                host_cursor_apply(h, h->host_cursor_buffer, 0, 0, sz, sz);
        }
        munmap(px, size);
    } else if (fd >= 0) {
        close(fd);
    }
    host_cursor_cache_refresh(h);
    image_capture_cursor_changed(h);
}
/* Apply the validated `[cursor]` config live (Rust cursor_config reload). An
 * explicit process environment wins like CursorTheme::from_environment;
 * otherwise the config theme/size is used and exported for spawned clients. */
int32_t wmwl_set_cursor_config(uint64_t handle, const uint8_t *theme, int32_t size) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    if (!h->cursor_env_captured) {
        h->cursor_env_captured = 1;
        const char *et = getenv("XCURSOR_THEME");
        if (et != NULL && et[0] != 0) snprintf(h->cursor_env_theme, sizeof h->cursor_env_theme, "%s", et);
        const char *es = getenv("XCURSOR_SIZE");
        h->cursor_env_size = (es != NULL && atoi(es) > 0) ? atoi(es) : 0;
    }
    uint32_t env_theme_present = h->cursor_env_theme[0] != 0 ? 1u : 0u;
    uint32_t cfg_theme_present = (theme != NULL && theme[0] != 0) ? 1u : 0u;
    HostCursorStylePlanC style;
    wmwl_hostwin_cursor_config_style(
        env_theme_present, h->cursor_env_size, cfg_theme_present, size, &style);
    char want_theme[64];
    if (style.theme_kind == HOSTWIN_CURSOR_THEME_PRIMARY && env_theme_present != 0u) {
        snprintf(want_theme, sizeof want_theme, "%s", h->cursor_env_theme);
    } else if (style.theme_kind == HOSTWIN_CURSOR_THEME_FALLBACK && cfg_theme_present != 0u) {
        snprintf(want_theme, sizeof want_theme, "%s", (const char *)theme);
    } else {
        snprintf(want_theme, sizeof want_theme, "Adwaita");
    }
    int32_t want_size = style.size;
    snprintf(h->cursor_theme_name, sizeof h->cursor_theme_name, "%s", want_theme);
    h->cursor_theme_size = want_size;
    setenv("XCURSOR_THEME", h->cursor_theme_name, 1);
    char size_buf[16];
    snprintf(size_buf, sizeof size_buf, "%d", (int)want_size);
    setenv("XCURSOR_SIZE", size_buf, 1);
    h->cursor_img_valid = 0;
    h->cursor_texture_valid = 0;
    h->cursor_img_theme[0] = 0;
    if (h->host_shm != NULL) {
        struct wl_cursor_theme *old = h->cursor_theme;
        h->cursor_theme = wl_cursor_theme_load(h->cursor_theme_name, (int)want_size, h->host_shm);
        h->cursor_theme_tried = 1;
        if (h->host_compositor != NULL && h->host_pointer != NULL) host_ensure_cursor(h);
        if (old != NULL) wl_cursor_theme_destroy(old);
        host_cursor_cache_refresh(h);
    } else {
        h->cursor_theme_tried = 0;
    }
    image_capture_cursor_changed(h);
    return 1;
}

void shortcut_cancel(WmwlHost *h) {
    if (h->shortcut_timer && h->shortcut.code)
        wl_event_source_timer_update(h->shortcut_timer, 0);
    h->shortcut.code = 0;
}

/* Requeue a WM press with its verdict slot. Never depress the XKB key
 * twice or forward a synthetic press to a new keyboard owner. */
int shortcut_repeat(void *data) {
    WmwlHost *h = data;
    WmwlEvent ev = h->shortcut;
    uint32_t flags = 0u;
    if (ev.code != 0u) flags |= HOSTWIN_REPEAT_IN_CODE;
    if (h->key_policy) flags |= HOSTWIN_REPEAT_IN_KEY_POLICY;
    if (h->xkb_state != NULL) flags |= HOSTWIN_REPEAT_IN_HAS_XKB;
    if (h->repeat_rate > 0) flags |= HOSTWIN_REPEAT_IN_REPEAT_RATE;
    if (h->session_lock != NULL) flags |= HOSTWIN_REPEAT_IN_SESSION_LOCK;
    if (h->popup_grab != NULL) flags |= HOSTWIN_REPEAT_IN_POPUP_GRAB;
    if (im_keyboard_grab_active(h)) flags |= HOSTWIN_REPEAT_IN_IM_GRAB;
    if (layer_exclusive_focused(h)) flags |= HOSTWIN_REPEAT_IN_LAYER_EXCLUSIVE;
    if (h->focused != NULL && h->focused->shortcuts_inhibited > 0)
        flags |= HOSTWIN_REPEAT_IN_SHORTCUTS_INHIBITED;
    if (x11_mods_of(h->xkb_state) == ev.mods) flags |= HOSTWIN_REPEAT_IN_MODS_MATCH;
    if (xkb_raw_keysym(h, ev.code + 8u) == ev.keysym)
        flags |= HOSTWIN_REPEAT_IN_KEYSYM_MATCH;
    uint32_t ready = wmwl_hostwin_shortcut_repeat_ready(flags);
    int reserve_ok = 0;
    if (ready != 0u) reserve_ok = reserve_event(h, 1);
    uint32_t action = wmwl_hostwin_shortcut_repeat_action(
        ready, reserve_ok ? 1u : 0u);
    if ((action & HOSTWIN_REPEAT_ACT_REQUEUE) != 0u) {
        ev.serial = wl_display_next_serial(h->display);
        push_event(h, ev);
        if ((action & HOSTWIN_REPEAT_ACT_DEFER) != 0u)
            key_policy_defer(h, ev.code, 1);
        return 0;
    }
    if ((action & HOSTWIN_REPEAT_ACT_CANCEL) != 0u) shortcut_cancel(h);
    return 0;
}

void host_key(WmwlHost *h, uint32_t evdev, int pressed) {
    shortcut_cancel(h);
    if (h->xkb_state == NULL) {
        (void)wmwl_hostwin_key_pre_route(0u);
        return;
    }
    xkb_keycode_t kc = evdev + 8u;
    xkb_state_update_key(h->xkb_state, kc, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    uint32_t mods = x11_mods_of(h->xkb_state);
    idle_activity(h);
    uint32_t flags = HOSTWIN_KEY_IN_HAS_XKB | (pressed ? HOSTWIN_KEY_IN_PRESSED : 0u);
    if (h->popup_grab != NULL && pressed) {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(h->xkb_state, kc);
        if (sym == 0xFF1Bu) flags |= HOSTWIN_KEY_IN_ESCAPE; /* Escape dismisses a popup grab */
    }
    if (im_keyboard_grab_active(h)) flags |= HOSTWIN_KEY_IN_IM_GRAB;
    if (h->session_lock != NULL) flags |= HOSTWIN_KEY_IN_SESSION_LOCK;
    if (h->popup_grab != NULL) flags |= HOSTWIN_KEY_IN_POPUP_GRAB;
    if (h->focused != NULL && h->focused->shortcuts_inhibited > 0)
        flags |= HOSTWIN_KEY_IN_SHORTCUTS_INHIBITED;
    if (layer_exclusive_focused(h)) flags |= HOSTWIN_KEY_IN_LAYER_EXCLUSIVE;
    uint32_t route = wmwl_hostwin_key_pre_route(flags);
    if ((route & HOSTWIN_KEY_PRE_IM_GRAB) != 0u) {
        im_keyboard_grab_key(h, evdev, pressed, now_ms());
        return;
    }
    if ((route & HOSTWIN_KEY_PRE_SEND_FOCUS) != 0u) {
        key_send_to_focus(h, evdev, pressed);
        return;
    }
    if ((route & HOSTWIN_KEY_PRE_POPUP_DISMISS) != 0u) {
        popup_grab_end(h, 1);
        return;
    }
    if ((route & HOSTWIN_KEY_PRE_RESERVE) == 0u) return;
    int reserved = reserve_event(h, h->key_policy);
    uint32_t post = wmwl_hostwin_key_post_route(
        h->key_policy ? 1u : 0u, reserved ? 1u : 0u);
    if ((post & HOSTWIN_KEY_POST_DROP) != 0u) {
        h->dropped_events++;
        if ((post & HOSTWIN_KEY_POST_FORWARD) != 0u)
            key_send_to_focus(h, evdev, pressed);
        return;
    }
    if ((post & HOSTWIN_KEY_POST_PUBLISH) != 0u) {
        if (pressed) {
            /* Binding chords use the unshifted (level 0) keysym plus the
             * modifier mask, matching the X11 backend and Rust raw_syms[0]. */
            xkb_keysym_t sym = xkb_raw_keysym(h, kc);
            WmwlEvent ev = event_new(WM_EVENT_KEY_PRESS, 0);
            ev.keysym = (uint32_t)sym;
            ev.mods = mods;
            ev.code = evdev;
            ev.serial = wl_display_next_serial(h->display);
            if (h->shortcut_timer && h->key_policy && evdev < WM_KEY_STATE_CAP)
                h->shortcut = ev;
            NESTED_DEBUG("key press code=%u keysym=0x%x mods=0x%x\n", evdev, ev.keysym, mods);
            push_event(h, ev);
        } else {
            WmwlEvent ev = event_new(WM_EVENT_KEY_RELEASE, 0);
            ev.mods = mods;
            ev.code = evdev;
            push_event(h, ev);
        }
    }
    /* With the Blood backend policy wrapper active, hold the client key
     * until the WM reports whether it consumed the event (deferral keeps
     * WM keybindings, menus, overview and gesture keys from leaking to the
     * focused client). */
    if ((post & HOSTWIN_KEY_POST_DEFER) != 0u) {
        if (key_policy_defer(h, evdev, pressed)) return;
    }
    if ((post & HOSTWIN_KEY_POST_FORWARD) != 0u)
        key_send_to_focus(h, evdev, pressed);
}

void host_pointer_motion(WmwlHost *h, double x, double y) {
    double ox = h->pointer_x, oy = h->pointer_y;
    int locked = 0;
    pointer_constraints_filter(h, &x, &y, &locked);
    uint32_t flags = 0u;
    if (locked) flags |= HOSTWIN_MOTION_IN_LOCKED;
    if (h->session_lock != NULL) flags |= HOSTWIN_MOTION_IN_SESSION_LOCK;
    if (h->ev_head == h->ev_tail) {
        flags |= HOSTWIN_MOTION_IN_QUEUE_EMPTY;
    } else {
        uint32_t last = (h->ev_head + h->event_capacity - 1u) % h->event_capacity;
        if (h->events[last].kind == WM_EVENT_MOTION)
            flags |= HOSTWIN_MOTION_IN_LAST_MOTION;
    }
    if (client_cursor_presentation(h) != 0)
        flags |= HOSTWIN_MOTION_IN_CURSOR_PRESENTED;
    if (h->drag_active) flags |= HOSTWIN_MOTION_IN_DRAG_ACTIVE;
    uint32_t win = 0u;
    if (!locked && h->session_lock == NULL) {
        WmwlSurface *ring = wmwl_border_ring_surface_at(h, (int32_t)x, (int32_t)y);
        win = ring != NULL ? ring->id : window_at(h, (int32_t)x, (int32_t)y);
        if (win != h->hover_win) flags |= HOSTWIN_MOTION_IN_WIN_CHANGED;
    }
    if (h->hover_win != 0u) flags |= HOSTWIN_MOTION_IN_HOVER_NONZERO;
    if (win != 0u) flags |= HOSTWIN_MOTION_IN_WIN_NONZERO;
    uint32_t route = wmwl_hostwin_pointer_motion_route(flags);
    if ((route & HOSTWIN_MOTION_ACT_UPDATE_POINTER) != 0u) {
        h->pointer_x = x;
        h->pointer_y = y;
    }
    if ((route & HOSTWIN_MOTION_ACT_IMAGE) != 0u) image_capture_pointer_motion(h);
    if ((route & HOSTWIN_MOTION_ACT_IDLE) != 0u) idle_activity(h);
    NESTED_DEBUG("motion %.1f,%.1f%s\n", x, y, locked ? " (locked)" : "");
    if ((route & (HOSTWIN_MOTION_ACT_PUSH_MOTION |
                  HOSTWIN_MOTION_ACT_COALESCE_MOTION)) != 0u) {
        WmwlEvent ev = event_new(WM_EVENT_MOTION, 0);
        ev.x = (int32_t)x;
        ev.y = (int32_t)y;
        /* Coalesce: if the newest queued event is also a MOTION, overwrite it.
         * The runtime can always re-read the position via pointer_location(). */
        if ((route & HOSTWIN_MOTION_ACT_COALESCE_MOTION) != 0u) {
            uint32_t last = wmwl_core_event_last_index(h->ev_head, h->event_capacity);
            h->events[last] = ev;
        } else {
            push_event(h, ev);
        }
    }
    if ((route & HOSTWIN_MOTION_ACT_LEAVE) != 0u)
        push_event(h, event_new(WM_EVENT_LEAVE, h->hover_win));
    if ((route & HOSTWIN_MOTION_ACT_ENTER) != 0u && win != 0u)
        push_event(h, event_new(WM_EVENT_ENTER, win));
    if ((route & HOSTWIN_MOTION_ACT_UPDATE_HOVER) != 0u) h->hover_win = win;
    pointer_focus_update(h, (route & HOSTWIN_MOTION_ACT_FOCUS_MOVE) != 0u ? 1 : 0);
    if ((route & HOSTWIN_MOTION_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
    relative_motion_send(h, x - ox, y - oy);
    if ((route & HOSTWIN_MOTION_ACT_DRAG) != 0u) drag_motion(h);
}

/* Linux evdev button codes reach the WM raw in WmwlEvent.code; Blood maps
 * them to X11 button details (x11_button_of in wayland.blood), the numbering
 * the WM core matches bindings against. libinput and wl_pointer both report
 * evdev codes (BTN_LEFT = 0x110). */

void host_pointer_button(WmwlHost *h, uint32_t button, int pressed) {
    uint32_t flags = pressed ? HOSTWIN_BUTTON_IN_PRESSED : 0u;
    if (h->drag_active) flags |= HOSTWIN_BUTTON_IN_DRAG_ACTIVE;
    if (h->popup_grab != NULL) {
        flags |= HOSTWIN_BUTTON_IN_POPUP_GRAB;
        if (pressed) {
            WmwlSurface *under = surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
            if (popup_within_grab(h, under)) flags |= HOSTWIN_BUTTON_IN_WITHIN_GRAB;
        }
    }
    if (h->session_lock != NULL) flags |= HOSTWIN_BUTTON_IN_SESSION_LOCK;
    uint32_t route = wmwl_hostwin_pointer_button_route(flags);
    if ((route & HOSTWIN_BUTTON_ACT_IDLE) != 0u) idle_activity(h);
    if ((route & HOSTWIN_BUTTON_ACT_DRAG_DROP) != 0u) { drag_drop(h); return; }
    /* An active popup grab owns the pointer: a press outside its tree
     * dismisses it (and is swallowed, like a menu click), anything else is
     * delivered to the grab's client. */
    if ((route & HOSTWIN_BUTTON_ACT_POPUP_DISMISS) != 0u) {
        popup_grab_end(h, 1);
        return;
    }
    if ((route & HOSTWIN_BUTTON_ACT_WM_EVENT) != 0u) {
        WmwlSurface *ring = wmwl_border_ring_surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
        uint32_t win = ring != NULL ? ring->id : window_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
        WmwlEvent ev = event_new(pressed ? WM_EVENT_BUTTON_PRESS : WM_EVENT_BUTTON_RELEASE, win);
        ev.x = (int32_t)h->pointer_x;
        ev.y = (int32_t)h->pointer_y;
        ev.code = button;
        ev.mods = x11_mods_of(h->xkb_state);
        ev.serial = wl_display_next_serial(h->display);
        NESTED_DEBUG("button %u %s at %d,%d win=%u\n", button,
                     pressed ? "press" : "release", ev.x, ev.y, win);
        push_event(h, ev);
    }
    if ((route & HOSTWIN_BUTTON_ACT_POINTER_SEND) != 0u)
        pointer_button_send(h, button, pressed);
}

/* --- parent keyboard/pointer listeners --- */

static void host_kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int fd, uint32_t size) {
    (void)kb;
    WmwlHost *h = data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0) {
        close(fd);
        return;
    }
    /* A configured layout (wmwl_set_keyboard_layout) owns the keymap: parent
     * layout updates must not clobber it while physical keycodes keep arriving
     * through the parent seat. */
    if (h->xkb_layout_configured) {
        close(fd);
        return;
    }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *km = xkb_keymap_new_from_string(h->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (km != NULL) {
        keymap_set(h, km);
        /* clients need the new keymap too */
        WmwlKbd *k;
        wl_list_for_each(k, &h->keyboard_resources, link) send_keymap_to(h, k->resource);
        im_keyboard_grab_keymap(h);
    }
}

static void host_kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                          struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}

static void host_kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surface) {
    (void)data; (void)kb; (void)serial; (void)surface;
}

static void host_kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
                        uint32_t key, uint32_t state) {
    (void)kb; (void)serial; (void)time;
    WmwlHost *h = data;
    host_key(h, key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
}

static void host_kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                              uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    (void)kb; (void)serial;
    WmwlHost *h = data;
    h->mods_depressed = depressed;
    h->mods_latched = latched;
    h->mods_locked = locked;
    h->mods_group = group;
    if (h->xkb_state != NULL) {
        xkb_state_update_mask(h->xkb_state, depressed, latched, locked, 0, 0, group);
    }
    modifiers_send(h);
}

static void host_kb_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)kb;
    WmwlHost *h = data;
    h->repeat_rate = rate;
    h->repeat_delay = delay;
}

static const struct wl_keyboard_listener host_keyboard_listener = {
    .keymap = host_kb_keymap,
    .enter = host_kb_enter,
    .leave = host_kb_leave,
    .key = host_kb_key,
    .modifiers = host_kb_modifiers,
    .repeat_info = host_kb_repeat_info,
};

/* Parent pointer coordinates arrive in host-window surface-local pixels
 * (buffer scale 1) = raw output framebuffer coordinates. Convert through the
 * configured output transform/scale into root logical scene coordinates
 * before they enter the WM/input path. */
void host_pointer_parent_motion(WmwlHost *h, double sx, double sy) {
    if (h == NULL) return;
    double lx = sx, ly = sy;
    wmwl_output_raw_to_logical(h, sx, sy, &lx, &ly);
    host_pointer_motion(h, lx, ly);
}

static void host_ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                           struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    (void)ptr;
    (void)surface;
    WmwlHost *h = data;
    h->host_pointer_enter_serial = serial;
    h->host_cursor_hidden = 0;
    host_ensure_cursor(h);
    host_pointer_parent_motion(h, wl_fixed_to_double(sx), wl_fixed_to_double(sy));
}

static void host_ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *surface) {
    (void)data; (void)ptr; (void)serial; (void)surface;
}

static void host_ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
    (void)ptr; (void)time;
    WmwlHost *h = data;
    host_pointer_parent_motion(h, wl_fixed_to_double(sx), wl_fixed_to_double(sy));
}

static void host_ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial, uint32_t time,
                            uint32_t button, uint32_t state) {
    (void)ptr; (void)serial; (void)time;
    WmwlHost *h = data;
    host_pointer_button(h, button, state == WL_POINTER_BUTTON_STATE_PRESSED);
}

static void host_ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time, uint32_t axis, wl_fixed_t value) {
    (void)time;
    WmwlHost *h = data;
    host_axis_add(h, axis, value);
    /* Parent pointers older than v5 have no wl_pointer.frame event. */
    if (wl_proxy_get_version((struct wl_proxy *)ptr) < 5) host_axis_frame(h);
}
static void host_ptr_frame(void *data, struct wl_pointer *ptr) {
    (void)ptr;
    host_axis_frame(data);
}
static void host_ptr_axis_source(void *data, struct wl_pointer *ptr, uint32_t src) {
    (void)ptr;
    host_axis_set_source(data, src);
}
static void host_ptr_axis_stop(void *data, struct wl_pointer *ptr, uint32_t time, uint32_t axis) {
    (void)ptr;
    host_axis_set_stop(data, axis, time);
}
static void host_ptr_axis_discrete(void *data, struct wl_pointer *ptr, uint32_t axis, int32_t discrete) {
    (void)ptr;
    host_axis_set_discrete(data, axis, discrete);
}
static void host_ptr_axis_value120(void *data, struct wl_pointer *ptr, uint32_t axis, int32_t value120) {
    (void)ptr;
    host_axis_set_value120(data, axis, value120);
}
static void host_ptr_axis_relative_direction(void *data, struct wl_pointer *ptr, uint32_t axis, uint32_t direction) {
    (void)ptr;
    host_axis_set_relative(data, axis, direction);
}

static const struct wl_pointer_listener host_pointer_listener = {
    .enter = host_ptr_enter,
    .leave = host_ptr_leave,
    .motion = host_ptr_motion,
    .button = host_ptr_button,
    .axis = host_ptr_axis,
    .frame = host_ptr_frame,
    .axis_source = host_ptr_axis_source,
    .axis_stop = host_ptr_axis_stop,
    .axis_discrete = host_ptr_axis_discrete,
    .axis_value120 = host_ptr_axis_value120,
    .axis_relative_direction = host_ptr_axis_relative_direction,
};

/* --- parent touch listener --- */

static void host_touch_parent_motion(WmwlHost *h, double rx, double ry,
                                      double *lx, double *ly) {
    wmwl_output_raw_to_logical(h, rx, ry, lx, ly);
}

static void host_touch_down_cb(void *data, struct wl_touch *touch, uint32_t serial,
                               uint32_t time, struct wl_surface *surface, int32_t id,
                               wl_fixed_t x, wl_fixed_t y) {
    (void)touch; (void)serial; (void)surface;
    WmwlHost *h = data;
    double lx = 0.0, ly = 0.0;
    host_touch_parent_motion(h, wl_fixed_to_double(x), wl_fixed_to_double(y), &lx, &ly);
    host_touch_down(h, id, time, lx, ly);
}

static void host_touch_up_cb(void *data, struct wl_touch *touch, uint32_t serial,
                             uint32_t time, int32_t id) {
    (void)touch; (void)serial;
    host_touch_up(data, id, time);
}

static void host_touch_motion_cb(void *data, struct wl_touch *touch, uint32_t time,
                                 int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)touch;
    WmwlHost *h = data;
    double lx = 0.0, ly = 0.0;
    host_touch_parent_motion(h, wl_fixed_to_double(x), wl_fixed_to_double(y), &lx, &ly);
    host_touch_motion(h, id, time, lx, ly);
}

static void host_touch_frame_cb(void *data, struct wl_touch *touch) {
    (void)touch;
    host_touch_frame(data);
}

static void host_touch_cancel_cb(void *data, struct wl_touch *touch) {
    (void)touch;
    host_touch_cancel(data);
}

static void host_touch_shape_cb(void *data, struct wl_touch *touch, int32_t id,
                                wl_fixed_t major, wl_fixed_t minor) {
    (void)touch;
    host_touch_shape(data, id, major, minor);
}

static void host_touch_orientation_cb(void *data, struct wl_touch *touch, int32_t id,
                                      wl_fixed_t orientation) {
    (void)touch;
    host_touch_orientation(data, id, orientation);
}

static const struct wl_touch_listener host_touch_listener = {
    .down = host_touch_down_cb,
    .up = host_touch_up_cb,
    .motion = host_touch_motion_cb,
    .frame = host_touch_frame_cb,
    .cancel = host_touch_cancel_cb,
    .shape = host_touch_shape_cb,
    .orientation = host_touch_orientation_cb,
};

static void host_output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                                 int32_t pw, int32_t ph, int32_t subpixel,
                                 const char *make, const char *model, int32_t transform) {
    (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel;
    (void)make; (void)model; (void)transform;
}

static void host_output_mode(void *data, struct wl_output *o, uint32_t flags,
                             int32_t w, int32_t ht, int32_t refresh) {
    (void)data; (void)o; (void)flags; (void)w; (void)ht; (void)refresh;
}

static void host_output_done(void *data, struct wl_output *o) { (void)data; (void)o; }

/* Use the largest scale on outputs intersecting the nested window. Seed
 * from the first output before mapping. Between leave and enter, retain
 * the previous scale so crossing a gap does not resize the workspace. */
void host_refresh_scale(WmwlHost *h) {
    WmwlParentOutput *output;
    int32_t factor = 0;
    int seen = 0;
    wl_list_for_each(output, &h->host_outputs, link) {
        uint64_t step = wmwl_hostwin_scale_admit(
            h->host_surface != NULL ? 1u : 0u, seen ? 1u : 0u,
            output->entered != 0 ? 1u : 0u, output->scale, factor);
        factor = (int32_t)(uint32_t)step;
        seen = (int)((step >> 32u) & 1u);
    }
    if (factor <= 0) return;
    uint64_t committed = wmwl_hostwin_scale_commit(h->scale_milli, factor);
    int32_t next_milli = (int32_t)(uint32_t)committed;
    if ((committed >> 32u) == 0u) return;
    h->scale_milli = next_milli;
    h->scale = factor;
    /* fractional-scale clients see the scale in 120ths. */
    wmwl_fractional_scale_update_all(h);
    surface_preferred_update_all(h);
    WmwlOutputRes *or;
    wl_list_for_each(or, &h->output_resources, link) {
        if (wl_resource_get_version(or->resource) >= 2) {
            wl_output_send_scale(or->resource, factor);
            wl_output_send_done(or->resource);
        }
    }
    image_capture_output_changed(h);
    xdg_outputs_update(h);
    output_heads_broadcast(h);
    WmwlEvent ev = event_new(WM_EVENT_RANDR_NOTIFY, 0);
    ev.w = h->width;
    ev.h = h->height;
    push_event(h, ev);
    mark_dirty(h);
}

void host_parent_output_scale(WmwlParentOutput *output, int32_t factor) {
    if (output == NULL || output->host == NULL) return;
    if (wmwl_hostwin_scale_valid(factor) == 0u) return;
    output->scale = factor;
    host_refresh_scale(output->host);
}

static void host_output_scale(void *data, struct wl_output *proxy, int32_t factor) {
    (void)proxy;
    host_parent_output_scale(data, factor);
}

/* Other users of the same display (e.g. EGL) can bind their own output
 * proxies. Never interpret another listener's user data as WmwlParentOutput. */
void host_parent_output_membership(WmwlHost *h, struct wl_output *proxy, int entered) {
    if (h == NULL) return;
    WmwlParentOutput *output;
    wl_list_for_each(output, &h->host_outputs, link) {
        if (output->proxy != proxy) continue;
        output->entered = entered;
        host_refresh_scale(h);
        return;
    }
}

static void host_surface_membership(WmwlHost *h, struct wl_output *proxy, int entered) {
    host_parent_output_membership(h, proxy, entered);
}

static void host_surface_enter(void *data, struct wl_surface *surface, struct wl_output *proxy) {
    (void)surface;
    host_surface_membership(data, proxy, 1);
}

static void host_surface_leave(void *data, struct wl_surface *surface, struct wl_output *proxy) {
    (void)surface;
    host_surface_membership(data, proxy, 0);
}

static const struct wl_surface_listener host_surface_listener = {
    .enter = host_surface_enter,
    .leave = host_surface_leave,
};

static void host_output_name(void *data, struct wl_output *o, const char *name) { (void)data; (void)o; (void)name; }
static void host_output_description(void *data, struct wl_output *o, const char *d) { (void)data; (void)o; (void)d; }

static const struct wl_output_listener host_output_listener = {
    .geometry = host_output_geometry,
    .mode = host_output_mode,
    .done = host_output_done,
    .scale = host_output_scale,
    .name = host_output_name,
    .description = host_output_description,
};

static void host_seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    WmwlHost *h = data;
    h->host_seat_caps = caps;
    uint32_t plan = wmwl_hostwin_seat_plan(
        caps, h->host_keyboard != NULL ? 1u : 0u,
        h->host_pointer != NULL ? 1u : 0u,
        h->host_touch != NULL ? 1u : 0u);
    int touch = (plan & HOSTWIN_SEAT_ACT_TOUCH) != 0;
    h->touch_available = touch;
    NESTED_DEBUG("seat capabilities 0x%x (keyboard=%d pointer=%d touch=%d)\n", caps,
                 (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0,
                 (caps & WL_SEAT_CAPABILITY_POINTER) != 0, touch);
    if ((plan & HOSTWIN_SEAT_ACT_CREATE_KEYBOARD) != 0u) {
        h->host_keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(h->host_keyboard, &host_keyboard_listener, h);
    }
    if ((plan & HOSTWIN_SEAT_ACT_CREATE_POINTER) != 0u) {
        h->host_pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(h->host_pointer, &host_pointer_listener, h);
    }
    if ((plan & HOSTWIN_SEAT_ACT_CREATE_TOUCH) != 0u) {
        h->host_touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(h->host_touch, &host_touch_listener, h);
    }
    if ((plan & HOSTWIN_SEAT_ACT_UPDATE_SEAT) != 0u) seat_capabilities_update(h);
    if ((plan & HOSTWIN_SEAT_ACT_ATTACH_GESTURES) != 0u) gestures_host_attach(h, h->host_pointer);
    if ((plan & HOSTWIN_SEAT_ACT_ATTACH_TABLET) != 0u) tablet_host_attach(h);
}

static void host_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener host_seat_listener = {
    .capabilities = host_seat_capabilities,
    .name = host_seat_name,
};

/* --- parent xdg window --- */

static void host_xdg_wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener host_xdg_wm_base_listener = {
    .ping = host_xdg_wm_base_ping,
};

static void host_xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    WmwlHost *h = data;
    xdg_surface_ack_configure(xs, serial);
    h->host_configured = 1;
}

static const struct xdg_surface_listener host_xdg_surface_listener = {
    .configure = host_xdg_surface_configure,
};

int host_apply_toplevel_configure(WmwlHost *h, int32_t w, int32_t ht) {
    if (h == NULL) return 0;
    HostWinSizePlanC plan;
    wmwl_hostwin_size_plan(h->width, h->height, w, ht, &plan);
    if (plan.changed == 0u) return 0;
    h->width = plan.width;
    h->height = plan.height;
    if (h->host_egl_window != NULL)
        wl_egl_window_resize(h->host_egl_window, h->width, h->height, 0, 0);
    output_send_mode(h);
    xdg_outputs_update(h);
    WmwlEvent ev = event_new(WM_EVENT_RANDR_NOTIFY, 0);
    ev.w = h->width;
    ev.h = h->height;
    push_event(h, ev);
    mark_dirty(h);
    return 1;
}

static void host_xdg_toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t ht,
                                       struct wl_array *states) {
    (void)tl; (void)states;
    (void)host_apply_toplevel_configure(data, w, ht);
}

int host_request_close(WmwlHost *h) {
    if (h == NULL) return 0;
    if (wmwl_hostwin_close_step(h->host_closed != 0 ? 1u : 0u) == 0u) return 0;
    h->host_closed = 1;
    push_event(h, event_new(WM_EVENT_HOST_CLOSED, 0));
    return 1;
}

static void host_xdg_toplevel_close(void *data, struct xdg_toplevel *tl) {
    (void)tl;
    (void)host_request_close(data);
}

static void host_xdg_toplevel_configure_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}

static void host_xdg_toplevel_wm_capabilities(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}

static const struct xdg_toplevel_listener host_xdg_toplevel_listener = {
    .configure = host_xdg_toplevel_configure,
    .close = host_xdg_toplevel_close,
    .configure_bounds = host_xdg_toplevel_configure_bounds,
    .wm_capabilities = host_xdg_toplevel_wm_capabilities,
};

/* --- event loop integration for the host display fd --- */

static int host_fd_cb(int fd, uint32_t mask, void *data) {
    (void)fd;
    WmwlHost *h = data;
    if (h->host_display == NULL || h->host_closed) return 0;
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        (void)host_request_close(h);
        return 0;
    }
    if (mask & WL_EVENT_READABLE) {
        if (wl_display_prepare_read(h->host_display) == 0) {
            wl_display_read_events(h->host_display);
            wl_display_dispatch_pending(h->host_display);
        } else {
            wl_display_dispatch_pending(h->host_display);
        }
    }
    wl_display_flush(h->host_display);
    /* No unconditional mark_dirty here: the parent's 60 Hz frame callback is
     * an event too, and marking on every one re-rendered the whole scene
     * continuously (llvmpipe above 100% CPU). The handlers that actually
     * change something (configure, scale, client commits) mark dirty
     * themselves; frame pacing already limits a present to one in flight. */
    return 0;
}

/* Keep the nested host window framebuffer in sync with the configured output
 * mode (raw framebuffer dimensions = h->width x h->height). Called after
 * output-management / [monitors] output configuration applies. The host
 * surface stays at buffer scale 1. */
void host_window_sync_output(WmwlHost *h) {
    if (h == NULL) return;
    if (h->host_surface != NULL) wl_surface_set_buffer_scale(h->host_surface, 1);
    if (h->host_egl_window != NULL && h->width > 0 && h->height > 0) {
        wl_egl_window_resize(h->host_egl_window, h->width, h->height, 0, 0);
    }
}

int host_connect(WmwlHost *h) {
    if (h->host_display == NULL) return 0; /* the parent connection is opened first */
    h->host_registry = wl_display_get_registry(h->host_display);
    wl_registry_add_listener(h->host_registry, &host_registry_listener, h);
    wl_display_roundtrip(h->host_display);
    wl_display_roundtrip(h->host_display);
    if (h->host_compositor == NULL || h->host_xdg_wm_base == NULL || h->host_shm == NULL) return 0;
    NESTED_DEBUG("registry ready\n");

    xdg_wm_base_add_listener(h->host_xdg_wm_base, &host_xdg_wm_base_listener, h);
    h->host_surface = wl_compositor_create_surface(h->host_compositor);
    if (h->host_surface == NULL) return 0;
    wl_surface_add_listener(h->host_surface, &host_surface_listener, h);
    h->host_xdg_surface = xdg_wm_base_get_xdg_surface(h->host_xdg_wm_base, h->host_surface);
    if (h->host_xdg_surface == NULL) return 0;
    xdg_surface_add_listener(h->host_xdg_surface, &host_xdg_surface_listener, h);
    h->host_toplevel = xdg_surface_get_toplevel(h->host_xdg_surface);
    if (h->host_toplevel == NULL) return 0;
    xdg_toplevel_add_listener(h->host_toplevel, &host_xdg_toplevel_listener, h);
    xdg_toplevel_set_title(h->host_toplevel, "instantWM nested");
    xdg_toplevel_set_app_id(h->host_toplevel, "instantwm");
    wl_surface_commit(h->host_surface);
    NESTED_DEBUG("host surface committed\n");

    int tries = 0;
    while (!h->host_configured && !h->host_closed && tries < 200) {
        host_pump_once(h, 50);
        tries++;
    }
    if (!h->host_configured) return 0;
    NESTED_DEBUG("host configured %dx%d\n", h->width, h->height);
    if (h->width <= 0) h->width = 1280;
    if (h->height <= 0) h->height = 720;

    h->host_egl_window = wl_egl_window_create(h->host_surface, h->width, h->height);
    if (h->host_egl_window == NULL) return 0;
    NESTED_DEBUG("egl window ready\n");

    h->egl_display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, h->host_display, NULL);
    if (h->egl_display == EGL_NO_DISPLAY) h->egl_display = eglGetDisplay((EGLNativeDisplayType)h->host_display);
    if (h->egl_display == EGL_NO_DISPLAY) return 0;
    NESTED_DEBUG("egl display %p\n", (void *)h->egl_display);
    EGLint major = 0, minor = 0;
    if (!eglInitialize(h->egl_display, &major, &minor)) return 0;
    NESTED_DEBUG("egl initialized %d.%d\n", (int)major, (int)minor);
    if (!eglBindAPI(EGL_OPENGL_ES_API)) return 0;
    EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLint ncfg = 0;
    if (!eglChooseConfig(h->egl_display, cfg_attr, &h->egl_config, 1, &ncfg) || ncfg < 1) return 0;
    NESTED_DEBUG("egl config chosen\n");
    h->egl_surface = eglCreateWindowSurface(h->egl_display, h->egl_config,
                                           (EGLNativeWindowType)h->host_egl_window, NULL);
    if (h->egl_surface == EGL_NO_SURFACE) return 0;
    NESTED_DEBUG("egl surface ready\n");
    EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    h->egl_context = eglCreateContext(h->egl_display, h->egl_config, EGL_NO_CONTEXT, ctx_attr);
    if (h->egl_context == EGL_NO_CONTEXT) return 0;
    NESTED_DEBUG("egl context ready\n");
    if (!eglMakeCurrent(h->egl_display, h->egl_surface, h->egl_surface, h->egl_context)) return 0;
    /* Never block the loop on the parent's frame: presentation is paced by
     * render() against a monotonic clock instead. The DRM path keeps its
     * page-flip semantics (this is the nested host display only). */
    eglSwapInterval(h->egl_display, 0);
    NESTED_DEBUG("egl current\n");
    if (!gl_init(h)) return 0;
    NESTED_DEBUG("gl ready\n");

    h->host_source = wl_event_loop_add_fd(h->loop, wl_display_get_fd(h->host_display),
                                         WL_EVENT_READABLE, host_fd_cb, h);
    return 1;
}

/* Semantic kind for a WM cursor shape; the table is Blood's
 * (cursor_kind_builtin in wayland.blood), the host asks through the hook. */
static uint32_t wm_cursor_kind(uint32_t shape) {
    if (g_wmwl_cursor_kind_builtin == NULL) return 0u;
    return g_wmwl_cursor_kind_builtin(shape);
}

int32_t wmwl_set_cursor(uint64_t handle, uint32_t shape) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    /* CURSOR_LEFT_PTR releases the gesture or edge offer. Client surface
     * and hide requests remain live throughout the override. */
    h->wm_cursor_active = shape != 0;
    h->cursor_shape = shape ? shape : h->app_cursor_shape;
    h->cursor_kind = shape ? wm_cursor_kind(shape) : h->app_cursor_kind;
    cursor_presentation_changed(h);
    return 1;
}

/* Protocol family of a managed window: 0 unknown, 1 X11, 2 Wayland,
 * 3 XWayland. Bars/unknown ids report 0. */
int32_t wmwl_window_protocol(uint64_t handle, uint32_t win) {
    WmwlHost *h = host_of(handle);
    int xwl_match = 0;
    WmwlSurface *s = NULL;
    if (h != NULL && win != 0u) {
        xwl_match = xwl_win_by_id(h, win) != NULL ? 1 : 0;
        s = surface_by_id(h, win);
    }
    return (int32_t)wmwl_hostwin_window_protocol(
        h != NULL ? 1u : 0u, win != 0u ? 1u : 0u,
        xwl_match != 0 ? 1u : 0u, s != NULL ? 1u : 0u,
        (s != NULL && s->role == WM_ROLE_TOPLEVEL) ? 1u : 0u);
}

/* --- Blood-callable hooks -------------------------------------------------
 * The slots are filled by host_hooks_install (wayland.blood) and are NULL in
 * a process that never installed them; the callers below keep a correct
 * fallback for that window (production installs them before any client). */

WmwlBufferModeFn g_wmwl_buffer_mode = NULL;
WmwlIdleDecideFn g_wmwl_idle_decide = NULL;
WmwlLockFocusFn g_wmwl_lock_focus = NULL;
WmwlFractionalScaleFn g_wmwl_fractional_scale = NULL;
WmwlCursorShapeFn g_wmwl_cursor_shape = NULL;
WmwlCursorKindFn g_wmwl_cursor_kind = NULL;
WmwlCursorKindFn g_wmwl_cursor_kind_builtin = NULL;
WmwlCursorNameFn g_wmwl_cursor_name = NULL;

void wmwl_set_hooks(WmwlBufferModeFn buffer_mode, WmwlIdleDecideFn idle,
                    WmwlFractionalScaleFn fractional) {
    g_wmwl_buffer_mode = buffer_mode;
    g_wmwl_idle_decide = idle;
    g_wmwl_fractional_scale = fractional;
}

void wmwl_set_cursor_hooks(WmwlCursorShapeFn shape, WmwlCursorKindFn kind,
                           WmwlCursorKindFn kind_builtin, WmwlCursorNameFn name) {
    g_wmwl_cursor_shape = shape;
    g_wmwl_cursor_kind = kind;
    g_wmwl_cursor_kind_builtin = kind_builtin;
    g_wmwl_cursor_name = name;
}
