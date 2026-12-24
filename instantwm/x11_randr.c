/*
 * x11_randr.c - RandR outputs/modes and CRTC configuration.
 *
 * Split from x11_host.c; behaviour is unchanged. The private interface
 * shared with the other modules is x11_host.h.
 */

#define _POSIX_C_SOURCE 200809L
#include "x11_host.h"

#include <dbus/dbus.h>
#include <time.h>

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

/* Test hook: the refresh formula on a synthetic mode timing, so the Blood
 * mirror (mode_refresh_milli in backend/x11_backend.blood) can be
 * cross-checked over a grid without a live RandR mode table. */
uint32_t wm_test_mode_refresh_milli(uint32_t dot_clock, uint16_t htotal,
                                   uint16_t vtotal, uint32_t flags) {
    xcb_randr_mode_info_t mode;
    memset(&mode, 0, sizeof mode);
    mode.dot_clock = dot_clock;
    mode.htotal = htotal;
    mode.vtotal = vtotal;
    mode.mode_flags = flags;
    return mode_refresh_milli(&mode);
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
            o->rotation = crtc_replies[i]->rotation;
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
            o->rotations = crtc_replies[i]->rotations;
            for (int mi = 0; mi < mode_count; mi++) {
                if (modes[mi].id == crtc_replies[i]->mode) {
                    o->refresh_milli = mode_refresh_milli(&modes[mi]);
                    break;
                }
            }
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

/* Write the RandR output property `_VARIABLE_REFRESH` (VRR on/off). The
 * property is driver-defined; success only means the server accepted the
 * change, not that the GPU enables adaptive sync. */
int32_t wm_randr_set_vrr(uint64_t handle, uint32_t output, int32_t enabled) {
    (void)handle;
    if (!host_ready() || output == XCB_NONE) return 0;
    xcb_atom_t atom = (xcb_atom_t)atom_intern_cached("_VARIABLE_REFRESH");
    if (atom == XCB_ATOM_NONE) return 0;
    uint32_t value = enabled != 0 ? 1u : 0u;
    xcb_generic_error_t *err = NULL;
    xcb_void_cookie_t cookie = xcb_randr_change_output_property_checked(
        g_host.conn, (xcb_randr_output_t)output, atom, XCB_ATOM_INTEGER, 32,
        0, 1, &value);
    err = xcb_request_check(g_host.conn, cookie);
    if (err != NULL) {
        free(err);
        return 0;
    }
    return 1;
}

static uint64_t lid_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

/* UPower `LidIsClosed` on the system bus, cached for half a second so the
 * poll loop can cheaply notice a lid transition without spawning a thread.
 * Returns -1 when no system bus/UPower property is reachable. */
int32_t wm_lid_state(void) {
    static int cached = -1;
    static uint64_t checked_ms = 0;
    uint64_t now = lid_monotonic_ms();
    if (checked_ms != 0 && now >= checked_ms && now - checked_ms < 500u) {
        return cached;
    }
    checked_ms = now;
    int state = -1;
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
    if (conn != NULL) {
        dbus_connection_set_exit_on_disconnect(conn, FALSE);
        DBusMessage *msg = dbus_message_new_method_call(
            "org.freedesktop.UPower", "/org/freedesktop/UPower",
            "org.freedesktop.DBus.Properties", "Get");
        if (msg != NULL) {
            const char *iface = "org.freedesktop.UPower";
            const char *prop = "LidIsClosed";
            if (dbus_message_append_args(msg, DBUS_TYPE_STRING, &iface,
                                         DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID)) {
                DBusMessage *reply = dbus_connection_send_with_reply_and_block(
                    conn, msg, 100, &err);
                if (reply != NULL) {
                    DBusMessageIter it;
                    if (dbus_message_iter_init(reply, &it)
                        && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
                        DBusMessageIter vit;
                        dbus_message_iter_recurse(&it, &vit);
                        if (dbus_message_iter_get_arg_type(&vit) == DBUS_TYPE_BOOLEAN) {
                            dbus_bool_t closed = FALSE;
                            dbus_message_iter_get_basic(&vit, &closed);
                            state = closed ? 1 : 0;
                        }
                    }
                    dbus_message_unref(reply);
                }
            }
            dbus_message_unref(msg);
        }
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
    }
    dbus_error_free(&err);
    cached = state;
    return state;
}
