/*
 * x11_host.c - flat C host layer for the instantWM X11 backend.
 *
 * Why this file exists
 * --------------------
 * Blood never touches Xlib/xcb structs. This shim owns the protocol state and
 * exposes only flat, scalar-shaped entry points prefixed `wm_`. Everything is
 * driven over one xcb connection; a second Xlib Display is opened lazily and
 * used *only* for Xft text/font drawing (Xft has no xcb API), exactly like the
 * Rust original's DrawContext. Both connections talk to the same server, so
 * window ids created through xcb are valid drawables for Xlib.
 *
 * Ownership / lifetime
 * --------------------
 * The X11 backend is single-instance and single-threaded, so the host state is
 * one process-global `g_host`; the `uint64_t` handle returned by wm_open is a
 * pointer to it (non-zero on success). That global C state is why
 * instantwm.XcbHost is declared as a non-shareable extern service on the Blood
 * side. wm_close releases every resource the host allocated.
 *
 * Conventions
 * -----------
 * - `[u8]`/`[u32]` arguments arrive as (pointer, length).
 * - Out parameters arrive as pointers to @repr(C) structs declared in x11.blood.
 * - Functions returning int32 answer 1/0 (ok/failed) unless documented.
 * - Requests whose failure matters are checked; every reply is freed.
 */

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
/* Wire structs shared with x11.blood (keep the two in sync)                   */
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
} WmOutput;

/* Event kinds; mirrored by instantwm.EV_* constants in x11.blood. */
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

/* Layout contract with the @repr(C) mirrors in x11.blood. */
_Static_assert(sizeof(WmScreen) == 12, "WmScreen layout");
_Static_assert(sizeof(WmPoint) == 8, "WmPoint layout");
_Static_assert(sizeof(WmGeometry) == 20, "WmGeometry layout");
_Static_assert(sizeof(WmWinAttrs) == 8, "WmWinAttrs layout");
_Static_assert(sizeof(WmOutput) == 56, "WmOutput layout");
_Static_assert(sizeof(WmEvent) == 96, "WmEvent layout");
_Static_assert(offsetof(WmEvent, win) == 8, "WmEvent.win offset");
_Static_assert(offsetof(WmEvent, data) == 48, "WmEvent.data offset");
_Static_assert(offsetof(WmEvent, mods) == 88, "WmEvent.mods offset");

/* ------------------------------------------------------------------------- */
/* Host state                                                                 */
/* ------------------------------------------------------------------------- */

#define WM_MAX_FONTS 32
#define WM_MAX_CURSORS 16
#define WM_MAX_ATOMS 64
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

static WmHost g_host;

/* Xlib's default error handler exits the process. A window manager must
 * survive drawing races (for example a bar window destroyed mid-frame), so
 * errors are counted and logged instead; wm_error_count reports them. */
static int g_x_errors;

static int x_error_handler(Display *dpy, XErrorEvent *e) {
    (void)dpy;
    g_x_errors++;
    fprintf(stderr, "x11_host: X error %d (request %d.%d, resource 0x%lx)\n",
            e->error_code, e->request_code, e->minor_code, e->resourceid);
    return 0;
}

static uint64_t host_handle(void) { return (uint64_t)(uintptr_t)&g_host; }

/* Defined below; wm_open reuses the same teardown path. */
void wm_close(uint64_t handle);
int32_t wm_send_client_message(uint64_t win, uint64_t type_atom, const int64_t *data);

static int host_ready(void) { return g_host.open && g_host.conn != NULL; }

/* Copy a length-delimited argument into `buf` as a NUL-terminated string.
 * Returns NULL for an empty span (meaning "default"/absent). */
static const char *cstr_arg(const uint8_t *data, size_t len, char *buf, size_t cap) {
    if (data == NULL || len == 0 || cap == 0) return NULL;
    size_t n = len < cap - 1 ? len : cap - 1;
    memcpy(buf, data, n);
    buf[n] = 0;
    return buf;
}

static uint32_t atom_intern_cached(const char *name) {
    if (name == NULL || name[0] == 0) return 0;
    for (int i = 0; i < g_host.atom_count; i++) {
        if (strcmp(g_host.atoms[i].name, name) == 0) return g_host.atoms[i].atom;
    }
    xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(
        g_host.conn, xcb_intern_atom(g_host.conn, 0, (uint16_t)strlen(name), name), NULL);
    if (reply == NULL) return 0;
    uint32_t atom = reply->atom;
    free(reply);
    if (atom != 0 && g_host.atom_count < WM_MAX_ATOMS) {
        snprintf(g_host.atoms[g_host.atom_count].name, 64, "%s", name);
        g_host.atoms[g_host.atom_count].atom = atom;
        g_host.atom_count++;
    }
    return atom;
}

static int check_void(xcb_void_cookie_t cookie) {
    xcb_generic_error_t *error = xcb_request_check(g_host.conn, cookie);
    if (error != NULL) {
        free(error);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Connection lifecycle                                                       */
/* ------------------------------------------------------------------------- */

static void release_draw(void) {
    if (g_host.dpy != NULL) {
        if (g_host.xft_draw != NULL) XftDrawDestroy(g_host.xft_draw);
        if (g_host.drawable != 0) XFreePixmap(g_host.dpy, g_host.drawable);
        if (g_host.gc != NULL) XFreeGC(g_host.dpy, g_host.gc);
        for (int i = 0; i < g_host.cursor_count; i++) {
            if (g_host.cursors[i].cursor != 0) XFreeCursor(g_host.dpy, g_host.cursors[i].cursor);
        }
    }
    g_host.xft_draw = NULL;
    g_host.drawable = 0;
    g_host.gc = NULL;
    g_host.draw_w = 0;
    g_host.draw_h = 0;
    g_host.cursor_count = 0;
}

static void release_fonts(void) {
    for (int i = 0; i < g_host.font_count; i++) {
        WmFont *f = &g_host.fonts[i];
        if (f->owns_pattern && f->pattern != NULL) FcPatternDestroy(f->pattern);
        if (f->xfont != NULL && g_host.dpy != NULL) XftFontClose(g_host.dpy, f->xfont);
    }
    g_host.font_count = 0;
    g_host.nomatch_count = 0;
}

/* Open the xcb connection (and the Xlib drawing connection).
 * `display` is a UTF-8 name; an empty span means $DISPLAY. Returns the opaque
 * handle, or 0 when the xcb connection could not be established. */
uint64_t wm_open(const uint8_t *display, size_t display_len) {
    if (g_host.open) wm_close(host_handle());
    memset(&g_host, 0, sizeof g_host);

    char namebuf[256];
    const char *name = cstr_arg(display, display_len, namebuf, sizeof namebuf);

    int screen_num = 0;
    g_host.conn = xcb_connect(name, &screen_num);
    if (g_host.conn == NULL || xcb_connection_has_error(g_host.conn)) {
        if (g_host.conn != NULL) xcb_disconnect(g_host.conn);
        memset(&g_host, 0, sizeof g_host);
        return 0;
    }
    g_host.screen_num = screen_num;
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(g_host.conn));
    for (int i = 0; i < screen_num && it.rem > 0; i++) xcb_screen_next(&it);
    g_host.screen = it.data;
    if (g_host.screen == NULL) {
        xcb_disconnect(g_host.conn);
        memset(&g_host, 0, sizeof g_host);
        return 0;
    }
    g_host.root = g_host.screen->root;

    const xcb_query_extension_reply_t *ext =
        xcb_get_extension_data(g_host.conn, &xcb_randr_id);
    if (ext != NULL && ext->present) g_host.randr_event_base = ext->first_event;
    ext = xcb_get_extension_data(g_host.conn, &xcb_input_id);
    if (ext != NULL && ext->present) g_host.xinput_event_base = ext->first_event;

    /* Drawing connection. Failure is not fatal: the WM core is pure xcb. */
    g_host.dpy = XOpenDisplay(name);
    if (g_host.dpy != NULL) {
        g_host.xscreen = DefaultScreen(g_host.dpy);
        g_host.visual = DefaultVisual(g_host.dpy, g_host.xscreen);
        g_host.colormap = DefaultColormap(g_host.dpy, g_host.xscreen);
        g_host.depth = DefaultDepth(g_host.dpy, g_host.xscreen);
        g_x_errors = 0;
        XSetErrorHandler(x_error_handler);
        FcInit();
        XftInit(NULL);
    }

    g_host.open = 1;
    return host_handle();
}

/* Close both connections and release every resource. */
void wm_close(uint64_t handle) {
    (void)handle;
    release_fonts();
    release_draw();
    if (g_host.dpy != NULL) XCloseDisplay(g_host.dpy);
    free(g_host.keysyms);
    if (g_host.conn != NULL) xcb_disconnect(g_host.conn);
    memset(&g_host, 0, sizeof g_host);
}

int32_t wm_fd(uint64_t handle) {
    (void)handle;
    if (!host_ready()) return -1;
    return xcb_get_file_descriptor(g_host.conn);
}

/* Number of asynchronous Xlib errors since wm_open (for diagnostics/tests). */
uint32_t wm_error_count(uint64_t handle) {
    (void)handle;
    return (uint32_t)g_x_errors;
}

/* Flush both connections so buffered requests reach the server. */
int32_t wm_flush(uint64_t handle) {
    (void)handle;
    if (!host_ready()) return 0;
    xcb_flush(g_host.conn);
    if (g_host.dpy != NULL) XFlush(g_host.dpy);
    return 1;
}

/* Fill the root window id and screen dimensions. */
int32_t wm_screen(uint64_t handle, WmScreen *out) {
    (void)handle;
    if (!host_ready() || out == NULL) return 0;
    out->root = g_host.root;
    out->width = (int32_t)g_host.screen->width_in_pixels;
    out->height = (int32_t)g_host.screen->height_in_pixels;
    return 1;
}

/* Intern `name` and remember it in the small cache used by convenience ops. */
uint64_t wm_intern_atom(uint64_t handle, const uint8_t *name, size_t name_len) {
    (void)handle;
    if (!host_ready() || name == NULL || name_len == 0) return 0;
    char buf[64];
    if (name_len >= sizeof buf) return 0; /* no silent truncation */
    const char *s = cstr_arg(name, name_len, buf, sizeof buf);
    if (s == NULL) return 0;
    return atom_intern_cached(s);
}

/* ------------------------------------------------------------------------- */
/* Event pump                                                                 */
/* ------------------------------------------------------------------------- */

static void event_zero(WmEvent *ev) { memset(ev, 0, sizeof *ev); }

/* Decode one UTF-8 scalar; invalid input yields U+FFFD and consumes 1 byte. */
static size_t utf8_next(const uint8_t *s, size_t len, size_t at, uint32_t *cp) {
    uint8_t b = s[at];
    if (b < 0x80) {
        *cp = b;
        return 1;
    }
    size_t need = 0;
    uint32_t v = 0;
    if ((b & 0xE0) == 0xC0) {
        need = 1;
        v = b & 0x1F;
    } else if ((b & 0xF0) == 0xE0) {
        need = 2;
        v = b & 0x0F;
    } else if ((b & 0xF8) == 0xF0) {
        need = 3;
        v = b & 0x07;
    } else {
        *cp = 0xFFFD;
        return 1;
    }
    if (at + need >= len) {
        *cp = 0xFFFD;
        return 1;
    }
    for (size_t i = 1; i <= need; i++) {
        uint8_t c = s[at + i];
        if ((c & 0xC0) != 0x80) {
            *cp = 0xFFFD;
            return 1;
        }
        v = (v << 6) | (c & 0x3F);
    }
    *cp = v;
    return need + 1;
}

/* Nerd Font icon ranges (same policy as the Rust bar text code). */
static uint32_t role_for_cp(uint32_t cp) {
    if ((cp >= 0xE000 && cp <= 0xF8FF) || (cp >= 0xF0000 && cp <= 0xFFFFD) ||
        (cp >= 0x100000 && cp <= 0x10FFFD) || (cp >= 0x23FB && cp <= 0x23FE) || cp == 0x2B58) {
        return 1;
    }
    return 0;
}

/* Read one xcb event. Unknown events are skipped by looping. Returns 1 when
 * `ev` was filled, 0 when the queue is empty. */
int32_t wm_poll_event(uint64_t handle, WmEvent *ev) {
    (void)handle;
    if (!host_ready() || ev == NULL) return 0;
    for (;;) {
        xcb_generic_event_t *raw = xcb_poll_for_event(g_host.conn);
        if (raw == NULL) return 0;
        uint8_t type = raw->response_type & 0x7F;
        event_zero(ev);
        int known = 1;
        switch (type) {
            case 0: { /* error */
                xcb_generic_error_t *e = (xcb_generic_error_t *)raw;
                ev->kind = WM_EVENT_ERROR;
                ev->win = e->resource_id;
                ev->data[0] = e->error_code;
                ev->data[1] = e->major_code;
                ev->data[2] = e->minor_code;
                break;
            }
            case XCB_BUTTON_PRESS: {
                xcb_button_press_event_t *e = (xcb_button_press_event_t *)raw;
                ev->kind = WM_EVENT_BUTTON_PRESS;
                ev->win = e->event;
                ev->x = e->event_x;
                ev->y = e->event_y;
                ev->w = e->root_x;
                ev->h = e->root_y;
                ev->button = e->detail;
                ev->mods = e->state;
                ev->data[0] = e->time;
                break;
            }
            case XCB_BUTTON_RELEASE: {
                xcb_button_release_event_t *e = (xcb_button_release_event_t *)raw;
                ev->kind = WM_EVENT_BUTTON_RELEASE;
                ev->win = e->event;
                ev->x = e->event_x;
                ev->y = e->event_y;
                ev->w = e->root_x;
                ev->h = e->root_y;
                ev->button = e->detail;
                ev->mods = e->state;
                ev->data[0] = e->time;
                break;
            }
            case XCB_MOTION_NOTIFY: {
                xcb_motion_notify_event_t *e = (xcb_motion_notify_event_t *)raw;
                ev->kind = WM_EVENT_MOTION;
                ev->win = e->event;
                ev->x = e->event_x;
                ev->y = e->event_y;
                ev->w = e->root_x;
                ev->h = e->root_y;
                ev->mods = e->state;
                ev->data[0] = e->time;
                break;
            }
            case XCB_KEY_PRESS:
            case XCB_KEY_RELEASE: {
                xcb_key_press_event_t *e = (xcb_key_press_event_t *)raw;
                ev->kind = type == XCB_KEY_PRESS ? WM_EVENT_KEY_PRESS : WM_EVENT_KEY_RELEASE;
                ev->win = e->event;
                ev->keycode = e->detail;
                ev->mods = e->state;
                ev->data[0] = e->time;
                ev->x = e->root_x;
                ev->y = e->root_y;
                if (g_host.keysyms != NULL && e->detail >= g_host.min_keycode &&
                    e->detail <= g_host.max_keycode) {
                    uint32_t off = (uint32_t)(e->detail - g_host.min_keycode) *
                                   g_host.keysyms_per_code;
                    ev->keysym = g_host.keysyms[off];
                }
                break;
            }
            case XCB_MAP_REQUEST: {
                xcb_map_request_event_t *e = (xcb_map_request_event_t *)raw;
                ev->kind = WM_EVENT_MAP_REQUEST;
                ev->win = e->window;
                ev->data[0] = e->parent;
                break;
            }
            case XCB_CONFIGURE_REQUEST: {
                xcb_configure_request_event_t *e = (xcb_configure_request_event_t *)raw;
                ev->kind = WM_EVENT_CONFIGURE_REQUEST;
                ev->win = e->window;
                ev->x = e->x;
                ev->y = e->y;
                ev->w = (int32_t)e->width;
                ev->h = (int32_t)e->height;
                ev->border = e->border_width;
                ev->mode = (uint8_t)(e->value_mask & 0xFF);
                ev->data[0] = e->value_mask;
                ev->data[1] = e->parent;
                ev->data[2] = e->sibling;
                ev->data[3] = e->stack_mode;
                break;
            }
            case XCB_DESTROY_NOTIFY: {
                xcb_destroy_notify_event_t *e = (xcb_destroy_notify_event_t *)raw;
                ev->kind = WM_EVENT_DESTROY_NOTIFY;
                ev->win = e->window;
                ev->atom = e->event;
                break;
            }
            case XCB_UNMAP_NOTIFY: {
                xcb_unmap_notify_event_t *e = (xcb_unmap_notify_event_t *)raw;
                ev->kind = WM_EVENT_UNMAP_NOTIFY;
                ev->win = e->window;
                ev->synthetic = (raw->response_type & 0x80) ? 1 : 0;
                ev->data[0] = e->event;
                ev->data[1] = e->from_configure;
                break;
            }
            case XCB_PROPERTY_NOTIFY: {
                xcb_property_notify_event_t *e = (xcb_property_notify_event_t *)raw;
                ev->kind = WM_EVENT_PROPERTY_NOTIFY;
                ev->win = e->window;
                ev->atom = e->atom;
                ev->mode = (uint8_t)e->state;
                ev->data[0] = e->time;
                break;
            }
            case XCB_CLIENT_MESSAGE: {
                xcb_client_message_event_t *e = (xcb_client_message_event_t *)raw;
                ev->kind = WM_EVENT_CLIENT_MESSAGE;
                ev->win = e->window;
                ev->atom = e->type;
                for (int i = 0; i < 5; i++) ev->data[i] = e->data.data32[i];
                break;
            }
            case XCB_FOCUS_IN:
            case XCB_FOCUS_OUT: {
                xcb_focus_in_event_t *e = (xcb_focus_in_event_t *)raw;
                ev->kind = type == XCB_FOCUS_IN ? WM_EVENT_FOCUS_IN : WM_EVENT_FOCUS_OUT;
                ev->win = e->event;
                ev->mode = (uint8_t)e->mode;
                ev->data[0] = e->detail;
                break;
            }
            case XCB_ENTER_NOTIFY:
            case XCB_LEAVE_NOTIFY: {
                xcb_enter_notify_event_t *e = (xcb_enter_notify_event_t *)raw;
                ev->kind = type == XCB_ENTER_NOTIFY ? WM_EVENT_ENTER : WM_EVENT_LEAVE;
                ev->win = e->event;
                ev->x = e->event_x;
                ev->y = e->event_y;
                ev->w = e->root_x;
                ev->h = e->root_y;
                ev->mode = (uint8_t)e->mode;
                ev->data[0] = e->detail;
                ev->data[1] = e->time;
                break;
            }
            case XCB_EXPOSE: {
                xcb_expose_event_t *e = (xcb_expose_event_t *)raw;
                ev->kind = WM_EVENT_EXPOSE;
                ev->win = e->window;
                ev->x = e->x;
                ev->y = e->y;
                ev->w = (int32_t)e->width;
                ev->h = (int32_t)e->height;
                ev->data[0] = e->count;
                break;
            }
            case XCB_MAPPING_NOTIFY: {
                xcb_mapping_notify_event_t *e = (xcb_mapping_notify_event_t *)raw;
                ev->kind = WM_EVENT_MAPPING_NOTIFY;
                ev->mode = (uint8_t)e->request;
                ev->data[0] = e->first_keycode;
                ev->data[1] = e->count;
                break;
            }
            case XCB_CONFIGURE_NOTIFY: {
                xcb_configure_notify_event_t *e = (xcb_configure_notify_event_t *)raw;
                ev->kind = WM_EVENT_CONFIGURE_NOTIFY;
                ev->win = e->window;
                ev->x = e->x;
                ev->y = e->y;
                ev->w = (int32_t)e->width;
                ev->h = (int32_t)e->height;
                ev->border = e->border_width;
                ev->atom = e->above_sibling;
                ev->data[0] = e->event;
                ev->data[1] = e->override_redirect;
                break;
            }
            case XCB_REPARENT_NOTIFY: {
                xcb_reparent_notify_event_t *e = (xcb_reparent_notify_event_t *)raw;
                ev->kind = WM_EVENT_REPARENT_NOTIFY;
                ev->win = e->window;
                ev->atom = e->parent;
                ev->x = e->x;
                ev->y = e->y;
                ev->data[0] = e->event;
                break;
            }
            case XCB_CREATE_NOTIFY: {
                xcb_create_notify_event_t *e = (xcb_create_notify_event_t *)raw;
                ev->kind = WM_EVENT_CREATE_NOTIFY;
                ev->win = e->window;
                ev->atom = e->parent;
                ev->x = e->x;
                ev->y = e->y;
                ev->w = (int32_t)e->width;
                ev->h = (int32_t)e->height;
                ev->border = e->border_width;
                ev->data[0] = e->override_redirect;
                break;
            }
            case XCB_SELECTION_CLEAR: {
                xcb_selection_clear_event_t *e = (xcb_selection_clear_event_t *)raw;
                ev->kind = WM_EVENT_SELECTION_CLEAR;
                ev->win = e->owner;
                ev->atom = e->selection;
                ev->data[0] = e->time;
                break;
            }
            case XCB_SELECTION_REQUEST: {
                xcb_selection_request_event_t *e = (xcb_selection_request_event_t *)raw;
                ev->kind = WM_EVENT_SELECTION_REQUEST;
                ev->win = e->owner;
                ev->atom = e->selection;
                ev->data[0] = e->requestor;
                ev->data[1] = e->target;
                ev->data[2] = e->property;
                ev->data[3] = e->time;
                break;
            }
            case XCB_MAP_NOTIFY: {
                xcb_map_notify_event_t *e = (xcb_map_notify_event_t *)raw;
                ev->kind = WM_EVENT_MAP_NOTIFY;
                ev->win = e->window;
                ev->data[0] = e->event;
                ev->data[1] = e->override_redirect;
                break;
            }
            default:
                known = 0;
                break;
        }
        if (!known) {
            /* RandR and XInput events live above the core range. */
            if (g_host.randr_event_base != 0 &&
                type == g_host.randr_event_base + XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
                xcb_randr_screen_change_notify_event_t *e =
                    (xcb_randr_screen_change_notify_event_t *)raw;
                ev->kind = WM_EVENT_RANDR_SCREEN_CHANGE;
                ev->win = e->root;
                ev->w = (int32_t)e->width;
                ev->h = (int32_t)e->height;
                ev->data[0] = e->timestamp;
                known = 1;
            } else if (g_host.randr_event_base != 0 &&
                       type == g_host.randr_event_base + XCB_RANDR_NOTIFY) {
                xcb_randr_notify_event_t *e = (xcb_randr_notify_event_t *)raw;
                ev->kind = WM_EVENT_RANDR_NOTIFY;
                ev->mode = (uint8_t)e->subCode;
                switch (e->subCode) {
                    case XCB_RANDR_NOTIFY_CRTC_CHANGE:
                        ev->win = e->u.cc.window;
                        ev->atom = e->u.cc.crtc;
                        ev->x = e->u.cc.x;
                        ev->y = e->u.cc.y;
                        ev->w = (int32_t)e->u.cc.width;
                        ev->h = (int32_t)e->u.cc.height;
                        ev->data[0] = e->u.cc.timestamp;
                        break;
                    case XCB_RANDR_NOTIFY_OUTPUT_CHANGE:
                        ev->win = e->u.oc.window;
                        ev->atom = e->u.oc.output;
                        ev->data[0] = e->u.oc.timestamp;
                        ev->data[1] = e->u.oc.crtc;
                        ev->data[2] = e->u.oc.mode;
                        break;
                    case XCB_RANDR_NOTIFY_OUTPUT_PROPERTY:
                        ev->win = e->u.op.window;
                        ev->atom = e->u.op.atom;
                        ev->data[0] = e->u.op.timestamp;
                        break;
                    default:
                        break;
                }
                known = 1;
            } else if (g_host.xinput_event_base != 0 &&
                       type == g_host.xinput_event_base + XCB_INPUT_RAW_MOTION) {
                xcb_input_raw_motion_event_t *e = (xcb_input_raw_motion_event_t *)raw;
                ev->kind = WM_EVENT_XI_RAW_MOTION;
                ev->data[0] = e->time;
                known = 1;
            }
        }
        free(raw);
        if (known) return 1;
    }
}

/* ------------------------------------------------------------------------- */
/* Window management requests                                                 */
/* ------------------------------------------------------------------------- */

int32_t wm_configure(uint64_t win, int32_t x, int32_t y, int32_t w, int32_t h,
                     int32_t border) {
    if (!host_ready()) return 0;
    uint32_t values[5] = {(uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h,
                          (uint32_t)border};
    uint16_t mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                    XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_BORDER_WIDTH;
    return check_void(xcb_configure_window_checked(g_host.conn, (xcb_window_t)win, mask, values));
}

int32_t wm_map(uint64_t win) {
    if (!host_ready()) return 0;
    return check_void(xcb_map_window_checked(g_host.conn, (xcb_window_t)win));
}

int32_t wm_unmap(uint64_t win) {
    if (!host_ready()) return 0;
    return check_void(xcb_unmap_window_checked(g_host.conn, (xcb_window_t)win));
}

/* Set the border pixel color of `win`. */
int32_t wm_set_border_color(uint64_t win, uint32_t pixel) {
    if (!host_ready()) return 0;
    uint32_t values[1] = {pixel};
    return check_void(xcb_change_window_attributes_checked(
        g_host.conn, (xcb_window_t)win, XCB_CW_BORDER_PIXEL, values));
}

/* Raise `win` to the top of the stack. */
int32_t wm_raise(uint64_t win) {
    if (!host_ready()) return 0;
    uint32_t values[1] = {XCB_STACK_MODE_ABOVE};
    return check_void(xcb_configure_window_checked(
        g_host.conn, (xcb_window_t)win, XCB_CONFIG_WINDOW_STACK_MODE, values));
}

/* Give `win` the keyboard focus (Parent focus). `win == 0` focuses
 * PointerRoot instead, the ICCCM hand-back used when nothing is focused. */
int32_t wm_focus(uint64_t win) {
    if (!host_ready()) return 0;
    if (win == 0) {
        return check_void(xcb_set_input_focus_checked(
            g_host.conn, XCB_INPUT_FOCUS_POINTER_ROOT, g_host.root, XCB_CURRENT_TIME));
    }
    return check_void(xcb_set_input_focus_checked(g_host.conn, XCB_INPUT_FOCUS_PARENT,
                                                 (xcb_window_t)win, XCB_CURRENT_TIME));
}

/* Current keyboard-focus window, or 0 for PointerRoot/None. */
uint64_t wm_get_focus(uint64_t handle) {
    (void)handle;
    if (!host_ready()) return 0;
    xcb_get_input_focus_reply_t *reply =
        xcb_get_input_focus_reply(g_host.conn, xcb_get_input_focus(g_host.conn), NULL);
    if (reply == NULL) return 0;
    uint32_t focus = reply->focus;
    free(reply);
    if (focus == XCB_NONE || focus == XCB_INPUT_FOCUS_POINTER_ROOT) return 0;
    return focus;
}

/* Terminate every client owning `win` (XKillClient). */
int32_t wm_kill(uint64_t win) {
    if (!host_ready()) return 0;
    return check_void(xcb_kill_client_checked(g_host.conn, (xcb_window_t)win));
}

/* Send WM_PROTOCOLS/WM_DELETE_WINDOW when the client advertises it.
 * Returns 1 when the message was sent, 0 when unsupported/failed. */
int32_t wm_send_wm_delete(uint64_t win) {
    if (!host_ready()) return 0;
    uint32_t protocols = atom_intern_cached("WM_PROTOCOLS");
    uint32_t del = atom_intern_cached("WM_DELETE_WINDOW");
    if (protocols == 0 || del == 0) return 0;
    xcb_get_property_reply_t *reply = xcb_get_property_reply(
        g_host.conn,
        xcb_get_property(g_host.conn, 0, (xcb_window_t)win, protocols, XCB_ATOM_ATOM, 0, 32),
        NULL);
    int supported = 0;
    if (reply != NULL) {
        if (reply->format == 32) {
            uint32_t n = (uint32_t)xcb_get_property_value_length(reply) / 4u;
            const uint32_t *vals = (const uint32_t *)xcb_get_property_value(reply);
            for (uint32_t i = 0; i < n; i++) {
                if (vals[i] == del) supported = 1;
            }
        }
        free(reply);
    }
    if (!supported) return 0;
    int64_t data[5] = {(int64_t)del, 0, 0, 0, 0};
    return wm_send_client_message(win, protocols, data);
}

/* Send a 32-bit ClientMessage. Root-directed messages use the substructure
 * masks a WM subscribes to; client-directed messages use no event mask. */
int32_t wm_send_client_message(uint64_t win, uint64_t type_atom, const int64_t *data) {
    if (!host_ready() || data == NULL) return 0;
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = (xcb_window_t)win;
    ev.type = (xcb_atom_t)type_atom;
    for (int i = 0; i < 5; i++) ev.data.data32[i] = (uint32_t)data[i];
    uint32_t mask = (xcb_window_t)win == g_host.root
                       ? (XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
                          XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY)
                       : XCB_EVENT_MASK_NO_EVENT;
    return check_void(xcb_send_event_checked(g_host.conn, 0, (xcb_window_t)win, mask,
                                             (const char *)&ev));
}

/* Send a synthetic ConfigureNotify (ICCCM: tell a window where it ended up). */
int32_t wm_send_configure(uint64_t win, int32_t x, int32_t y, int32_t w, int32_t h,
                         int32_t border) {
    if (!host_ready()) return 0;
    xcb_configure_notify_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CONFIGURE_NOTIFY;
    ev.event = (xcb_window_t)win;
    ev.window = (xcb_window_t)win;
    ev.x = (int16_t)x;
    ev.y = (int16_t)y;
    ev.width = (uint16_t)w;
    ev.height = (uint16_t)h;
    ev.border_width = (uint16_t)border;
    return check_void(xcb_send_event_checked(g_host.conn, 0, (xcb_window_t)win,
                                             XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                                             (const char *)&ev));
}

/* MANAGER client message used by the XEmbed tray protocol. */
int32_t wm_send_manager_message(uint64_t win, uint64_t manager_atom, const int64_t *data) {
    if (!host_ready() || data == NULL) return 0;
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = (xcb_window_t)win;
    ev.type = (xcb_atom_t)manager_atom;
    for (int i = 0; i < 5; i++) ev.data.data32[i] = (uint32_t)data[i];
    return check_void(xcb_send_event_checked(g_host.conn, 0, g_host.root,
                                             XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                                             (const char *)&ev));
}

/* Publish _NET_ACTIVE_WINDOW on the root window (0 clears it). */
int32_t wm_set_active_window(uint64_t win) {
    if (!host_ready()) return 0;
    uint32_t atom = atom_intern_cached("_NET_ACTIVE_WINDOW");
    if (atom == 0) return 0;
    if (win == 0) {
        return check_void(xcb_delete_property_checked(g_host.conn, g_host.root, atom));
    }
    uint32_t value[1] = {(uint32_t)win};
    return check_void(xcb_change_property_checked(
        g_host.conn, XCB_PROP_MODE_REPLACE, g_host.root, atom, XCB_ATOM_WINDOW, 32, 1,
        value));
}

/* Replace a 32-bit property. `values` is (ptr, count). */
int32_t wm_change_property32(uint64_t win, uint64_t prop, uint64_t type_atom,
                             const uint32_t *values, size_t values_len) {
    if (!host_ready()) return 0;
    return check_void(xcb_change_property_checked(
        g_host.conn, XCB_PROP_MODE_REPLACE, (xcb_window_t)win, (xcb_atom_t)prop,
        (xcb_atom_t)type_atom, 32, (uint32_t)values_len, values));
}

/* Replace an 8-bit property. `data` is (ptr, length in bytes). */
int32_t wm_change_property8(uint64_t win, uint64_t prop, uint64_t type_atom,
                            const uint8_t *data, size_t data_len) {
    if (!host_ready()) return 0;
    return check_void(xcb_change_property_checked(
        g_host.conn, XCB_PROP_MODE_REPLACE, (xcb_window_t)win, (xcb_atom_t)prop,
        (xcb_atom_t)type_atom, 8, (uint32_t)data_len, data));
}

/* Read a 32-bit property into `out` (capacity out_len elements).
 * Returns the property's element count (may exceed out_len when truncated). */
uint32_t wm_get_property32(uint64_t win, uint64_t prop, uint32_t *out, size_t out_len) {
    if (!host_ready()) return 0;
    if (out == NULL) out_len = 0;
    xcb_get_property_reply_t *reply = xcb_get_property_reply(
        g_host.conn,
        xcb_get_property(g_host.conn, 0, (xcb_window_t)win, (xcb_atom_t)prop, XCB_ATOM_ANY,
                         0, (uint32_t)out_len),
        NULL);
    if (reply == NULL) return 0;
    uint32_t total = 0;
    if (reply->format == 32) {
        uint32_t n = (uint32_t)xcb_get_property_value_length(reply) / 4u;
        const uint32_t *vals = (const uint32_t *)xcb_get_property_value(reply);
        total = n;
        uint32_t copy = n < (uint32_t)out_len ? n : (uint32_t)out_len;
        for (uint32_t i = 0; i < copy; i++) out[i] = vals[i];
    }
    free(reply);
    return total;
}

/* Read an 8-bit property into `out` (capacity out_len bytes).
 * Returns the property's byte count (may exceed out_len when truncated). */
uint32_t wm_get_property8(uint64_t win, uint64_t prop, uint8_t *out, size_t out_len) {
    if (!host_ready()) return 0;
    if (out == NULL) out_len = 0;
    xcb_get_property_reply_t *reply = xcb_get_property_reply(
        g_host.conn,
        xcb_get_property(g_host.conn, 0, (xcb_window_t)win, (xcb_atom_t)prop, XCB_ATOM_ANY,
                         0, (uint32_t)((out_len + 3u) / 4u)),
        NULL);
    if (reply == NULL) return 0;
    uint32_t total = 0;
    if (reply->format == 8) {
        uint32_t n = (uint32_t)xcb_get_property_value_length(reply);
        const uint8_t *vals = (const uint8_t *)xcb_get_property_value(reply);
        total = n;
        uint32_t copy = n < (uint32_t)out_len ? n : (uint32_t)out_len;
        for (uint32_t i = 0; i < copy; i++) out[i] = vals[i];
    }
    free(reply);
    return total;
}

int32_t wm_delete_property(uint64_t win, uint64_t prop) {
    if (!host_ready()) return 0;
    return check_void(
        xcb_delete_property_checked(g_host.conn, (xcb_window_t)win, (xcb_atom_t)prop));
}

/* Window class / override-redirect / viewable state. */
int32_t wm_get_window_attributes(uint64_t win, WmWinAttrs *out) {
    if (!host_ready() || out == NULL) return 0;
    xcb_get_window_attributes_reply_t *reply = xcb_get_window_attributes_reply(
        g_host.conn, xcb_get_window_attributes(g_host.conn, (xcb_window_t)win), NULL);
    if (reply == NULL) return 0;
    out->class_ = (int32_t)reply->_class;
    out->override_redirect = reply->override_redirect ? 1 : 0;
    out->mapped = reply->map_state == XCB_MAP_STATE_VIEWABLE ? 1 : 0;
    out->pad[0] = 0;
    out->pad[1] = 0;
    free(reply);
    return 1;
}

/* Children of the root window. Returns the total child count; copies at most
 * out_len ids (call again with a larger buffer when truncated). */
uint32_t wm_query_tree(uint64_t handle, uint32_t *out, size_t out_len) {
    (void)handle;
    if (!host_ready()) return 0;
    xcb_query_tree_reply_t *reply = xcb_query_tree_reply(
        g_host.conn, xcb_query_tree(g_host.conn, g_host.root), NULL);
    if (reply == NULL) return 0;
    uint32_t n = (uint32_t)xcb_query_tree_children_length(reply);
    xcb_window_t *kids = xcb_query_tree_children(reply);
    uint32_t copy = n < (uint32_t)out_len ? n : (uint32_t)out_len;
    if (out != NULL) {
        for (uint32_t i = 0; i < copy; i++) out[i] = kids[i];
    }
    free(reply);
    return n;
}

int32_t wm_get_geometry(uint64_t win, WmGeometry *out) {
    if (!host_ready() || out == NULL) return 0;
    xcb_get_geometry_reply_t *reply = xcb_get_geometry_reply(
        g_host.conn, xcb_get_geometry(g_host.conn, (xcb_window_t)win), NULL);
    if (reply == NULL) return 0;
    out->x = reply->x;
    out->y = reply->y;
    out->w = (int32_t)reply->width;
    out->h = (int32_t)reply->height;
    out->border = reply->border_width;
    free(reply);
    return 1;
}

/* Subscribe `win` to an xcb event mask. */
int32_t wm_select_input(uint64_t win, uint32_t mask) {
    if (!host_ready()) return 0;
    uint32_t values[1] = {mask};
    return check_void(xcb_change_window_attributes_checked(
        g_host.conn, (xcb_window_t)win, XCB_CW_EVENT_MASK, values));
}

/* ------------------------------------------------------------------------- */
/* Keyboard                                                                   */
/* ------------------------------------------------------------------------- */

static int fetch_keymap(void) {
    if (!host_ready()) return 0;
    g_host.numlock_mask = 0;
    const xcb_setup_t *setup = xcb_get_setup(g_host.conn);
    uint8_t min = setup->min_keycode;
    uint8_t max = setup->max_keycode;
    xcb_get_keyboard_mapping_reply_t *reply = xcb_get_keyboard_mapping_reply(
        g_host.conn,
        xcb_get_keyboard_mapping(g_host.conn, min, (uint8_t)(max - min + 1)), NULL);
    if (reply == NULL) return 0;
    uint32_t per = reply->keysyms_per_keycode;
    uint32_t count = (uint32_t)(max - min + 1) * per;
    const uint32_t *syms = xcb_get_keyboard_mapping_keysyms(reply);
    uint32_t *copy = malloc((size_t)count * sizeof(uint32_t));
    if (copy == NULL) {
        free(reply);
        return 0;
    }
    memcpy(copy, syms, (size_t)count * sizeof(uint32_t));
    free(g_host.keysyms);
    g_host.keysyms = copy;
    g_host.min_keycode = min;
    g_host.max_keycode = max;
    g_host.keysyms_per_code = (uint8_t)per;
    free(reply);
    return 1;
}

static int fetch_modmap(void) {
    if (!host_ready()) return 0;
    g_host.numlock_mask = 0;
    xcb_get_modifier_mapping_reply_t *reply = xcb_get_modifier_mapping_reply(
        g_host.conn, xcb_get_modifier_mapping(g_host.conn), NULL);
    if (reply == NULL) return 0;
    uint32_t per = reply->keycodes_per_modifier;
    uint32_t n = 8u * per;
    if (n > sizeof g_host.modmap) n = sizeof g_host.modmap;
    memcpy(g_host.modmap, xcb_get_modifier_mapping_keycodes(reply), n);
    g_host.modmap_len = n;
    g_host.modmap_per = per;
    free(reply);
    return 1;
}

static uint32_t keysym_of(uint8_t code, uint8_t column) {
    if (g_host.keysyms == NULL || code < g_host.min_keycode || code > g_host.max_keycode) {
        return 0;
    }
    if (column >= g_host.keysyms_per_code) return 0;
    uint32_t off = (uint32_t)(code - g_host.min_keycode) * g_host.keysyms_per_code + column;
    return g_host.keysyms[off];
}

/* Copy the server keyboard mapping and return packed metadata:
 * min_keycode | max_keycode << 8 | keysyms_per_keycode << 16. */
uint32_t wm_get_keymap(uint32_t *out, size_t out_len) {
    if (!fetch_keymap()) return 0;
    uint32_t count = (uint32_t)(g_host.max_keycode - g_host.min_keycode + 1) *
                     g_host.keysyms_per_code;
    uint32_t copy = count < (uint32_t)out_len ? count : (uint32_t)out_len;
    if (out != NULL) {
        for (uint32_t i = 0; i < copy; i++) out[i] = g_host.keysyms[i];
    }
    return (uint32_t)g_host.min_keycode | ((uint32_t)g_host.max_keycode << 8) |
           ((uint32_t)g_host.keysyms_per_code << 16);
}

/* Copy the modifier mapping (8 modifiers x keycodes_per_modifier bytes).
 * Returns keycodes_per_modifier. */
uint32_t wm_get_modifier_mapping(uint8_t *out, size_t out_len) {
    if (!fetch_modmap()) return 0;
    uint32_t copy = g_host.modmap_len < (uint32_t)out_len ? g_host.modmap_len
                                                         : (uint32_t)out_len;
    if (out != NULL) {
        for (uint32_t i = 0; i < copy; i++) out[i] = g_host.modmap[i];
    }
    return g_host.modmap_per;
}

uint32_t wm_keysym_from_code(uint64_t handle, uint8_t code, uint8_t column) {
    (void)handle;
    if (g_host.keysyms == NULL && !fetch_keymap()) return 0;
    return keysym_of(code, column);
}

/* Modifier bit Num Lock occupies (0 when the server maps no Num Lock key). */
uint16_t wm_numlock_mask(uint64_t handle) {
    (void)handle;
    if (g_host.numlock_mask != 0) return g_host.numlock_mask;
    if (g_host.keysyms == NULL && !fetch_keymap()) return 0;
    if (g_host.modmap_len == 0 && !fetch_modmap()) return 0;
    uint16_t mask = 0;
    for (uint32_t i = 0; i < g_host.modmap_len; i++) {
        if (keysym_of(g_host.modmap[i], 0) == 0xFF7F) { /* XK_Num_Lock */
            uint32_t mod = i / g_host.modmap_per;
            if (mod < 8) mask = (uint16_t)(1u << mod);
            break;
        }
    }
    g_host.numlock_mask = mask;
    return mask;
}

/* Passive key grab on the root window; 1 on success. */
int32_t wm_grab_key(uint16_t mods, uint8_t keycode) {
    if (!host_ready()) return 0;
    return check_void(xcb_grab_key_checked(g_host.conn, 0, g_host.root, mods, keycode,
                                          XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC));
}

int32_t wm_ungrab_key(uint16_t mods, uint8_t keycode) {
    if (!host_ready()) return 0;
    xcb_ungrab_key(g_host.conn, keycode, g_host.root, mods);
    return 1;
}

/* One passive button grab on `win`; 1 on success. */
int32_t wm_grab_button(uint64_t win, uint8_t button, uint16_t mods, uint32_t event_mask) {
    if (!host_ready()) return 0;
    return check_void(xcb_grab_button_checked(
        g_host.conn, 0, (xcb_window_t)win,
        event_mask != 0 ? event_mask : (XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE),
        XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_SYNC, XCB_NONE, XCB_NONE, button, mods));
}

int32_t wm_ungrab_button(uint64_t win, uint8_t button, uint16_t mods) {
    if (!host_ready()) return 0;
    xcb_ungrab_button(g_host.conn, button, (xcb_window_t)win, mods);
    return 1;
}

/* Grab buttons 1..3 with the four CapsLock/NumLock lock combinations.
 * `base_mask` is the chord modifier set, `numlock_mask` the server's Num Lock
 * bit. Stops and returns 0 on the first failed grab. */
int32_t wm_grab_buttons(uint64_t win, uint16_t base_mask, uint16_t numlock_mask) {
    uint16_t locks[4] = {0, numlock_mask, 1 /* CapsLock */,
                        (uint16_t)(numlock_mask | 1)};
    for (uint8_t button = 1; button <= 3; button++) {
        for (int i = 0; i < 4; i++) {
            if (!wm_grab_button(win, button, (uint16_t)(base_mask | locks[i]), 0)) return 0;
        }
    }
    return 1;
}

/* Release every button grab this WM owns on `win`. */
int32_t wm_ungrab_buttons(uint64_t win) {
    if (!host_ready()) return 0;
    xcb_ungrab_button(g_host.conn, XCB_BUTTON_INDEX_ANY, (xcb_window_t)win,
                      XCB_MOD_MASK_ANY);
    return 1;
}

/* Active pointer grab with press/release/motion delivery. 1 on success. */
int32_t wm_grab_pointer(uint64_t win) {
    if (!host_ready()) return 0;
    xcb_grab_pointer_reply_t *reply = xcb_grab_pointer_reply(
        g_host.conn,
        xcb_grab_pointer(g_host.conn, 0, (xcb_window_t)win,
                         XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                             XCB_EVENT_MASK_POINTER_MOTION,
                         XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
                         XCB_CURRENT_TIME),
        NULL);
    if (reply == NULL) return 0;
    int ok = reply->status == XCB_GRAB_STATUS_SUCCESS;
    free(reply);
    return ok;
}

int32_t wm_ungrab_pointer(void) {
    if (!host_ready()) return 0;
    xcb_ungrab_pointer(g_host.conn, XCB_CURRENT_TIME);
    return 1;
}

/* Replay/freeze the pointer after a grab (xcb_allow_events mode). */
int32_t wm_allow_events(uint8_t mode) {
    if (!host_ready()) return 0;
    xcb_allow_events(g_host.conn, mode, XCB_CURRENT_TIME);
    return 1;
}

int32_t wm_warp_pointer(int32_t x, int32_t y) {
    if (!host_ready()) return 0;
    xcb_warp_pointer(g_host.conn, XCB_NONE, g_host.root, 0, 0, 0, 0, (int16_t)x,
                     (int16_t)y);
    return 1;
}

/* Root-relative pointer position. */
int32_t wm_query_pointer(WmPoint *out) {
    if (!host_ready() || out == NULL) return 0;
    xcb_query_pointer_reply_t *reply = xcb_query_pointer_reply(
        g_host.conn, xcb_query_pointer(g_host.conn, g_host.root), NULL);
    if (reply == NULL) return 0;
    out->x = reply->root_x;
    out->y = reply->root_y;
    free(reply);
    return 1;
}

int32_t wm_grab_server(void) {
    if (!host_ready()) return 0;
    return check_void(xcb_grab_server_checked(g_host.conn));
}

int32_t wm_ungrab_server(void) {
    if (!host_ready()) return 0;
    xcb_ungrab_server(g_host.conn);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Windows, cursors, selections                                               */
/* ------------------------------------------------------------------------- */

/* Create an override-redirect bar window (unmapped). Returns the window id. */
uint64_t wm_create_bar_window(int32_t x, int32_t y, int32_t w, int32_t h,
                             uint32_t background) {
    if (!host_ready()) return 0;
    xcb_window_t win = xcb_generate_id(g_host.conn);
    /* values[] follows the lowest set bit of the mask:
     * BACK_PIXEL(bit 1), OVERRIDE_REDIRECT(bit 9), EVENT_MASK(bit 11). */
    uint32_t values[3] = {background, 1u /* override_redirect */,
                          XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                              XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_LEAVE_WINDOW};
    xcb_void_cookie_t cookie = xcb_create_window_checked(
        g_host.conn, XCB_COPY_FROM_PARENT, win, g_host.root, (int16_t)x, (int16_t)y,
        (uint16_t)w, (uint16_t)h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
        XCB_CW_OVERRIDE_REDIRECT | XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);
    if (!check_void(cookie)) return 0;
    return win;
}

/* Create an override-redirect helper window for WM overlays (insertion
 * preview strips, slop path surface, pointer-grab window). Unlike a bar it is
 * not mapped here and selects only Exposure: callers drive it with the
 * ordinary wm_configure/wm_map/wm_unmap/drawing requests. Returns the window
 * id, or 0 on failure. */
uint64_t wm_create_overlay_window(int32_t x, int32_t y, int32_t w, int32_t h,
                                  uint32_t background) {
    if (!host_ready()) return 0;
    xcb_window_t win = xcb_generate_id(g_host.conn);
    uint32_t values[3] = {background, 1u /* override_redirect */,
                          XCB_EVENT_MASK_EXPOSURE};
    xcb_void_cookie_t cookie = xcb_create_window_checked(
        g_host.conn, XCB_COPY_FROM_PARENT, win, g_host.root, (int16_t)x, (int16_t)y,
        (uint16_t)(w > 0 ? w : 1), (uint16_t)(h > 0 ? h : 1), 0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
        XCB_CW_OVERRIDE_REDIRECT | XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);
    if (!check_void(cookie)) return 0;
    return win;
}

/* Create (once) and install the root cursor for an X cursor shape. */
int32_t wm_set_cursor(uint32_t shape) {
    if (g_host.dpy == NULL) return 0;
    Cursor cursor = 0;
    for (int i = 0; i < g_host.cursor_count; i++) {
        if (g_host.cursors[i].shape == shape) {
            cursor = g_host.cursors[i].cursor;
            break;
        }
    }
    if (cursor == 0) {
        cursor = XCreateFontCursor(g_host.dpy, shape);
        if (cursor == 0) return 0;
        if (g_host.cursor_count < WM_MAX_CURSORS) {
            g_host.cursors[g_host.cursor_count].shape = shape;
            g_host.cursors[g_host.cursor_count].cursor = cursor;
            g_host.cursor_count++;
        }
    }
    XDefineCursor(g_host.dpy, DefaultRootWindow(g_host.dpy), cursor);
    XFlush(g_host.dpy);
    return 1;
}

/* Insert (1) or delete (0) `win` from the save set. */
int32_t wm_change_save_set(uint64_t win, uint32_t insert) {
    if (!host_ready()) return 0;
    return check_void(xcb_change_save_set_checked(
        g_host.conn, insert != 0 ? XCB_SET_MODE_INSERT : XCB_SET_MODE_DELETE,
        (xcb_window_t)win));
}

int32_t wm_set_selection_owner(uint64_t win, uint64_t atom) {
    if (!host_ready()) return 0;
    return check_void(xcb_set_selection_owner_checked(
        g_host.conn, (xcb_window_t)win, (xcb_atom_t)atom, XCB_CURRENT_TIME));
}

/* ------------------------------------------------------------------------- */
/* Fonts and drawing (Xlib + Xft)                                              */
/* ------------------------------------------------------------------------- */

static int font_append(XftFont *xfont, FcPattern *pattern, int owns_pattern,
                       uint32_t role) {
    if (xfont == NULL || g_host.font_count >= WM_MAX_FONTS) return -1;
    int idx = g_host.font_count++;
    WmFont *f = &g_host.fonts[idx];
    f->xfont = xfont;
    f->pattern = pattern;
    f->owns_pattern = owns_pattern;
    f->role = role;
    f->ascent = xfont->ascent;
    f->descent = xfont->descent;
    f->height = xfont->ascent + xfont->descent;
    return idx;
}

/* Load one named Xft font for a role. Returns the font index or -1. */
static int font_open_named(uint32_t role, const char *family, int32_t size_x10) {
    if (g_host.dpy == NULL || family == NULL) return -1;
    char pattern[256];
    int whole = size_x10 / 10;
    int frac = size_x10 % 10;
    if (frac < 0) frac = -frac;
    snprintf(pattern, sizeof pattern, "%s:pixelsize=%d.%d", family, whole, frac);

    XftFont *xfont = XftFontOpenName(g_host.dpy, g_host.xscreen, pattern);
    if (xfont == NULL) return -1;
    FcPattern *pat = FcNameParse((const FcChar8 *)pattern);
    if (pat == NULL) {
        XftFontClose(g_host.dpy, xfont);
        return -1;
    }
    int idx = font_append(xfont, pat, 1, role);
    if (idx < 0) {
        FcPatternDestroy(pat);
        XftFontClose(g_host.dpy, xfont);
    }
    return idx;
}

/* Load the two base faces (text and icon). Sizes are in tenths of a pixel.
 * Returns the number of faces loaded (0 when drawing is unavailable). */
int32_t wm_fonts_load(const uint8_t *text_family, size_t text_family_len,
                     int32_t text_size_x10, const uint8_t *icon_family,
                     size_t icon_family_len, int32_t icon_size_x10) {
    if (g_host.dpy == NULL) return 0;
    release_fonts();
    char textbuf[128];
    char iconbuf[128];
    const char *text = cstr_arg(text_family, text_family_len, textbuf, sizeof textbuf);
    const char *icon = cstr_arg(icon_family, icon_family_len, iconbuf, sizeof iconbuf);
    if (text != NULL) font_open_named(0, text, text_size_x10);
    if (icon != NULL) font_open_named(1, icon, icon_size_x10);
    return g_host.font_count;
}

static int nomatch_contains(uint32_t cp) {
    for (int i = 0; i < g_host.nomatch_count; i++) {
        if (g_host.nomatches[i] == cp) return 1;
    }
    return 0;
}

static void nomatch_add(uint32_t cp) {
    if (g_host.nomatch_count >= WM_NOMATCH) {
        memmove(g_host.nomatches, g_host.nomatches + 1,
                sizeof(uint32_t) * (WM_NOMATCH - 1));
        g_host.nomatch_count = WM_NOMATCH - 1;
    }
    g_host.nomatches[g_host.nomatch_count++] = cp;
}

/* Find (or load) a font covering `cp`; falls back to the role's base face. */
static int font_for_cp(uint32_t cp) {
    if (g_host.font_count == 0) return -1;
    uint32_t role = role_for_cp(cp);
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role &&
            XftCharExists(g_host.dpy, g_host.fonts[i].xfont, cp)) {
            return i;
        }
    }
    int base = -1;
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role) {
            base = i;
            break;
        }
    }
    if (base < 0) base = 0;
    if (nomatch_contains(cp)) return base;

    /* Fontconfig fallback, mirroring the Rust DrawContext::font_for_char. */
    int anchor = -1;
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role && g_host.fonts[i].pattern != NULL) {
            anchor = i;
            break;
        }
    }
    if (anchor < 0) {
        for (int i = 0; i < g_host.font_count; i++) {
            if (g_host.fonts[i].pattern != NULL) {
                anchor = i;
                break;
            }
        }
    }
    if (anchor >= 0) {
        FcCharSet *charset = FcCharSetCreate();
        if (charset != NULL) {
            FcCharSetAddChar(charset, cp);
            FcPattern *pat = FcPatternDuplicate(g_host.fonts[anchor].pattern);
            if (pat != NULL) {
                FcPatternAddCharSet(pat, FC_CHARSET, charset);
                FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
                FcConfigSubstitute(NULL, pat, FcMatchPattern);
                FcDefaultSubstitute(pat);
                XftResult result = 0;
                FcPattern *match =
                    XftFontMatch(g_host.dpy, g_host.xscreen, pat, &result);
                FcPatternDestroy(pat);
                if (match != NULL) {
                    /* XftFontOpenPattern takes ownership of `match`
                     * (also on failure), so it is never destroyed here. */
                    XftFont *xfont = XftFontOpenPattern(g_host.dpy, match);
                    if (xfont != NULL) {
                        if (XftCharExists(g_host.dpy, xfont, cp)) {
                            int idx = font_append(xfont, match, 0, role);
                            if (idx >= 0) {
                                FcCharSetDestroy(charset);
                                return idx;
                            }
                        }
                        XftFontClose(g_host.dpy, xfont);
                    }
                }
            }
            FcCharSetDestroy(charset);
        }
    }
    nomatch_add(cp);
    return base;
}

/* Line height of the first face for `role` (0 when not loaded). */
int32_t wm_font_height(uint32_t role) {
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role) return g_host.fonts[i].height;
    }
    return g_host.font_count > 0 ? g_host.fonts[0].height : 0;
}

int32_t wm_font_ascent(uint32_t role) {
    for (int i = 0; i < g_host.font_count; i++) {
        if (g_host.fonts[i].role == role) return g_host.fonts[i].ascent;
    }
    return g_host.font_count > 0 ? g_host.fonts[0].ascent : 0;
}

/* Advance width of a scalar in `font`. */
static uint32_t glyph_advance(XftFont *font, const uint8_t *bytes, size_t len) {
    XGlyphInfo ext;
    memset(&ext, 0, sizeof ext);
    XftTextExtentsUtf8(g_host.dpy, font, bytes, (int)len, &ext);
    return ext.xOff;
}

/* Sum the advance widths of `text`, selecting a face per scalar. */
int32_t wm_text_width(const uint8_t *text, size_t text_len, uint32_t role) {
    (void)role;
    if (g_host.dpy == NULL || text == NULL || text_len == 0) return 0;
    int32_t width = 0;
    size_t at = 0;
    while (at < text_len) {
        uint32_t cp = 0;
        size_t n = utf8_next(text, text_len, at, &cp);
        int fi = font_for_cp(cp);
        if (fi < 0) {
            at += n;
            continue;
        }
        width += (int32_t)glyph_advance(g_host.fonts[fi].xfont, text + at, n);
        at += n;
    }
    return width;
}

static int ensure_draw_surface(int32_t w, int32_t h) {
    if (g_host.dpy == NULL || w <= 0 || h <= 0) return 0;
    if (g_host.drawable != 0 && g_host.draw_w == w && g_host.draw_h == h &&
        g_host.xft_draw != NULL) {
        return 1;
    }
    if (g_host.xft_draw != NULL) {
        XftDrawDestroy(g_host.xft_draw);
        g_host.xft_draw = NULL;
    }
    if (g_host.drawable != 0) {
        XFreePixmap(g_host.dpy, g_host.drawable);
        g_host.drawable = 0;
    }
    g_host.drawable = XCreatePixmap(g_host.dpy, DefaultRootWindow(g_host.dpy), (unsigned)w,
                                   (unsigned)h, (unsigned)g_host.depth);
    if (g_host.drawable == 0) return 0;
    if (g_host.gc == NULL) {
        g_host.gc = XCreateGC(g_host.dpy, g_host.drawable, 0, NULL);
        if (g_host.gc == NULL) {
            XFreePixmap(g_host.dpy, g_host.drawable);
            g_host.drawable = 0;
            return 0;
        }
    }
    g_host.xft_draw =
        XftDrawCreate(g_host.dpy, g_host.drawable, g_host.visual, g_host.colormap);
    if (g_host.xft_draw == NULL) {
        XFreePixmap(g_host.dpy, g_host.drawable);
        g_host.drawable = 0;
        return 0;
    }
    g_host.draw_w = w;
    g_host.draw_h = h;
    return 1;
}

/* Bind the off-screen surface to `win` and size it to w x h. The target is
 * round-tripped on the xcb connection first: drawing goes through a second
 * (Xlib) connection, and the server must already know the window id before
 * Xlib submits a request against it. */
int32_t wm_draw_begin(uint64_t win, int32_t w, int32_t h) {
    if (!host_ready() || win == 0) return 0;
    xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(
        g_host.conn, xcb_get_geometry(g_host.conn, (xcb_drawable_t)win), NULL);
    if (geometry == NULL) return 0;
    free(geometry);
    if (!ensure_draw_surface(w, h)) return 0;
    g_host.draw_target = win;
    return 1;
}

static XRenderColor render_color(uint32_t argb) {
    uint32_t a = (argb >> 24) & 0xFF;
    uint32_t r = ((argb >> 16) & 0xFF) * a / 255;
    uint32_t g = ((argb >> 8) & 0xFF) * a / 255;
    uint32_t b = (argb & 0xFF) * a / 255;
    XRenderColor c;
    c.red = (unsigned short)(r * 0x101);
    c.green = (unsigned short)(g * 0x101);
    c.blue = (unsigned short)(b * 0x101);
    c.alpha = (unsigned short)(a * 0x101);
    return c;
}

/* Fill a rectangle with a straight (non-premultiplied) ARGB color. */
int32_t wm_draw_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb) {
    if (g_host.xft_draw == NULL || w <= 0 || h <= 0) return 0;
    XftColor color;
    XRenderColor rc = render_color(argb);
    if (!XftColorAllocValue(g_host.dpy, g_host.visual, g_host.colormap, &rc, &color)) {
        return 0;
    }
    XftDrawRect(g_host.xft_draw, &color, x, y, (unsigned)w, (unsigned)h);
    XftColorFree(g_host.dpy, g_host.visual, g_host.colormap, &color);
    return 1;
}

/* Draw `text` at x with the given baseline. `clip_w` > 0 stops before the
 * first scalar that would overflow it. Returns the advance drawn. */
int32_t wm_draw_text(int32_t x, int32_t baseline, const uint8_t *text, size_t text_len,
                     uint32_t argb, uint32_t role, int32_t clip_w) {
    (void)role;
    if (g_host.xft_draw == NULL || text == NULL || text_len == 0) return 0;
    XftColor color;
    XRenderColor rc = render_color(argb);
    if (!XftColorAllocValue(g_host.dpy, g_host.visual, g_host.colormap, &rc, &color)) {
        return 0;
    }
    int32_t pen = x;
    size_t at = 0;
    while (at < text_len) {
        uint32_t cp = 0;
        size_t n = utf8_next(text, text_len, at, &cp);
        int fi = font_for_cp(cp);
        if (fi < 0) break;
        WmFont *font = &g_host.fonts[fi];
        uint32_t adv = glyph_advance(font->xfont, text + at, n);
        if (clip_w > 0 && pen - x + (int32_t)adv > clip_w) break;
        XftDrawStringUtf8(g_host.xft_draw, &color, font->xfont, pen, baseline, text + at, n);
        pen += (int32_t)adv;
        at += n;
    }
    XftColorFree(g_host.dpy, g_host.visual, g_host.colormap, &color);
    return pen - x;
}

/* Blit the off-screen surface to `win` and flush both connections. */
int32_t wm_draw_present(uint64_t win) {
    if (g_host.dpy == NULL || g_host.drawable == 0 || g_host.gc == NULL) return 0;
    xcb_window_t target = (xcb_window_t)(win != 0 ? win : g_host.draw_target);
    if (target == 0) return 0;
    XCopyArea(g_host.dpy, g_host.drawable, (Drawable)target, g_host.gc, 0, 0,
              (unsigned)g_host.draw_w, (unsigned)g_host.draw_h, 0, 0);
    XFlush(g_host.dpy);
    if (g_host.conn != NULL) xcb_flush(g_host.conn);
    return 1;
}

static unsigned channel_shift(unsigned long mask) {
    unsigned shift = 0;
    if (mask == 0) return 0;
    while ((mask & 1u) == 0) {
        mask >>= 1;
        shift++;
    }
    return shift;
}

/* Alpha-blend a non-premultiplied RGBA8 image into the off-screen surface. */
int32_t wm_draw_image(const uint8_t *rgba, size_t rgba_len, int32_t x, int32_t y,
                      int32_t w, int32_t h) {
    if (g_host.dpy == NULL || g_host.drawable == 0 || rgba == NULL) return 0;
    if (w <= 0 || h <= 0) return 0;
    if (rgba_len < (size_t)w * (size_t)h * 4u) return 0;
    if (x < 0 || y < 0 || x + w > g_host.draw_w || y + h > g_host.draw_h) return 0;
    XImage *img = XGetImage(g_host.dpy, g_host.drawable, x, y, (unsigned)w, (unsigned)h,
                            AllPlanes, ZPixmap);
    if (img == NULL) return 0;
    unsigned rs = channel_shift(img->red_mask);
    unsigned gs = channel_shift(img->green_mask);
    unsigned bs = channel_shift(img->blue_mask);
    uint32_t rm = (uint32_t)(img->red_mask >> rs);
    uint32_t gm = (uint32_t)(img->green_mask >> gs);
    uint32_t bm = (uint32_t)(img->blue_mask >> bs);
    /* Blend in 0..255, then rescale to each channel's real width (RGB565 and
     * friends have less than 8 bits per channel). */
    for (int row = 0; row < h; row++) {
        for (int col = 0; col < w; col++) {
            const uint8_t *p = rgba + ((size_t)row * (size_t)w + (size_t)col) * 4u;
            unsigned long dst = XGetPixel(img, col, row);
            uint32_t dr = (uint32_t)((dst & img->red_mask) >> rs);
            uint32_t dg = (uint32_t)((dst & img->green_mask) >> gs);
            uint32_t db = (uint32_t)((dst & img->blue_mask) >> bs);
            if (rm != 0) dr = dr * 255u / rm;
            if (gm != 0) dg = dg * 255u / gm;
            if (bm != 0) db = db * 255u / bm;
            uint32_t a = p[3];
            uint32_t r = ((uint32_t)p[0] * a + dr * (255u - a)) / 255u;
            uint32_t g = ((uint32_t)p[1] * a + dg * (255u - a)) / 255u;
            uint32_t b = ((uint32_t)p[2] * a + db * (255u - a)) / 255u;
            if (rm != 0) r = r * rm / 255u;
            if (gm != 0) g = g * gm / 255u;
            if (bm != 0) b = b * bm / 255u;
            unsigned long pixel = ((r << rs) & img->red_mask) |
                                  ((g << gs) & img->green_mask) |
                                  ((b << bs) & img->blue_mask);
            XPutPixel(img, col, row, pixel);
        }
    }
    GC gc = g_host.gc != NULL ? g_host.gc : DefaultGC(g_host.dpy, g_host.xscreen);
    XPutImage(g_host.dpy, g_host.drawable, gc, img, 0, 0, x, y, (unsigned)w, (unsigned)h);
    XDestroyImage(img);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* RandR outputs                                                              */
/* ------------------------------------------------------------------------- */

static uint32_t mode_refresh_milli(const xcb_randr_mode_info_t *mode) {
    if (mode == NULL) return 0;
    uint64_t numerator = (uint64_t)mode->dot_clock * 1000u;
    uint64_t divisor = (uint64_t)mode->htotal * (uint64_t)mode->vtotal;
    if (numerator == 0 || divisor == 0) return 0;
    if (mode->mode_flags & XCB_RANDR_MODE_FLAG_INTERLACE) numerator *= 2u;
    if (mode->mode_flags & XCB_RANDR_MODE_FLAG_DOUBLE_SCAN) divisor *= 2u;
    uint64_t value = numerator / divisor;
    return value > 0xFFFFFFFFu ? 0 : (uint32_t)value;
}

/* Active/connected RandR outputs. Returns the total output count; fills at
 * most out_len WmOutput records. */
uint32_t wm_outputs(uint64_t handle, WmOutput *out, size_t out_len) {
    (void)handle;
    if (!host_ready() || out == NULL || out_len == 0) return 0;
    xcb_randr_get_screen_resources_current_reply_t *res =
        xcb_randr_get_screen_resources_current_reply(
            g_host.conn,
            xcb_randr_get_screen_resources_current(g_host.conn, g_host.root), NULL);
    if (res == NULL) return 0;
    uint32_t total = res->num_outputs;
    if (total == 0) {
        free(res);
        return 0;
    }
    xcb_randr_output_t *outputs =
        xcb_randr_get_screen_resources_current_outputs(res);
    xcb_randr_mode_info_t *modes = xcb_randr_get_screen_resources_current_modes(res);
    int mode_count = res->num_modes;

    xcb_randr_get_output_info_cookie_t *info_cookies =
        calloc(total, sizeof *info_cookies);
    xcb_randr_get_output_info_reply_t **infos =
        calloc(total, sizeof *infos);
    xcb_randr_get_crtc_info_cookie_t *crtc_cookies =
        calloc(total, sizeof *crtc_cookies);
    xcb_randr_get_crtc_info_reply_t **crtc_replies =
        calloc(total, sizeof *crtc_replies);
    if (info_cookies == NULL || infos == NULL || crtc_cookies == NULL ||
        crtc_replies == NULL) {
        free(info_cookies);
        free(infos);
        free(crtc_cookies);
        free(crtc_replies);
        free(res);
        return 0;
    }

    uint32_t config_ts = res->config_timestamp;
    /* Batch every output query first ... */
    for (uint32_t i = 0; i < total; i++) {
        info_cookies[i] = xcb_randr_get_output_info(g_host.conn, outputs[i], config_ts);
    }
    for (uint32_t i = 0; i < total; i++) {
        infos[i] = xcb_randr_get_output_info_reply(g_host.conn, info_cookies[i], NULL);
    }
    /* ... then every CRTC query (an output without a CRTC has none). */
    for (uint32_t i = 0; i < total; i++) {
        if (infos[i] != NULL && infos[i]->crtc != XCB_NONE) {
            crtc_cookies[i] =
                xcb_randr_get_crtc_info(g_host.conn, infos[i]->crtc, config_ts);
        }
    }
    for (uint32_t i = 0; i < total; i++) {
        if (infos[i] != NULL && infos[i]->crtc != XCB_NONE) {
            crtc_replies[i] = xcb_randr_get_crtc_info_reply(g_host.conn, crtc_cookies[i], NULL);
        }
    }

    xcb_randr_get_output_primary_reply_t *primary =
        xcb_randr_get_output_primary_reply(
            g_host.conn, xcb_randr_get_output_primary(g_host.conn, g_host.root), NULL);

    uint32_t filled = 0;
    uint32_t limit = total < (uint32_t)out_len ? total : (uint32_t)out_len;
    for (uint32_t i = 0; i < limit; i++) {
        if (infos[i] == NULL) continue;
        WmOutput *o = &out[filled];
        memset(o, 0, sizeof *o);
        uint32_t name_len = infos[i]->name_len;
        if (name_len > 31) name_len = 31;
        const uint8_t *name = xcb_randr_get_output_info_name(infos[i]);
        for (uint32_t j = 0; j < name_len; j++) o->name[j] = name[j];
        o->connected = infos[i]->connection == XCB_RANDR_CONNECTION_CONNECTED ? 1 : 0;
        if (crtc_replies[i] != NULL) {
            o->x = crtc_replies[i]->x;
            o->y = crtc_replies[i]->y;
            o->w = (int32_t)crtc_replies[i]->width;
            o->h = (int32_t)crtc_replies[i]->height;
            o->active = o->connected ? 1 : 0;
            for (int mi = 0; mi < mode_count; mi++) {
                if (modes[mi].id == crtc_replies[i]->mode) {
                    o->refresh_milli = mode_refresh_milli(&modes[mi]);
                    break;
                }
            }
        }
        if (primary != NULL && primary->output == outputs[i]) o->primary = 1;
        filled++;
    }

    free(primary);
    for (uint32_t i = 0; i < total; i++) {
        free(infos[i]);
        free(crtc_replies[i]);
    }
    free(info_cookies);
    free(infos);
    free(crtc_cookies);
    free(crtc_replies);
    free(res);
    return total;
}

/* ------------------------------------------------------------------------- */
/* RandR configuration                                                       */
/* ------------------------------------------------------------------------- */

typedef struct WmRandrOutput {
    uint8_t name[32];
    uint32_t output;
    uint32_t crtc;
    uint32_t mode;
    int32_t x, y;
    uint32_t w, h;
    uint32_t rotation;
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

_Static_assert(sizeof(WmRandrOutput) == 68, "WmRandrOutput layout");
_Static_assert(sizeof(WmModeInfo) == 16, "WmModeInfo layout");
_Static_assert(sizeof(WmRandrCrtc) == 32, "WmRandrCrtc layout");

/* Outputs with the ids needed to reconfigure CRTCs. Returns the total output
 * count; fills at most out_len records. An output without a CRTC reports the
 * first free one (so a disabled head can be enabled), or XCB_NONE. */
uint32_t wm_randr_outputs(uint64_t handle, WmRandrOutput *out, size_t out_len) {
    (void)handle;
    if (!host_ready() || out == NULL || out_len == 0) return 0;
    xcb_randr_get_screen_resources_current_reply_t *res =
        xcb_randr_get_screen_resources_current_reply(
            g_host.conn,
            xcb_randr_get_screen_resources_current(g_host.conn, g_host.root), NULL);
    if (res == NULL) return 0;
    uint32_t total = res->num_outputs;
    if (total == 0) {
        free(res);
        return 0;
    }
    xcb_randr_output_t *outputs =
        xcb_randr_get_screen_resources_current_outputs(res);
    xcb_randr_crtc_t *crtcs = xcb_randr_get_screen_resources_current_crtcs(res);
    int crtc_count = res->num_crtcs;

    xcb_randr_get_output_info_cookie_t *info_cookies =
        calloc(total, sizeof *info_cookies);
    xcb_randr_get_output_info_reply_t **infos =
        calloc(total, sizeof *infos);
    xcb_randr_get_crtc_info_cookie_t *crtc_cookies =
        calloc(total, sizeof *crtc_cookies);
    xcb_randr_get_crtc_info_reply_t **crtc_replies =
        calloc(total, sizeof *crtc_replies);
    uint8_t *crtc_used = calloc(crtc_count > 0 ? (size_t)crtc_count : 1u, 1u);
    if (info_cookies == NULL || infos == NULL || crtc_cookies == NULL ||
        crtc_replies == NULL || crtc_used == NULL) {
        free(info_cookies);
        free(infos);
        free(crtc_cookies);
        free(crtc_replies);
        free(crtc_used);
        free(res);
        return 0;
    }

    uint32_t config_ts = res->config_timestamp;
    for (uint32_t i = 0; i < total; i++) {
        info_cookies[i] = xcb_randr_get_output_info(g_host.conn, outputs[i], config_ts);
    }
    for (uint32_t i = 0; i < total; i++) {
        infos[i] = xcb_randr_get_output_info_reply(g_host.conn, info_cookies[i], NULL);
        /* Mark CRTCs already used so free ones can be offered below. */
        if (infos[i] != NULL && infos[i]->crtc != XCB_NONE) {
            for (int c = 0; c < crtc_count; c++) {
                if (crtcs[c] == infos[i]->crtc) crtc_used[c] = 1;
            }
        }
    }
    for (uint32_t i = 0; i < total; i++) {
        if (infos[i] != NULL && infos[i]->crtc != XCB_NONE) {
            crtc_cookies[i] =
                xcb_randr_get_crtc_info(g_host.conn, infos[i]->crtc, config_ts);
        }
    }
    for (uint32_t i = 0; i < total; i++) {
        if (infos[i] != NULL && infos[i]->crtc != XCB_NONE) {
            crtc_replies[i] = xcb_randr_get_crtc_info_reply(g_host.conn, crtc_cookies[i], NULL);
        }
    }

    uint32_t filled = 0;
    uint32_t limit = total < (uint32_t)out_len ? total : (uint32_t)out_len;
    for (uint32_t i = 0; i < limit; i++) {
        if (infos[i] == NULL) continue;
        WmRandrOutput *o = &out[filled];
        memset(o, 0, sizeof *o);
        uint32_t name_len = infos[i]->name_len;
        if (name_len > 31) name_len = 31;
        const uint8_t *name = xcb_randr_get_output_info_name(infos[i]);
        for (uint32_t j = 0; j < name_len; j++) o->name[j] = name[j];
        o->output = outputs[i];
        o->connected = infos[i]->connection == XCB_RANDR_CONNECTION_CONNECTED ? 1 : 0;
        o->crtc = infos[i]->crtc;
        o->mode = XCB_NONE;
        o->rotation = XCB_RANDR_ROTATION_ROTATE_0;
        if (crtc_replies[i] != NULL) {
            o->x = crtc_replies[i]->x;
            o->y = crtc_replies[i]->y;
            o->w = crtc_replies[i]->width;
            o->h = crtc_replies[i]->height;
            o->mode = crtc_replies[i]->mode;
            o->rotation = crtc_replies[i]->rotation;
            o->active = o->connected ? 1 : 0;
        } else if (infos[i]->crtc == XCB_NONE) {
            /* Head without a CRTC: offer a free one so it can be enabled. */
            for (int c = 0; c < crtc_count; c++) {
                if (!crtc_used[c]) {
                    crtc_used[c] = 1;
                    o->crtc = crtcs[c];
                    break;
                }
            }
        }
        filled++;
    }

    for (uint32_t i = 0; i < total; i++) {
        free(infos[i]);
        free(crtc_replies[i]);
    }
    free(info_cookies);
    free(infos);
    free(crtc_cookies);
    free(crtc_replies);
    free(crtc_used);
    free(res);
    return total;
}

/* Advertised modes of one output as WmModeInfo records. Returns the mode
 * count; fills at most out_len. */
uint32_t wm_output_modes(uint64_t handle, uint32_t output, WmModeInfo *out, size_t out_len) {
    (void)handle;
    if (!host_ready() || out == NULL || out_len == 0) return 0;
    xcb_randr_get_screen_resources_current_reply_t *res =
        xcb_randr_get_screen_resources_current_reply(
            g_host.conn,
            xcb_randr_get_screen_resources_current(g_host.conn, g_host.root), NULL);
    if (res == NULL) return 0;
    xcb_randr_mode_info_t *modes = xcb_randr_get_screen_resources_current_modes(res);
    int mode_count = res->num_modes;
    xcb_randr_get_output_info_reply_t *info =
        xcb_randr_get_output_info_reply(
            g_host.conn,
            xcb_randr_get_output_info(g_host.conn, output, res->config_timestamp), NULL);
    if (info == NULL) {
        free(res);
        return 0;
    }
    uint32_t total = info->num_modes;
    xcb_randr_mode_t *ids = xcb_randr_get_output_info_modes(info);
    uint32_t filled = 0;
    uint32_t limit = total < (uint32_t)out_len ? total : (uint32_t)out_len;
    for (uint32_t i = 0; i < limit; i++) {
        WmModeInfo *m = &out[filled];
        memset(m, 0, sizeof *m);
        m->id = ids[i];
        for (int k = 0; k < mode_count; k++) {
            if (modes[k].id == ids[i]) {
                m->w = modes[k].width;
                m->h = modes[k].height;
                m->refresh_milli = mode_refresh_milli(&modes[k]);
                break;
            }
        }
        filled++;
    }
    free(info);
    free(res);
    return total;
}

/* One RRSetCrtcConfig and its reply status. Returns 1 on success. */
static int randr_set_crtc(
    xcb_randr_crtc_t crtc, int16_t x, int16_t y, xcb_randr_mode_t mode,
    uint16_t rotation, xcb_randr_output_t output, int enable) {
    xcb_randr_set_crtc_config_cookie_t cookie = xcb_randr_set_crtc_config(
        g_host.conn, crtc, XCB_CURRENT_TIME, XCB_CURRENT_TIME, x, y, mode, rotation,
        enable ? 1u : 0u, enable ? &output : NULL);
    xcb_generic_error_t *err = NULL;
    xcb_randr_set_crtc_config_reply_t *reply =
        xcb_randr_set_crtc_config_reply(g_host.conn, cookie, &err);
    int ok = 0;
    if (reply != NULL) {
        ok = reply->status == XCB_RANDR_SET_CONFIG_SUCCESS ? 1 : 0;
        free(reply);
    }
    free(err);
    return ok;
}

/* Configure CRTCs: one SetCrtcConfig per request (mode 0 disables), growing the
 * framebuffer before enabling and shrinking it after disabling. Returns the
 * number of requests the server accepted. */
int32_t wm_randr_apply(uint64_t handle, const WmRandrCrtc *reqs, size_t len) {
    (void)handle;
    if (!host_ready() || reqs == NULL || len == 0) return 0;
    int32_t max_x = 0;
    int32_t max_y = 0;
    for (size_t i = 0; i < len; i++) {
        if (reqs[i].mode == XCB_NONE) continue;
        int32_t right = reqs[i].x + (int32_t)reqs[i].w;
        int32_t bottom = reqs[i].y + (int32_t)reqs[i].h;
        if (right > max_x) max_x = right;
        if (bottom > max_y) max_y = bottom;
    }
    /* The root window tracks the RandR framebuffer size. */
    uint16_t cur_w = (uint16_t)g_host.screen->width_in_pixels;
    uint16_t cur_h = (uint16_t)g_host.screen->height_in_pixels;
    int32_t applied = 0;
    if (max_x > 0 && max_y > 0 && ((uint32_t)max_x > cur_w || (uint32_t)max_y > cur_h)) {
        xcb_generic_error_t *err = xcb_request_check(
            g_host.conn,
            xcb_randr_set_screen_size_checked(
                g_host.conn, g_host.root, (uint16_t)max_x, (uint16_t)max_y, 0, 0));
        if (err != NULL) free(err);
    }
    for (size_t i = 0; i < len; i++) {
        xcb_randr_crtc_t crtc = reqs[i].crtc;
        if (crtc == XCB_NONE) continue;
        uint16_t rotation = (uint16_t)(reqs[i].rotation != 0 ? reqs[i].rotation
                                                            : XCB_RANDR_ROTATION_ROTATE_0);
        if (reqs[i].mode == XCB_NONE) {
            if (randr_set_crtc(crtc, 0, 0, XCB_NONE, XCB_RANDR_ROTATION_ROTATE_0, 0, 0)) applied++;
        } else {
            if (randr_set_crtc(crtc, (int16_t)reqs[i].x, (int16_t)reqs[i].y, reqs[i].mode,
                               rotation, reqs[i].output, 1)) applied++;
        }
    }
    /* Shrink the framebuffer to the enabled extent (never below 1x1). */
    if (max_x > 0 && max_y > 0 && ((uint32_t)max_x < cur_w || (uint32_t)max_y < cur_h)) {
        xcb_generic_error_t *err = xcb_request_check(
            g_host.conn,
            xcb_randr_set_screen_size_checked(
                g_host.conn, g_host.root, (uint16_t)max_x, (uint16_t)max_y, 0, 0));
        if (err != NULL) free(err);
    }
    return applied;
}

/* ------------------------------------------------------------------------- */
/* XInput2                                                                   */
/* ------------------------------------------------------------------------- */

/* Packed XI2 version (major << 16 | minor), or 0 when unavailable. */
uint32_t wm_xi_query_version(uint64_t handle) {
    (void)handle;
    if (!host_ready()) return 0;
    xcb_input_xi_query_version_reply_t *reply = xcb_input_xi_query_version_reply(
        g_host.conn, xcb_input_xi_query_version(g_host.conn, 2, 2), NULL);
    if (reply == NULL) return 0;
    uint32_t v = ((uint32_t)reply->major_version << 16) | reply->minor_version;
    free(reply);
    return v;
}

/* Subscribe to XI2 raw motion on `root` (0 = the default root). 1 on success. */
int32_t wm_xi_select_raw_motion(uint64_t handle, uint32_t root) {
    (void)handle;
    if (!host_ready()) return 0;
    struct {
        xcb_input_event_mask_t mask;
        uint32_t bits;
    } selection;
    selection.mask.deviceid = XCB_INPUT_DEVICE_ALL_MASTER;
    selection.mask.mask_len = 1;
    selection.bits = XCB_INPUT_XI_EVENT_MASK_RAW_MOTION;
    return check_void(xcb_input_xi_select_events_checked(
        g_host.conn, root != 0 ? root : g_host.root, 1, &selection.mask));
}

/* ------------------------------------------------------------------------- */
/* System tray (XEmbed)                                                      */
/* ------------------------------------------------------------------------- */

/* Create an override-redirect tray manager window (unmapped). Unlike a bar it
 * selects SubstructureNotify (icon reparent/map/destroy) plus its own
 * Structure/Property/Exposure events. Returns the window id. */
uint64_t wm_create_tray_window(int32_t x, int32_t y, int32_t w, int32_t h,
                              uint32_t background) {
    if (!host_ready()) return 0;
    xcb_window_t win = xcb_generate_id(g_host.conn);
    uint32_t values[3] = {background, 1u /* override_redirect */,
                          XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                              XCB_EVENT_MASK_STRUCTURE_NOTIFY |
                              XCB_EVENT_MASK_PROPERTY_CHANGE |
                              XCB_EVENT_MASK_EXPOSURE};
    xcb_void_cookie_t cookie = xcb_create_window_checked(
        g_host.conn, XCB_COPY_FROM_PARENT, win, g_host.root, (int16_t)x, (int16_t)y,
        (uint16_t)w, (uint16_t)h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
        XCB_CW_OVERRIDE_REDIRECT | XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);
    if (!check_void(cookie)) return 0;
    return win;
}

/* Reparent `win` into `parent` at (x, y). */
int32_t wm_reparent_window(uint64_t win, uint64_t parent, int32_t x, int32_t y) {
    if (!host_ready()) return 0;
    return check_void(xcb_reparent_window_checked(
        g_host.conn, (xcb_window_t)win, (xcb_window_t)parent, (int16_t)x, (int16_t)y));
}

/* Children of an arbitrary window (`win == 0` means the root). Returns the
 * total child count; copies at most out_len ids. */
uint32_t wm_query_tree_of(uint64_t win, uint32_t *out, size_t out_len) {
    if (!host_ready()) return 0;
    xcb_window_t target = win != 0 ? (xcb_window_t)win : g_host.root;
    xcb_query_tree_reply_t *reply = xcb_query_tree_reply(
        g_host.conn, xcb_query_tree(g_host.conn, target), NULL);
    if (reply == NULL) return 0;
    uint32_t n = (uint32_t)xcb_query_tree_children_length(reply);
    xcb_window_t *kids = xcb_query_tree_children(reply);
    uint32_t copy = n < (uint32_t)out_len ? n : (uint32_t)out_len;
    if (out != NULL) {
        for (uint32_t i = 0; i < copy; i++) out[i] = kids[i];
    }
    free(reply);
    return n;
}

/* Current owner of selection `atom`, or 0 when unowned. */
uint64_t wm_get_selection_owner(uint64_t atom) {
    if (!host_ready()) return 0;
    xcb_get_selection_owner_reply_t *reply = xcb_get_selection_owner_reply(
        g_host.conn, xcb_get_selection_owner(g_host.conn, (xcb_atom_t)atom), NULL);
    if (reply == NULL) return 0;
    uint32_t owner = reply->owner;
    free(reply);
    return owner;
}

/* Slice forms of the message sends for the Blood extern ops: a fixed-size
 * array is not an FFI argument shape, so the length travels explicitly and is
 * validated against the five protocol words. */
int32_t wm_send_client_message_slice(uint64_t win, uint64_t type_atom,
                                     const int64_t *data, size_t data_len) {
    if (data == NULL || data_len < 5) return 0;
    return wm_send_client_message(win, type_atom, data);
}

int32_t wm_send_manager_message_slice(uint64_t win, uint64_t manager_atom,
                                      const int64_t *data, size_t data_len) {
    if (data == NULL || data_len < 5) return 0;
    return wm_send_manager_message(win, manager_atom, data);
}
