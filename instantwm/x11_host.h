/*
 * x11_host.h - shared C ABI, wire records and prototypes for the X11 backend.
 *
 * Why this file exists
 * --------------------
 * All production X11 host implementations now live in Blood FFI modules
 * (`backend/x11_*_host.blood`) and use direct xcb/Xlib/Xft FFI. This header
 * remains the shared ABI contract: wire/record layouts, C prototypes used by
 * native test clients, and the `wm_*` entry points exported by the Blood C ABI
 * wrappers. Everything is driven over one xcb connection; a second Xlib Display
 * is used only for Xft text/font drawing.
 *
 * Ownership / lifetime
 * --------------------
 * The backend is single-instance and single-threaded. `WmHost` is allocated on
 * the C heap by backend/x11/x11_core_host.blood in BLOOD_SLOT_X11_CORE and reached
 * through wm_x11_host_ptr() (the `g_host` macro below); wm_open returns its
 * address as the opaque u64 handle. wm_close releases every resource and clears
 * the slot.
 *
 * Conventions
 * -----------
 * - `[u8]`/`[u32]` arguments arrive as (pointer, length).
 * - Out parameters arrive as pointers to @repr(C) structs declared in backend/x11/x11.blood.
 * - Functions returning int32 answer 1/0 (ok/failed) unless documented.
 * - Requests whose failure matters are checked; every reply is freed.
 *
 * Module map
 * ----------
 * Blood FFI hosts own the implementation; this header holds their shared ABI.
 * Shared mirror layouts live in backend/x11/x11_host_abi.blood,
 * backend/x11/xcb_host_abi.blood and backend/common/host_abi.blood.
 *
 *   backend/x11/x11_core_host.blood    host state, connection lifecycle, error handling, atom cache, event pump
 *   backend/x11/x11_window_host.blood  window management requests, properties, focus, message sends, cursors, selections
 *   backend/x11/x11_input_host.blood keyboard/modifier mapping, key/button/pointer grabs, server grabs, XInput2
 *   backend/x11/x11_draw_host.blood  Xft fonts, text measurement, drawing surface, rect/text/image drawing, release
 *   backend/x11/x11_randr_host.blood RandR outputs/modes and CRTC configuration
 *   backend/x11/x11_tray_host.blood  XEmbed tray window/selection helpers, live tray bridge and message slice forms
 */

#ifndef INSTANTWM_X11_HOST_H
#define INSTANTWM_X11_HOST_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fontconfig/fontconfig.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>
#include <xcb/xinput.h>
#include <xcb/xproto.h>

#include <X11/Xlib.h>
#include <X11/Xft/Xft.h>
#include <X11/extensions/Xrender.h>

/* ------------------------------------------------------------------------- */
/* Wire structs shared with backend/x11/x11.blood (keep the two in sync)                   */
/* ------------------------------------------------------------------------- */

typedef struct WmScreen {
    uint32_t root;
    int32_t width;
    int32_t height;
} WmScreen;

typedef struct WmPoint {
    int32_t x;
    int32_t y;
} WmPoint;

typedef struct WmGeometry {
    int32_t x, y, w, h, border;
} WmGeometry;

/* One entry of the X11 visibility transaction (see backend/x11/visibility.rs
 * in the Rust original): visible clients are positioned at x/y/w/h first,
 * invisible/hidden clients are parked at negative x. `border` is the client's
 * model border width, used to compute the parked offset. */
typedef struct WmVisEntry {
    uint32_t win;
    int32_t x, y, w, h, border;
    uint8_t visible;
    uint8_t pad[3];
} WmVisEntry;

typedef struct WmWinAttrs {
    int32_t class_;
    uint8_t override_redirect;
    uint8_t mapped;
    uint8_t pad[2];
} WmWinAttrs;

typedef struct WmOutput {
    uint8_t name[32];
    int32_t x, y, w, h;
    uint8_t connected;
    uint8_t active;
    uint8_t primary;
    uint8_t pad;
    uint32_t refresh_milli;
    uint32_t rotation;
} WmOutput;

/* Event kinds; mirrored by instantwm.EV_* constants in backend/x11/x11.blood. */
enum {
    WM_EVENT_NONE = 0,
    WM_EVENT_BUTTON_PRESS = 1,
    WM_EVENT_BUTTON_RELEASE = 2,
    WM_EVENT_MOTION = 3,
    WM_EVENT_KEY_PRESS = 4,
    WM_EVENT_KEY_RELEASE = 5,
    WM_EVENT_MAP_REQUEST = 6,
    WM_EVENT_CONFIGURE_REQUEST = 7,
    WM_EVENT_DESTROY_NOTIFY = 8,
    WM_EVENT_UNMAP_NOTIFY = 9,
    WM_EVENT_PROPERTY_NOTIFY = 10,
    WM_EVENT_CLIENT_MESSAGE = 11,
    WM_EVENT_FOCUS_IN = 12,
    WM_EVENT_FOCUS_OUT = 13,
    WM_EVENT_ENTER = 14,
    WM_EVENT_LEAVE = 15,
    WM_EVENT_EXPOSE = 16,
    WM_EVENT_MAPPING_NOTIFY = 17,
    WM_EVENT_RANDR_SCREEN_CHANGE = 18,
    WM_EVENT_RANDR_NOTIFY = 19,
    WM_EVENT_XI_RAW_MOTION = 20,
    WM_EVENT_CONFIGURE_NOTIFY = 21,
    WM_EVENT_REPARENT_NOTIFY = 22,
    WM_EVENT_CREATE_NOTIFY = 23,
    WM_EVENT_SELECTION_CLEAR = 24,
    WM_EVENT_SELECTION_REQUEST = 25,
    WM_EVENT_ERROR = 26,
    WM_EVENT_MAP_NOTIFY = 27,
};

/*
 * Flat event record. Pointer events put the event-relative coordinates in
 * x/y and the root coordinates in w/h; geometry-ish events (Configure,
 * Expose, RandR) use x/y/w/h as their area. `mode` carries focus/notify/
 * mapping sub-codes, `synthetic` the send_event bit.
 */
typedef struct WmEvent {
    uint32_t kind;
    uint32_t pad0;
    uint64_t win;
    int32_t x, y, w, h, border;
    uint32_t keysym;
    uint64_t atom;
    int64_t data[5];
    uint16_t mods;
    uint8_t button;
    uint8_t keycode;
    uint8_t mode;
    uint8_t synthetic;
    uint8_t pad1[2];
} WmEvent;

/* Layout contract with the @repr(C) mirrors in backend/x11/x11.blood. */
_Static_assert(sizeof(WmScreen) == 12, "WmScreen layout");
_Static_assert(sizeof(WmPoint) == 8, "WmPoint layout");
_Static_assert(sizeof(WmGeometry) == 20, "WmGeometry layout");
_Static_assert(sizeof(WmVisEntry) == 28, "WmVisEntry layout");
_Static_assert(sizeof(WmWinAttrs) == 8, "WmWinAttrs layout");
_Static_assert(sizeof(WmOutput) == 60, "WmOutput layout");
_Static_assert(sizeof(WmEvent) == 96, "WmEvent layout");
_Static_assert(offsetof(WmEvent, win) == 8, "WmEvent.win offset");
_Static_assert(offsetof(WmEvent, data) == 48, "WmEvent.data offset");
_Static_assert(offsetof(WmEvent, mods) == 88, "WmEvent.mods offset");

/* RandR configuration wire structs (shared with backend/x11/x11.blood, moved from the
 * RandR configuration section). */

typedef struct WmRandrOutput {
    uint8_t name[32];
    uint32_t output;
    uint32_t crtc;
    uint32_t mode;
    int32_t x, y;
    uint32_t w, h;
    uint32_t rotation;
    uint32_t refresh_milli;
    uint32_t rotations;
    uint8_t connected;
    uint8_t active;
    uint8_t pad[2];
} WmRandrOutput;

typedef struct WmModeInfo {
    uint32_t id;
    uint32_t w, h;
    uint32_t refresh_milli;
} WmModeInfo;

typedef struct WmRandrCrtc {
    uint32_t crtc;
    uint32_t output;
    uint32_t mode;
    int32_t x, y;
    uint32_t w, h;
    uint32_t rotation;
} WmRandrCrtc;

_Static_assert(sizeof(WmRandrOutput) == 76, "WmRandrOutput layout");
_Static_assert(sizeof(WmModeInfo) == 16, "WmModeInfo layout");
_Static_assert(sizeof(WmRandrCrtc) == 32, "WmRandrCrtc layout");

/* ------------------------------------------------------------------------- */
/* Host state                                                                 */
/* ------------------------------------------------------------------------- */

#define WM_MAX_FONTS 32
#define WM_MAX_CURSORS 16
#define WM_MAX_ATOMS 128
#define WM_NOMATCH 64

typedef struct WmFont {
    XftFont *xfont;
    FcPattern *pattern;
    int owns_pattern;
    uint32_t role; /* 0 = text, 1 = icon */
    int ascent;
    int descent;
    int height;
} WmFont;

typedef struct WmHost {
    int open;
    xcb_connection_t *conn;
    int screen_num;
    xcb_screen_t *screen;
    uint32_t root;
    uint8_t randr_event_base;
    uint8_t xinput_event_base;
    uint8_t xinput_opcode;

    /* Xlib connection: Xft drawing only. */
    Display *dpy;
    int xscreen;
    Visual *visual;
    Colormap colormap;
    int depth;

    struct {
        char name[64];
        uint32_t atom;
    } atoms[WM_MAX_ATOMS];
    int atom_count;

    uint8_t min_keycode;
    uint8_t max_keycode;
    uint8_t keysyms_per_code;
    uint32_t *keysyms;
    uint8_t modmap[8 * 8];
    uint32_t modmap_len;
    uint32_t modmap_per;
    uint16_t numlock_mask;

    WmFont fonts[WM_MAX_FONTS];
    int font_count;
    uint32_t nomatches[WM_NOMATCH];
    int nomatch_count;

    Pixmap drawable;
    GC gc;
    XftDraw *xft_draw;
    int draw_w;
    int draw_h;
    uint64_t draw_target;

    struct {
        uint32_t shape;
        Cursor cursor;
    } cursors[WM_MAX_CURSORS];
    int cursor_count;
} WmHost;

/* The single host instance is owned by Blood (backend/x11/x11_core_host.blood)
 * and stored in BLOOD_SLOT_X11_CORE. Modules still access its fields through
 * `g_host`; the accessor returns the current C-heap WmHost allocation and
 * must not be cached across wm_open/wm_close. */
WmHost *wm_x11_host_ptr(void);
#define g_host (*wm_x11_host_ptr())

/* Layout contract with the @repr(C) mirrors in the Blood X11 hosts. */
_Static_assert(sizeof(WmHost) == 10728, "WmHost layout");
_Static_assert(offsetof(WmHost, conn) == 8, "WmHost.conn offset");
_Static_assert(offsetof(WmHost, screen) == 24, "WmHost.screen offset");
_Static_assert(offsetof(WmHost, root) == 32, "WmHost.root offset");
_Static_assert(offsetof(WmHost, dpy) == 40, "WmHost.dpy offset");
_Static_assert(offsetof(WmHost, visual) == 56, "WmHost.visual offset");
_Static_assert(offsetof(WmHost, colormap) == 64, "WmHost.colormap offset");
_Static_assert(sizeof(WmFont) == 40, "WmFont layout");
_Static_assert(offsetof(WmFont, xfont) == 0, "WmFont.xfont offset");
_Static_assert(offsetof(WmFont, pattern) == 8, "WmFont.pattern offset");
_Static_assert(offsetof(WmFont, owns_pattern) == 16, "WmFont.owns_pattern offset");
_Static_assert(offsetof(WmFont, role) == 20, "WmFont.role offset");
_Static_assert(offsetof(WmFont, ascent) == 24, "WmFont.ascent offset");
_Static_assert(offsetof(WmFont, descent) == 28, "WmFont.descent offset");
_Static_assert(offsetof(WmFont, height) == 32, "WmFont.height offset");
_Static_assert(offsetof(WmHost, xscreen) == 48, "WmHost.xscreen offset");
_Static_assert(offsetof(WmHost, depth) == 72, "WmHost.depth offset");
_Static_assert(offsetof(WmHost, cursors) == 10464, "WmHost.cursors offset");
_Static_assert(offsetof(WmHost, cursor_count) == 10720, "WmHost.cursor_count offset");
_Static_assert(offsetof(WmHost, open) == 0, "WmHost.open offset");
_Static_assert(offsetof(WmHost, xinput_event_base) == 37, "WmHost.xinput_event_base offset");
_Static_assert(offsetof(WmHost, min_keycode) == 8784, "WmHost.min_keycode offset");
_Static_assert(offsetof(WmHost, max_keycode) == 8785, "WmHost.max_keycode offset");
_Static_assert(offsetof(WmHost, keysyms_per_code) == 8786, "WmHost.keysyms_per_code offset");
_Static_assert(offsetof(WmHost, keysyms) == 8792, "WmHost.keysyms offset");
_Static_assert(offsetof(WmHost, modmap) == 8800, "WmHost.modmap offset");
_Static_assert(offsetof(WmHost, modmap_len) == 8864, "WmHost.modmap_len offset");
_Static_assert(offsetof(WmHost, modmap_per) == 8868, "WmHost.modmap_per offset");
_Static_assert(offsetof(WmHost, numlock_mask) == 8872, "WmHost.numlock_mask offset");
_Static_assert(sizeof(xcb_void_cookie_t) == 4, "xcb_void_cookie_t layout");
_Static_assert(sizeof(xcb_grab_pointer_cookie_t) == 4, "xcb_grab_pointer_cookie_t layout");
_Static_assert(sizeof(xcb_query_pointer_cookie_t) == 4, "xcb_query_pointer_cookie_t layout");
_Static_assert(sizeof(xcb_setup_t) == 40, "xcb_setup_t layout");
_Static_assert(offsetof(xcb_setup_t, min_keycode) == 34, "xcb_setup_t.min_keycode offset");
_Static_assert(offsetof(xcb_setup_t, max_keycode) == 35, "xcb_setup_t.max_keycode offset");
_Static_assert(sizeof(xcb_get_keyboard_mapping_reply_t) == 32, "xcb keyboard mapping reply layout");
_Static_assert(sizeof(xcb_get_modifier_mapping_reply_t) == 32, "xcb modifier mapping reply layout");
_Static_assert(sizeof(xcb_grab_pointer_reply_t) == 8, "xcb_grab_pointer_reply_t layout");
_Static_assert(offsetof(xcb_grab_pointer_reply_t, status) == 1, "xcb_grab_pointer_reply_t.status offset");
_Static_assert(sizeof(xcb_query_pointer_reply_t) == 28, "xcb_query_pointer_reply_t layout");
_Static_assert(offsetof(xcb_query_pointer_reply_t, root_x) == 16, "xcb_query_pointer_reply_t.root_x offset");
_Static_assert(offsetof(xcb_query_pointer_reply_t, root_y) == 18, "xcb_query_pointer_reply_t.root_y offset");
_Static_assert(offsetof(xcb_query_pointer_reply_t, mask) == 24, "xcb_query_pointer_reply_t.mask offset");
_Static_assert(sizeof(xcb_input_xi_query_version_reply_t) == 32, "xcb xi query version reply layout");
_Static_assert(offsetof(xcb_input_xi_query_version_reply_t, major_version) == 8, "xcb xi version major offset");
_Static_assert(offsetof(xcb_input_xi_query_version_reply_t, minor_version) == 10, "xcb xi version minor offset");
_Static_assert(sizeof(xcb_input_event_mask_t) == 4, "xcb_input_event_mask_t layout");
_Static_assert(offsetof(WmHost, font_count) == 10160, "WmHost.font_count offset");
_Static_assert(offsetof(WmHost, nomatches) == 10164, "WmHost.nomatches offset");
_Static_assert(offsetof(WmHost, nomatch_count) == 10420, "WmHost.nomatch_count offset");
_Static_assert(offsetof(WmHost, drawable) == 10424, "WmHost.drawable offset");
_Static_assert(offsetof(WmHost, gc) == 10432, "WmHost.gc offset");
_Static_assert(offsetof(WmHost, xft_draw) == 10440, "WmHost.xft_draw offset");
_Static_assert(offsetof(WmHost, draw_w) == 10448, "WmHost.draw_w offset");
_Static_assert(offsetof(WmHost, draw_h) == 10452, "WmHost.draw_h offset");
_Static_assert(offsetof(WmHost, draw_target) == 10456, "WmHost.draw_target offset");
_Static_assert(sizeof(XftFont) == 32, "XftFont layout");
_Static_assert(offsetof(XftFont, ascent) == 0, "XftFont.ascent offset");
_Static_assert(offsetof(XftFont, descent) == 4, "XftFont.descent offset");
_Static_assert(offsetof(XftFont, height) == 8, "XftFont.height offset");
_Static_assert(sizeof(XftColor) == 16, "XftColor layout");
_Static_assert(sizeof(XGlyphInfo) == 12, "XGlyphInfo layout");
_Static_assert(offsetof(XGlyphInfo, xOff) == 8, "XGlyphInfo.xOff offset");
_Static_assert(sizeof(XRenderColor) == 8, "XRenderColor layout");
_Static_assert(sizeof(XImage) == 136, "XImage layout");
_Static_assert(offsetof(XImage, red_mask) == 56, "XImage.red_mask offset");
_Static_assert(offsetof(XImage, green_mask) == 64, "XImage.green_mask offset");
_Static_assert(offsetof(XImage, blue_mask) == 72, "XImage.blue_mask offset");

/* ------------------------------------------------------------------------- */
/* Cross-module prototypes                                                    */
/* ------------------------------------------------------------------------- */

/* --- backend/x11/x11_core_host.blood: host state, lifecycle, errors, atoms, event pump --- */
int host_ready(void);
/* cstr_arg is an inline helper in host_text_util.h (shared with Wayland). */
/* One-shot stderr warning for a backend table overflow (see backend/x11/x11_core_host.blood). */
void wm_warn_once(uint32_t slot);
uint32_t atom_intern_cached(const char *name);
int check_void(xcb_void_cookie_t cookie);
uint64_t wm_open(const uint8_t *display, size_t display_len);
void wm_close(uint64_t handle);
int32_t wm_fd(uint64_t handle);
uint32_t wm_error_count(uint64_t handle);
/* Round-trip accounting (benchmarks): every awaited xcb reply bumps one
 * counter, readable and resettable from Blood via XcbHost.round_trips /
 * XcbHost.reset_round_trips. Counter only: no behaviour change. */
void wm_rt_tick(void);
uint64_t wm_round_trips(void);
void wm_reset_round_trips(void);
int32_t wm_flush(uint64_t handle);
int32_t wm_screen(uint64_t handle, WmScreen *out);
uint64_t wm_intern_atom(uint64_t handle, const uint8_t *name, size_t name_len);
int32_t wm_poll_event(uint64_t handle, WmEvent *ev);

/* --- backend/x11/x11_window_host.blood: window management requests, properties, focus, message sends, cursors, selections --- */
int32_t wm_configure(uint64_t win, int32_t x, int32_t y, int32_t w, int32_t h, int32_t border);
int32_t wm_map(uint64_t win);
int32_t wm_unmap(uint64_t win);
int32_t wm_set_border_color(uint64_t win, uint32_t pixel);
/* Test/diagnostic hook: the window's current border pixel, or ~0 on error. */
uint64_t wm_get_border_color(uint64_t win);
int32_t wm_raise(uint64_t win);
int32_t wm_focus(uint64_t win);
uint64_t wm_get_focus(uint64_t handle);
int32_t wm_kill(uint64_t win);
int32_t wm_send_client_message(uint64_t win, uint64_t type_atom, const int64_t *data);
int32_t wm_send_manager_message(uint64_t win, uint64_t manager_atom, const int64_t *data);
int32_t wm_send_configure(uint64_t win, int32_t x, int32_t y, int32_t w, int32_t h, int32_t border);
int32_t wm_set_active_window(uint64_t win);
int32_t wm_change_property32(uint64_t win, uint64_t prop, uint64_t type_atom, const uint32_t *values, size_t values_len);
int32_t wm_change_property8(uint64_t win, uint64_t prop, uint64_t type_atom, const uint8_t *data, size_t data_len);
uint32_t wm_get_property32(uint64_t win, uint64_t prop, uint32_t *out, size_t out_len);
uint32_t wm_get_property8(uint64_t win, uint64_t prop, uint8_t *out, size_t out_len);
int32_t wm_delete_property(uint64_t win, uint64_t prop);
int32_t wm_get_window_attributes(uint64_t win, WmWinAttrs *out);
uint32_t wm_query_tree(uint64_t handle, uint32_t *out, size_t out_len);
int32_t wm_get_geometry(uint64_t win, WmGeometry *out);
int32_t wm_select_input(uint64_t win, uint32_t mask);
/* Event mask selected on `win` by this connection (0 on failure). */
uint32_t wm_get_event_mask(uint64_t win);
/* Test hook: deliver a synthetic ButtonPress (kind 1) / ButtonRelease (2)
 * through the server's event-mask selection, like a real pointer click. */
int32_t wm_test_send_button(uint64_t win, uint32_t kind, int32_t x, int32_t y,
                            uint8_t button, uint16_t state);
uint64_t wm_create_bar_window(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t background);
uint64_t wm_create_overlay_window(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t background);
int32_t wm_set_cursor(uint32_t shape);
void wm_cursors_release(void);
xcb_cursor_t wm_cursor_for_shape(uint32_t shape);
void wm_cursor_note_root(xcb_cursor_t cursor);
void wm_cursor_note_grab(xcb_cursor_t cursor);
uint32_t wm_test_last_root_cursor(void);
uint32_t wm_test_last_grab_cursor(void);
uint64_t wm_test_create_client_window(int32_t w, int32_t h);
int32_t wm_change_save_set(uint64_t win, uint32_t insert);
int32_t wm_set_selection_owner(uint64_t win, uint64_t atom);

/* Release Blood-owned window-host state (border-color cache in
 * backend/x11/x11_window_host.blood). Called from wm_close. */
void wm_x11_window_teardown(void);

/* --- EWMH / visibility transaction helpers (backend/x11/x11_window_host.blood) --- */
/* Create the 1x1 _NET_SUPPORTING_WM_CHECK window (unmapped). */
uint64_t wm_create_wm_check_window(void);
/* Map/unmap a managed client without generating MapNotify/UnmapNotify for
 * this connection's root/client masks; restores the masks under a server
 * grab, mirroring Rust subscriptions::suppress_unmap. */
int32_t wm_map_client(uint64_t win, uint32_t root_mask, uint32_t client_mask);
int32_t wm_unmap_client(uint64_t win, uint32_t root_mask, uint32_t client_mask);
/* Apply the visibility transaction (visible entries first, then parked
 * offscreen entries) under one server grab. */
int32_t wm_apply_visibility(const WmVisEntry *entries, size_t len);

/* --- X11 session environment (backend/x11/x11_core_host.blood; Rust backend/x11/session.rs) --- */
int32_t wm_wayland_session_alive(void);
int32_t wm_env_set(const uint8_t *name, size_t name_len, const uint8_t *value, size_t value_len);
int32_t wm_env_unset(const uint8_t *name, size_t name_len);
/* Best-effort systemctl/dbus-update-activation-environment notification. */
int32_t wm_session_env_notify(void);

/* --- backend/x11/x11_input_host.blood: keyboard/modifier mapping, key/button/pointer grabs, server grabs, XInput2 --- */
uint32_t wm_get_keymap(uint32_t *out, size_t out_len);
uint32_t wm_get_modifier_mapping(uint8_t *out, size_t out_len);
uint32_t wm_keysym_from_code(uint64_t handle, uint8_t code, uint8_t column);
uint16_t wm_numlock_mask(uint64_t handle);
int32_t wm_grab_key(uint16_t mods, uint8_t keycode);
int32_t wm_ungrab_key(uint16_t mods, uint8_t keycode);
int32_t wm_grab_button(uint64_t win, uint8_t button, uint16_t mods, uint32_t event_mask);
int32_t wm_ungrab_button(uint64_t win, uint8_t button, uint16_t mods);
int32_t wm_grab_buttons(uint64_t win, uint16_t base_mask, uint16_t numlock_mask);
int32_t wm_ungrab_buttons(uint64_t win);
int32_t wm_grab_pointer(uint64_t win, uint32_t cursor_shape);
int32_t wm_ungrab_pointer(void);
int32_t wm_allow_events(uint8_t mode);
int32_t wm_warp_pointer(int32_t x, int32_t y);
int32_t wm_query_pointer(WmPoint *out);
int32_t wm_query_pointer_mask(void);
int32_t wm_grab_server(void);
int32_t wm_ungrab_server(void);
uint32_t wm_xi_query_version(uint64_t handle);
int32_t wm_xi_select_raw_motion(uint64_t handle, uint32_t root);
int32_t wm_xi_select_window_motion(uint64_t win);
/* Release Blood-owned input state and free the keysym array (wm_close). */
void wm_x11_input_teardown(void);

/* --- backend/x11/x11_draw_host.blood: Xft fonts, text measurement, drawing surface, rect/text/image drawing, release --- */
void release_draw(void);
void release_fonts(void);
int32_t wm_fonts_load(const uint8_t *text_family, size_t text_family_len, int32_t text_size_x10, const uint8_t *icon_family, size_t icon_family_len, int32_t icon_size_x10);
int32_t wm_font_height(uint32_t role);
int32_t wm_font_ascent(uint32_t role);
int32_t wm_text_width(const uint8_t *text, size_t text_len, uint32_t role);
int32_t wm_draw_begin(uint64_t win, int32_t w, int32_t h);
int32_t wm_draw_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb);
int32_t wm_draw_text(int32_t x, int32_t baseline, const uint8_t *text, size_t text_len, uint32_t argb, uint32_t role, int32_t clip_w);
int32_t wm_draw_present(uint64_t win);
int32_t wm_draw_image(const uint8_t *rgba, size_t rgba_len, int32_t x, int32_t y, int32_t w, int32_t h);

/* --- backend/x11/x11_randr_host.blood: RandR outputs/modes and CRTC configuration --- */
uint32_t wm_outputs(uint64_t handle, WmOutput *out, size_t out_len);
uint32_t wm_randr_outputs(uint64_t handle, WmRandrOutput *out, size_t out_len);
uint32_t wm_output_modes(uint64_t handle, uint32_t output, WmModeInfo *out, size_t out_len);
int32_t wm_randr_resize(uint16_t width, uint16_t height);
int32_t wm_randr_configure(const WmRandrCrtc *r);
/* Write the RandR `_VARIABLE_REFRESH` output property (VRR on/off). */
int32_t wm_randr_set_vrr(uint64_t handle, uint32_t output, int32_t enabled);
/* UPower LidIsClosed: 1 closed, 0 open, -1 unavailable (cached ~500 ms). */
int32_t wm_lid_state(void);
/* Test hook: the mode refresh formula on a synthetic timing. */
uint32_t wm_test_mode_refresh_milli(uint32_t dot_clock, uint16_t htotal, uint16_t vtotal, uint32_t flags);
/* Release the C-allocated RandR host state (called from wm_close). */
void wm_x11_randr_teardown(void);

/* --- backend/x11/x11_tray_host.blood: XEmbed tray window/selection helpers and message slice forms --- */
void wm_tray_host_teardown(void);
uint64_t wm_create_tray_window(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t background);
int32_t wm_tray_configure(int32_t show, int32_t spacing);
int32_t wm_tray_set_bar(uint32_t win);
int32_t wm_tray_width(void);
int32_t wm_reparent_window(uint64_t win, uint64_t parent, int32_t x, int32_t y);
uint32_t wm_query_tree_of(uint64_t win, uint32_t *out, size_t out_len);
uint64_t wm_get_selection_owner(uint64_t atom);
int32_t wm_send_client_message_slice(uint64_t win, uint64_t type_atom, const int64_t *data, size_t data_len);
int32_t wm_send_manager_message_slice(uint64_t win, uint64_t manager_atom, const int64_t *data, size_t data_len);

/* ------------------------------------------------------------------------- */
/* Round-trip accounting                                                      */
/* ------------------------------------------------------------------------- */
/* Every helper below blocks waiting for a server reply, so each call is one
 * round trip. Wrapping the reply helpers here counts all of them without
 * touching the call sites: a function-like macro is not expanded inside its
 * own expansion, so `xcb_get_property_reply(...)` still calls the real libxcb
 * function. Keep this list in sync with the `*_reply(` calls in the Blood X11 hosts. */
#define xcb_intern_atom_reply(...) (wm_rt_tick(), xcb_intern_atom_reply(__VA_ARGS__))
#define xcb_request_check(...) (wm_rt_tick(), xcb_request_check(__VA_ARGS__))
#define xcb_get_geometry_reply(...) (wm_rt_tick(), xcb_get_geometry_reply(__VA_ARGS__))
#define xcb_get_input_focus_reply(...) (wm_rt_tick(), xcb_get_input_focus_reply(__VA_ARGS__))
#define xcb_get_keyboard_mapping_reply(...) (wm_rt_tick(), xcb_get_keyboard_mapping_reply(__VA_ARGS__))
#define xcb_get_modifier_mapping_reply(...) (wm_rt_tick(), xcb_get_modifier_mapping_reply(__VA_ARGS__))
#define xcb_get_property_reply(...) (wm_rt_tick(), xcb_get_property_reply(__VA_ARGS__))
#define xcb_get_selection_owner_reply(...) (wm_rt_tick(), xcb_get_selection_owner_reply(__VA_ARGS__))
#define xcb_get_window_attributes_reply(...) (wm_rt_tick(), xcb_get_window_attributes_reply(__VA_ARGS__))
#define xcb_grab_pointer_reply(...) (wm_rt_tick(), xcb_grab_pointer_reply(__VA_ARGS__))
#define xcb_input_xi_query_version_reply(...) (wm_rt_tick(), xcb_input_xi_query_version_reply(__VA_ARGS__))
#define xcb_query_pointer_reply(...) (wm_rt_tick(), xcb_query_pointer_reply(__VA_ARGS__))
#define xcb_query_tree_reply(...) (wm_rt_tick(), xcb_query_tree_reply(__VA_ARGS__))
#define xcb_randr_get_crtc_info_reply(...) (wm_rt_tick(), xcb_randr_get_crtc_info_reply(__VA_ARGS__))
#define xcb_randr_get_output_info_reply(...) (wm_rt_tick(), xcb_randr_get_output_info_reply(__VA_ARGS__))
#define xcb_randr_get_output_primary_reply(...) (wm_rt_tick(), xcb_randr_get_output_primary_reply(__VA_ARGS__))
#define xcb_randr_get_screen_resources_current_reply(...) (wm_rt_tick(), xcb_randr_get_screen_resources_current_reply(__VA_ARGS__))
#define xcb_randr_set_crtc_config_reply(...) (wm_rt_tick(), xcb_randr_set_crtc_config_reply(__VA_ARGS__))

#endif /* INSTANTWM_X11_HOST_H */
