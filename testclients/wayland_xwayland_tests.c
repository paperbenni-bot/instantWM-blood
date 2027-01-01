/*
 * wayland_xwayland_tests.c - native XWayland regression clients moved out of
 * the production wayland_xwayland.c host plus new XWM policy regressions.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include <xcb/xcb.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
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
               "-bw", "0", "-geometry", "200x120+30+30", (char *)NULL);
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
            /* Cross into xev from outside and click before another motion.
             * Xwayland must not apply the crossing delta again at frame. */
            host_pointer_absolute(h, 660, 100);
            host_pointer_absolute(h, 60, 60);
            host_pointer_button(h, 274 /* BTN_MIDDLE */, 1);
            host_pointer_button(h, 274, 0);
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

        char out[16384];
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
        const char *press = strstr(out, "ButtonPress event");
        const char *release = strstr(out, "ButtonRelease event");
        const char *pos = press ? strstr(press, "root:(60,60)") : NULL;
        if (strstr(out, "EnterNotify") && strstr(out, "KeyPress") &&
            pos && release && pos < release && strstr(release, "root:(60,60)"))
            ok = 1;
        if (!ok) fprintf(stderr, "xev crossing trace: %s\n", out);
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
    uint32_t hints[18] = { 0x170u, 0, 0, 0, 0, 111u, 222u, 333u, 444u,
                           6, 13, 0, 0, 0, 0, 4, 4, 0 };
    xcb_change_property(cc, XCB_PROP_MODE_REPLACE, w1, normal_hints,
                        xwtest_intern(cc, "WM_SIZE_HINTS"), 32, 18, hints);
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
        if (props.base_width != 4 || props.base_height != 4 ||
            props.width_inc != 6 || props.height_inc != 13) goto out;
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

/* --- streamed Wayland <-> XWayland clipboard regression helpers --- */

static int xwtest_write_all_fd(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) return 0;
        p += n;
        len -= (size_t)n;
    }
    return 1;
}

static void xwtest_pump_clipboard(WmwlHost *h) {
    wl_event_loop_dispatch(h->loop, 10);
    wl_display_flush_clients(h->display);
    h->xwl.clip.check_x11 = 1;
    xwl_process_pending(h);
    wl_display_flush_clients(h->display);
}

static int xwtest_setup_input(const void *input, size_t input_len) {
    if (input == NULL) return -1;
    int fd = memfd_create("xwclip", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (!xwtest_write_all_fd(fd, input, input_len) ||
        lseek(fd, 0, SEEK_SET) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static pid_t xwtest_spawn_wl(WmwlHost *h, char *const argv[],
                             const void *input, size_t input_len) {
    int in_fd = xwtest_setup_input(input, input_len);
    if (input != NULL && in_fd < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        if (in_fd >= 0) close(in_fd);
        return -1;
    }
    if (pid == 0) {
        if (in_fd >= 0) {
            dup2(in_fd, 0);
            close(in_fd);
        }
        setenv("WAYLAND_DISPLAY", h->socket, 1);
        unsetenv("DISPLAY");
        execvp(argv[0], argv);
        _exit(127);
    }
    if (in_fd >= 0) close(in_fd);
    return pid;
}

static pid_t xwtest_spawn_x11_owner(WmwlHost *h, char *const argv[],
                                    const void *input, size_t input_len) {
    int in_fd = xwtest_setup_input(input, input_len);
    if (input != NULL && in_fd < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        if (in_fd >= 0) close(in_fd);
        return -1;
    }
    if (pid == 0) {
        if (in_fd >= 0) {
            dup2(in_fd, 0);
            close(in_fd);
        }
        int null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (null_fd >= 0) {
            dup2(null_fd, 2);
            close(null_fd);
        }
        char disp[32];
        snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
        setenv("DISPLAY", disp, 1);
        unsetenv("WAYLAND_DISPLAY");
        execvp(argv[0], argv);
        _exit(127);
    }
    if (in_fd >= 0) close(in_fd);
    return pid;
}

static void xwtest_kill_pid(pid_t pid) {
    if (pid <= 0) return;
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) return;
    kill(pid, SIGTERM);
    for (int i = 0; i < 100; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) return;
        usleep(5000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
}

static int xwtest_capture_child(WmwlHost *h, pid_t pid, int rfd,
                                uint8_t *out, size_t cap, size_t *got_out,
                                int timeout_ms) {
    size_t got = 0;
    int exited = 0;
    uint64_t deadline = (uint64_t)now_ms() + (uint64_t)timeout_ms;
    while ((uint64_t)now_ms() < deadline) {
        xwtest_pump_clipboard(h);
        struct pollfd pfd;
        pfd.fd = rfd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 0);
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP)) && got < cap) {
            ssize_t n = read(rfd, out + got, cap - got);
            if (n > 0) got += (size_t)n;
        }
        if (!exited) {
            int status = 0;
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid || (r < 0 && errno == ECHILD)) {
                exited = 1;
                pid = -1;
            }
        }
        if (exited) {
            for (;;) {
                struct pollfd pp;
                pp.fd = rfd;
                pp.events = POLLIN;
                pp.revents = 0;
                if (poll(&pp, 1, 0) <= 0 ||
                    !(pp.revents & (POLLIN | POLLHUP)) || got == cap) break;
                ssize_t n = read(rfd, out + got, cap - got);
                if (n <= 0) break;
                got += (size_t)n;
            }
            break;
        }
    }
    close(rfd);
    if (pid > 0) xwtest_kill_pid(pid);
    *got_out = got;
    return exited;
}

static int xwtest_run_capture(WmwlHost *h, int wayland, char *const argv[],
                              const void *input, size_t input_len,
                              uint8_t *out, size_t cap, size_t *got_out,
                              int timeout_ms) {
    int op[2];
    if (pipe2(op, O_CLOEXEC) != 0) return 0;
    int in_fd = xwtest_setup_input(input, input_len);
    if (input != NULL && in_fd < 0) {
        close(op[0]);
        close(op[1]);
        return 0;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (in_fd >= 0) close(in_fd);
        close(op[0]);
        close(op[1]);
        return 0;
    }
    if (pid == 0) {
        dup2(op[1], 1);
        close(op[0]);
        close(op[1]);
        if (in_fd >= 0) {
            dup2(in_fd, 0);
            close(in_fd);
        }
        if (wayland) {
            setenv("WAYLAND_DISPLAY", h->socket, 1);
            unsetenv("DISPLAY");
        } else {
            char disp[32];
            snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
            setenv("DISPLAY", disp, 1);
            unsetenv("WAYLAND_DISPLAY");
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    if (in_fd >= 0) close(in_fd);
    close(op[1]);
    return xwtest_capture_child(
        h, pid, op[0], out, cap, got_out, timeout_ms
    );
}

static int xwtest_wait_native_x11_owner(WmwlHost *h, int primary,
                                        int timeout_ms) {
    uint64_t deadline = (uint64_t)now_ms() + (uint64_t)timeout_ms;
    while ((uint64_t)now_ms() < deadline) {
        xwtest_pump_clipboard(h);
        if (primary) {
            if (h->primary_source != NULL &&
                h->xwl.primary_pending == 0 &&
                h->xwl.primary_owner == h->xwl.sel_window) return 1;
        } else {
            if (h->selection_source != NULL &&
                h->xwl.clip.sel_owned != 0u &&
                h->xwl.clip.last_owner == h->xwl.sel_window) return 1;
        }
    }
    return 0;
}

static int xwtest_wait_clipboard_cleared(WmwlHost *h, int timeout_ms) {
    uint64_t deadline = (uint64_t)now_ms() + (uint64_t)timeout_ms;
    while ((uint64_t)now_ms() < deadline) {
        xwtest_pump_clipboard(h);
        if (h->selection_source == NULL &&
            h->xwl.clip.sel_owned == 0u &&
            !h->wm_clip_owned) return 1;
    }
    return 0;
}

static int xwtest_wait_primary_cleared(WmwlHost *h, int timeout_ms) {
    uint64_t deadline = (uint64_t)now_ms() + (uint64_t)timeout_ms;
    while ((uint64_t)now_ms() < deadline) {
        xwtest_pump_clipboard(h);
        if (h->primary_source == NULL &&
            h->xwl.primary_data == NULL &&
            h->xwl.primary_pending == 0 &&
            h->xwl.primary_owner == 0u) return 1;
    }
    return 0;
}

static int xwtest_wait_wm_clip(WmwlHost *h, const char *mime,
                               const void *want, size_t len, int timeout_ms) {
    uint64_t deadline = (uint64_t)now_ms() + (uint64_t)timeout_ms;
    while ((uint64_t)now_ms() < deadline) {
        xwtest_pump_clipboard(h);
        if (h->wm_clip_owned && h->wm_clip_data != NULL &&
            h->wm_clip_len == len && h->wm_clip_mime != NULL &&
            strcmp(h->wm_clip_mime, mime) == 0 &&
            memcmp(h->wm_clip_data, want, len) == 0) return 1;
    }
    return 0;
}

static int xwtest_wait_primary_data(WmwlHost *h, const char *mime,
                                    const void *want, size_t len,
                                    int timeout_ms) {
    uint64_t deadline = (uint64_t)now_ms() + (uint64_t)timeout_ms;
    while ((uint64_t)now_ms() < deadline) {
        xwtest_pump_clipboard(h);
        if (h->xwl.primary_data != NULL &&
            h->xwl.primary_len == len && h->xwl.primary_mime != NULL &&
            strcmp(h->xwl.primary_mime, mime) == 0 &&
            memcmp(h->xwl.primary_data, want, len) == 0) return 1;
    }
    return 0;
}

/* Raw X11 selection transfer client: requires the target to be advertised in
 * TARGETS, then requests it and writes "1" + payload bytes to stdout. */
static xcb_atom_t xwtest_xcb_intern(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_cookie_t ck =
        xcb_intern_atom(c, 0, (uint16_t)strlen(name), name);
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, ck, NULL);
    if (r == NULL) return XCB_NONE;
    xcb_atom_t atom = r->atom;
    free(r);
    return atom;
}

static int xwtest_xcb_convert(xcb_connection_t *c, xcb_window_t win,
                              xcb_atom_t selection, xcb_atom_t target,
                              xcb_atom_t prop,
                              xcb_atom_t *got_target, xcb_atom_t *got_prop) {
    xcb_convert_selection(c, win, selection, target, prop, XCB_CURRENT_TIME);
    xcb_flush(c);
    for (;;) {
        xcb_generic_event_t *ev = xcb_wait_for_event(c);
        if (ev == NULL) return 0;
        int type = ev->response_type & ~0x80;
        if (type == XCB_SELECTION_NOTIFY) {
            xcb_selection_notify_event_t *sn = (void *)ev;
            if (sn->requestor == win && sn->selection == selection &&
                sn->target == target) {
                *got_target = sn->target;
                *got_prop = sn->property;
                free(ev);
                return 1;
            }
        }
        free(ev);
    }
}

static int xwtest_xcb_read_prop(xcb_connection_t *c, xcb_window_t win,
                                xcb_atom_t prop, uint8_t **out,
                                size_t *out_len, uint8_t *out_format,
                                xcb_atom_t *out_type) {
    uint8_t *buf = NULL;
    size_t total = 0;
    uint8_t fmt = 0;
    xcb_atom_t ptype = XCB_NONE;
    int ok = 0;
    for (;;) {
        uint32_t offset = (uint32_t)((total + 3u) / 4u);
        xcb_get_property_cookie_t ck = xcb_get_property(
            c, 0, win, prop, XCB_GET_PROPERTY_TYPE_ANY, offset, 0x40000u
        );
        xcb_get_property_reply_t *r = xcb_get_property_reply(c, ck, NULL);
        if (r == NULL) break;
        if (r->type == XCB_NONE) {
            free(r);
            break;
        }
        ptype = r->type;
        fmt = r->format;
        int n = xcb_get_property_value_length(r);
        const uint8_t *val = xcb_get_property_value(r);
        if (n > 0) {
            uint8_t *nb = realloc(buf, total + (size_t)n);
            if (nb == NULL) {
                free(r);
                break;
            }
            buf = nb;
            memcpy(buf + total, val, (size_t)n);
            total += (size_t)n;
        }
        uint32_t after = r->bytes_after;
        free(r);
        if (after == 0u) {
            ok = 1;
            break;
        }
        if (n <= 0) break;
    }
    if (ok) {
        *out = buf;
        *out_len = total;
        *out_format = fmt;
        *out_type = ptype;
    } else {
        free(buf);
    }
    return ok;
}

static int xwtest_xcb_child(const char *disp, const char *selection_name,
                            const char *target_name) {
    xcb_connection_t *c = xcb_connect(disp, NULL);
    xcb_window_t win = 0;
    int ok = 0;
    if (c == NULL || xcb_connection_has_error(c)) goto out;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    if (scr == NULL) goto out;
    win = xcb_generate_id(c);
    xcb_create_window(c, XCB_COPY_FROM_PARENT, win, scr->root, 0, 0, 1, 1,
                      0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                      0, NULL);
    xcb_flush(c);
    xcb_atom_t selection = xwtest_xcb_intern(c, selection_name);
    xcb_atom_t target = xwtest_xcb_intern(c, target_name);
    xcb_atom_t targets = xwtest_xcb_intern(c, "TARGETS");
    xcb_atom_t prop = xwtest_xcb_intern(c, "_INSTANTWM_TEST_SEL");
    xcb_atom_t atom_atom = xwtest_xcb_intern(c, "ATOM");
    if (selection == XCB_NONE || target == XCB_NONE ||
        targets == XCB_NONE || prop == XCB_NONE) goto out;

    xcb_atom_t got_target = XCB_NONE;
    xcb_atom_t got_prop = XCB_NONE;
    if (!xwtest_xcb_convert(c, win, selection, targets, prop,
                            &got_target, &got_prop) ||
        got_prop == XCB_NONE) goto out;
    uint8_t *tdata = NULL;
    size_t tlen = 0;
    uint8_t tfmt = 0;
    xcb_atom_t ttype = XCB_NONE;
    if (!xwtest_xcb_read_prop(c, win, got_prop, &tdata, &tlen, &tfmt, &ttype))
        goto out;
    int advertised = 0;
    if (tfmt == 32u && ttype == atom_atom && tlen >= 4u) {
        size_t count = tlen / 4u;
        for (size_t i = 0; i < count; i++) {
            xcb_atom_t a = 0;
            memcpy(&a, tdata + i * 4u, sizeof a);
            if (a == target) advertised = 1;
        }
    }
    free(tdata);
    if (!advertised) goto out;

    if (!xwtest_xcb_convert(c, win, selection, target, prop,
                            &got_target, &got_prop) ||
        got_prop == XCB_NONE) goto out;
    uint8_t *data = NULL;
    size_t len = 0;
    uint8_t fmt = 0;
    xcb_atom_t type = XCB_NONE;
    if (!xwtest_xcb_read_prop(c, win, got_prop, &data, &len, &fmt, &type))
        goto out;
    if (fmt == 8u) {
        uint8_t marker = 1u;
        if (xwtest_write_all_fd(1, &marker, 1u) &&
            (len == 0u || xwtest_write_all_fd(1, data, len))) ok = 1;
    }
    free(data);
out:
    if (!ok) {
        uint8_t marker = 0u;
        (void)xwtest_write_all_fd(1, &marker, 1u);
    }
    if (win != 0) {
        xcb_destroy_window(c, win);
        xcb_flush(c);
    }
    if (c != NULL) xcb_disconnect(c);
    return ok;
}

static int xwtest_run_x11_target(WmwlHost *h, const char *selection,
                                 const char *target, uint8_t *out,
                                 size_t out_cap, size_t *got_out,
                                 int timeout_ms) {
    int op[2];
    if (pipe2(op, O_CLOEXEC) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) {
        close(op[0]);
        close(op[1]);
        return 0;
    }
    if (pid == 0) {
        dup2(op[1], 1);
        close(op[0]);
        close(op[1]);
        char disp[32];
        snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
        xwtest_xcb_child(disp, selection, target);
        _exit(0);
    }
    close(op[1]);
    uint8_t *tmp = malloc(out_cap + 1u);
    if (tmp == NULL) {
        close(op[0]);
        xwtest_kill_pid(pid);
        return 0;
    }
    size_t got = 0;
    int exited = xwtest_capture_child(
        h, pid, op[0], tmp, out_cap + 1u, &got, timeout_ms
    );
    int ok = 0;
    if (exited && got >= 1u && tmp[0] == 1u && got - 1u <= out_cap) {
        memcpy(out, tmp + 1u, got - 1u);
        *got_out = got - 1u;
        ok = 1;
    }
    free(tmp);
    return ok;
}

static void xwtest_fill_text(uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)('a' + (i % 26u));
        if (i % 61u == 60u) buf[i] = (uint8_t)'\n';
    }
}

static void xwtest_fill_png(uint8_t *buf, size_t len, uint8_t seed) {
    static const uint8_t sig[8] = {
        0x89u, 0x50u, 0x4eu, 0x47u, 0x0du, 0x0au, 0x1au, 0x0au,
    };
    for (size_t i = 0; i < len; i++) {
        buf[i] = i < sizeof sig ? sig[i]
            : (uint8_t)((i * 7u + seed * 13u + 3u) & 0xffu);
    }
}

int32_t wmwl_test_xwayland_clipboard_stream(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return -1;
    int ok = 1;

    const char *short_text = "QA native clipboard short test.\n";
    size_t short_len = strlen(short_text);
    char *copy_argv[] = {
        (char *)"wl-copy", (char *)"-f", (char *)"-t",
        (char *)"text/plain;charset=utf-8", (char *)NULL,
    };
    pid_t copy_pid = xwtest_spawn_wl(
        h, copy_argv, short_text, short_len
    );
    if (copy_pid < 0) return -1;
    if (!xwtest_wait_native_x11_owner(h, 0, 5000)) ok = 0;
    uint8_t short_out[256];
    size_t got = 0;
    if (!xwtest_run_x11_target(h, "CLIPBOARD", "UTF8_STRING",
                               short_out, sizeof short_out, &got, 6000) ||
        got != short_len || memcmp(short_out, short_text, short_len) != 0)
        ok = 0;
    char *xclip_get[] = {
        (char *)"xclip", (char *)"-selection", (char *)"clipboard",
        (char *)"-o", (char *)NULL,
    };
    uint8_t xclip_out[256];
    size_t xclip_got = 0;
    if (!xwtest_run_capture(h, 0, xclip_get, NULL, 0,
                            xclip_out, sizeof xclip_out, &xclip_got, 6000) ||
        xclip_got != short_len ||
        memcmp(xclip_out, short_text, short_len) != 0)
        ok = 0;
    xwtest_kill_pid(copy_pid);
    xwtest_wait_clipboard_cleared(h, 5000);

    const size_t big_len = 196731u; /* 3 * 64 KiB + trailing partial chunk */
    uint8_t *big = malloc(big_len);
    uint8_t *big_out = malloc(big_len + 32u);
    if (big == NULL || big_out == NULL) {
        free(big);
        free(big_out);
        return 0;
    }
    xwtest_fill_text(big, big_len);
    copy_pid = xwtest_spawn_wl(h, copy_argv, big, big_len);
    if (copy_pid < 0) {
        free(big);
        free(big_out);
        return 0;
    }
    if (!xwtest_wait_native_x11_owner(h, 0, 5000)) ok = 0;
    got = 0;
    if (!xwtest_run_x11_target(h, "CLIPBOARD", "UTF8_STRING",
                               big_out, big_len + 32u, &got, 10000) ||
        got != big_len || memcmp(big_out, big, big_len) != 0)
        ok = 0;
    size_t cli_got = 0;
    if (!xwtest_run_capture(h, 0, xclip_get, NULL, 0,
                            big_out, big_len + 32u, &cli_got, 10000) ||
        cli_got != big_len || memcmp(big_out, big, big_len) != 0)
        ok = 0;
    xwtest_kill_pid(copy_pid);
    xwtest_wait_clipboard_cleared(h, 5000);

    /* Reverse large transfer: an X11 owner is pulled into the Wayland copy
     * and served byte-for-byte through wl-paste. */
    char *xclip_set[] = {
        (char *)"xclip", (char *)"-selection", (char *)"clipboard",
        (char *)"-loops", (char *)"3", (char *)"-quiet", (char *)"-i",
        (char *)NULL,
    };
    pid_t owner_pid = xwtest_spawn_x11_owner(h, xclip_set, big, big_len);
    if (owner_pid < 0) ok = 0;
    if (!xwtest_wait_wm_clip(h, "text/plain;charset=utf-8",
                             big, big_len, 8000))
        ok = 0;
    char *paste_argv[] = {
        (char *)"wl-paste", (char *)"--no-newline", (char *)"-t",
        (char *)"text/plain;charset=utf-8", (char *)NULL,
    };
    cli_got = 0;
    if (!xwtest_run_capture(h, 1, paste_argv, NULL, 0,
                            big_out, big_len + 32u, &cli_got, 8000) ||
        cli_got != big_len || memcmp(big_out, big, big_len) != 0)
        ok = 0;
    xwtest_kill_pid(owner_pid);
    free(big);
    free(big_out);
    return ok;
}

int32_t wmwl_test_xwayland_clipboard_primary(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return -1;
    int ok = 1;

    const char *native_text = "native primary\nsecond line\n";
    size_t native_len = strlen(native_text);
    char *copy_primary[] = {
        (char *)"wl-copy", (char *)"-f", (char *)"-p", (char *)"-t",
        (char *)"text/plain;charset=utf-8", (char *)NULL,
    };
    pid_t copy_pid = xwtest_spawn_wl(
        h, copy_primary, native_text, native_len
    );
    if (copy_pid < 0) return -1;
    if (!xwtest_wait_native_x11_owner(h, 1, 5000)) ok = 0;
    uint8_t out[512];
    size_t got = 0;
    if (!xwtest_run_x11_target(h, "PRIMARY", "UTF8_STRING",
                               out, sizeof out, &got, 6000) ||
        got != native_len || memcmp(out, native_text, native_len) != 0)
        ok = 0;
    char *xclip_primary_get[] = {
        (char *)"xclip", (char *)"-selection", (char *)"primary",
        (char *)"-o", (char *)NULL,
    };
    size_t clip_got = 0;
    if (!xwtest_run_capture(h, 0, xclip_primary_get, NULL, 0,
                            out, sizeof out, &clip_got, 6000) ||
        clip_got != native_len || memcmp(out, native_text, native_len) != 0)
        ok = 0;

    /* X11 primary replaces the native source with distinct data. */
    const char *x11_text = "X11 primary replacement\n";
    size_t x11_len = strlen(x11_text);
    char *xclip_primary_set[] = {
        (char *)"xclip", (char *)"-selection", (char *)"primary",
        (char *)"-loops", (char *)"3", (char *)"-quiet", (char *)"-i",
        (char *)NULL,
    };
    pid_t owner_pid = xwtest_spawn_x11_owner(
        h, xclip_primary_set, x11_text, x11_len
    );
    if (owner_pid < 0 ||
        !xwtest_wait_primary_data(h, "text/plain;charset=utf-8",
                                  x11_text, x11_len, 6000))
        ok = 0;
    char *paste_primary[] = {
        (char *)"wl-paste", (char *)"--primary", (char *)"--no-newline",
        (char *)"-t", (char *)"text/plain;charset=utf-8", (char *)NULL,
    };
    clip_got = 0;
    if (!xwtest_run_capture(h, 1, paste_primary, NULL, 0,
                            out, sizeof out, &clip_got, 6000) ||
        clip_got != x11_len || memcmp(out, x11_text, x11_len) != 0)
        ok = 0;
    xwtest_kill_pid(owner_pid);
    xwtest_kill_pid(copy_pid);

    /* Arbitrary MIME on PRIMARY also advertises and transfers exactly. */
    uint8_t png[573];
    xwtest_fill_png(png, sizeof png, 7u);
    char *copy_primary_png[] = {
        (char *)"wl-copy", (char *)"-f", (char *)"-p", (char *)"-t",
        (char *)"image/png", (char *)NULL,
    };
    copy_pid = xwtest_spawn_wl(h, copy_primary_png, png, sizeof png);
    if (copy_pid < 0) {
        ok = 0;
    } else {
        if (!xwtest_wait_native_x11_owner(h, 1, 5000)) ok = 0;
        uint8_t *png_out = malloc(sizeof png + 16u);
        size_t png_got = 0;
        if (png_out == NULL ||
            !xwtest_run_x11_target(h, "PRIMARY", "image/png",
                                   png_out, sizeof png + 16u, &png_got, 6000) ||
            png_got != sizeof png ||
            memcmp(png_out, png, sizeof png) != 0)
            ok = 0;
        free(png_out);
        xwtest_kill_pid(copy_pid);
        xwtest_wait_primary_cleared(h, 5000);
    }

    /* Reverse arbitrary MIME on PRIMARY from X11 to Wayland. */
    uint8_t png2[512];
    xwtest_fill_png(png2, sizeof png2, 11u);
    char *xclip_primary_png_set[] = {
        (char *)"xclip", (char *)"-selection", (char *)"primary",
        (char *)"-t", (char *)"image/png", (char *)"-loops", (char *)"3",
        (char *)"-quiet", (char *)"-i", (char *)NULL,
    };
    owner_pid = xwtest_spawn_x11_owner(
        h, xclip_primary_png_set, png2, sizeof png2
    );
    if (owner_pid < 0 ||
        !xwtest_wait_primary_data(h, "image/png", png2, sizeof png2, 6000))
        ok = 0;
    char *paste_primary_png[] = {
        (char *)"wl-paste", (char *)"--primary", (char *)"--no-newline",
        (char *)"-t", (char *)"image/png", (char *)NULL,
    };
    uint8_t pout[512 + 16];
    size_t pgot = 0;
    if (!xwtest_run_capture(h, 1, paste_primary_png, NULL, 0,
                            pout, sizeof pout, &pgot, 6000) ||
        pgot != sizeof png2 || memcmp(pout, png2, sizeof png2) != 0)
        ok = 0;
    xwtest_kill_pid(owner_pid);
    return ok;
}

int32_t wmwl_test_xwayland_clipboard_mime(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return -1;
    int ok = 1;

    uint8_t png[573];
    xwtest_fill_png(png, sizeof png, 3u);
    char *copy_png[] = {
        (char *)"wl-copy", (char *)"-f", (char *)"-t",
        (char *)"image/png", (char *)NULL,
    };
    pid_t copy_pid = xwtest_spawn_wl(h, copy_png, png, sizeof png);
    if (copy_pid < 0) return -1;
    if (!xwtest_wait_native_x11_owner(h, 0, 5000)) ok = 0;
    uint8_t *out = malloc(sizeof png + 32u);
    if (out == NULL) {
        xwtest_kill_pid(copy_pid);
        return 0;
    }
    size_t got = 0;
    if (!xwtest_run_x11_target(h, "CLIPBOARD", "image/png",
                               out, sizeof png + 32u, &got, 6000) ||
        got != sizeof png || memcmp(out, png, sizeof png) != 0)
        ok = 0;
    char *xclip_png_get[] = {
        (char *)"xclip", (char *)"-selection", (char *)"clipboard",
        (char *)"-t", (char *)"image/png", (char *)"-o", (char *)NULL,
    };
    size_t cli_got = 0;
    if (!xwtest_run_capture(h, 0, xclip_png_get, NULL, 0,
                            out, sizeof png + 32u, &cli_got, 6000) ||
        cli_got != sizeof png || memcmp(out, png, sizeof png) != 0)
        ok = 0;

    /* Reverse: a different PNG from an X11 owner becomes a MIME offer on the
     * Wayland clipboard and transfers exact binary bytes. */
    uint8_t png2[512];
    xwtest_fill_png(png2, sizeof png2, 9u);
    char *xclip_png_set[] = {
        (char *)"xclip", (char *)"-selection", (char *)"clipboard",
        (char *)"-t", (char *)"image/png", (char *)"-loops", (char *)"3",
        (char *)"-quiet", (char *)"-i", (char *)NULL,
    };
    pid_t owner_pid = xwtest_spawn_x11_owner(
        h, xclip_png_set, png2, sizeof png2
    );
    if (owner_pid < 0 ||
        !xwtest_wait_wm_clip(h, "image/png", png2, sizeof png2, 6000))
        ok = 0;
    char *list_types[] = {
        (char *)"wl-paste", (char *)"--list-types", (char *)NULL,
    };
    uint8_t types[256];
    memset(types, 0, sizeof types);
    size_t types_got = 0;
    if (!xwtest_run_capture(h, 1, list_types, NULL, 0,
                            types, sizeof types - 1u, &types_got, 6000) ||
        types_got == 0 || strstr((char *)types, "image/png") == NULL)
        ok = 0;
    char *paste_png[] = {
        (char *)"wl-paste", (char *)"--no-newline", (char *)"-t",
        (char *)"image/png", (char *)NULL,
    };
    cli_got = 0;
    if (!xwtest_run_capture(h, 1, paste_png, NULL, 0,
                            out, sizeof png2 + 32u, &cli_got, 6000) ||
        cli_got != sizeof png2 ||
        memcmp(out, png2, sizeof png2) != 0)
        ok = 0;
    xwtest_kill_pid(owner_pid);
    xwtest_kill_pid(copy_pid);
    free(out);
    return ok;
}

/* --- native Wayland -> XWayland XDND drag-and-drop regression ------------ */

typedef struct XwDndSource {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_seat *seat;
    struct wl_data_device_manager *ddm;
    struct wl_data_device *device;
    struct wl_data_source *source;
    struct wl_surface *origin;
    const char *mime;
    const char *expect_mime;
    const uint8_t *payload;
    size_t payload_len;
    int alive;
    int target_events;
    int target_null;
    char last_target[128];
    int send_events;
    int send_mime_ok;
    int cancelled;
    int drop_performed;
    int finished;
    int action_events;
    uint32_t last_action;
} XwDndSource;

typedef struct XwDndTarget {
    xcb_connection_t *conn;
    xcb_window_t win;
    xcb_atom_t mime;
    xcb_atom_t prop;
    xcb_atom_t xdnd_aware;
    xcb_atom_t xdnd_enter;
    xcb_atom_t xdnd_leave;
    xcb_atom_t xdnd_position;
    xcb_atom_t xdnd_status;
    xcb_atom_t xdnd_drop;
    xcb_atom_t xdnd_finished;
    xcb_atom_t xdnd_selection;
    xcb_atom_t xdnd_action_copy, xdnd_action_move, xdnd_action_list;
    int actions_ok;
    xcb_atom_t xdnd_type_list;
    xcb_window_t source;
    uint32_t drop_time;
    int enter_events;
    int position_events;
    int leave_events;
    int drop_events;
    int status_sent;
    int finished_sent;
    int convert_sent;
    int notify_events;
    int property_missing;
    int type_list_events;
    int type_list_has_mime;
    int probe_before_drop;
    int positions_at_probe;
    uint8_t *data;
    size_t len;
    uint8_t fmt;
    xcb_atom_t ptype;
} XwDndTarget;

static void xwdnd_source_write_fd(const XwDndSource *s, int fd) {
    if (fd < 0) return;
    size_t off = 0;
    while (off < s->payload_len) {
        ssize_t n = write(fd, s->payload + off, s->payload_len - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
    close(fd);
}

static void xwdnd_source_target(void *data, struct wl_data_source *src,
                                const char *mime) {
    (void)src;
    XwDndSource *s = data;
    s->target_events++;
    if (mime == NULL) {
        s->target_null = 1;
        s->last_target[0] = '\0';
    } else {
        snprintf(s->last_target, sizeof s->last_target, "%s", mime);
    }
}
static void xwdnd_source_send(void *data, struct wl_data_source *src,
                              const char *mime, int32_t fd) {
    (void)src;
    XwDndSource *s = data;
    s->send_events++;
    const char *want = s->expect_mime != NULL ? s->expect_mime : s->mime;
    if (mime != NULL && want != NULL && strcmp(mime, want) == 0)
        s->send_mime_ok = 1;
    xwdnd_source_write_fd(s, fd);
}
static void xwdnd_source_cancelled(void *data, struct wl_data_source *src) {
    (void)src;
    ((XwDndSource *)data)->cancelled++;
}
static void xwdnd_source_drop(void *data, struct wl_data_source *src) {
    (void)src;
    ((XwDndSource *)data)->drop_performed++;
}
static void xwdnd_source_finished(void *data, struct wl_data_source *src) {
    (void)src;
    ((XwDndSource *)data)->finished++;
}
static void xwdnd_source_action(void *data, struct wl_data_source *src,
                                uint32_t action) {
    (void)src;
    XwDndSource *s = data;
    s->action_events++;
    s->last_action = action;
}
static const struct wl_data_source_listener xwdnd_source_listener = {
    .target = xwdnd_source_target,
    .send = xwdnd_source_send,
    .cancelled = xwdnd_source_cancelled,
    .dnd_drop_performed = xwdnd_source_drop,
    .dnd_finished = xwdnd_source_finished,
    .action = xwdnd_source_action,
};

static void xwdnd_dd_data_offer(void *data, struct wl_data_device *dev,
                                struct wl_data_offer *offer) {
    (void)data; (void)dev;
    if (offer != NULL) wl_data_offer_destroy(offer);
}
static void xwdnd_dd_enter(void *data, struct wl_data_device *dev, uint32_t serial,
                           struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
                           struct wl_data_offer *offer) {
    (void)data; (void)dev; (void)serial; (void)surface; (void)x; (void)y;
    if (offer != NULL) wl_data_offer_destroy(offer);
}
static void xwdnd_dd_leave(void *data, struct wl_data_device *dev) {
    (void)data; (void)dev;
}
static void xwdnd_dd_motion(void *data, struct wl_data_device *dev,
                            uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)dev; (void)time; (void)x; (void)y;
}
static void xwdnd_dd_drop(void *data, struct wl_data_device *dev) {
    (void)data; (void)dev;
}
static void xwdnd_dd_selection(void *data, struct wl_data_device *dev,
                               struct wl_data_offer *offer) {
    (void)data; (void)dev;
    if (offer != NULL) wl_data_offer_destroy(offer);
}
static const struct wl_data_device_listener xwdnd_dd_listener = {
    .data_offer = xwdnd_dd_data_offer,
    .enter = xwdnd_dd_enter,
    .leave = xwdnd_dd_leave,
    .motion = xwdnd_dd_motion,
    .drop = xwdnd_dd_drop,
    .selection = xwdnd_dd_selection,
};

static void xwdnd_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)data; (void)seat; (void)caps;
}
static void xwdnd_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}
static const struct wl_seat_listener xwdnd_seat_listener = {
    .capabilities = xwdnd_seat_caps,
    .name = xwdnd_seat_name,
};

static void xwdnd_registry_global(void *data, struct wl_registry *reg,
                                  uint32_t name, const char *iface,
                                  uint32_t version) {
    XwDndSource *s = data;
    if (iface == NULL) return;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        s->compositor = wl_registry_bind(
            reg, name, &wl_compositor_interface, version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        uint32_t v = version < 2u ? version : 2u;
        s->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
        wl_seat_add_listener(s->seat, &xwdnd_seat_listener, s);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        s->ddm = wl_registry_bind(
            reg, name, &wl_data_device_manager_interface,
            version < 3u ? version : 3u);
    }
}
static void xwdnd_registry_remove(void *data, struct wl_registry *reg,
                                  uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener xwdnd_registry_listener = {
    .global = xwdnd_registry_global,
    .global_remove = xwdnd_registry_remove,
};

static int xwdnd_source_open(XwDndSource *s, WmwlHost *h, const char *mime,
                             const uint8_t *payload, size_t payload_len) {
    memset(s, 0, sizeof *s);
    s->host = h;
    s->mime = mime;
    s->payload = payload;
    s->payload_len = payload_len;
    s->alive = 1;
    s->display = wl_display_connect(h->socket);
    if (s->display == NULL) return 0;
    s->registry = wl_display_get_registry(s->display);
    if (s->registry == NULL) return 0;
    wl_registry_add_listener(s->registry, &xwdnd_registry_listener, s);
    for (int i = 0; i < 6; i++) {
        wl_display_flush(s->display);
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(s->display) < 0) return 0;
        if (wl_display_prepare_read(s->display) == 0) {
            struct pollfd p = { wl_display_get_fd(s->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(s->display);
                if (wl_display_dispatch_pending(s->display) < 0) return 0;
            } else {
                wl_display_cancel_read(s->display);
            }
        }
    }
    if (s->compositor == NULL || s->seat == NULL || s->ddm == NULL) return 0;
    s->device = wl_data_device_manager_get_data_device(s->ddm, s->seat);
    if (s->device == NULL) return 0;
    wl_data_device_add_listener(s->device, &xwdnd_dd_listener, s);
    s->origin = wl_compositor_create_surface(s->compositor);
    if (s->origin == NULL) return 0;
    s->source = wl_data_device_manager_create_data_source(s->ddm);
    if (s->source == NULL) return 0;
    wl_data_source_add_listener(s->source, &xwdnd_source_listener, s);
    wl_data_source_offer(s->source, mime);
    wl_data_source_set_actions(s->source, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |
        WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
    return 1;
}

static void xwdnd_source_close(XwDndSource *s) {
    if (s->source != NULL) {
        wl_data_source_destroy(s->source);
        s->source = NULL;
    }
    if (s->origin != NULL) {
        wl_surface_destroy(s->origin);
        s->origin = NULL;
    }
    if (s->display != NULL) {
        wl_display_flush(s->display);
        struct wl_display *d = s->display;
        s->display = NULL;
        /* Pump the host once so source destruction is processed. */
        if (s->host != NULL) {
            wl_event_loop_dispatch(s->host->loop, 0);
            wl_display_flush_clients(s->host->display);
        }
        wl_display_disconnect(d);
    }
}

static int xwdnd_target_reset(XwDndTarget *t, const char *mime) {
    free(t->data);
    t->data = NULL;
    t->len = 0;
    t->fmt = 0;
    t->ptype = XCB_NONE;
    t->mime = xwtest_xcb_intern(t->conn, mime);
    if (t->mime == XCB_NONE) return 0;
    t->source = XCB_NONE;
    t->drop_time = 0;
    t->enter_events = 0;
    t->position_events = 0;
    t->leave_events = 0;
    t->drop_events = 0;
    t->status_sent = 0;
    t->finished_sent = 0;
    t->convert_sent = 0;
    t->notify_events = 0;
    t->property_missing = 0;
    t->type_list_events = 0;
    t->type_list_has_mime = 0;
    t->positions_at_probe = -1;
    t->probe_before_drop = t->actions_ok = 0;
    return 1;
}

static void xwdnd_target_send_message(XwDndTarget *t, xcb_window_t dest,
                                      xcb_atom_t type,
                                      uint32_t d0, uint32_t d1,
                                      uint32_t d2, uint32_t d3,
                                      uint32_t d4) {
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = dest;
    ev.type = type;
    ev.data.data32[0] = d0;
    ev.data.data32[1] = d1;
    ev.data.data32[2] = d2;
    ev.data.data32[3] = d3;
    ev.data.data32[4] = d4;
    xcb_send_event(t->conn, 0, dest, XCB_EVENT_MASK_NO_EVENT,
                   (const char *)&ev);
    xcb_flush(t->conn);
}

static void xwdnd_target_send_status(XwDndTarget *t) {
    if (t->source == XCB_NONE) return;
    xwdnd_target_send_message(
        t, t->source, t->xdnd_status, t->win,
        1u /* accept */, 0u, 0u, t->probe_before_drop ? t->xdnd_action_move : t->xdnd_action_copy);
    t->status_sent++;
}

static void xwdnd_target_send_finished(XwDndTarget *t, int accepted) {
    if (t->source == XCB_NONE) return;
    xwdnd_target_send_message(
        t, t->source, t->xdnd_finished, t->win,
        accepted ? 1u : 0u, t->probe_before_drop ? t->xdnd_action_move : t->xdnd_action_copy, 0u, 0u);
    t->finished_sent++;
}

static void xwdnd_target_drain(XwDndTarget *t) {
    for (;;) {
        xcb_generic_event_t *gev = xcb_poll_for_event(t->conn);
        if (gev == NULL) break;
        int type = gev->response_type & ~0x80;
        if (type == XCB_CLIENT_MESSAGE) {
            xcb_client_message_event_t *cm = (void *)gev;
            if (cm->type == t->xdnd_enter) {
                t->source = cm->data.data32[0];
                t->enter_events++;
                xcb_get_property_reply_t *actions = xcb_get_property_reply(t->conn,
                    xcb_get_property(t->conn, 0, t->source, t->xdnd_action_list,
                                     XCB_ATOM_ATOM, 0, 3), NULL);
                if (actions && xcb_get_property_value_length(actions) == 8) {
                    const xcb_atom_t *list = xcb_get_property_value(actions);
                    t->actions_ok = list[0] == t->xdnd_action_copy &&
                                    list[1] == t->xdnd_action_move;
                }
                free(actions);
                if ((cm->data.data32[1] & 1u) != 0u &&
                    t->xdnd_type_list != XCB_NONE) {
                    xcb_get_property_reply_t *pr = xcb_get_property_reply(
                        t->conn,
                        xcb_get_property(t->conn, 0, cm->data.data32[0],
                                         t->xdnd_type_list, XCB_ATOM_ATOM,
                                         0, 32),
                        NULL);
                    if (pr != NULL) {
                        t->type_list_events++;
                        int n = xcb_get_property_value_length(pr) / 4;
                        const xcb_atom_t *atoms =
                            xcb_get_property_value(pr);
                        for (int i = 0; i < n; i++) {
                            if (atoms[i] == t->mime)
                                t->type_list_has_mime++;
                        }
                        free(pr);
                    }
                }
            } else if (cm->type == t->xdnd_position) {
                t->position_events++;
                if (t->probe_before_drop) {
                    if (t->position_events == 1)
                        xcb_convert_selection(t->conn, t->win, t->xdnd_selection,
                                              t->mime, t->prop, cm->data.data32[3]);
                    xwdnd_target_send_message(t, t->source, t->xdnd_status,
                                              t->win, 0, 0, 0, XCB_NONE);
                } else {
                    xwdnd_target_send_status(t);
                }
            } else if (cm->type == t->xdnd_leave) {
                t->leave_events++;
            } else if (cm->type == t->xdnd_drop) {
                t->drop_events++;
                t->drop_time = cm->data.data32[2];
                if (!t->convert_sent) {
                    xcb_convert_selection(
                        t->conn, t->win, t->xdnd_selection, t->mime,
                        t->prop, t->drop_time);
                    xcb_flush(t->conn);
                    t->convert_sent = 1;
                }
            }
        } else if (type == XCB_SELECTION_NOTIFY) {
            xcb_selection_notify_event_t *sn = (void *)gev;
            if (sn->requestor == t->win &&
                sn->selection == t->xdnd_selection) {
                if (t->probe_before_drop && !t->drop_events)
                    t->positions_at_probe = t->position_events;
                t->notify_events++;
                if (sn->property == XCB_NONE) {
                    t->property_missing = 1;
                } else {
                    uint8_t *data = NULL;
                    size_t len = 0;
                    uint8_t fmt = 0;
                    xcb_atom_t ptype = XCB_NONE;
                    if (xwtest_xcb_read_prop(t->conn, t->win, sn->property,
                                             &data, &len, &fmt, &ptype)) {
                        free(t->data);
                        t->data = data;
                        t->len = len;
                        t->fmt = fmt;
                        t->ptype = ptype;
                    }
                }
                if (t->drop_events)
                    xwdnd_target_send_finished(
                        t, t->data != NULL && !t->property_missing);
            }
        }
        free(gev);
    }
}

static int xwdnd_pump(XwDndSource *s, WmwlHost *h, XwDndTarget *t) {
    wl_display_flush(s->display);
    wl_event_loop_dispatch(h->loop, 10);
    wl_display_flush_clients(h->display);
    xwl_process_pending(h);
    wl_display_flush_clients(h->display);
    if (wl_display_dispatch_pending(s->display) < 0) {
        s->alive = 0;
        return 0;
    }
    if (wl_display_prepare_read(s->display) == 0) {
        struct pollfd p = { wl_display_get_fd(s->display), POLLIN, 0 };
        if (poll(&p, 1, 0) > 0) {
            wl_display_read_events(s->display);
            if (wl_display_dispatch_pending(s->display) < 0) {
                s->alive = 0;
                return 0;
            }
        } else {
            wl_display_cancel_read(s->display);
        }
    }
    xwdnd_target_drain(t);
    return s->alive;
}

/* Run one successful native-source -> X11-XDND-target drop and validate both
 * sides of the protocol plus the exact transferred bytes. */
static int xwdnd_drop_round(WmwlHost *h, uint64_t handle, XwDndTarget *t,
                            const char *first_mime, const char *request_mime,
                            const char *const *extra_mimes, int extra_count,
                            const uint8_t *payload, size_t payload_len,
                            uint32_t serial, int expect_type_list) {
    XwDndSource s;
    memset(&s, 0, sizeof s);
    int ok = 0;
    if (!xwdnd_target_reset(t, request_mime)) return 0;
    if (!xwdnd_source_open(&s, h, first_mime, payload, payload_len)) goto out;
    t->probe_before_drop = expect_type_list;
    s.expect_mime = request_mime;
    for (int i = 0; i < extra_count; i++)
        wl_data_source_offer(s.source, extra_mimes[i]);
    wl_data_device_start_drag(s.device, s.source, s.origin, NULL, serial);
    {
        uint64_t deadline = (uint64_t)now_ms() + 3000u;
        while ((uint64_t)now_ms() < deadline &&
               (h->drag_active == 0 || h->drag_source == NULL)) {
            xwdnd_pump(&s, h, t);
        }
        if (h->drag_active == 0 || h->drag_source == NULL) goto out;
    }
    if (wmwl_test_inject_pointer(handle, 150, 150, 0u, 0) != 1) goto out;
    uint32_t expected_action = expect_type_list ? WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE
                                                : WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    /* Thunar can reject during a URI probe and accept after release. */
    if (expect_type_list) {
        uint64_t deadline = (uint64_t)now_ms() + 4000u;
        /* Startup and pointer injection can both generate motion. Require
         * a fresh Position after SelectionNotify, before release can itself
         * produce another motion. */
        while ((uint64_t)now_ms() < deadline &&
               (t->positions_at_probe < 0 || t->position_events == t->positions_at_probe ||
                !s.action_events))
            if (!xwdnd_pump(&s, h, t)) break;
        if (t->positions_at_probe < 1 || t->position_events != t->positions_at_probe + 1 ||
            !s.action_events || s.last_action || t->notify_events != 1 ||
            t->len != payload_len || !t->data || memcmp(t->data, payload, payload_len))
            goto out;
        if (wmwl_test_inject_pointer(handle, 150, 150, BTN_LEFT, 0) != 1 ||
            h->drag_active || !h->xwl.dnd_release || h->xwl.dnd_dropped)
            goto out;
        if (!xwdnd_pump(&s, h, t) || s.cancelled || s.drop_performed ||
            t->drop_events) goto out;
        xwdnd_target_send_status(t);
    }
    {
        uint64_t deadline = (uint64_t)now_ms() + 4000u;
        while ((uint64_t)now_ms() < deadline &&
               (t->enter_events == 0 || t->position_events == 0 ||
                t->status_sent == 0 || s.action_events == 0 ||
                s.last_action != expected_action)) {
            if (!xwdnd_pump(&s, h, t)) break;
        }
        if (t->enter_events == 0 || t->position_events == 0 ||
            t->status_sent == 0 || s.action_events == 0 ||
            s.last_action != expected_action)
            goto out;
    }
    if (!expect_type_list && wmwl_test_inject_pointer(
            handle, 150, 150, BTN_LEFT, 0) != 1) goto out;
    {
        uint64_t deadline = (uint64_t)now_ms() + 6000u;
        while ((uint64_t)now_ms() < deadline &&
               (t->drop_events == 0 || t->finished_sent == 0 ||
                s.drop_performed == 0 || s.finished == 0 ||
                h->xwl.dnd_source != NULL || h->xwl.dnd_target != 0u)) {
            if (!xwdnd_pump(&s, h, t)) break;
        }
    }
    NESTED_DEBUG(
        "dnd enter=%d pos=%d drop=%d leave=%d notify=%d missing=%d "
        "typelist=%d/%d len=%zu send=%d mime_ok=%d target=%d last=%s "
        "drop_perf=%d finished=%d cancelled=%d action_ev=%d action=%u\n",
        t->enter_events, t->position_events, t->drop_events, t->leave_events,
        t->notify_events, t->property_missing, t->type_list_events,
        t->type_list_has_mime, t->len, s.send_events, s.send_mime_ok,
        s.target_events, s.last_target, s.drop_performed, s.finished,
        s.cancelled, s.action_events, s.last_action);
    if (!t->actions_ok || t->enter_events != 1 || t->position_events < 1 ||
        t->drop_events != 1 || t->leave_events != 0 ||
        t->notify_events != 1 + expect_type_list || t->property_missing ||
        t->status_sent < 1 || t->finished_sent != 1 ||
        t->len != payload_len || t->fmt != 8u || t->ptype != t->mime ||
        t->data == NULL || memcmp(t->data, payload, payload_len) != 0)
        goto out;
    if (expect_type_list) {
        if (t->type_list_events != 1 || t->type_list_has_mime != 1)
            goto out;
    } else if (t->type_list_events != 0) {
        goto out;
    }
    if (s.target_events < 1 || s.target_null ||
        strcmp(s.last_target, request_mime) != 0 ||
        s.send_events != 1 + expect_type_list || !s.send_mime_ok ||
        s.drop_performed != 1 || s.finished != 1 || s.cancelled != 0 ||
        s.action_events < 1 ||
        s.last_action != expected_action)
        goto out;
    if (h->drag_active != 0 || h->drag_source != NULL ||
        h->xwl.dnd_source != NULL || h->xwl.dnd_target != 0u ||
        h->xwl.dnd_accepted != 0u || h->xwl.dnd_dropped != 0u)
        goto out;
    ok = 1;
out:
    xwdnd_source_close(&s);
    return ok;
}

int32_t wmwl_test_xwayland_dnd(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !h->xwl.available) return -1;
    if (!xwtest_ensure_ready(h, 5000)) return -1;

    static const uint8_t payload[44] = {
        'n','a','t','i','v','e','-','>','x','w','a','y','l','a','n','d',
        ' ','X','D','N','D',' ','4','4',' ','b','y','t','e',' ','p','a',
        'y','l','o','a','d','\n','0','1','2','3','4','5',
    };
    static const char mime[] = "text/plain;charset=utf-8";
    char disp[32];
    snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);

    XwDndTarget t;
    memset(&t, 0, sizeof t);
    t.source = XCB_NONE;
    t.mime = XCB_NONE;
    t.prop = XCB_NONE;
    XwDndSource s;
    memset(&s, 0, sizeof s);
    int32_t rc = 0;
    XwlWindow *w = NULL;

    t.conn = xcb_connect(disp, NULL);
    if (t.conn == NULL || xcb_connection_has_error(t.conn)) goto out;
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(t.conn)).data;
    if (scr == NULL) goto out;

    t.mime = xwtest_xcb_intern(t.conn, mime);
    t.prop = xwtest_xcb_intern(t.conn, "_INSTANTWM_XDND_DATA");
    t.xdnd_aware = xwtest_xcb_intern(t.conn, "XdndAware");
    t.xdnd_enter = xwtest_xcb_intern(t.conn, "XdndEnter");
    t.xdnd_leave = xwtest_xcb_intern(t.conn, "XdndLeave");
    t.xdnd_position = xwtest_xcb_intern(t.conn, "XdndPosition");
    t.xdnd_status = xwtest_xcb_intern(t.conn, "XdndStatus");
    t.xdnd_drop = xwtest_xcb_intern(t.conn, "XdndDrop");
    t.xdnd_finished = xwtest_xcb_intern(t.conn, "XdndFinished");
    t.xdnd_selection = xwtest_xcb_intern(t.conn, "XdndSelection");
    t.xdnd_action_copy = xwtest_xcb_intern(t.conn, "XdndActionCopy");
    t.xdnd_action_move = xwtest_xcb_intern(t.conn, "XdndActionMove");
    t.xdnd_action_list = xwtest_xcb_intern(t.conn, "XdndActionList");
    t.xdnd_type_list = xwtest_xcb_intern(t.conn, "XdndTypeList");
    if (t.mime == XCB_NONE || t.prop == XCB_NONE ||
        t.xdnd_aware == XCB_NONE || t.xdnd_enter == XCB_NONE ||
        t.xdnd_position == XCB_NONE || t.xdnd_status == XCB_NONE ||
        t.xdnd_drop == XCB_NONE || t.xdnd_finished == XCB_NONE ||
        t.xdnd_selection == XCB_NONE || t.xdnd_action_copy == XCB_NONE)
        goto out;

    t.win = xcb_generate_id(t.conn);
    uint32_t attrs[3];
    attrs[0] = scr->white_pixel;
    attrs[1] = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    attrs[2] = 5u; /* XDND version */
    xcb_create_window(
        t.conn, XCB_COPY_FROM_PARENT, t.win, scr->root,
        100, 100, 200, 160, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
        XCB_COPY_FROM_PARENT,
        XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, attrs);
    uint32_t version = 5u;
    xcb_change_property(
        t.conn, XCB_PROP_MODE_REPLACE, t.win, t.xdnd_aware,
        XCB_ATOM_ATOM, 32, 1, &version);
    xcb_map_window(t.conn, t.win);
    xcb_clear_area(t.conn, 0, t.win, 0, 0, 200, 160);
    xcb_flush(t.conn);

    if (!xwtest_wait_win(h, t.win, &w, 3000)) goto out;
    {
        uint64_t deadline = (uint64_t)now_ms() + 3000u;
        int ready = 0;
        while ((uint64_t)now_ms() < deadline && !ready) {
            xwl_process_pending(h);
            wl_display_flush_clients(h->display);
            wl_event_loop_dispatch(h->loop, 10);
            xwl_process_pending(h);
            if (w->policy.managed && w->policy.map_requested) {
                xwl_configure_win(h, w, 100, 100, 200, 160);
                if (xwl_map_win(h, w)) ready = 1;
            }
            xcb_get_input_focus_reply_t *fr =
                xcb_get_input_focus_reply(h->xwl.conn,
                    xcb_get_input_focus(h->xwl.conn), NULL);
            if (fr != NULL) free(fr);
            (void)xcb_get_geometry_reply(
                t.conn, xcb_get_geometry(t.conn, t.win), NULL);
        }
        if (!ready) goto out;
    }
    /* Wait for Xwayland to associate and paint the target surface so the
     * drag target scene walk picks it up. */
    {
        uint64_t deadline = (uint64_t)now_ms() + 4000u;
        while ((uint64_t)now_ms() < deadline) {
            xwl_process_pending(h);
            wl_display_flush_clients(h->display);
            wl_event_loop_dispatch(h->loop, 10);
            xwl_process_pending(h);
            if (w->surface != NULL && w->surface->buffer != NULL &&
                w->policy.associated != 0u &&
                drag_target_surface_at(h, 150, 150) == w->surface) break;
            xcb_get_input_focus_reply_t *fr =
                xcb_get_input_focus_reply(h->xwl.conn,
                    xcb_get_input_focus(h->xwl.conn), NULL);
            if (fr != NULL) free(fr);
            xcb_clear_area(t.conn, 0, t.win, 0, 0, 200, 160);
            xcb_flush(t.conn);
            xcb_get_geometry_reply_t *gr = xcb_get_geometry_reply(
                t.conn, xcb_get_geometry(t.conn, t.win), NULL);
            if (gr != NULL) free(gr);
        }
        NESTED_DEBUG("dnd target surface=%p buffer=%p hit=%p\n",
                     (void *)w->surface,
                     w->surface != NULL ? (void *)w->surface->buffer : NULL,
                     (void *)drag_target_surface_at(h, 150, 150));
        if (w->surface == NULL || w->surface->buffer == NULL ||
            drag_target_surface_at(h, 150, 150) != w->surface) goto out;
    }

    /* Reported case: 44-byte text/plain;charset=utf-8 drag to an X11 XDND
     * target, with exact bytes and XdndFinished acceptance. */
    if (!xwdnd_drop_round(
            h, handle, &t, mime, mime, NULL, 0,
            payload, sizeof payload, 1u, 0))
        goto out;

    /* Thunar-style file drag: four offered types require XdndTypeList and the
     * target requests a non-first text/uri-list payload. */
    static const char uri_mime[] = "text/uri-list";
    static const char *const multi_mimes[3] = {
        "text/html", "image/png", "text/uri-list",
    };
    static const uint8_t uri_bytes[] = "file:///tmp/qa-marker.txt\r\n";
    if (!xwdnd_drop_round(
            h, handle, &t, mime, uri_mime, multi_mimes, 3,
            uri_bytes, sizeof uri_bytes - 1u, 2u, 1))
        goto out;

    /* A second drag cancelled by destroying the native source mid-hover
     * must send XdndLeave and clear the bridge without leaving a stale
     * drag target. */
    if (!xwdnd_target_reset(&t, mime)) goto out;
    if (!xwdnd_source_open(&s, h, mime, payload, sizeof payload)) goto out;
    wl_data_device_start_drag(s.device, s.source, s.origin, NULL, 3u);
    {
        uint64_t deadline = (uint64_t)now_ms() + 3000u;
        while ((uint64_t)now_ms() < deadline &&
               (h->drag_active == 0 || h->drag_source == NULL)) {
            xwdnd_pump(&s, h, &t);
        }
        if (h->drag_active == 0 || h->drag_source == NULL) goto out;
    }
    if (wmwl_test_inject_pointer(handle, 150, 150, 0u, 0) != 1) goto out;
    {
        uint64_t deadline = (uint64_t)now_ms() + 4000u;
        while ((uint64_t)now_ms() < deadline &&
               (t.enter_events < 1 || t.position_events < 1 ||
                t.status_sent < 1)) {
            if (!xwdnd_pump(&s, h, &t)) break;
        }
        if (t.enter_events != 1 || t.position_events < 1 ||
            t.status_sent < 1)
            goto out;
    }
    wl_data_source_destroy(s.source);
    s.source = NULL;
    {
        uint64_t deadline = (uint64_t)now_ms() + 3000u;
        while ((uint64_t)now_ms() < deadline &&
               (t.leave_events != 1 || h->drag_active != 0 ||
                h->drag_source != NULL || h->xwl.dnd_target != 0u)) {
            if (!xwdnd_pump(&s, h, &t)) break;
        }
    }
    if (t.leave_events != 1 || h->drag_active != 0 ||
        h->drag_source != NULL || h->xwl.dnd_source != NULL ||
        h->xwl.dnd_target != 0u || h->xwl.dnd_accepted != 0u ||
        h->xwl.dnd_dropped != 0u)
        goto out;
    rc = 1;
out:
    xwdnd_source_close(&s);
    if (t.data != NULL) free(t.data);
    if (t.conn != NULL) {
        if (t.win != XCB_NONE) {
            xcb_destroy_window(t.conn, t.win);
            xcb_flush(t.conn);
        }
        xcb_disconnect(t.conn);
    }
    return rc;
}
