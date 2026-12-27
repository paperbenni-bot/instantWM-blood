#define _POSIX_C_SOURCE 200809L

/*
 * x11_core.c - host state, connection lifecycle, error handling, atom cache, event pump.
 *
 * Split from x11_host.c; behaviour is unchanged. The private interface
 * shared with the other modules is x11_host.h.
 */

#include "x11_host.h"
#include "host_text_util.h"

/* Blood-owned X11 host policy hooks (backend/x11_host_policy.blood). */
extern int32_t wm_x11_property_notify_ignored(int32_t root_window,
                                              const uint8_t *name, size_t name_len);
extern int32_t wm_x11_close_clears_property(const uint8_t *name, size_t name_len);
extern int32_t wm_x11_window_is_ours(uint32_t win, uint32_t resource_base,
                                     uint32_t resource_mask);
extern int64_t wm_x11_keysym_offset(uint8_t code, uint8_t column,
                                    uint8_t min_keycode, uint8_t max_keycode,
                                    uint8_t per_code);

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

WmHost g_host;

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

int host_ready(void) { return g_host.open && g_host.conn != NULL; }

/* One-shot capacity warnings from backend/x11_backend.blood. Slot numbers
 * are shared with the Wayland host. */
static uint64_t g_x_warned_slots;

static void x11_warn_once(uint32_t slot, const char *msg) {
    if (slot >= 64u) return;
    uint64_t bit = 1ull << slot;
    if ((g_x_warned_slots & bit) != 0) return;
    g_x_warned_slots |= bit;
    if (msg != NULL) fprintf(stderr, "%s\n", msg);
}

void wm_warn_once(uint32_t slot) {
    if (slot == 0) {
        x11_warn_once(0,
            "instantwm: x11 border table at capacity (512 windows); "
            "further windows get no tracked border state");
    } else if (slot == 1) {
        x11_warn_once(1,
            "instantwm: x11 grab table at capacity; "
            "further grabs are not tracked for release");
    } else if (slot == 2) {
        x11_warn_once(2,
            "instantwm: x11 managed window table at capacity (1024 windows); "
            "further windows are not tracked for configure/unmap bookkeeping");
    }
}

uint32_t atom_intern_cached(const char *name) {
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

int check_void(xcb_void_cookie_t cookie) {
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

/* Open the xcb connection (and the Xlib drawing connection).
 * `display` is a UTF-8 name; an empty span means $DISPLAY. Returns the opaque
 * handle, or 0 when the xcb connection could not be established. */
uint64_t wm_open(const uint8_t *display, size_t display_len) {
    if (g_host.open) wm_close(host_handle_of(&g_host));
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
    if (ext != NULL && ext->present) {
        g_host.xinput_event_base = ext->first_event;
        g_host.xinput_opcode = ext->major_opcode;
    }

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
    return host_handle_of(&g_host);
}

/* Close both connections and release every resource. */
void wm_close(uint64_t handle) {
    (void)handle;
    if (g_host.conn != NULL && host_ready()) {
        /* Rust lifecycle::cleanup clears the WM identity properties so a
         * later WM does not inherit this connection's check window. */
        for (int i = 0; i < g_host.atom_count; i++) {
            const char *name = g_host.atoms[i].name;
            if (wm_x11_close_clears_property((const uint8_t *)name, strlen(name)) != 0) {
                xcb_delete_property(g_host.conn, g_host.root, g_host.atoms[i].atom);
            }
        }
        xcb_flush(g_host.conn);
    }
    release_fonts();
    release_draw();
    wm_cursors_release();
    wm_x11_window_teardown();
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

/* Round-trip accounting for benchmarks: one tick per awaited xcb reply
 * (see the reply-helper macros in x11_host.h). Process-global like g_host. */
static uint64_t g_round_trips;

void wm_rt_tick(void) { g_round_trips++; }

uint64_t wm_round_trips(void) { return g_round_trips; }

void wm_reset_round_trips(void) { g_round_trips = 0; }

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

/* A MapNotify for a window owned by this connection is used by host/smoke
 * diagnostics; MapNotify for client/override-redirect windows has no
 * BackendEvent translation. MapNotify for a client window is skipped below so
 * an override-redirect map storm cannot leave the backend returning None with
 * xcb-buffered events behind it (which stalls the runtime for one poll
 * timeout per event). */
static int window_is_ours_event(uint32_t win) {
    const xcb_setup_t *setup = xcb_get_setup(g_host.conn);
    if (setup == NULL) return 0;
    return wm_x11_window_is_ours(win, setup->resource_id_base,
                                 setup->resource_id_mask) != 0;
}

/* Cached property name for an interned atom (filled by X11Atoms.new at
 * backend creation; unknown/uncached atoms never match). */
static const char *atom_cached_name(uint32_t atom) {
    for (int i = 0; i < g_host.atom_count; i++) {
        if (g_host.atoms[i].atom == atom) return g_host.atoms[i].name;
    }
    return NULL;
}

/* PropertyNotify feedback filter. The WM publishes EWMH/ICCCM mirror
 * properties on the root and on every managed client (and updates them on
 * every snapshot change), while its root/client event masks include
 * PropertyChange. Reading our own mirror write back as a client property
 * change made every snapshot change trigger O(clients) PropertyNotify events,
 * each doing a full read_props round-trip batch and another snapshot build:
 * with ~60 top-level windows the event loop fell behind indefinitely (~85%
 * CPU, new MapRequests unhandled). None of these WM-owned mirror properties
 * affect runtime property refresh (desktop/client-info/state are only read at
 * map time; root properties are ignored by runtime event_property), so skip
 * their echo notifications here. Client-owned properties (title, class,
 * hints, protocols, _NET_WM_STATE, ...) are still delivered. */
static int property_notify_ignored(uint32_t win, uint32_t atom) {
    const char *name = atom_cached_name(atom);
    if (name == NULL) return 0;
    return wm_x11_property_notify_ignored(
        win == g_host.root ? 1 : 0, (const uint8_t *)name, strlen(name)) != 0;
}

/* Read one xcb event. Unknown events, and event kinds the Blood backend has
 * no translation for (errors, configure/reparent/create/selection
 * notifications, and non-WM-owned MapNotify), are skipped by looping. This
 * matters because xcb may have already buffered further events in userspace
 * when we consume one; returning None from the backend for a dropped event
 * would stop the runtime's drain while the X fd is no longer readable, costing
 * one poll timeout per dropped event and delaying client MapRequests behind a
 * burst (for example the ConfigureNotify pairs every animation frame emits).
 * Returns 1 when `ev` was filled, 0 when the queue is empty. */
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
            case 0: { /* error: no BackendEvent translation; skip */
                known = 0;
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
                ev->synthetic = (raw->response_type & 0x80) ? 1 : 0;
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
                ev->synthetic = (raw->response_type & 0x80) ? 1 : 0;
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
                if (g_host.keysyms != NULL) {
                    int64_t off = wm_x11_keysym_offset(
                        e->detail, (uint8_t)0, g_host.min_keycode, g_host.max_keycode,
                        g_host.keysyms_per_code);
                    if (off >= 0) ev->keysym = g_host.keysyms[(size_t)off];
                }
                break;
            }
            case XCB_MAP_REQUEST: {
                xcb_map_request_event_t *e = (xcb_map_request_event_t *)raw;
                xcb_get_window_attributes_reply_t *attrs =
                    xcb_get_window_attributes_reply(
                        g_host.conn,
                        xcb_get_window_attributes(g_host.conn, e->window), NULL);
                if (attrs == NULL) {
                    /* The window vanished before we could inspect it. */
                    known = 0;
                    break;
                }
                int input_only = attrs->_class == XCB_WINDOW_CLASS_INPUT_ONLY;
                free(attrs);
                if (input_only) {
                    /* InputOnly windows have no drawable content and cannot
                     * carry a frame/tile slot. WMs traditionally leave them
                     * unmanaged, but a redirected MapRequest still has to be
                     * granted or the client stays unmapped and stalls. Map it
                     * directly and keep it out of the managed model. */
                    xcb_map_window(g_host.conn, e->window);
                    xcb_flush(g_host.conn);
                    known = 0;
                    break;
                }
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
                if (property_notify_ignored(e->window, e->atom)) {
                    known = 0;
                    break;
                }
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
            case XCB_CONFIGURE_NOTIFY:
            case XCB_REPARENT_NOTIFY:
            case XCB_CREATE_NOTIFY:
            case XCB_SELECTION_CLEAR:
            case XCB_SELECTION_REQUEST: {
                /* No BackendEvent translation: skip rather than returning a
                 * dropped event that would still incur a poll timeout. */
                known = 0;
                break;
            }
            case XCB_MAP_NOTIFY: {
                xcb_map_notify_event_t *e = (xcb_map_notify_event_t *)raw;
                if (!window_is_ours_event(e->window)) {
                    /* Client/override-redirect mapping: dropped by the
                     * backend translation; skip without a poll stall. */
                    known = 0;
                    break;
                }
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
            /* XGE events (XInput2) arrive as XCB_GE_GENERIC with the extension
             * opcode and real event type in the generic header. libxcb does
             * not expand unregistered extension events into their dedicated
             * structs, so the old first_event+opcode check never matched. */
            if (type == XCB_GE_GENERIC) {
                xcb_ge_generic_event_t *ge = (xcb_ge_generic_event_t *)raw;
                if (g_host.xinput_opcode != 0 &&
                    ge->extension == g_host.xinput_opcode &&
                    (ge->event_type == XCB_INPUT_RAW_MOTION ||
                     ge->event_type == XCB_INPUT_MOTION)) {
                    ev->kind = WM_EVENT_XI_RAW_MOTION;
                    known = 1;
                }
            }
            /* RandR and XInput events live above the core range. */
            if (!known && g_host.randr_event_base != 0 &&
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
            }
        }
        free(raw);
        if (known) return 1;
    }
}

/* ------------------------------------------------------------------------- */
/* X11 session environment (Rust backend/x11/session.rs)                      */
/* ------------------------------------------------------------------------- */

/* True when WAYLAND_DISPLAY names a compositor socket that accepts a
 * connection. A stale variable pointing at a dead socket is not live. */
int32_t wm_wayland_session_alive(void) {
    const char *display = getenv("WAYLAND_DISPLAY");
    if (display == NULL || display[0] == 0) return 0;
    char path[512];
    if (display[0] == '/') {
        if (strlen(display) >= sizeof path) return 0;
        snprintf(path, sizeof path, "%s", display);
    } else {
        const char *runtime = getenv("XDG_RUNTIME_DIR");
        if (runtime == NULL || runtime[0] == 0) return 0;
        if (strlen(runtime) + 1 + strlen(display) >= sizeof path) return 0;
        snprintf(path, sizeof path, "%s/%s", runtime, display);
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof addr.sun_path) {
        close(fd);
        return 0;
    }
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
    int ok = connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0;
    close(fd);
    return ok ? 1 : 0;
}

int32_t wm_env_set(const uint8_t *name, size_t name_len, const uint8_t *value,
                   size_t value_len) {
    char namebuf[128];
    char valuebuf[1024];
    const char *n = cstr_arg(name, name_len, namebuf, sizeof namebuf);
    const char *v = cstr_arg(value, value_len, valuebuf, sizeof valuebuf);
    if (n == NULL || v == NULL) return 0;
    return setenv(n, v, 1) == 0 ? 1 : 0;
}

int32_t wm_env_unset(const uint8_t *name, size_t name_len) {
    char namebuf[128];
    const char *n = cstr_arg(name, name_len, namebuf, sizeof namebuf);
    if (n == NULL) return 0;
    return unsetenv(n) == 0 ? 1 : 0;
}

/* Best-effort helper run: fork/exec with stdio on /dev/null, wait quietly.
 * Returns 1 only when the helper ran and exited successfully. */
static int run_quiet_argv(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return 0;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* Update systemd's user manager and the D-Bus activation environment, like
 * Rust export_session_env's helper invocations. `dbus-update-activation-
 * environment` can only set variables, so stale Wayland variables are
 * removed from systemd explicitly; without --systemd support we fall back to
 * a plain notification. */
int32_t wm_session_env_notify(void) {
    char *unset_argv[] = {"systemctl", "--user", "unset-environment",
                          "WAYLAND_DISPLAY", "WAYLAND_SOCKET", NULL};
    (void)run_quiet_argv(unset_argv);

    static const char *const names[] = {
        "DISPLAY", "XAUTHORITY", "XDG_SESSION_TYPE", "XDG_CURRENT_DESKTOP",
        "XDG_SESSION_DESKTOP", "DESKTOP_SESSION",
    };
    const char *present[6];
    size_t count = 0;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        const char *v = getenv(names[i]);
        if (v != NULL && v[0] != 0) present[count++] = names[i];
    }
    if (count == 0) return 1;

    char *argv[10];
    size_t at = 0;
    argv[at++] = "dbus-update-activation-environment";
    argv[at++] = "--systemd";
    for (size_t i = 0; i < count; i++) argv[at++] = (char *)present[i];
    argv[at] = NULL;
    if (run_quiet_argv(argv)) return 1;

    at = 0;
    argv[at++] = "dbus-update-activation-environment";
    for (size_t i = 0; i < count; i++) argv[at++] = (char *)present[i];
    argv[at] = NULL;
    return run_quiet_argv(argv) ? 1 : 0;
}
