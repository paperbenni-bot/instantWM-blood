/*
 * adv_x11.c - small adversarial X11 clients for instantWM robustness tests.
 *
 * Build: cc -std=c11 -Wall -Wextra -O2 adv_x11.c -o adv_x11 -lX11 -lXext
 *
 * One configurable client (`window` + option flags) plus a few multi-window /
 * storm modes. Every window that is created is reported as `WIN <id> <role>`
 * and a final `READY` is written after mapping/flushing so native tests can
 * synchronise without guessing window ids. `--report PATH` appends the report
 * (unbuffered); without it the report goes to stdout.
 *
 * Modes:
 *   window       generic top level (all flags below)
 *   dialog       parent + transient child (optional modal)
 *   multi N      N top levels in one process sharing WM_CLASS
 *   mapstorm N   map/unmap cycles on one managed window
 *   destroystorm N  create/map/destroy cycles, then a survivor window
 *   destroyrace N  create+map then destroy before the WM handled the map
 *   popupstorm N override-redirect focus/map/unmap cycles
 *   grab KIND    pointer | keyboard | confine (stays alive, logs events)
 *   propschurn N mutate/delete properties after mapping
 *   selftile W H request a different size on ConfigureNotify (up to N times)
 *   confstorm N  send N ConfigureRequests then stay
 *   closecheck   advertise/no WM_DELETE_WINDOW and log ClientMessages
 */
#define _POSIX_C_SOURCE 200809L

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static Display *g_dpy;
static Window g_root;
static FILE *g_report;
static int g_report_is_file;
static int g_verbose;

static Atom atom(const char *name) { return XInternAtom(g_dpy, name, False); }

static void report(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (g_report != NULL) {
        vfprintf(g_report, fmt, ap);
        fputc('\n', g_report);
        fflush(g_report);
    }
    va_end(ap);
}

static int x_error_handler(Display *dpy, XErrorEvent *e) {
    (void)dpy;
    if (g_verbose) {
        fprintf(stderr, "adv_x11: X error code=%d request=%d.%d resource=0x%lx\n",
                e->error_code, e->request_code, e->minor_code, e->resourceid);
    }
    return 0;
}

static long now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long)tv.tv_sec * 1000L + (long)(tv.tv_usec / 1000L);
}

static void msleep(int ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static uint32_t parse_u32(const char *s) {
    if (s == NULL) return 0;
    return (uint32_t)strtoul(s, NULL, 0);
}

static int has_flag(int argc, char **argv, const char *flag) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], flag) == 0) return 1;
    }
    return 0;
}

static const char *opt_value(int argc, char **argv, const char *flag) {
    for (int i = 1; i < argc - 1; i++) {
        if (strcmp(argv[i], flag) == 0) return argv[i + 1];
    }
    return NULL;
}

struct options {
    int x, y, w, h;
    const char *class_name;
    const char *instance;
    const char *title;
    const char *role;
    const char *state_atoms;
    const char *hints_spec;
    const char *raw_hints;
    int hints_format;
    int hints_count;
    int override;
    int input_only;
    int has_title;
    int has_class;
    int has_name;
    int urgent;
    int never_focus;
    int no_delete;
    int take_focus;
    int no_protocols;
    int dialog_type;
    int modal;
    int argb;
    int shape;
    int motif_decor_none;
    int self_resize;
    int self_resize_w;
    int self_resize_h;
    int self_resize_max;
    int lifetime_ms;
    int report_focus;
    int bad_title;
    long transient_for;
    int title_len;
    int steal_focus;
    int drop_first_after;
    int self_unmap_after_ms;
};

static void options_default(struct options *o) {
    memset(o, 0, sizeof *o);
    o->x = 120;
    o->y = 140;
    o->w = 320;
    o->h = 200;
    o->class_name = "AdvClient";
    o->instance = "advclient";
    o->title = "adv client";
    o->role = "main";
    o->hints_format = 32;
    o->hints_count = 18;
    o->has_title = 1;
    o->has_class = 1;
    o->has_name = 1;
    o->lifetime_ms = 0;
    o->report_focus = 1;
    o->self_resize_max = 4;
}

static void parse_options(int argc, char **argv, struct options *o) {
    options_default(o);
    const char *v;
    if ((v = opt_value(argc, argv, "--x")) != NULL) o->x = (int)strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--y")) != NULL) o->y = (int)strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--w")) != NULL) o->w = (int)strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--h")) != NULL) o->h = (int)strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--class")) != NULL) o->class_name = v;
    if ((v = opt_value(argc, argv, "--instance")) != NULL) o->instance = v;
    if ((v = opt_value(argc, argv, "--title")) != NULL) o->title = v;
    if ((v = opt_value(argc, argv, "--role")) != NULL) o->role = v;
    if ((v = opt_value(argc, argv, "--state")) != NULL) o->state_atoms = v;
    if ((v = opt_value(argc, argv, "--normal-hints")) != NULL) o->hints_spec = v;
    if ((v = opt_value(argc, argv, "--raw-hints")) != NULL) o->raw_hints = v;
    if ((v = opt_value(argc, argv, "--hints-format")) != NULL) o->hints_format = (int)strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--hints-count")) != NULL) o->hints_count = (int)strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--transient")) != NULL) o->transient_for = strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--lifetime")) != NULL) o->lifetime_ms = (int)strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--title-len")) != NULL) o->title_len = (int)strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--self-resize")) != NULL) {
        o->self_resize = 1;
        o->self_resize_w = (int)strtol(v, NULL, 0);
        const char *v2 = opt_value(argc, argv, "--self-resize-h");
        o->self_resize_h = v2 != NULL ? (int)strtol(v2, NULL, 0) : o->self_resize_w / 2;
    }
    if ((v = opt_value(argc, argv, "--resize-count")) != NULL) {
        o->self_resize_max = (int)strtol(v, NULL, 0);
    }
    o->override = has_flag(argc, argv, "--override");
    o->input_only = has_flag(argc, argv, "--input-only");
    o->has_title = !has_flag(argc, argv, "--no-title");
    o->has_class = !has_flag(argc, argv, "--no-class");
    o->has_name = !has_flag(argc, argv, "--no-name");
    o->urgent = has_flag(argc, argv, "--urgent");
    o->never_focus = has_flag(argc, argv, "--never-focus");
    o->no_delete = has_flag(argc, argv, "--no-delete");
    o->take_focus = has_flag(argc, argv, "--take-focus");
    o->no_protocols = has_flag(argc, argv, "--no-protocols");
    o->dialog_type = has_flag(argc, argv, "--dialog-type");
    o->modal = has_flag(argc, argv, "--modal");
    o->argb = has_flag(argc, argv, "--argb");
    o->shape = has_flag(argc, argv, "--shape");
    o->motif_decor_none = has_flag(argc, argv, "--borderless");
    o->bad_title = has_flag(argc, argv, "--bad-title");
    o->steal_focus = has_flag(argc, argv, "--steal-focus");
    if ((v = opt_value(argc, argv, "--drop-first-after")) != NULL)
        o->drop_first_after = (int)strtol(v, NULL, 0);
    if ((v = opt_value(argc, argv, "--self-unmap-after")) != NULL)
        o->self_unmap_after_ms = (int)strtol(v, NULL, 0);
    if (has_flag(argc, argv, "--no-focus-log")) o->report_focus = 0;
}

static uint32_t *parse_u32_list(const char *spec, int *count) {
    uint32_t *vals = NULL;
    int n = 0;
    char *copy = strdup(spec != NULL ? spec : "");
    if (copy == NULL) {
        *count = 0;
        return NULL;
    }
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok != NULL;
         tok = strtok_r(NULL, ",", &save)) {
        vals = realloc(vals, sizeof(uint32_t) * (size_t)(n + 1));
        vals[n++] = parse_u32(tok);
    }
    free(copy);
    *count = n;
    return vals;
}

static void set_property_bytes(Window win, Atom prop, Atom type, const unsigned char *data,
                               int len) {
    XChangeProperty(g_dpy, win, prop, type, 8, PropModeReplace, data, len);
}

static void change_prop32(Window win, Atom prop, Atom type, const uint32_t *vals, int n) {
    unsigned long *wide = calloc((size_t)(n > 0 ? n : 1), sizeof(unsigned long));
    if (wide == NULL) return;
    for (int i = 0; i < n; i++) wide[i] = (unsigned long)vals[i];
    XChangeProperty(g_dpy, win, prop, type, 32, PropModeReplace,
                    (const unsigned char *)wide, n);
    free(wide);
}

static void set_title_raw(Window win, const char *title) {
    /* WM_NAME is latin-1/compound text; keep raw bytes for bad UTF-8 tests. */
    set_property_bytes(win, XA_WM_NAME, XA_STRING, (const unsigned char *)title,
                       (int)strlen(title));
    Atom net_wm_name = atom("_NET_WM_NAME");
    Atom utf8 = atom("UTF8_STRING");
    set_property_bytes(win, net_wm_name, utf8, (const unsigned char *)title,
                       (int)strlen(title));
}

static void set_title_long(Window win, int len) {
    unsigned char *buf = malloc((size_t)len + 1u);
    if (buf == NULL) return;
    for (int i = 0; i < len; i++) buf[i] = (unsigned char)('A' + (i % 26));
    buf[len] = 0;
    set_title_raw(win, (const char *)buf);
    free(buf);
}

static void set_normal_hints(struct options *o, Window win) {
    if (o->raw_hints != NULL) {
        int count = 0;
        uint32_t *vals = parse_u32_list(o->raw_hints, &count);
        int use = o->hints_count > 0 && o->hints_count < count ? o->hints_count : count;
        if (o->hints_format == 8) {
            unsigned char *bytes = calloc((size_t)(use > 0 ? use : 1), 1u);
            for (int i = 0; i < use; i++) bytes[i] = (unsigned char)vals[i];
            set_property_bytes(win, atom("WM_NORMAL_HINTS"), atom("WM_NORMAL_HINTS"),
                               bytes, use);
            free(bytes);
        } else if (o->hints_format == 16) {
            unsigned short *words = calloc((size_t)(use > 0 ? use : 1), sizeof(unsigned short));
            for (int i = 0; i < use; i++) words[i] = (unsigned short)vals[i];
            XChangeProperty(g_dpy, win, atom("WM_NORMAL_HINTS"), atom("WM_NORMAL_HINTS"), 16,
                            PropModeReplace, (const unsigned char *)words, use);
            free(words);
        } else {
            change_prop32(win, atom("WM_NORMAL_HINTS"), atom("WM_NORMAL_HINTS"), vals, use);
        }
        free(vals);
        return;
    }
    if (o->hints_spec == NULL) return;
    int count = 0;
    uint32_t *vals = parse_u32_list(o->hints_spec, &count);
    if (count >= 18) {
        change_prop32(win, atom("WM_NORMAL_HINTS"), atom("WM_NORMAL_HINTS"), vals, count);
    }
    free(vals);
}

static void apply_state_atoms(struct options *o, Window win) {
    uint32_t atoms[32];
    int n = 0;
    if (o->state_atoms != NULL) {
        char *copy = strdup(o->state_atoms);
        char *save = NULL;
        for (char *tok = strtok_r(copy, ",", &save); tok != NULL && n < 32;
             tok = strtok_r(NULL, ",", &save)) {
            const char *suffix = tok;
            if (strcmp(tok, "max_vert") == 0 || strcmp(tok, "maximized_vert") == 0) {
                suffix = "MAXIMIZED_VERT";
            } else if (strcmp(tok, "max_horz") == 0 || strcmp(tok, "maximized_horz") == 0) {
                suffix = "MAXIMIZED_HORZ";
            } else if (strcmp(tok, "maximized") == 0) {
                uint32_t v = (uint32_t)atom("_NET_WM_STATE_MAXIMIZED_VERT");
                uint32_t h = (uint32_t)atom("_NET_WM_STATE_MAXIMIZED_HORZ");
                if (n < 31) { atoms[n++] = v; atoms[n++] = h; }
                continue;
            }
            char upper[96];
            size_t si = 0;
            for (; suffix[si] != 0 && si + 1 < sizeof upper; si++) {
                char ch = suffix[si];
                if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                upper[si] = ch;
            }
            upper[si] = 0;
            char full[128];
            snprintf(full, sizeof full, "_NET_WM_STATE_%s", upper);
            atoms[n++] = (uint32_t)atom(full);
        }
        free(copy);
    }
    if (o->modal) {
        uint32_t modal = (uint32_t)atom("_NET_WM_STATE_MODAL");
        int seen = 0;
        for (int i = 0; i < n; i++) if (atoms[i] == modal) seen = 1;
        if (!seen && n < 32) atoms[n++] = modal;
    }
    if (n > 0) {
        change_prop32(win, atom("_NET_WM_STATE"), XA_ATOM, atoms, n);
    }
}

static void apply_hints_and_protocols(struct options *o, Window win) {
    if (o->has_title && o->title_len > 0) {
        set_title_long(win, o->title_len);
    } else if (o->has_title && o->bad_title) {
        static const unsigned char bad[] = {
            0xff, 0xfe, 0xfd, 0x80, 0xc0, 0xaf, 'b', 'a', 'd', 0xed, 0xa0, 0x80,
            0xf4, 0x90, 0x80, 0x80, 0x00, 'x', 'y', 'z', 0x01, 0x02, 0x03,
        };
        set_property_bytes(win, XA_WM_NAME, XA_STRING, bad, (int)sizeof bad);
        set_property_bytes(win, atom("_NET_WM_NAME"), atom("UTF8_STRING"), bad,
                           (int)sizeof bad);
    } else if (o->has_title) {
        set_title_raw(win, o->title);
    }
    if (o->has_name) {
        XStoreName(g_dpy, win, o->title);
    }
    if (o->has_class) {
        XClassHint ch;
        ch.res_name = (char *)o->instance;
        ch.res_class = (char *)o->class_name;
        XSetClassHint(g_dpy, win, &ch);
    }
    set_normal_hints(o, win);
    apply_state_atoms(o, win);
    if (o->dialog_type) {
        uint32_t type = (uint32_t)atom("_NET_WM_WINDOW_TYPE_DIALOG");
        change_prop32(win, atom("_NET_WM_WINDOW_TYPE"), XA_ATOM, &type, 1);
    }
    if (o->motif_decor_none) {
        uint32_t hints[5] = {2u, 0u, 0u, 0u, 0u};
        change_prop32(win, atom("_MOTIF_WM_HINTS"), atom("_MOTIF_WM_HINTS"), hints, 5);
    }
    if (o->urgent || o->never_focus) {
        uint32_t hints[9] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        uint32_t flags = 0u;
        if (o->urgent) flags |= 1u << 8;
        if (o->never_focus) {
            flags |= 1u;
            hints[1] = 0u;
        }
        hints[0] = flags;
        change_prop32(win, atom("WM_HINTS"), atom("WM_HINTS"), hints, 9);
    }
    if (o->transient_for != 0) {
        uint32_t parent = (uint32_t)o->transient_for;
        change_prop32(win, atom("WM_TRANSIENT_FOR"), XA_WINDOW, &parent, 1);
    }
    if (!o->no_protocols) {
        uint32_t protos[2];
        int n = 0;
        if (!o->no_delete) protos[n++] = (uint32_t)atom("WM_DELETE_WINDOW");
        if (o->take_focus) protos[n++] = (uint32_t)atom("WM_TAKE_FOCUS");
        if (n > 0) {
            change_prop32(win, atom("WM_PROTOCOLS"), XA_ATOM, protos, n);
        }
    }
}

static Window create_window(struct options *o, const char *class_override, const char *role) {
    int x = o->x, y = o->y, w = o->w, h = o->h;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    Window win = 0;
    if (o->input_only) {
        XSetWindowAttributes attrs;
        memset(&attrs, 0, sizeof attrs);
        attrs.event_mask = StructureNotifyMask | FocusChangeMask | PropertyChangeMask;
        win = XCreateWindow(g_dpy, g_root, x, y, (unsigned)w, (unsigned)h, 0, 0,
                            InputOnly, CopyFromParent, CWEventMask, &attrs);
    } else if (o->argb) {
        XVisualInfo vinfo;
        memset(&vinfo, 0, sizeof vinfo);
        XVisualInfo tmpl;
        memset(&tmpl, 0, sizeof tmpl);
        tmpl.depth = 32;
        tmpl.class = TrueColor;
        int found = 0;
        XVisualInfo *list = XGetVisualInfo(g_dpy, VisualDepthMask | VisualClassMask, &tmpl, &found);
        if (list != NULL && found > 0) {
            vinfo = list[0];
            found = 1;
        } else {
            found = 0;
        }
        if (list != NULL) XFree(list);
        if (!found) {
            report("SKIP argb");
            return 0;
        }
        Colormap cmap = XCreateColormap(g_dpy, g_root, vinfo.visual, AllocNone);
        XSetWindowAttributes attrs;
        memset(&attrs, 0, sizeof attrs);
        attrs.colormap = cmap;
        attrs.border_pixel = 0;
        attrs.background_pixel = 0;
        attrs.override_redirect = o->override ? True : False;
        attrs.event_mask = StructureNotifyMask | FocusChangeMask | PropertyChangeMask |
                           ExposureMask;
        win = XCreateWindow(g_dpy, g_root, x, y, (unsigned)w, (unsigned)h, 0, 32,
                            InputOutput, vinfo.visual,
                            CWColormap | CWBorderPixel | CWBackPixel | CWEventMask |
                                (o->override ? CWOverrideRedirect : 0),
                            &attrs);
    } else {
        XSetWindowAttributes attrs;
        memset(&attrs, 0, sizeof attrs);
        attrs.override_redirect = o->override ? True : False;
        attrs.event_mask = StructureNotifyMask | FocusChangeMask | PropertyChangeMask |
                           ExposureMask;
        attrs.background_pixel = 0x202020;
        unsigned long mask = CWEventMask | CWBackPixel;
        if (o->override) mask |= CWOverrideRedirect;
        win = XCreateWindow(g_dpy, g_root, x, y, (unsigned)w, (unsigned)h, 0,
                            CopyFromParent, InputOutput, CopyFromParent, mask, &attrs);
    }
    if (win == 0) {
        report("FAIL create");
        return 0;
    }
    if (o->shape && !o->input_only) {
        int ev_base, err_base, major, minor;
        if (XShapeQueryExtension(g_dpy, &ev_base, &err_base) &&
            XShapeQueryVersion(g_dpy, &major, &minor)) {
            XRectangle rects[1];
            rects[0].x = 0;
            rects[0].y = 0;
            rects[0].width = (unsigned short)(w / 2 > 0 ? w / 2 : 1);
            rects[0].height = (unsigned short)h;
            XShapeCombineRectangles(g_dpy, win, ShapeBounding, 0, 0, rects, 1,
                                    ShapeSet, Unsorted);
            XShapeCombineRectangles(g_dpy, win, ShapeInput, 0, 0, rects, 1,
                                    ShapeSet, Unsorted);
        } else {
            report("SKIP shape");
        }
    }
    if (class_override != NULL) {
        o->class_name = class_override;
    }
    if (role != NULL) {
        o->role = role;
    }
    apply_hints_and_protocols(o, win);
    XSync(g_dpy, False);
    report("WIN %lu %s", (unsigned long)win, o->role);
    return win;
}

static void log_event(XEvent *ev) {
    switch (ev->type) {
        case FocusIn:
            report("FOCUS_IN %lu detail=%d mode=%d", (unsigned long)ev->xfocus.window,
                   ev->xfocus.detail, ev->xfocus.mode);
            break;
        case FocusOut:
            report("FOCUS_OUT %lu detail=%d mode=%d", (unsigned long)ev->xfocus.window,
                   ev->xfocus.detail, ev->xfocus.mode);
            break;
        case ClientMessage:
            if (ev->xclient.message_type == atom("WM_PROTOCOLS")) {
                Atom p = (Atom)ev->xclient.data.l[0];
                report("WM_PROTOCOL %lu %s", (unsigned long)ev->xclient.window,
                       XGetAtomName(g_dpy, p));
            } else {
                char *name = XGetAtomName(g_dpy, ev->xclient.message_type);
                report("CLIENT_MESSAGE %lu %s",
                       (unsigned long)ev->xclient.window, name != NULL ? name : "?");
                if (name != NULL) XFree(name);
            }
            break;
        case ConfigureNotify:
            report("CONFIGURE %lu %d,%d %dx%d border=%d",
                   (unsigned long)ev->xconfigure.window, ev->xconfigure.x,
                   ev->xconfigure.y, ev->xconfigure.width, ev->xconfigure.height,
                   ev->xconfigure.border_width);
            break;
        case MapNotify:
            report("MAP %lu", (unsigned long)ev->xmap.window);
            break;
        case UnmapNotify:
            report("UNMAP %lu", (unsigned long)ev->xunmap.window);
            break;
        case ButtonPress:
            report("BUTTON_PRESS %lu %u", (unsigned long)ev->xbutton.window,
                   ev->xbutton.button);
            break;
        case KeyPress:
            report("KEY_PRESS %lu", (unsigned long)ev->xkey.window);
            break;
        case MotionNotify:
            report("MOTION %lu", (unsigned long)ev->xmotion.window);
            break;
        default:
            break;
    }
}

static void event_loop(Display *dpy, struct options *o, Window self, int *configure_requests) {
    long deadline = o->lifetime_ms > 0 ? now_ms() + o->lifetime_ms : 0;
    for (;;) {
        while (XPending(dpy) > 0) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            log_event(&ev);
            if (ev.type == ConfigureNotify && self != 0 && configure_requests != NULL &&
                ev.xconfigure.window == self && *configure_requests < o->self_resize_max) {
                (*configure_requests)++;
                XWindowChanges wc;
                memset(&wc, 0, sizeof wc);
                wc.width = (unsigned)o->self_resize_w;
                wc.height = (unsigned)o->self_resize_h;
                XConfigureWindow(dpy, self, CWWidth | CWHeight, &wc);
                XFlush(dpy);
            }
        }
        if (deadline != 0 && now_ms() >= deadline) break;
        msleep(10);
    }
}

static void maybe_steal_focus(struct options *o, Window win) {
    if (!o->steal_focus) return;
    XSetInputFocus(g_dpy, win, RevertToPointerRoot, CurrentTime);
    XSync(g_dpy, False);
    report("STOLE_FOCUS %lu", (unsigned long)win);
}

static int mode_window(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    Window win = create_window(&o, NULL, o.role);
    if (win == 0) return 1;
    XMapWindow(g_dpy, win);
    XSync(g_dpy, False);
    report("READY");
    maybe_steal_focus(&o, win);
    if (o.self_unmap_after_ms > 0) {
        msleep(o.self_unmap_after_ms);
        XUnmapWindow(g_dpy, win);
        XSync(g_dpy, False);
        report("UNMAPPED %lu", (unsigned long)win);
    }
    int configure_requests = 0;
    event_loop(g_dpy, &o, win, &configure_requests);
    return 0;
}

static int mode_dialog(int argc, char **argv) {
    struct options po;
    parse_options(argc, argv, &po);
    po.override = 0;
    po.x = 160;
    po.y = 120;
    po.w = 420;
    po.h = 300;
    po.class_name = "AdvParent";
    po.instance = "advparent";
    po.title = "adv parent";
    po.role = "parent";
    Window parent = create_window(&po, NULL, "parent");
    if (parent == 0) return 1;
    XMapWindow(g_dpy, parent);
    XSync(g_dpy, False);
    msleep(150);
    struct options co = po;
    co.x = po.x + 80;
    co.y = po.y + 60;
    co.w = 240;
    co.h = 160;
    co.class_name = "AdvDialog";
    co.instance = "advdialog";
    co.title = "adv dialog";
    co.transient_for = (long)parent;
    co.modal = has_flag(argc, argv, "--modal") || po.modal;
    if (has_flag(argc, argv, "--dialog-type")) co.dialog_type = 1;
    Window child = create_window(&co, NULL, "dialog");
    if (child == 0) return 1;
    XMapWindow(g_dpy, child);
    XSync(g_dpy, False);
    report("READY");
    int configure_requests = 0;
    event_loop(g_dpy, &co, 0, &configure_requests);
    return 0;
}

static int mode_multi(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    int count = 3;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "multi") == 0 && i + 1 < argc) {
            count = (int)strtol(argv[i + 1], NULL, 0);
        }
    }
    if (count < 1) count = 1;
    if (count > 200) count = 200;
    Window wins[200];
    for (int i = 0; i < count; i++) {
        Window w = create_window(&o, NULL, "multi");
        if (w == 0) return 1;
        wins[i] = w;
    }
    for (int i = 0; i < count; i++) XMapWindow(g_dpy, wins[i]);
    XSync(g_dpy, False);
    report("READY");
    if (has_flag(argc, argv, "--last-configure") && count > 0) {
        /* Wait until the WM has placed the last tile (first ConfigureNotify)
         * before asking it to move/resize itself; this exercises a managed
         * window's ConfigureRequest after it is tracked by the WM. */
        Window last = wins[count - 1];
        long deadline = now_ms() + 3000;
        int saw = 0;
        while (now_ms() < deadline && !saw) {
            while (XPending(g_dpy) > 0) {
                XEvent ev;
                XNextEvent(g_dpy, &ev);
                log_event(&ev);
                if (ev.type == ConfigureNotify && ev.xconfigure.window == last) saw = 1;
            }
            if (!saw) msleep(5);
        }
        report("CONF_READY %d", saw);
        XWindowChanges wc;
        memset(&wc, 0, sizeof wc);
        wc.x = 3;
        wc.y = 7;
        wc.width = 999;
        wc.height = 777;
        XConfigureWindow(g_dpy, last, CWX | CWY | CWWidth | CWHeight, &wc);
        XSync(g_dpy, False);
        report("CONF_SENT");
    }
    if (o.drop_first_after > 0 && count > 0) {
        msleep(o.drop_first_after);
        XDestroyWindow(g_dpy, wins[0]);
        XSync(g_dpy, False);
        report("DROPPED 0");
    }
    int configure_requests = 0;
    event_loop(g_dpy, &o, 0, &configure_requests);
    return 0;
}

static int mode_mapstorm(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.class_name = "AdvStorm";
    o.title = "adv storm";
    int cycles = 20;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "mapstorm") == 0 && i + 1 < argc) {
            cycles = (int)strtol(argv[i + 1], NULL, 0);
        }
    }
    Window win = create_window(&o, NULL, "storm");
    if (win == 0) return 1;
    XMapWindow(g_dpy, win);
    XSync(g_dpy, False);
    report("READY");
    for (int i = 0; i < cycles; i++) {
        XUnmapWindow(g_dpy, win);
        XSync(g_dpy, False);
        msleep(2);
        XMapWindow(g_dpy, win);
        XSync(g_dpy, False);
        msleep(2);
    }
    report("DONE");
    event_loop(g_dpy, &o, 0, NULL);
    return 0;
}

static int mode_destroystorm(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.class_name = "AdvEphemeral";
    o.title = "ephemeral";
    int cycles = 20;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "destroystorm") == 0 && i + 1 < argc) {
            cycles = (int)strtol(argv[i + 1], NULL, 0);
        }
    }
    for (int i = 0; i < cycles; i++) {
        struct options eo = o;
        eo.x = 40 + (i % 10) * 20;
        eo.y = 60 + (i % 10) * 15;
        eo.w = 180 + (i % 5) * 10;
        eo.h = 120 + (i % 4) * 5;
        Window w = create_window(&eo, NULL, "ephemeral");
        if (w == 0) continue;
        XMapWindow(g_dpy, w);
        XSync(g_dpy, False);
        if (i % 3 == 0) msleep(3);
        XDestroyWindow(g_dpy, w);
        XSync(g_dpy, False);
    }
    struct options so = o;
    so.class_name = "AdvSurvivor";
    so.title = "survivor";
    so.x = 240;
    so.y = 180;
    so.w = 300;
    so.h = 220;
    Window survivor = create_window(&so, NULL, "survivor");
    if (survivor == 0) return 1;
    XMapWindow(g_dpy, survivor);
    XSync(g_dpy, False);
    report("READY");
    event_loop(g_dpy, &so, survivor, NULL);
    return 0;
}

static int mode_destroyrace(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.class_name = "AdvRace";
    int cycles = 30;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "destroyrace") == 0 && i + 1 < argc) {
            cycles = (int)strtol(argv[i + 1], NULL, 0);
        }
    }
    for (int i = 0; i < cycles; i++) {
        struct options eo = o;
        Window w = create_window(&eo, NULL, "race");
        if (w == 0) continue;
        XMapWindow(g_dpy, w);
        XDestroyWindow(g_dpy, w);
        XSync(g_dpy, False);
    }
    report("READY");
    msleep(200);
    return 0;
}

static int mode_popupstorm(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.override = 1;
    o.class_name = "AdvPopup";
    o.title = "adv popup";
    o.x = 200;
    o.y = 180;
    o.w = 220;
    o.h = 100;
    int cycles = 20;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "popupstorm") == 0 && i + 1 < argc) {
            cycles = (int)strtol(argv[i + 1], NULL, 0);
        }
    }
    Window win = create_window(&o, NULL, "popup");
    if (win == 0) return 1;
    for (int i = 0; i < cycles; i++) {
        XMapWindow(g_dpy, win);
        XSync(g_dpy, False);
        XSetInputFocus(g_dpy, win, RevertToPointerRoot, CurrentTime);
        XSync(g_dpy, False);
        msleep(5);
        XUnmapWindow(g_dpy, win);
        XSync(g_dpy, False);
    }
    XMapWindow(g_dpy, win);
    XSync(g_dpy, False);
    XSetInputFocus(g_dpy, win, RevertToPointerRoot, CurrentTime);
    XSync(g_dpy, False);
    report("READY");
    event_loop(g_dpy, &o, win, NULL);
    return 0;
}

static int mode_grab(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.class_name = "AdvGrab";
    o.title = "adv grab";
    const char *kind = "pointer";
    for (int i = 1; i < argc - 1; i++) {
        if (strcmp(argv[i], "grab") == 0) kind = argv[i + 1];
    }
    Window win = create_window(&o, NULL, "grab");
    if (win == 0) return 1;
    XSelectInput(g_dpy, win, StructureNotifyMask | FocusChangeMask | ButtonPressMask |
                                ButtonReleaseMask | PointerMotionMask | KeyPressMask |
                                KeyReleaseMask);
    XMapWindow(g_dpy, win);
    XSync(g_dpy, False);
    msleep(100);
    if (strcmp(kind, "keyboard") == 0) {
        int r = XGrabKeyboard(g_dpy, win, False, GrabModeAsync, GrabModeAsync, CurrentTime);
        report("KGRAB %d", r);
    } else {
        int confine = strcmp(kind, "confine") == 0;
        int r = XGrabPointer(g_dpy, win, False,
                             ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                             GrabModeAsync, GrabModeAsync, confine ? win : None, None,
                             CurrentTime);
        report("GRAB %d", r);
        if (confine) {
            XWarpPointer(g_dpy, None, win, 0, 0, 0, 0, o.w / 2, o.h / 2);
        }
    }
    XSync(g_dpy, False);
    report("READY");
    event_loop(g_dpy, &o, win, NULL);
    return 0;
}

static int mode_propschurn(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.class_name = "AdvChurn";
    o.title = "churn";
    int cycles = 20;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "propschurn") == 0 && i + 1 < argc) {
            cycles = (int)strtol(argv[i + 1], NULL, 0);
        }
    }
    Window win = create_window(&o, NULL, "churn");
    if (win == 0) return 1;
    XMapWindow(g_dpy, win);
    XSync(g_dpy, False);
    report("READY");
    for (int i = 0; i < cycles; i++) {
        char title[64];
        snprintf(title, sizeof title, "churn-%d-\xff\xfe", i);
        set_title_raw(win, title);
        char cls[64];
        snprintf(cls, sizeof cls, "AdvChurn%d", i);
        XClassHint ch = { cls, cls };
        XSetClassHint(g_dpy, win, &ch);
        uint32_t state[2] = {(uint32_t)atom(i % 2 ? "_NET_WM_STATE_ABOVE" : "_NET_WM_STATE_FULLSCREEN"), 0u};
        change_prop32(win, atom("_NET_WM_STATE"), XA_ATOM, state, i % 3 == 0 ? 1 : 2);
        uint32_t hints[9] = {1u << 8, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        if (i % 4 == 0) {
            hints[0] = 0u;
        }
        change_prop32(win, atom("WM_HINTS"), atom("WM_HINTS"), hints, 9);
        if (i % 5 == 0) {
            XDeleteProperty(g_dpy, win, XA_WM_NAME);
            XDeleteProperty(g_dpy, win, atom("_NET_WM_NAME"));
            XDeleteProperty(g_dpy, win, XA_WM_CLASS);
        }
        XSync(g_dpy, False);
        msleep(5);
    }
    report("DONE");
    event_loop(g_dpy, &o, win, NULL);
    return 0;
}

static int mode_confstorm(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.class_name = "AdvConfStorm";
    int count = 30;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "confstorm") == 0 && i + 1 < argc) {
            count = (int)strtol(argv[i + 1], NULL, 0);
        }
    }
    Window win = create_window(&o, NULL, "confstorm");
    if (win == 0) return 1;
    XMapWindow(g_dpy, win);
    XSync(g_dpy, False);
    report("READY");
    for (int i = 0; i < count; i++) {
        XWindowChanges wc;
        memset(&wc, 0, sizeof wc);
        wc.x = (i * 37) % 900 - 100;
        wc.y = (i * 53) % 700 - 80;
        wc.width = (unsigned)(100 + (i * 17) % 1400);
        wc.height = (unsigned)(80 + (i * 29) % 900);
        wc.border_width = (unsigned)(i % 7);
        XConfigureWindow(g_dpy, win,
                         CWX | CWY | CWWidth | CWHeight | CWBorderWidth, &wc);
        if (i % 4 == 0) XSync(g_dpy, False);
    }
    XSync(g_dpy, False);
    report("DONE");
    event_loop(g_dpy, &o, win, NULL);
    return 0;
}

static int mode_selftile(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.class_name = "AdvSelfResize";
    o.title = "self resize";
    if (!o.self_resize) {
        o.self_resize = 1;
        o.self_resize_w = 700;
        o.self_resize_h = 500;
    }
    Window win = create_window(&o, NULL, "selfresize");
    if (win == 0) return 1;
    XSelectInput(g_dpy, win, StructureNotifyMask | FocusChangeMask | PropertyChangeMask);
    XMapWindow(g_dpy, win);
    XSync(g_dpy, False);
    report("READY");
    int configure_requests = 0;
    event_loop(g_dpy, &o, win, &configure_requests);
    report("RESIZED %d", configure_requests);
    return 0;
}

static int mode_closecheck(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.class_name = "AdvClose";
    Window win = create_window(&o, NULL, "closecheck");
    if (win == 0) return 1;
    XMapWindow(g_dpy, win);
    XSync(g_dpy, False);
    report("READY");
    event_loop(g_dpy, &o, win, NULL);
    return 0;
}

static void send_client_message(Window win, Atom type, const long data[5]) {
    XEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.xclient.type = ClientMessage;
    ev.xclient.window = win;
    ev.xclient.message_type = type;
    ev.xclient.format = 32;
    for (int i = 0; i < 5; i++) ev.xclient.data.l[i] = data[i];
    XSendEvent(g_dpy, g_root, False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
}

static int mode_badmessages(int argc, char **argv) {
    struct options o;
    parse_options(argc, argv, &o);
    o.class_name = "AdvBadMsg";
    o.title = "bad messages";
    Window win = create_window(&o, NULL, "badmsg");
    if (win == 0) return 1;
    XMapWindow(g_dpy, win);
    XSync(g_dpy, False);
    report("READY");
    msleep(80);
    long d[5];
    Atom net_state = atom("_NET_WM_STATE");
    Atom fs = atom("_NET_WM_STATE_FULLSCREEN");
    Atom unknown = atom("_ADV_UNKNOWN_STATE");
    Atom zero = 0;
    memset(d, 0, sizeof d);
    d[0] = 7; d[1] = (long)fs; d[2] = (long)unknown; d[3] = 2; d[4] = 1;
    send_client_message(win, net_state, d);
    memset(d, 0, sizeof d);
    d[0] = 1; d[1] = (long)unknown; d[2] = (long)zero;
    send_client_message(win, net_state, d);
    memset(d, 0, sizeof d);
    d[0] = 0xdeadbeefL; d[1] = (long)fs;
    send_client_message(win, net_state, d);
    memset(d, 0, sizeof d);
    d[0] = 99999;
    send_client_message(win, atom("_NET_CURRENT_DESKTOP"), d);
    memset(d, 0, sizeof d);
    d[0] = -1;
    send_client_message(win, atom("_NET_CURRENT_DESKTOP"), d);
    memset(d, 0, sizeof d);
    d[0] = 0xffffffffL;
    send_client_message(win, atom("_NET_WM_DESKTOP"), d);
    memset(d, 0, sizeof d);
    d[0] = 99999;
    send_client_message(win, atom("_NET_WM_DESKTOP"), d);
    memset(d, 0, sizeof d);
    d[0] = -1;
    send_client_message(win, atom("_NET_WM_DESKTOP"), d);
    memset(d, 0, sizeof d);
    d[0] = 10; d[1] = 10; d[2] = 9999; d[3] = 99; d[4] = 0;
    send_client_message(win, atom("_NET_WM_MOVERESIZE"), d);
    memset(d, 0, sizeof d);
    d[0] = 0; d[1] = 9999; d[2] = 0xdeadbeefL;
    send_client_message(win, atom("_NET_SYSTEM_TRAY_OPCODE"), d);
    memset(d, 0, sizeof d);
    send_client_message(win, atom("_ADV_UNKNOWN_CLIENT_MESSAGE"), d);
    {
        uint32_t tr = (uint32_t)win;
        change_prop32(win, atom("WM_TRANSIENT_FOR"), XA_WINDOW, &tr, 1);
        uint32_t modal = (uint32_t)atom("_NET_WM_STATE_MODAL");
        change_prop32(win, atom("_NET_WM_STATE"), XA_ATOM, &modal, 1);
    }
    memset(d, 0, sizeof d);
    d[0] = 2; d[1] = 0xdeadbeefL;
    send_client_message(0xdeadbeefL, atom("_NET_ACTIVE_WINDOW"), d);
    XSync(g_dpy, False);
    report("DONE");
    event_loop(g_dpy, &o, win, NULL);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <mode> [options]\n", argv[0]);
        return 2;
    }
    const char *mode = argv[1];
    g_verbose = has_flag(argc, argv, "--verbose");
    const char *report_path = opt_value(argc, argv, "--report");
    if (report_path != NULL) {
        g_report = fopen(report_path, "a");
        if (g_report == NULL) {
            fprintf(stderr, "adv_x11: cannot open report '%s': %s\n", report_path,
                    strerror(errno));
            return 2;
        }
        g_report_is_file = 1;
    } else {
        g_report = stdout;
    }
    g_dpy = XOpenDisplay(NULL);
    if (g_dpy == NULL) {
        fprintf(stderr, "adv_x11: cannot open display\n");
        return 1;
    }
    XSetErrorHandler(x_error_handler);
    g_root = DefaultRootWindow(g_dpy);
    int rc = 0;
    if (strcmp(mode, "window") == 0) rc = mode_window(argc, argv);
    else if (strcmp(mode, "dialog") == 0) rc = mode_dialog(argc, argv);
    else if (strcmp(mode, "multi") == 0) rc = mode_multi(argc, argv);
    else if (strcmp(mode, "mapstorm") == 0) rc = mode_mapstorm(argc, argv);
    else if (strcmp(mode, "destroystorm") == 0) rc = mode_destroystorm(argc, argv);
    else if (strcmp(mode, "destroyrace") == 0) rc = mode_destroyrace(argc, argv);
    else if (strcmp(mode, "popupstorm") == 0) rc = mode_popupstorm(argc, argv);
    else if (strcmp(mode, "grab") == 0) rc = mode_grab(argc, argv);
    else if (strcmp(mode, "propschurn") == 0) rc = mode_propschurn(argc, argv);
    else if (strcmp(mode, "confstorm") == 0) rc = mode_confstorm(argc, argv);
    else if (strcmp(mode, "selftile") == 0) rc = mode_selftile(argc, argv);
    else if (strcmp(mode, "closecheck") == 0) rc = mode_closecheck(argc, argv);
    else if (strcmp(mode, "badmessages") == 0) rc = mode_badmessages(argc, argv);
    else {
        fprintf(stderr, "adv_x11: unknown mode '%s'\n", mode);
        rc = 2;
    }
    if (g_report_is_file && g_report != NULL) fclose(g_report);
    XCloseDisplay(g_dpy);
    return rc;
}
