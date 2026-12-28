/*
 * wayland_xwayland_tests.c - native XWayland regression clients moved out of
 * the production wayland_xwayland.c host plus new XWM policy regressions.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include <xcb/xcb.h>
#include <poll.h>
#include <sys/wait.h>

/* --- Pure policy cross-check hooks moved from the production host --- */

extern int32_t wmwl_xwl_override_focus(const uint8_t *app_id, size_t len);
extern uint64_t wmwl_xwl_net_wm_state(uint32_t action, uint32_t first, uint32_t second,
    uint32_t modal_atom, uint32_t max_vert_atom, uint32_t max_horz_atom,
    uint32_t fullscreen_atom);
extern uint64_t wmwl_xwl_wm_state_step(uint32_t current, uint32_t ev);
extern uint32_t wmwl_xwl_props_flags(uint32_t mapped, uint32_t configured,
    uint32_t fullscreen, uint32_t maximized_v, uint32_t maximized_h,
    uint32_t transient, uint32_t activated);
extern int32_t wmwl_xwl_parse_display(const uint8_t *raw, size_t len);
extern uint64_t wmwl_selection_step(uint32_t owner, uint32_t event);
extern uint32_t wmwl_xwl_surface_commit_serial(XwlSurfaceAssocState *state);
extern int32_t wmwl_xwl_displayfd_chunks(const uint8_t *first, size_t n1,
                                         const uint8_t *second, size_t n2,
                                         uint8_t *out, size_t out_len);

int32_t wmwl_test_xwayland_launcher_focus(const uint8_t *app_id, size_t len) {
    return wmwl_xwl_override_focus(app_id, len);
}

uint64_t wmwl_test_xwayland_net_wm_state(uint32_t action, uint32_t first, uint32_t second,
    uint32_t modal_atom, uint32_t max_vert_atom, uint32_t max_horz_atom,
    uint32_t fullscreen_atom) {
    return wmwl_xwl_net_wm_state(action, first, second,
        modal_atom, max_vert_atom, max_horz_atom, fullscreen_atom);
}

uint64_t wmwl_test_xwayland_wm_state_step(uint32_t current, uint32_t ev) {
    return wmwl_xwl_wm_state_step(current, ev);
}

uint32_t wmwl_test_xwayland_props_flags(uint32_t mapped, uint32_t configured,
    uint32_t fullscreen, uint32_t max_v, uint32_t max_h, uint32_t transient,
    uint32_t activated) {
    return wmwl_xwl_props_flags(mapped, configured, fullscreen, max_v,
                                 max_h, transient, activated);
}

int32_t wmwl_test_xwayland_display_number(const uint8_t *raw, size_t len) {
    return wmwl_xwl_parse_display(raw, len);
}

/* Feed a split -displayfd write ("<digits>" then "\n", as Xwayland does) through
 * the same line accumulator as xwl_displayfd_cb. Returns the parsed display
 * number when the first chunk is incomplete and the second completes a valid
 * line; -1 when a chunk boundary or parse is wrong. */
int32_t wmwl_test_xwayland_displayfd_chunks(const uint8_t *first, size_t n1,
                                            const uint8_t *second, size_t n2) {
    uint8_t buf[32];
    memset(buf, 0, sizeof buf);
    int32_t len = wmwl_xwl_displayfd_chunks(first, n1, second, n2, buf, sizeof buf);
    if (len <= 0) return -1;
    int32_t num = wmwl_xwl_parse_display(buf, (size_t)len);
    return num >= 0 ? num : -1;
}

uint64_t wmwl_test_xwayland_selection_step(uint32_t owner, uint32_t ev) {
    return wmwl_selection_step(owner, ev);
}

/* Start Xwayland if needed and pump the loop until the XWM is ready. */
static int xwtest_ensure_ready(WmwlHost *h, int timeout_ms) {
    if (h->xwl.ready) return 1;
    if (!h->xwl.available) return 0;
    if (!wmwl_x11_start(host_handle())) return 0;
    uint64_t deadline = (uint64_t)now_ms() + (uint64_t)timeout_ms;
    while (!h->xwl.ready && (uint64_t)now_ms() < deadline) {
        wl_event_loop_dispatch(h->loop, 10);
        wl_display_flush_clients(h->display);
    }
    return h->xwl.ready;
}

/* Run a child with DISPLAY set to the XWayland display. `input` is fed on
 * stdin when non-NULL; up to `out_cap` bytes of stdout are returned in `out`
 * (the host loop is pumped while waiting so the clipboard bridge runs). */
static int xwtest_run_child(WmwlHost *h, char *const argv[], const char *input, size_t input_len,
                         char *out, size_t out_cap) {
    int in[2] = { -1, -1 };
    int op[2] = { -1, -1 };
    if (input != NULL && pipe2(in, O_CLOEXEC) != 0) return -1;
    if (pipe2(op, O_CLOEXEC) != 0) {
        if (in[0] >= 0) { close(in[0]); close(in[1]); }
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (in[0] >= 0) { close(in[0]); close(in[1]); }
        close(op[0]); close(op[1]);
        return -1;
    }
    if (pid == 0) {
        if (input != NULL) { dup2(in[0], 0); close(in[0]); close(in[1]); }
        dup2(op[1], 1);
        close(op[0]);
        close(op[1]);
        char disp[32];
        snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
        setenv("DISPLAY", disp, 1);
        execvp(argv[0], argv);
        _exit(127);
    }
    if (input != NULL) {
        close(in[0]);
        if (input_len > 0) {
            ssize_t wr = write(in[1], input, input_len);
            (void)wr;
        }
        close(in[1]);
    }
    close(op[1]);
    size_t got = 0;
    uint64_t deadline = (uint64_t)now_ms() + 4000u;
    while (got < out_cap && (uint64_t)now_ms() < deadline) {
        struct pollfd pfds[2];
        pfds[0].fd = op[0];
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = wl_event_loop_get_fd(h->loop);
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int pr = poll(pfds, 2, 20);
        if (pr <= 0) continue;
        if (pfds[1].revents & POLLIN) wl_event_loop_dispatch(h->loop, 0);
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(op[0], out + got, out_cap - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
    }
    close(op[0]);
    int status = 0;
    for (int i = 0; i < 200; i++) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) { pid = -1; break; }
        usleep(10000);
    }
    if (pid > 0) { kill(pid, SIGTERM); waitpid(pid, NULL, 0); }
    return (int)got;
}

/* Clipboard bridge roundtrip: X11 -> Wayland (an xclip owner is pulled into
 * the WM-owned Wayland selection) and Wayland -> X11 (the WM selection is
 * served to an X11 requestor). Returns 1 on success, 0 on mismatch, -1 when
 * XWayland/xclip are unavailable. */
int32_t wmwl_test_xwayland_clipboard(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return -1;

    /* X11 -> Wayland. -loops 1 makes the owner exit after one transfer. */
    char *set_argv[] = { (char *)"xclip", (char *)"-selection", (char *)"clipboard",
                        (char *)"-loops", (char *)"1", (char *)"-i", NULL };
    const char *x11_text = "from-x11";
    if (xwtest_run_child(h, set_argv, x11_text, strlen(x11_text), NULL, 0) < 0) return -1;

    char mime[] = "text/plain;charset=utf-8";
    uint8_t buf[256];
    int32_t n = -1;
    for (int i = 0; i < 300 && n <= 0; i++) {
        wl_event_loop_dispatch(h->loop, 10);
        h->xwl.clip.check_x11 = 1;
        xwl_process_pending(h);
        n = wmwl_selection_read(handle, 0, (const uint8_t *)mime, strlen(mime), buf, sizeof buf);
    }
    NESTED_DEBUG("clip x11->wl n=%d data=%.*s\n", (int)n, n > 0 ? (int)n : 0, (const char *)buf);
    if (n != (int32_t)strlen(x11_text) || memcmp(buf, x11_text, (size_t)n) != 0) return 0;

    /* Wayland -> X11: own the WM clipboard, let the bridge take X11, read it
     * back with an X11 client. */
    const char *wl_text = "from-wayland";
    if (!wmwl_selection_write(handle, 0, (const uint8_t *)mime, strlen(mime),
                              (const uint8_t *)wl_text, strlen(wl_text))) return 0;
    h->xwl.clip.push_wayland = 1;
    xwl_process_pending(h);
    char out[64];
    memset(out, 0, sizeof out);
    char *get_argv[] = { (char *)"xclip", (char *)"-selection", (char *)"clipboard",
                        (char *)"-o", NULL };
    int got = xwtest_run_child(h, get_argv, NULL, 0, out, sizeof out - 1);
    NESTED_DEBUG("clip wl->x11 got=%d data=%.*s\n", got, got > 0 ? got : 0, out);
    if (got != (int)strlen(wl_text) || memcmp(out, wl_text, (size_t)got) != 0) return 0;
    return 1;
}

static int xwtest_pid_has_arg(const WmwlHost *h, const char *want) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/cmdline", (int)h->xwl.pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[2048];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    size_t want_len = strlen(want) + 1u;
    size_t pos = 0;
    while (pos < (size_t)n) {
        size_t len = strlen(buf + pos);
        if (len + 1u == want_len && memcmp(buf + pos, want, want_len) == 0)
            return 1;
        pos += len + 1u;
    }
    return 0;
}

/* Seat routing to an X11 client: an xev window is mapped and focused through
 * the WM path, a pointer motion and a key are injected through the nested
 * seat, and the X11 client must report EnterNotify and KeyPress. Returns 1 on
 * success, 0 when the events did not arrive, -1 when XWayland is unavailable.
 */
int32_t wmwl_test_xwayland_input(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return -1;
    /* Accelerated startup must not force Xwayland's software -shm path. */
    if (xwtest_pid_has_arg(h, "-shm")) return 0;
    int op[2];
    if (pipe2(op, O_CLOEXEC) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) { close(op[0]); close(op[1]); return 0; }
    if (pid == 0) {
        dup2(op[1], 1);
        close(op[0]);
        close(op[1]);
        char disp[32];
        snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
        setenv("DISPLAY", disp, 1);
        /* -oL: xev's stdout is a pipe, unbuffer it per line. */
        execlp("stdbuf", "stdbuf", "-oL", "xev", "-name", "xevtest",
               "-geometry", "200x120+30+30", (char *)NULL);
        _exit(127);
    }
    close(op[1]);
    fcntl(op[0], F_SETFL, O_NONBLOCK);

    XwlWindow *w = NULL;
    uint64_t deadline = (uint64_t)now_ms() + 5000u;
    while (w == NULL && (uint64_t)now_ms() < deadline) {
        wl_event_loop_dispatch(h->loop, 10);
        for (int i = 0; i < h->xwl.win_count; i++) {
            XwlWindow *c = &h->xwl.wins[i];
            /* The newest managed window is xev's: WM_CLASS may only appear
             * after the MapRequest, and this test owns a fresh host. */
            if (c->policy.managed) w = c;
        }
    }
    int ok = 0;
    if (w != NULL) {
        xwl_configure_win(h, w, 30, 30, 200, 120);
        xwl_map_win(h, w);
        xwl_focus_win(h, w);
        /* Focus arrives before Xwayland's asynchronous surface association.
         * Force an X round trip after mapping so Xwayland processes the map
         * and emits the association while this window stays focused. */
        xcb_get_input_focus_reply_t *wf =
            xcb_get_input_focus_reply(h->xwl.conn,
                xcb_get_input_focus(h->xwl.conn), NULL);
        if (wf != NULL) free(wf);
        /* The wl_surface association arrives asynchronously (serial client
         * message), and the client's first buffer later still; input can only
         * be routed once both exist. */
        uint64_t adeadline = (uint64_t)now_ms() + 3000u;
        while ((w->surface == NULL || w->surface->buffer == NULL)
               && (uint64_t)now_ms() < adeadline) {
            /* Xwayland emits the association on its Wayland-side map path;
             * a WM X round trip flushes the queued client message to us. */
            xcb_get_input_focus_reply_t *flush =
                xcb_get_input_focus_reply(h->xwl.conn,
                    xcb_get_input_focus(h->xwl.conn), NULL);
            if (flush != NULL) free(flush);
            wl_event_loop_dispatch(h->loop, 10);
            wl_display_flush_clients(h->display);
            xwl_process_pending(h);
        }
        NESTED_DEBUG("xev surface=%p buffer=%p\n", (void *)w->surface,
                     w->surface != NULL ? (void *)w->surface->buffer : NULL);
        if (w->surface != NULL) {
            /* Do not call xwl_focus_win again: association itself must
             * restore the Xwayland keyboard focus. */
            host_pointer_motion(h, 60, 60);
            host_key(h, 38 /* KEY_A */, 1);
            host_key(h, 38, 0);
            wl_display_flush_clients(h->display);
            xcb_query_pointer_reply_t *qp = xcb_query_pointer_reply(h->xwl.conn,
                xcb_query_pointer(h->xwl.conn, h->xwl.root), NULL);
            if (qp != NULL) {
                NESTED_DEBUG("x pointer %d,%d child=%u\n", (int)qp->root_x, (int)qp->root_y, (unsigned)qp->child);
                free(qp);
            }
            xcb_get_input_focus_reply_t *fp = xcb_get_input_focus_reply(h->xwl.conn,
                xcb_get_input_focus(h->xwl.conn), NULL);
            if (fp != NULL) {
                NESTED_DEBUG("x focus=%u want=%u\n", (unsigned)fp->focus, (unsigned)w->xid);
                free(fp);
            }
        }

        char out[4096];
        size_t got = 0;
        deadline = (uint64_t)now_ms() + 3000u;
        while (got < sizeof out - 1 && (uint64_t)now_ms() < deadline) {
            wl_event_loop_dispatch(h->loop, 10);
            wl_display_flush_clients(h->display);
            ssize_t n = read(op[0], out + got, sizeof out - 1 - got);
            if (n > 0) got += (size_t)n;
            else usleep(5000);
        }
        out[got] = 0;
        NESTED_DEBUG("xev reported: %s\n", out);
        if (strstr(out, "EnterNotify") != NULL && strstr(out, "KeyPress") != NULL) ok = 1;
    }
    close(op[0]);
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    return ok;
}

/* Override-redirect X11 menu focus: an override window with a launcher class
 * takes the seat keyboard (wl_keyboard.enter to Xwayland) and the X input
 * focus, receives an injected key, and releases both when destroyed.
 * Returns 1 on success, 0 on mismatch, -1 without XWayland. */
int32_t wmwl_test_xwayland_overlay(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return -1;
    char disp[32];
    snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
    int screen = 0;
    xcb_connection_t *cc = xcb_connect(disp, &screen);
    if (cc == NULL || xcb_connection_has_error(cc)) {
        if (cc != NULL) xcb_disconnect(cc);
        return -1;
    }
    int32_t rc = 0;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(cc)).data;
    if (scr == NULL) goto out;
    xcb_window_t xid = xcb_generate_id(cc);
    uint32_t values[2];
    values[0] = 1u; /* override-redirect */
    values[1] = XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE;
    xcb_create_window(cc, XCB_COPY_FROM_PARENT, xid, scr->root, 10, 10, 240, 120, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                      XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, values);
    xcb_intern_atom_reply_t *ar = xcb_intern_atom_reply(cc,
        xcb_intern_atom(cc, 0, 8, "WM_CLASS"), NULL);
    if (ar == NULL) goto out;
    xcb_atom_t wm_class = ar->atom;
    free(ar);
    /* NUL-separated instance\0class, exactly what XWM's app_id picks up. */
    const char klass[] = "instantmenu\0instantmenu";
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, xid, wm_class, XCB_ATOM_STRING, 8,
                        (uint32_t)(sizeof klass - 1u), klass);
    xcb_map_window(cc, xid);
    xcb_flush(cc);

    int focused = 0;
    uint64_t deadline = (uint64_t)now_ms() + 3000u;
    while ((uint64_t)now_ms() < deadline && !focused) {
        wl_event_loop_dispatch(h->loop, 10);
        focused = h->xwl_kbd_id != 0;
    }
    int xfocus = 0;
    if (focused) {
        xcb_get_input_focus_reply_t *fr =
            xcb_get_input_focus_reply(cc, xcb_get_input_focus(cc), NULL);
        if (fr != NULL) { xfocus = fr->focus == xid; free(fr); }
    }
    int got_key = 0;
    if (focused) {
        host_key(h, 38 /* KEY_A */, 1);
        wl_display_flush_clients(h->display);
        deadline = (uint64_t)now_ms() + 2000u;
        while ((uint64_t)now_ms() < deadline && !got_key) {
            wl_event_loop_dispatch(h->loop, 10);
            wl_display_flush_clients(h->display);
            xcb_generic_event_t *ge;
            while ((ge = xcb_poll_for_event(cc)) != NULL) {
                if ((ge->response_type & 0x7Fu) == XCB_KEY_PRESS) got_key = 1;
                free(ge);
            }
        }
        host_key(h, 38, 0);
    }
    xcb_destroy_window(cc, xid);
    xcb_flush(cc);
    deadline = (uint64_t)now_ms() + 2000u;
    while ((uint64_t)now_ms() < deadline && h->xwl_kbd_id != 0) wl_event_loop_dispatch(h->loop, 10);
    int cleared = h->xwl_kbd_id == 0;
    NESTED_DEBUG("overlay focus=%d xfocus=%d key=%d cleared=%d\n", focused, xfocus, got_key, cleared);
    rc = (focused && xfocus && got_key && cleared) ? 1 : 0;
out:
    xcb_disconnect(cc);
    return rc;
}

/* Send one X11 ClientMessage to root with SubstructureRedirect|Notify so the
 * XWM receives it exactly like a real EWMH client, with an explicit event
 * window. Returns 1 on delivery, 0 on mismatch, -1 when the XWM is not up. */
int32_t wmwl_test_xwayland_send_root_message(uint64_t handle, uint32_t window,
                                             const uint8_t *kind, size_t kind_len,
                                             uint32_t d0, uint32_t d1, uint32_t d2,
                                             uint32_t d3) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available || !h->xwl.ready || kind == NULL || kind_len == 0) {
        return -1;
    }
    char disp[32];
    snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
    int screen = 0;
    xcb_connection_t *cc = xcb_connect(disp, &screen);
    if (cc == NULL || xcb_connection_has_error(cc)) {
        if (cc != NULL) xcb_disconnect(cc);
        return -1;
    }
    int32_t rc = 0;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(cc)).data;
    xcb_intern_atom_reply_t *ar = xcb_intern_atom_reply(cc,
        xcb_intern_atom(cc, 0, (uint16_t)kind_len, (const char *)kind), NULL);
    if (scr != NULL && ar != NULL) {
        xcb_client_message_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.response_type = XCB_CLIENT_MESSAGE;
        ev.format = 32;
        ev.window = (xcb_window_t)window;
        ev.type = ar->atom;
        ev.data.data32[0] = d0;
        ev.data.data32[1] = d1;
        ev.data.data32[2] = d2;
        ev.data.data32[3] = d3;
        uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
        xcb_send_event(cc, 0, scr->root, mask, (const char *)&ev);
        xcb_flush(cc);
        xcb_get_input_focus_reply_t *fr =
            xcb_get_input_focus_reply(cc, xcb_get_input_focus(cc), NULL);
        if (fr != NULL) { rc = 1; free(fr); }
    }
    if (ar != NULL) free(ar);
    xcb_disconnect(cc);
    return rc;
}

/* Stop Xwayland and start it again on the same reservation: the display stays
 * reserved across server instances. Returns 1 when the second instance is
 * ready on the same display, 0 otherwise, -1 without a reservation. */
int32_t wmwl_test_xwayland_restart(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return 0;
    int first = h->xwl.display_number;
    wmwl_x11_stop(host_handle());
    if (h->xwl.ready) return 0;
    if (!xwtest_ensure_ready(h, 5000)) return 0;
    return h->xwl.display_number == first ? 1 : 0;
}


/* ------------------------------------------------------------------------- */
/* New XWM lifecycle/property/state native regression                        */
/* ------------------------------------------------------------------------- */

static void xwtest_drain_events(WmwlHost *h) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {}
}

static void xwtest_pump(WmwlHost *h, int rounds) {
    for (int i = 0; i < rounds; i++) {
        wl_event_loop_dispatch(h->loop, 10);
        wl_display_flush_clients(h->display);
    }
}

static xcb_atom_t xwtest_intern(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(
        c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    if (r == NULL) return XCB_ATOM_NONE;
    xcb_atom_t a = r->atom;
    free(r);
    return a;
}

static XwlWindow *xwtest_find_win(WmwlHost *h, xcb_window_t xid) {
    for (int i = 0; i < h->xwl.win_count; i++) {
        if (h->xwl.wins[i].xid == xid) return &h->xwl.wins[i];
    }
    return NULL;
}

static int xwtest_wait_win(WmwlHost *h, xcb_window_t xid, XwlWindow **out, int ms) {
    uint64_t deadline = (uint64_t)now_ms() + (uint64_t)ms;
    while ((uint64_t)now_ms() < deadline) {
        XwlWindow *w = xwtest_find_win(h, xid);
        if (w != NULL) { *out = w; return 1; }
        xwtest_pump(h, 1);
    }
    return 0;
}

static int xwtest_prop_word(xcb_connection_t *c, xcb_window_t win, xcb_atom_t prop,
                            uint32_t *out) {
    xcb_get_property_reply_t *r = xcb_get_property_reply(c,
        xcb_get_property(c, 0, win, prop, XCB_GET_PROPERTY_TYPE_ANY, 0, 1), NULL);
    if (r == NULL) return 0;
    int ok = 0;
    if (r->format == 32 && xcb_get_property_value_length(r) >= 4) {
        *out = *(uint32_t *)xcb_get_property_value(r);
        ok = 1;
    }
    free(r);
    return ok;
}

static int xwtest_prop_count(xcb_connection_t *c, xcb_window_t win, xcb_atom_t prop,
                             xcb_atom_t want) {
    xcb_get_property_reply_t *r = xcb_get_property_reply(c,
        xcb_get_property(c, 0, win, prop, XCB_ATOM_ATOM, 0, 32), NULL);
    if (r == NULL) return 0;
    int n = xcb_get_property_value_length(r) / 4;
    const xcb_atom_t *atoms = xcb_get_property_value(r);
    int count = 0;
    for (int i = 0; i < n; i++) if (atoms[i] == want) count++;
    free(r);
    return count;
}

static int xwtest_geometry(xcb_connection_t *c, xcb_window_t win,
                           int16_t *x, int16_t *y, uint16_t *w, uint16_t *h) {
    xcb_get_geometry_reply_t *r = xcb_get_geometry_reply(c, xcb_get_geometry(c, win), NULL);
    if (r == NULL) return 0;
    *x = r->x; *y = r->y; *w = r->width; *h = r->height;
    free(r);
    return 1;
}

static int xwtest_wait_geometry(xcb_connection_t *c, WmwlHost *h, xcb_window_t win,
                                int16_t ex, int16_t ey, uint16_t ew, uint16_t eh) {
    for (int i = 0; i < 100; i++) {
        xwtest_pump(h, 1);
        int16_t x = 0, y = 0; uint16_t w = 0, ht = 0;
        if (xwtest_geometry(c, win, &x, &y, &w, &ht)
            && x == ex && y == ey && w == ew && ht == eh) return 1;
    }
    return 0;
}

static int xwtest_wait_prop_word(xcb_connection_t *c, WmwlHost *h, xcb_window_t win,
                                 xcb_atom_t prop, uint32_t want) {
    for (int i = 0; i < 100; i++) {
        uint32_t v = 0;
        if (xwtest_prop_word(c, win, prop, &v) && v == want) return 1;
        xwtest_pump(h, 1);
    }
    return 0;
}

int32_t wmwl_test_xwayland_xwm_lifecycle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return -1;
    char disp[32];
    snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
    int screen = 0;
    xcb_connection_t *cc = xcb_connect(disp, &screen);
    if (cc == NULL || xcb_connection_has_error(cc)) {
        if (cc != NULL) xcb_disconnect(cc);
        return -1;
    }
    int32_t rc = 0;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(cc)).data;
    xcb_window_t parent = XCB_NONE;
    xcb_window_t w1 = XCB_NONE;
    if (scr == NULL) goto out;

    parent = xcb_generate_id(cc);
    xcb_create_window(cc, XCB_COPY_FROM_PARENT, parent, scr->root, 0, 0, 10, 10, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
    w1 = xcb_generate_id(cc);
    xcb_create_window(cc, XCB_COPY_FROM_PARENT, w1, scr->root, 10, 10, 50, 40, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
    xcb_flush(cc);
    XwlWindow *w = NULL;
    XwlWindow *pw = NULL;
    if (!xwtest_wait_win(h, w1, &w, 2000)) goto out;
    if (!xwtest_wait_win(h, parent, &pw, 2000)) goto out;
    if (w->policy.managed || w->policy.map_requested || w->policy.mapped) goto out;

    /* Unmanaged ConfigureRequest is granted with protocol clamps. */
    uint32_t cv[4] = { 200u, 150u, 120u, 90u };
    xcb_configure_window(cc, w1, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y
                         | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, cv);
    xcb_flush(cc);
    if (!xwtest_wait_geometry(cc, h, w1, 200, 150, 120, 90)) goto out;
    {
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_CONFIGURE_REQUEST && ev.win == w->id) goto out;
        }
    }

    /* MapRequest -> managed pending; WM maps -> Normal; WM hides -> Iconic;
     * echoed UnmapNotify is consumed; client unmap withdraws; remap uses the
     * in-place path (Expose, no second MapRequest). */
    xwtest_drain_events(h);
    xcb_map_window(cc, w1);
    xcb_flush(cc);
    int saw_map_request = 0;
    for (int i = 0; i < 200 && !saw_map_request; i++) {
        xwtest_pump(h, 1);
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_MAP_REQUEST && ev.win == w->id) saw_map_request = 1;
        }
    }
    if (!saw_map_request) goto out;
    if (!w->policy.managed || !w->policy.map_requested || w->policy.mapped) goto out;
    if (w->policy.wm_state != XWL_WM_STATE_WITHDRAWN) goto out;

    xcb_atom_t wm_state = xwtest_intern(cc, "WM_STATE");
    xcb_atom_t hidden = xwtest_intern(cc, "_NET_WM_STATE_HIDDEN");
    xcb_atom_t net_wm_state = xwtest_intern(cc, "_NET_WM_STATE");
    if (wm_state == XCB_ATOM_NONE || hidden == XCB_ATOM_NONE
        || net_wm_state == XCB_ATOM_NONE) goto out;

    xwl_configure_win(h, w, 30, 30, 200, 120);
    if (!xwl_map_win(h, w)) goto out;
    if (!w->policy.mapped || w->policy.wm_state != XWL_WM_STATE_NORMAL) goto out;
    if (!xwtest_wait_prop_word(cc, h, w1, wm_state, XWL_WM_STATE_NORMAL)) goto out;

    if (!xwl_unmap_win(h, w)) goto out;
    if (w->policy.mapped || w->policy.wm_state != XWL_WM_STATE_ICONIC) goto out;
    if (w->policy.ignore_unmap == 0u) goto out;
    if (!xwtest_wait_prop_word(cc, h, w1, wm_state, XWL_WM_STATE_ICONIC)) goto out;
    if (!xwtest_prop_count(cc, w1, net_wm_state, hidden)) goto out;
    for (int i = 0; i < 100 && w->policy.ignore_unmap > 0u; i++) xwtest_pump(h, 1);
    if (w->policy.ignore_unmap != 0u) goto out;
    {
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_UNMAP_NOTIFY && ev.win == w->id) goto out;
        }
    }

    if (!xwl_map_win(h, w)) goto out;
    if (!w->policy.mapped || w->policy.wm_state != XWL_WM_STATE_NORMAL) goto out;

    xwtest_drain_events(h);
    xcb_unmap_window(cc, w1);
    xcb_flush(cc);
    int saw_unmap = 0;
    for (int i = 0; i < 200 && !saw_unmap; i++) {
        xwtest_pump(h, 1);
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_UNMAP_NOTIFY && ev.win == w->id && ev.mode == 0u) {
                saw_unmap = 1;
            }
        }
    }
    if (!saw_unmap) goto out;
    if (w->policy.mapped || w->policy.wm_state != XWL_WM_STATE_WITHDRAWN) goto out;
    if (!xwtest_wait_prop_word(cc, h, w1, wm_state, XWL_WM_STATE_WITHDRAWN)) goto out;

    xwtest_drain_events(h);
    xcb_map_window(cc, w1);
    xcb_flush(cc);
    int saw_expose = 0, saw_second_map = 0;
    for (int i = 0; i < 200 && !saw_expose; i++) {
        xwtest_pump(h, 1);
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_EXPOSE && ev.win == w->id) saw_expose = 1;
            if (ev.kind == WM_EVENT_MAP_REQUEST && ev.win == w->id) saw_second_map = 1;
        }
    }
    if (!saw_expose || saw_second_map) goto out;
    if (!w->policy.mapped || w->policy.wm_state != XWL_WM_STATE_NORMAL) goto out;

    /* Managed ConfigureRequest is forwarded, not applied. */
    xwtest_drain_events(h);
    uint32_t mv[4] = { 300u, 250u, 333u, 222u };
    xcb_configure_window(cc, w1, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y
                         | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, mv);
    xcb_flush(cc);
    int got_forward = 0;
    for (int i = 0; i < 200 && !got_forward; i++) {
        xwtest_pump(h, 1);
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_CONFIGURE_REQUEST && ev.win == w->id) {
                if (ev.x != 300 || ev.y != 250 || ev.w != 333 || ev.h != 222) goto out;
                got_forward = 1;
            }
        }
    }
    if (!got_forward) goto out;
    {
        int16_t gx = 0, gy = 0; uint16_t gw = 0, gh = 0;
        if (!xwtest_geometry(cc, w1, &gx, &gy, &gw, &gh)) goto out;
        if (gx != 30 || gy != 30 || gw != 200 || gh != 120) goto out;
    }

    /* Property decode/refresh and read_props flag assembly. */
    xcb_atom_t net_wm_name = xwtest_intern(cc, "_NET_WM_NAME");
    xcb_atom_t wm_name = xwtest_intern(cc, "WM_NAME");
    xcb_atom_t wm_class = xwtest_intern(cc, "WM_CLASS");
    xcb_atom_t transient = xwtest_intern(cc, "WM_TRANSIENT_FOR");
    xcb_atom_t net_wm_pid = xwtest_intern(cc, "_NET_WM_PID");
    xcb_atom_t startup_id = xwtest_intern(cc, "_NET_STARTUP_ID");
    xcb_atom_t net_wm_desktop = xwtest_intern(cc, "_NET_WM_DESKTOP");
    xcb_atom_t normal_hints = xwtest_intern(cc, "WM_NORMAL_HINTS");
    xcb_atom_t utf8 = xwtest_intern(cc, "UTF8_STRING");
    xcb_atom_t fs = xwtest_intern(cc, "_NET_WM_STATE_FULLSCREEN");
    xcb_atom_t max_v = xwtest_intern(cc, "_NET_WM_STATE_MAXIMIZED_VERT");
    xcb_atom_t max_h = xwtest_intern(cc, "_NET_WM_STATE_MAXIMIZED_HORZ");
    xcb_atom_t modal = xwtest_intern(cc, "_NET_WM_STATE_MODAL");
    if (wm_name == XCB_ATOM_NONE || wm_class == XCB_ATOM_NONE || fs == XCB_ATOM_NONE) goto out;
    const char *t1 = "net-title";
    const char *t2 = "legacy-title";
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, net_wm_name, utf8, 8,
                        (uint32_t)strlen(t1), t1);
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, wm_name, XCB_ATOM_STRING, 8,
                        (uint32_t)strlen(t2), t2);
    const char klass[] = "inst\0Class";
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, wm_class, XCB_ATOM_STRING, 8,
                        (uint32_t)(sizeof klass), klass);
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, transient, XCB_ATOM_WINDOW, 32, 1,
                        &parent);
    uint32_t pidv = 4242u;
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, net_wm_pid, XCB_ATOM_CARDINAL, 32,
                        1, &pidv);
    const char *sid = "startup-xwm";
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, startup_id, utf8, 8,
                        (uint32_t)strlen(sid), sid);
    uint32_t desk = 0u;
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, net_wm_desktop, XCB_ATOM_CARDINAL,
                        32, 1, &desk);
    uint32_t hints[9] = { 0x30u, 0, 0, 0, 0, 111u, 222u, 333u, 444u };
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, normal_hints,
                        xwtest_intern(cc, "WM_SIZE_HINTS"), 32, 9, hints);
    xcb_atom_t state_atoms[2] = { fs, max_v };
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, net_wm_state, XCB_ATOM_ATOM, 32,
                        2, state_atoms);
    xcb_flush(cc);
    int props_ok = 0;
    for (int i = 0; i < 200 && !props_ok; i++) {
        xwtest_pump(h, 1);
        if (strcmp(w->title, "net-title") == 0 && strcmp(w->app_id, "Class") == 0
            && w->pid == 4242u && strcmp(w->startup_id, "startup-xwm") == 0
            && w->policy.has_desktop_hint == 1u && w->policy.desktop_hint == 0u
            && w->parent_xid == parent && w->min_w == 111 && w->min_h == 222
            && w->max_w == 333 && w->max_h == 444
            && w->policy.state_fullscreen == 1u && w->policy.state_max_v == 1u
            && w->policy.state_max_h == 0u) {
            props_ok = 1;
        }
    }
    if (!props_ok) goto out;
    {
        WmwlProps props;
        memset(&props, 0, sizeof props);
        if (!xwl_read_props_win(h, w, &props)) goto out;
        if (props.win != w->id || props.parent != pw->id) goto out;
        if (strcmp((const char *)props.title, "net-title") != 0) goto out;
        if (strcmp((const char *)props.app_id, "Class") != 0) goto out;
        if (strcmp((const char *)props.startup_id, "startup-xwm") != 0) goto out;
        if (props.pid != 4242u || props.min_w != 111 || props.max_h != 444) goto out;
        uint32_t need = WM_PROP_MAPPED | WM_PROP_CONFIGURED | WM_PROP_FULLSCREEN
            | WM_PROP_TRANSIENT | WM_PROP_HAS_DESKTOP;
        if ((props.flags & need) != need) goto out;
        if ((props.flags & (WM_PROP_MAXIMIZED | WM_PROP_ACTIVATED)) != 0u) goto out;
        if (props.desktop_hint != 0u) goto out;
    }
    xwtest_drain_events(h);

    /* _NET_WM_STATE client messages decode add/remove/toggle into runtime
     * slots; malformed actions and unknown atoms emit nothing. */
    int w1_destroyed = 0;
    {
        struct { uint32_t action, first, second; int emit; uint32_t sfirst, ssecond; } cases[3] = {
            { 1u, (uint32_t)modal, 0u, 1, 1u, 0u },
            { 0u, (uint32_t)fs, 0u, 1, 4u, 0u },
            { 2u, (uint32_t)max_v, (uint32_t)max_h, 1, 2u, 3u },
        };
        for (int ci = 0; ci < 3; ci++) {
            xwtest_drain_events(h);
            if (wmwl_test_xwayland_send_root_message(handle, (uint32_t)w1,
                    (const uint8_t *)"_NET_WM_STATE", 13,
                    cases[ci].action, cases[ci].first, cases[ci].second, 1u) != 1) {
                goto out;
            }
            int got = 0;
            for (int i = 0; i < 200 && !got; i++) {
                xwtest_pump(h, 1);
                WmwlEvent ev;
                while (pop_event(h, &ev)) {
                    if (ev.kind == WM_EVENT_CLIENT_MESSAGE && ev.win == w->id) {
                        if (ev.data[0] != 1 || ev.data[1] != (int64_t)cases[ci].action
                            || ev.data[2] != (int64_t)cases[ci].sfirst
                            || ev.data[3] != (int64_t)cases[ci].ssecond) goto out;
                        got = 1;
                    }
                }
            }
            if (!got) goto out;
        }
        uint32_t bad_cases[2][3] = {
            { 9u, (uint32_t)fs, 0u },
            { 1u, 999u, 0u },
        };
        for (int ci = 0; ci < 2; ci++) {
            xwtest_drain_events(h);
            if (wmwl_test_xwayland_send_root_message(handle, (uint32_t)w1,
                    (const uint8_t *)"_NET_WM_STATE", 13,
                    bad_cases[ci][0], bad_cases[ci][1], bad_cases[ci][2], 1u) != 1) {
                goto out;
            }
            xwtest_pump(h, 20);
            WmwlEvent ev;
            while (pop_event(h, &ev)) {
                if (ev.kind == WM_EVENT_CLIENT_MESSAGE && ev.win == w->id) goto out;
            }
        }
    }

    /* Host _NET_WM_STATE atom updates add/remove without duplicates. */
    xwl_set_fullscreen_win(h, w, 1);
    xwtest_pump(h, 2);
    if (xwtest_prop_count(cc, w1, net_wm_state, fs) != 1) goto out;
    xwl_set_fullscreen_win(h, w, 1);
    xwtest_pump(h, 2);
    if (xwtest_prop_count(cc, w1, net_wm_state, fs) != 1) goto out;
    xwl_set_fullscreen_win(h, w, 0);
    xwtest_pump(h, 2);
    if (xwtest_prop_count(cc, w1, net_wm_state, fs) != 0) goto out;
    xwl_set_maximized_win(h, w, 1, 1);
    xwtest_pump(h, 2);
    if (xwtest_prop_count(cc, w1, net_wm_state, max_v) != 1
        || xwtest_prop_count(cc, w1, net_wm_state, max_h) != 1) goto out;
    xwl_set_maximized_win(h, w, 0, 0);
    xwtest_pump(h, 2);
    if (xwtest_prop_count(cc, w1, net_wm_state, max_v) != 0
        || xwtest_prop_count(cc, w1, net_wm_state, max_h) != 0) goto out;
    if (!wmwl_xwl_set_modal_atom(handle, w->id, 1)) goto out;
    xwtest_pump(h, 2);
    if (xwtest_prop_count(cc, w1, net_wm_state, modal) != 1) goto out;
    if (!wmwl_xwl_set_modal_atom(handle, w->id, 0)) goto out;
    xwtest_pump(h, 2);
    if (xwtest_prop_count(cc, w1, net_wm_state, modal) != 0) goto out;

    /* Destroy completes the managed lifecycle. */
    xwtest_drain_events(h);
    xcb_destroy_window(cc, w1);
    xcb_flush(cc);
    w1_destroyed = 1;
    int saw_destroy = 0;
    for (int i = 0; i < 200 && !saw_destroy; i++) {
        xwtest_pump(h, 1);
        WmwlEvent ev;
        while (pop_event(h, &ev)) {
            if (ev.kind == WM_EVENT_DESTROY_NOTIFY && ev.win == w->id) saw_destroy = 1;
        }
        if (saw_destroy && xwtest_find_win(h, w1) == NULL) break;
    }
    if (!saw_destroy || xwtest_find_win(h, w1) != NULL) goto out;
    rc = 1;
out:
    if (cc != NULL) {
        if (!w1_destroyed && w1 != XCB_NONE) xcb_destroy_window(cc, w1);
        if (parent != XCB_NONE) xcb_destroy_window(cc, parent);
        xcb_flush(cc);
        xcb_disconnect(cc);
    }
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Serial association staging / stale serials / surface rebinding             */
/* ------------------------------------------------------------------------- */

typedef struct XwSerialClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_proxy *shell;
    int alive;
} XwSerialClient;

static void xwsc_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                 const char *iface, uint32_t version) {
    XwSerialClient *c = data;
    if (iface == NULL) return;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, "xwayland_shell_v1") == 0) {
        c->shell = (struct wl_proxy *)wl_registry_bind(
            reg, name, &xwayland_shell_v1_interface, 1u);
    }
}

static void xwsc_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener xwsc_registry_listener = {
    .global = xwsc_registry_global,
    .global_remove = xwsc_registry_remove,
};

static int xwsc_pump(XwSerialClient *c, int rounds) {
    WmwlHost *h = c->host;
    for (int i = 0; i < rounds && c->alive; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(c->display) < 0) {
            c->alive = 0;
            return 0;
        }
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) {
                    c->alive = 0;
                    return 0;
                }
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return c->alive;
}

static WmwlSurface *xwtest_surface_by_serial(WmwlHost *h, uint64_t serial) {
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->xwl_assoc.valid && s->xwl_assoc.serial == serial) return s;
    }
    return NULL;
}

static struct wl_proxy *xwsc_xwayland_surface(XwSerialClient *c, struct wl_surface *surface) {
    if (c->shell == NULL || surface == NULL) return NULL;
    return wl_proxy_marshal_flags(c->shell, 1 /* get_xwayland_surface */,
        &xwayland_surface_v1_interface, wl_proxy_get_version(c->shell), 0,
        NULL, surface);
}

static int xwsc_set_serial(XwSerialClient *c, struct wl_proxy *xs, uint32_t serial) {
    if (xs == NULL) return 0;
    wl_proxy_marshal_flags(xs, 0 /* set_serial */, NULL,
        wl_proxy_get_version(xs), 0, serial, 0u);
    return xwsc_pump(c, 2);
}

static int xwtest_send_window_serial(uint64_t handle, xcb_window_t xid, uint64_t serial) {
    uint32_t lo = (uint32_t)(serial & 0xFFFFFFFFu);
    uint32_t hi = (uint32_t)(serial >> 32u);
    return wmwl_test_xwayland_send_root_message(handle, (uint32_t)xid,
        (const uint8_t *)"WL_SURFACE_SERIAL", 17, lo, hi, 0u, 0u);
}

int32_t wmwl_test_xwayland_xwm_serial(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return -1;
    char disp[32];
    snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
    int screen = 0;
    xcb_connection_t *cc = xcb_connect(disp, &screen);
    if (cc == NULL || xcb_connection_has_error(cc)) {
        if (cc != NULL) xcb_disconnect(cc);
        return -1;
    }
    int32_t rc = 0;
    xcb_window_t w1 = XCB_NONE;
    XwSerialClient c;
    memset(&c, 0, sizeof c);
    struct wl_surface *sa = NULL;
    struct wl_surface *sb = NULL;
    struct wl_proxy *xa = NULL;
    struct wl_proxy *xb = NULL;
    c.host = h;
    c.alive = 1;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(cc)).data;
    if (scr == NULL) goto out;

    w1 = xcb_generate_id(cc);
    xcb_create_window(cc, XCB_COPY_FROM_PARENT, w1, scr->root, 5, 5, 64, 48, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
    xcb_flush(cc);
    XwlWindow *w = NULL;
    if (!xwtest_wait_win(h, w1, &w, 2000)) goto out;

    c.display = wl_display_connect(h->socket);
    if (c.display == NULL) goto out;
    c.registry = wl_display_get_registry(c.display);
    if (c.registry == NULL) goto out;
    wl_registry_add_listener(c.registry, &xwsc_registry_listener, &c);
    if (!xwsc_pump(&c, 6)) goto out;
    if (c.compositor == NULL || c.shell == NULL) goto out;

    sa = wl_compositor_create_surface(c.compositor);
    if (sa == NULL) goto out;
    if (!xwsc_pump(&c, 2)) goto out;
    xa = xwsc_xwayland_surface(&c, sa);
    if (xa == NULL) goto out;
    if (!xwsc_set_serial(&c, xa, 0x111u)) goto out;
    wl_surface_commit(sa);
    if (!xwsc_pump(&c, 4)) goto out;
    WmwlSurface *sa_srv = xwtest_surface_by_serial(h, 0x111u);
    if (sa_srv == NULL) goto out;

    /* A stale serial on the window is staged but does not bind surface A. */
    if (xwtest_send_window_serial(handle, w1, 0x222u) != 1) goto out;
    if (!xwsc_pump(&c, 4)) goto out;
    if (w->policy.serial_valid != 1u || w->policy.serial != 0x222u) goto out;
    if (w->policy.associated != 0u || w->surface != NULL) goto out;

    /* Zero serials are ignored and keep the staged serial. */
    if (xwtest_send_window_serial(handle, w1, 0u) != 1) goto out;
    if (!xwsc_pump(&c, 4)) goto out;
    if (w->policy.serial != 0x222u || w->policy.associated != 0u) goto out;

    /* Matching the committed surface serial completes the association once. */
    if (xwtest_send_window_serial(handle, w1, 0x111u) != 1) goto out;
    int bound = 0;
    for (int i = 0; i < 100 && !bound; i++) {
        xwsc_pump(&c, 1);
        if (w->policy.associated != 0u && w->surface == sa_srv) bound = 1;
    }
    if (!bound) goto out;
    if (sa_srv->id != w->id) goto out;

    /* A second surface with another serial does not steal an associated
     * window; after surface A is destroyed the window may rebind to B. */
    sb = wl_compositor_create_surface(c.compositor);
    if (sb == NULL) goto out;
    if (!xwsc_pump(&c, 2)) goto out;
    xb = xwsc_xwayland_surface(&c, sb);
    if (xb == NULL) goto out;
    if (!xwsc_set_serial(&c, xb, 0x333u)) goto out;
    wl_surface_commit(sb);
    if (!xwsc_pump(&c, 4)) goto out;
    WmwlSurface *sb_srv = xwtest_surface_by_serial(h, 0x333u);
    if (sb_srv == NULL) goto out;
    if (w->surface != sa_srv || w->policy.associated != 1u) goto out;

    wl_proxy_marshal_flags(xa, 1 /* destroy */, NULL,
        wl_proxy_get_version(xa), WL_MARSHAL_FLAG_DESTROY);
    xa = NULL;
    wl_surface_destroy(sa);
    sa = NULL;
    int detached = 0;
    for (int i = 0; i < 100 && !detached; i++) {
        xwsc_pump(&c, 1);
        if (w->policy.associated == 0u && w->surface == NULL) detached = 1;
    }
    if (!detached) goto out;

    if (xwtest_send_window_serial(handle, w1, 0x333u) != 1) goto out;
    int rebound = 0;
    for (int i = 0; i < 100 && !rebound; i++) {
        xwsc_pump(&c, 1);
        if (w->policy.associated != 0u && w->surface == sb_srv) rebound = 1;
    }
    if (!rebound) goto out;
    if (sb_srv->id != w->id) goto out;
    rc = 1;
out:
    if (xb != NULL) {
        wl_proxy_marshal_flags(xb, 1 /* destroy */, NULL,
            wl_proxy_get_version(xb), WL_MARSHAL_FLAG_DESTROY);
    }
    if (sb != NULL) wl_surface_destroy(sb);
    if (xa != NULL) {
        wl_proxy_marshal_flags(xa, 1 /* destroy */, NULL,
            wl_proxy_get_version(xa), WL_MARSHAL_FLAG_DESTROY);
    }
    if (sa != NULL) wl_surface_destroy(sa);
    if (c.alive) xwsc_pump(&c, 4);
    if (c.display != NULL) wl_display_disconnect(c.display);
    if (cc != NULL) {
        if (w1 != XCB_NONE) xcb_destroy_window(cc, w1);
        xcb_flush(cc);
        xcb_disconnect(cc);
    }
    return rc;
}
