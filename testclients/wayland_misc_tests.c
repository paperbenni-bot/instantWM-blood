/*
 * wayland_misc_tests.c - native regression hooks for output management/power,
 * bar overlay runtime, and the compatibility globals in wayland_extra.c.
 *
 * All clients are in-process libwayland clients connecting to the headless
 * host socket. Every hook returns 1 on success and 0 on failure, so the Blood
 * integration tests can assert strictly (no environment skip path).
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include "../instantwm/protocols/wlr-output-management-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-output-power-management-unstable-v1-client-protocol.h"

#include <poll.h>

#define MISC_MAX_GLOBALS 128
#define MISC_NAME 80

typedef struct MiscClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    int alive;
    int global_count;
    char names[MISC_MAX_GLOBALS][MISC_NAME];
    uint32_t ids[MISC_MAX_GLOBALS];
    uint32_t versions[MISC_MAX_GLOBALS];
    struct wl_compositor *compositor;
    struct wl_seat *seat;
    struct wl_output *output;
    struct xdg_wm_base *xdg;
    struct wl_proxy *decoration;
    struct wl_proxy *activation;
    struct wl_proxy *cursor_shape;
    struct wl_proxy *fractional;
    struct zwlr_output_manager_v1 *output_manager;
    struct zwlr_output_power_manager_v1 *power_manager;
} MiscClient;

static int misc_pump(MiscClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive) return 0;
    for (int i = 0; i < rounds; i++) {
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

static void misc_registry_global(void *data, struct wl_registry *reg,
                                 uint32_t name, const char *iface, uint32_t version) {
    MiscClient *c = data;
    if (iface == NULL) return;
    if (c->global_count < MISC_MAX_GLOBALS) {
        snprintf(c->names[c->global_count], MISC_NAME, "%s", iface);
        c->ids[c->global_count] = name;
        c->versions[c->global_count] = version;
        c->global_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0 && c->compositor == NULL) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && c->seat == NULL) {
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   version < 5u ? version : 5u);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL) {
        c->output = wl_registry_bind(reg, name, &wl_output_interface,
                                     version < 4u ? version : 4u);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0 && c->xdg == NULL) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
    } else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0
               && c->decoration == NULL) {
        c->decoration = wl_registry_bind(reg, name,
                                         &zxdg_decoration_manager_v1_interface, 1u);
    } else if (strcmp(iface, xdg_activation_v1_interface.name) == 0
               && c->activation == NULL) {
        c->activation = wl_registry_bind(reg, name, &xdg_activation_v1_interface, 1u);
    } else if (strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0
               && c->cursor_shape == NULL) {
        c->cursor_shape = wl_registry_bind(reg, name,
                                           &wp_cursor_shape_manager_v1_interface, 1u);
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0
               && c->fractional == NULL) {
        c->fractional = wl_registry_bind(reg, name,
                                         &wp_fractional_scale_manager_v1_interface, 1u);
    }
}

static void misc_registry_remove(void *data, struct wl_registry *reg,
                                 uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener misc_registry_listener = {
    .global = misc_registry_global,
    .global_remove = misc_registry_remove,
};

static void *misc_bind_global(MiscClient *c, const char *iface_name,
                              const struct wl_interface *iface, uint32_t max_version) {
    for (int i = 0; i < c->global_count; i++) {
        if (strcmp(c->names[i], iface_name) != 0) continue;
        uint32_t v = c->versions[i] < max_version ? c->versions[i] : max_version;
        if (v == 0u) v = 1u;
        return wl_registry_bind(c->registry, c->ids[i], iface, v);
    }
    return NULL;
}

static int misc_open(WmwlHost *h, uint64_t handle, MiscClient *c) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) return 0;
    c->alive = 1;
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        c->alive = 0;
        return 0;
    }
    wl_registry_add_listener(c->registry, &misc_registry_listener, c);
    misc_pump(c, 8);
    return c->alive;
}

static void misc_close(MiscClient *c) {
    WmwlHost *h = c->host;
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    if (h != NULL && h->display != NULL && h->loop != NULL) {
        for (int i = 0; i < 6; i++) {
            wl_event_loop_dispatch(h->loop, 0);
            wl_display_flush_clients(h->display);
        }
    }
    c->alive = 0;
}

static int misc_expect_error(MiscClient *c, const struct wl_interface *iface,
                             uint32_t want_code) {
    for (int i = 0; i < 16; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(c->host->loop, 0);
        wl_display_flush_clients(c->host->display);
        if (wl_display_dispatch_pending(c->display) < 0) break;
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) break;
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t code = wl_display_get_protocol_error(c->display, &got_iface, &got_id);
    return code == want_code && got_iface == iface;
}

/* ------------------------------------------------------------------------- */
/* Output management broadcast gating + output power invalid mode             */
/* ------------------------------------------------------------------------- */

typedef struct MiscOut {
    int heads;
    int done;
    uint32_t serial;
    struct zwlr_output_head_v1 *head;
    int succeeded;
    int failed;
} MiscOut;

static void misc_om_head(void *data, struct zwlr_output_manager_v1 *mgr,
                         struct zwlr_output_head_v1 *head) {
    (void)mgr;
    MiscOut *o = data;
    o->heads++;
    o->head = head;
}
static void misc_om_done(void *data, struct zwlr_output_manager_v1 *mgr,
                         uint32_t serial) {
    (void)mgr;
    MiscOut *o = data;
    o->done++;
    o->serial = serial;
}
static void misc_om_finished(void *data, struct zwlr_output_manager_v1 *mgr) {
    (void)data; (void)mgr;
}
static const struct zwlr_output_manager_v1_listener misc_om_listener = {
    .head = misc_om_head, .done = misc_om_done, .finished = misc_om_finished,
};
static void misc_cfg_succeeded(void *data, struct zwlr_output_configuration_v1 *cfg) {
    (void)cfg;
    ((MiscOut *)data)->succeeded++;
}
static void misc_cfg_failed(void *data, struct zwlr_output_configuration_v1 *cfg) {
    (void)cfg;
    ((MiscOut *)data)->failed++;
}
static const struct zwlr_output_configuration_v1_listener misc_cfg_listener = {
    .succeeded = misc_cfg_succeeded, .failed = misc_cfg_failed,
};

typedef struct MiscPower {
    int modes;
    uint32_t last;
    int failed;
} MiscPower;

static void misc_power_mode(void *data, struct zwlr_output_power_v1 *pw,
                            uint32_t mode) {
    (void)pw;
    MiscPower *p = data;
    p->modes++;
    p->last = mode;
}
static void misc_power_failed(void *data, struct zwlr_output_power_v1 *pw) {
    (void)pw;
    ((MiscPower *)data)->failed++;
}
static const struct zwlr_output_power_v1_listener misc_power_listener = {
    .mode = misc_power_mode, .failed = misc_power_failed,
};

int32_t wmwl_misc_test_output_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == '\0') return 0;
    int orig_enabled = h->output_enabled;
    int32_t orig_w = h->width, orig_h = h->height;
    uint32_t orig_refresh = h->output_refresh;
    int32_t orig_x = h->output_x, orig_y = h->output_y;
    int32_t orig_transform = h->output_transform;
    int32_t orig_scale_milli = h->scale_milli;
    int32_t orig_scale_int = h->scale;
    int ok = 0;
    int stage = 0;
    MiscOut o;
    memset(&o, 0, sizeof o);
    MiscClient c;

    if (misc_open(h, handle, &c)) {
        stage = 1;
        c.output_manager = misc_bind_global(
            &c, zwlr_output_manager_v1_interface.name,
            &zwlr_output_manager_v1_interface, 4u);
        if (c.output_manager != NULL && c.output != NULL) {
            zwlr_output_manager_v1_add_listener(c.output_manager, &misc_om_listener, &o);
            misc_pump(&c, 8);
            stage = 2;
            if (o.heads >= 1 && o.done >= 1 && o.head != NULL && c.alive) {
                int done_base = o.done;
                int heads_base = o.heads;
                /* Applying the current configuration is a no-op: succeed, do
                 * not rebroadcast head state. */
                struct zwlr_output_configuration_v1 *cfg =
                    zwlr_output_manager_v1_create_configuration(c.output_manager, o.serial);
                zwlr_output_configuration_v1_add_listener(cfg, &misc_cfg_listener, &o);
                struct zwlr_output_configuration_head_v1 *ch =
                    zwlr_output_configuration_v1_enable_head(cfg, o.head);
                zwlr_output_configuration_head_v1_set_custom_mode(
                    ch, orig_w, orig_h, orig_refresh > 0 ? (int32_t)orig_refresh : 60000);
                zwlr_output_configuration_v1_apply(cfg);
                misc_pump(&c, 8);
                int stage_ok = c.alive && o.succeeded == 1 && o.failed == 0 &&
                    o.done == done_base && o.heads == heads_base &&
                    h->width == orig_w && h->height == orig_h;
                if (!stage_ok) {
                    fprintf(stderr, "misc-out stage3 alive=%d succ=%d fail=%d done=%d/%d heads=%d/%d size=%dx%d/%dx%d\n",
                            c.alive, o.succeeded, o.failed, o.done, done_base, o.heads, heads_base,
                            h->width, h->height, orig_w, orig_h);
                }

                /* Test request with a different mode validates without
                 * changing live state or broadcasting. */
                if (stage_ok) {
                    o.succeeded = 0;
                    o.failed = 0;
                    int done_before_test = o.done;
                    struct zwlr_output_configuration_v1 *test_cfg =
                        zwlr_output_manager_v1_create_configuration(c.output_manager, o.serial);
                    zwlr_output_configuration_v1_add_listener(
                        test_cfg, &misc_cfg_listener, &o);
                    struct zwlr_output_configuration_head_v1 *test_ch =
                        zwlr_output_configuration_v1_enable_head(test_cfg, o.head);
                    int32_t tw = orig_w != 200 ? 200 : 240;
                    int32_t th = orig_h != 150 ? 150 : 180;
                    zwlr_output_configuration_head_v1_set_custom_mode(test_ch, tw, th, 60000);
                    zwlr_output_configuration_v1_test(test_cfg);
                    misc_pump(&c, 8);
                    stage_ok = c.alive && o.succeeded == 1 && o.failed == 0 &&
                        o.done == done_before_test && o.heads == heads_base &&
                        h->width == orig_w && h->height == orig_h;
                    if (!stage_ok) {
                        fprintf(stderr, "misc-out stage4 alive=%d succ=%d fail=%d done=%d/%d size=%dx%d/%dx%d\n",
                                c.alive, o.succeeded, o.failed, o.done, done_before_test,
                                h->width, h->height, orig_w, orig_h);
                    }
                    zwlr_output_configuration_v1_destroy(test_cfg);
                }
                /* Applying a real change succeeds and broadcasts the new head
                 * state (done increments). */
                if (stage_ok) {
                    o.succeeded = 0;
                    o.failed = 0;
                    int done_before_apply = o.done;
                    struct zwlr_output_configuration_v1 *change_cfg =
                        zwlr_output_manager_v1_create_configuration(c.output_manager, o.serial);
                    zwlr_output_configuration_v1_add_listener(
                        change_cfg, &misc_cfg_listener, &o);
                    struct zwlr_output_configuration_head_v1 *change_ch =
                        zwlr_output_configuration_v1_enable_head(change_cfg, o.head);
                    int32_t nw = orig_w != 200 ? 200 : 240;
                    int32_t nh = orig_h != 150 ? 150 : 180;
                    zwlr_output_configuration_head_v1_set_custom_mode(change_ch, nw, nh, 60000);
                    zwlr_output_configuration_v1_apply(change_cfg);
                    misc_pump(&c, 8);
                    stage_ok = c.alive && o.succeeded == 1 && o.failed == 0 &&
                        o.done > done_before_apply && h->width == nw && h->height == nh;
                    if (!stage_ok) {
                        fprintf(stderr, "misc-out stage5 alive=%d succ=%d fail=%d done=%d/%d size=%dx%d/%dx%d\n",
                                c.alive, o.succeeded, o.failed, o.done, done_before_apply,
                                h->width, h->height, nw, nh);
                    }
                    zwlr_output_configuration_v1_destroy(change_cfg);
                }
                zwlr_output_configuration_v1_destroy(cfg);
                if (stage_ok) ok = 1;
            }
        }
        misc_close(&c);
    }

    /* Restore the original output configuration before power checks. */
    if (h->output_enabled != orig_enabled || h->width != orig_w || h->height != orig_h ||
        h->output_x != orig_x || h->output_y != orig_y ||
        h->output_transform != orig_transform || h->scale_milli != orig_scale_milli ||
        (uint32_t)(h->output_refresh) != orig_refresh) {
        int32_t restore_scale = orig_scale_milli > 16 ? orig_scale_milli : orig_scale_int;
        (void)wmwl_apply_output_config(handle, orig_enabled ? 1 : 0, orig_w, orig_h,
                                       (int32_t)orig_refresh, orig_x, orig_y,
                                       orig_transform, restore_scale);
    }
    if (!ok) {
        fprintf(stderr, "misc-out failed before power stage %d\n", stage);
        return 0;
    }

    /* Output power invalid mode: protocol error, no mode event, no state. */
    MiscPower ps;
    memset(&ps, 0, sizeof ps);
    MiscClient pc;
    int power_ok = 0;
    if (misc_open(h, handle, &pc)) {
        pc.power_manager = misc_bind_global(
            &pc, zwlr_output_power_manager_v1_interface.name,
            &zwlr_output_power_manager_v1_interface, 1u);
        if (pc.power_manager != NULL && pc.output != NULL) {
            struct zwlr_output_power_v1 *pw =
                zwlr_output_power_manager_v1_get_output_power(pc.power_manager, pc.output);
            zwlr_output_power_v1_add_listener(pw, &misc_power_listener, &ps);
            misc_pump(&pc, 6);
            int before_modes = ps.modes;
            if (ps.modes >= 1 && ps.last == ZWLR_OUTPUT_POWER_V1_MODE_ON &&
                h->output_power_off == 0) {
                zwlr_output_power_v1_set_mode(pw, 7u);
                int error_ok = misc_expect_error(
                    &pc, &zwlr_output_power_v1_interface,
                    ZWLR_OUTPUT_POWER_V1_ERROR_INVALID_MODE);
                if (error_ok && h->output_power_off == 0 &&
                    ps.modes == before_modes && ps.last == ZWLR_OUTPUT_POWER_V1_MODE_ON) {
                    power_ok = 1;
                } else {
                    fprintf(stderr, "misc-out power fail err=%d off=%d modes=%d/%d last=%u\n",
                            error_ok, h->output_power_off, ps.modes, before_modes, ps.last);
                }
            } else {
                fprintf(stderr, "misc-out power initial fail modes=%d last=%u off=%d alive=%d\n",
                        ps.modes, ps.last, h->output_power_off, pc.alive);
            }
            zwlr_output_power_v1_destroy(pw);
        } else {
            fprintf(stderr, "misc-out power globals missing pm=%p out=%p\n",
                    (void *)pc.power_manager, (void *)pc.output);
        }
        misc_close(&pc);
    } else {
        fprintf(stderr, "misc-out power client open failed\n");
    }
    return power_ok;
}

/* ------------------------------------------------------------------------- */
/* Multi-mode output-management enumeration (new object ID ordering)          */
/* ------------------------------------------------------------------------- */

#define OM_ENUM_MAX_MODES 8
#define OM_ENUM_MAX_IDS 16

typedef struct OmEnumMode {
    struct zwlr_output_mode_v1 *proxy;
    int size_seen;
    int refresh_seen;
    int preferred_seen;
    int32_t w;
    int32_t h;
    int32_t refresh;
} OmEnumMode;

typedef struct OmEnumState {
    int done;
    int done_count;
    uint32_t serial;
    int heads;
    struct zwlr_output_head_v1 *head;
    int name_seen;
    char name[64];
    int enabled_seen;
    int32_t enabled;
    int current_seen;
    int current_index;
    int current_ready;
    OmEnumMode modes[OM_ENUM_MAX_MODES];
    int mode_count;
    uint32_t ids[OM_ENUM_MAX_IDS];
    int id_count;
    int ids_increasing;
} OmEnumState;

static void om_enum_note_id(OmEnumState *e, struct wl_proxy *proxy) {
    uint32_t id = wl_proxy_get_id(proxy);
    if (e->id_count > 0 && id <= e->ids[e->id_count - 1]) e->ids_increasing = 0;
    if (e->id_count < OM_ENUM_MAX_IDS) {
        e->ids[e->id_count++] = id;
    } else {
        e->ids_increasing = 0;
    }
}

static void om_enum_mode_size(void *data, struct zwlr_output_mode_v1 *m,
                              int32_t w, int32_t h) {
    (void)m;
    OmEnumMode *mode = data;
    mode->size_seen = 1;
    mode->w = w;
    mode->h = h;
}
static void om_enum_mode_refresh(void *data, struct zwlr_output_mode_v1 *m,
                                 int32_t refresh) {
    (void)m;
    OmEnumMode *mode = data;
    mode->refresh_seen = 1;
    mode->refresh = refresh;
}
static void om_enum_mode_preferred(void *data, struct zwlr_output_mode_v1 *m) {
    (void)m;
    ((OmEnumMode *)data)->preferred_seen = 1;
}
static void om_enum_mode_finished(void *data, struct zwlr_output_mode_v1 *m) {
    (void)data; (void)m;
}
static const struct zwlr_output_mode_v1_listener om_enum_mode_listener = {
    .size = om_enum_mode_size, .refresh = om_enum_mode_refresh,
    .preferred = om_enum_mode_preferred, .finished = om_enum_mode_finished,
};

static void om_enum_head_name(void *data, struct zwlr_output_head_v1 *h,
                              const char *name) {
    (void)h;
    OmEnumState *e = data;
    e->name_seen = 1;
    snprintf(e->name, sizeof e->name, "%s", name != NULL ? name : "");
}
static void om_enum_head_description(void *data, struct zwlr_output_head_v1 *h,
                                     const char *d) {
    (void)data; (void)h; (void)d;
}
static void om_enum_head_phys(void *data, struct zwlr_output_head_v1 *h,
                              int32_t w, int32_t ht) {
    (void)data; (void)h; (void)w; (void)ht;
}
static void om_enum_head_mode(void *data, struct zwlr_output_head_v1 *h,
                              struct zwlr_output_mode_v1 *m) {
    (void)h;
    OmEnumState *e = data;
    om_enum_note_id(e, (struct wl_proxy *)m);
    if (e->mode_count >= OM_ENUM_MAX_MODES) {
        e->ids_increasing = 0;
        return;
    }
    OmEnumMode *mode = &e->modes[e->mode_count++];
    memset(mode, 0, sizeof *mode);
    mode->proxy = m;
    zwlr_output_mode_v1_add_listener(m, &om_enum_mode_listener, mode);
}
static void om_enum_head_enabled(void *data, struct zwlr_output_head_v1 *h,
                                 int32_t enabled) {
    (void)h;
    OmEnumState *e = data;
    e->enabled_seen = 1;
    e->enabled = enabled;
}
static void om_enum_head_current_mode(void *data, struct zwlr_output_head_v1 *h,
                                      struct zwlr_output_mode_v1 *m) {
    (void)h;
    OmEnumState *e = data;
    e->current_seen = 1;
    e->current_index = -1;
    e->current_ready = 0;
    for (int i = 0; i < e->mode_count; i++) {
        if (e->modes[i].proxy == m) {
            e->current_index = i;
            e->current_ready = e->modes[i].size_seen && e->modes[i].refresh_seen;
            break;
        }
    }
}
static void om_enum_head_position(void *data, struct zwlr_output_head_v1 *h,
                                  int32_t x, int32_t y) {
    (void)data; (void)h; (void)x; (void)y;
}
static void om_enum_head_transform(void *data, struct zwlr_output_head_v1 *h,
                                   int32_t tr) {
    (void)data; (void)h; (void)tr;
}
static void om_enum_head_scale(void *data, struct zwlr_output_head_v1 *h,
                               wl_fixed_t sc) {
    (void)data; (void)h; (void)sc;
}
static void om_enum_head_finished(void *data, struct zwlr_output_head_v1 *h) {
    (void)data; (void)h;
}
static void om_enum_head_make(void *data, struct zwlr_output_head_v1 *h,
                              const char *m) {
    (void)data; (void)h; (void)m;
}
static void om_enum_head_model(void *data, struct zwlr_output_head_v1 *h,
                               const char *m) {
    (void)data; (void)h; (void)m;
}
static void om_enum_head_serial(void *data, struct zwlr_output_head_v1 *h,
                                const char *s) {
    (void)data; (void)h; (void)s;
}
static const struct zwlr_output_head_v1_listener om_enum_head_listener = {
    .name = om_enum_head_name, .description = om_enum_head_description,
    .physical_size = om_enum_head_phys, .mode = om_enum_head_mode,
    .enabled = om_enum_head_enabled, .current_mode = om_enum_head_current_mode,
    .position = om_enum_head_position, .transform = om_enum_head_transform,
    .scale = om_enum_head_scale, .finished = om_enum_head_finished,
    .make = om_enum_head_make, .model = om_enum_head_model,
    .serial_number = om_enum_head_serial,
};

static void om_enum_manager_head(void *data, struct zwlr_output_manager_v1 *m,
                                 struct zwlr_output_head_v1 *head) {
    (void)m;
    OmEnumState *e = data;
    e->heads++;
    if (e->head == NULL) e->head = head;
    om_enum_note_id(e, (struct wl_proxy *)head);
    zwlr_output_head_v1_add_listener(head, &om_enum_head_listener, e);
}
static void om_enum_manager_done(void *data, struct zwlr_output_manager_v1 *m,
                                 uint32_t serial) {
    (void)m;
    OmEnumState *e = data;
    e->done = 1;
    e->done_count++;
    e->serial = serial;
}
static void om_enum_manager_finished(void *data, struct zwlr_output_manager_v1 *m) {
    (void)data; (void)m;
}
static const struct zwlr_output_manager_v1_listener om_enum_manager_listener = {
    .head = om_enum_manager_head, .done = om_enum_manager_done,
    .finished = om_enum_manager_finished,
};

typedef struct OmEnumCfg {
    int succeeded;
    int failed;
} OmEnumCfg;

static void om_enum_cfg_succeeded(void *data, struct zwlr_output_configuration_v1 *cfg) {
    (void)cfg;
    ((OmEnumCfg *)data)->succeeded++;
}
static void om_enum_cfg_failed(void *data, struct zwlr_output_configuration_v1 *cfg) {
    (void)cfg;
    ((OmEnumCfg *)data)->failed++;
}
static const struct zwlr_output_configuration_v1_listener om_enum_cfg_listener = {
    .succeeded = om_enum_cfg_succeeded, .failed = om_enum_cfg_failed,
};

static void om_enum_init(OmEnumState *e) {
    memset(e, 0, sizeof *e);
    e->current_index = -1;
    e->ids_increasing = 1;
}

static int om_enum_verify(const OmEnumState *e) {
    static const struct {
        int32_t w;
        int32_t h;
        int32_t refresh;
        int preferred;
    } want[3] = {
        { 1920, 1080, 60000, 0 },
        { 1280, 800, 75000, 1 },
        { 640, 480, 60000, 0 },
    };
    if (!e->done || e->done_count != 1 || e->heads != 1 || e->head == NULL) return 0;
    if (!e->ids_increasing || e->id_count != 1 + 3) return 0;
    if (!e->name_seen || strcmp(e->name, "Virtual-1") != 0) return 0;
    if (!e->enabled_seen || e->enabled != 1) return 0;
    if (e->mode_count != 3) return 0;
    for (int i = 0; i < 3; i++) {
        const OmEnumMode *mode = &e->modes[i];
        if (mode->proxy == NULL || !mode->size_seen || !mode->refresh_seen) return 0;
        if (mode->w != want[i].w || mode->h != want[i].h ||
            mode->refresh != want[i].refresh) return 0;
        if (mode->preferred_seen != want[i].preferred) return 0;
    }
    if (!e->current_seen || e->current_index != 1 || !e->current_ready) return 0;
    if (e->modes[1].w != 1280 || e->modes[1].h != 800 ||
        e->modes[1].refresh != 75000) return 0;
    return 1;
}

static int om_enum_open_and_bind(WmwlHost *h, uint64_t handle, MiscClient *c,
                                 OmEnumState *e) {
    memset(c, 0, sizeof *c);
    om_enum_init(e);
    if (!misc_open(h, handle, c)) return 0;
    c->output_manager = misc_bind_global(
        c, zwlr_output_manager_v1_interface.name,
        &zwlr_output_manager_v1_interface, 4u);
    if (c->output_manager == NULL) return 0;
    zwlr_output_manager_v1_add_listener(c->output_manager, &om_enum_manager_listener, e);
    misc_pump(c, 16);
    return c->alive && wl_display_get_error(c->display) == 0 && om_enum_verify(e);
}

static int om_enum_config_test(MiscClient *c, const OmEnumState *e) {
    if (c->output_manager == NULL || e->head == NULL || e->mode_count < 1) return 0;
    OmEnumCfg res;
    memset(&res, 0, sizeof res);
    struct zwlr_output_configuration_v1 *cfg =
        zwlr_output_manager_v1_create_configuration(c->output_manager, e->serial);
    if (cfg == NULL) return 0;
    zwlr_output_configuration_v1_add_listener(cfg, &om_enum_cfg_listener, &res);
    struct zwlr_output_configuration_head_v1 *ch =
        zwlr_output_configuration_v1_enable_head(cfg, e->head);
    if (ch == NULL) {
        zwlr_output_configuration_v1_destroy(cfg);
        return 0;
    }
    /* Switch to the first advertised mode; test only validates without
     * touching the mock scanout. This exercises modes[] lookup bookkeeping. */
    zwlr_output_configuration_head_v1_set_mode(ch, e->modes[0].proxy);
    zwlr_output_configuration_v1_test(cfg);
    misc_pump(c, 12);
    int ok = c->alive && wl_display_get_error(c->display) == 0 &&
        res.succeeded == 1 && res.failed == 0;
    zwlr_output_configuration_v1_destroy(cfg);
    return ok;
}

int32_t wmwl_misc_test_output_enumeration(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == '\0') return 0;
    MiscClient a, b, c;
    OmEnumState ea, eb, ec;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    memset(&c, 0, sizeof c);
    om_enum_init(&ea);
    om_enum_init(&eb);
    om_enum_init(&ec);
    int first_ok = om_enum_open_and_bind(h, handle, &a, &ea);
    int second_ok = 0;
    int live_ok = 0;
    int third_ok = 0;

    if (first_ok) {
        /* A second manager binding while the first stays connected must
         * enumerate its own ordered resource set without disturbing A. */
        second_ok = om_enum_open_and_bind(h, handle, &b, &eb);
        if (second_ok) {
            /* Dropping A runs the mode/head destroy callbacks across the head
             * list; B's mode mapping must still resolve and remain intact. */
            misc_close(&a);
            live_ok = om_enum_config_test(&b, &eb);
        }
    }
    if (b.display != NULL) misc_close(&b);
    if (a.display != NULL) misc_close(&a);
    if (second_ok && live_ok) {
        /* A fresh bind after all prior clients are gone re-enumerates. */
        third_ok = om_enum_open_and_bind(h, handle, &c, &ec);
    }
    if (c.display != NULL) misc_close(&c);
    if (!(first_ok && second_ok && live_ok && third_ok)) {
        fprintf(stderr,
                "misc-out enum first=%d second=%d live=%d third=%d "
                "modes=%d/%d/%d ids_inc=%d/%d/%d cur=%d/%d/%d\n",
                first_ok, second_ok, live_ok, third_ok,
                ea.mode_count, eb.mode_count, ec.mode_count,
                ea.ids_increasing, eb.ids_increasing, ec.ids_increasing,
                ea.current_index, eb.current_index, ec.current_index);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Bar overlay runtime policy                                                 */
/* ------------------------------------------------------------------------- */

static int misc_pixel_is(const WmwlBar *b, int32_t x, int32_t y, uint32_t argb) {
    if (b == NULL || b->pixels == NULL || x < 0 || y < 0 || x >= b->w || y >= b->h)
        return 0;
    return b->pixels[(size_t)y * (size_t)b->w + (size_t)x] == argb;
}

int32_t wmwl_misc_test_bar_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    int stage = 0;
    uint32_t ids[32];
    int made = 0;
    uint32_t bar = wmwl_create_bar(handle, 0, 0, 8, 4);
    if (bar == 0u) return 0;
    WmwlBar *b = bar_by_id(h, bar);
    if (b == NULL) return 0;

    stage = 1;
    if (!wmwl_draw_begin(handle, bar, 8, 4)) goto fail;
    if (!wmwl_draw_rect(handle, 0, 0, 8, 4, 0xFF102030u)) goto fail;
    if (!misc_pixel_is(b, 0, 0, 0xFF102030u) || !misc_pixel_is(b, 7, 3, 0xFF102030u))
        goto fail;

    stage = 2;
    if (!wmwl_draw_rect(handle, 2, 1, 4, 2, 0x80FF0000u)) goto fail;
    /* 0x80 alpha over 0xFF102030 -> 0xFF870F17 by the integer blend. */
    if (!misc_pixel_is(b, 2, 1, 0xFF870F17u) || !misc_pixel_is(b, 5, 2, 0xFF870F17u))
        goto fail;
    if (!misc_pixel_is(b, 0, 0, 0xFF102030u) || !misc_pixel_is(b, 1, 1, 0xFF102030u) ||
        !misc_pixel_is(b, 6, 1, 0xFF102030u) || !misc_pixel_is(b, 2, 3, 0xFF102030u))
        goto fail;

    stage = 3;
    if (!wmwl_draw_rect(handle, 0, 0, 8, 4, 0x00FFFFFFu)) goto fail;
    if (!misc_pixel_is(b, 2, 1, 0xFF870F17u)) goto fail;
    if (!wmwl_draw_rect(handle, -2, -2, 100, 100, 0xFF00FF00u)) goto fail;
    if (!misc_pixel_is(b, 0, 0, 0xFF00FF00u) || !misc_pixel_is(b, 7, 3, 0xFF00FF00u))
        goto fail;

    stage = 4;
    static const uint8_t rgba[16] = {
        255, 0, 0, 255,     /* TL opaque red */
        0, 255, 0, 128,     /* TR half green */
        0, 0, 255, 0,       /* BL transparent */
        255, 255, 255, 255, /* BR opaque white */
    };
    if (!wmwl_draw_rect(handle, 0, 0, 8, 4, 0xFF000000u)) goto fail;
    if (wmwl_draw_image(handle, rgba, 15, 1, 1, 2, 2) != 0) goto fail;
    if (!misc_pixel_is(b, 1, 1, 0xFF000000u)) goto fail;
    if (wmwl_draw_image(handle, rgba, 16, 0, 0, 0, 2) != 0) goto fail;
    if (!wmwl_draw_image(handle, rgba, 16, 1, 1, 2, 2)) goto fail;
    if (!misc_pixel_is(b, 1, 1, 0xFFFF0000u) ||
        !misc_pixel_is(b, 2, 1, 0xFF008000u) ||
        !misc_pixel_is(b, 1, 2, 0xFF000000u) ||
        !misc_pixel_is(b, 2, 2, 0xFFFFFFFFu)) goto fail;
    if (!wmwl_draw_image(handle, rgba, 16, 100, 100, 2, 2)) goto fail;
    if (!wmwl_draw_rect(handle, 0, 0, 8, 4, 0xFF000000u)) goto fail;
    if (!wmwl_draw_image(handle, rgba, 16, -1, -1, 2, 2)) goto fail;
    if (!misc_pixel_is(b, 0, 0, 0xFFFFFFFFu) ||
        !misc_pixel_is(b, 1, 0, 0xFF000000u) ||
        !misc_pixel_is(b, 0, 1, 0xFF000000u)) goto fail;

    stage = 5;
    b->tex_valid = 1;
    if (!wmwl_draw_present(handle, bar)) goto fail;
    if (b->tex_valid != 0 || h->draw_bar != NULL) goto fail;

    /* Draw sizing/mapping transitions. */
    stage = 6;
    uint32_t pv = wmwl_create_bar(handle, 0, 0, 1, 1);
    if (pv == 0u) goto fail;
    WmwlBar *pb = bar_by_id(h, pv);
    if (pb == NULL) goto fail;
    if (!wmwl_unmap(handle, pv)) goto fail;
    if (pb->mapped != 0 || pb->w != 0 || pb->h != 0) goto fail;
    if (!wmwl_configure(handle, pv, 2, 3, 16, 4)) goto fail;
    if (pb->x != 2 || pb->y != 3 || pb->want_w != 16 || pb->want_h != 4 ||
        pb->w != 0 || pb->h != 0) goto fail;
    if (!wmwl_draw_begin(handle, pv, 16, 4)) goto fail;
    if (pb->w != 0 || pb->h != 0 || pb->want_w != 16 || pb->want_h != 4 ||
        pb->buf_w != 16 || pb->buf_h != 4 || pb->pixels == NULL) goto fail;
    if (!wmwl_map(handle, pv)) goto fail;
    if (pb->mapped != 1 || pb->w != 16 || pb->h != 4) goto fail;
    if (!wmwl_draw_begin(handle, pv, 0, 2)) goto fail;
    if (pb->w != 16 || pb->h != 2 || pb->want_w != 16 || pb->want_h != 2 ||
        pb->buf_w != 16 || pb->buf_h != 4) goto fail;
    if (!wmwl_draw_begin(handle, pv, 20, 6)) goto fail;
    if (pb->w != 20 || pb->h != 6 || pb->buf_w != 20 || pb->buf_h != 6 ||
        pb->pixels == NULL) goto fail;
    if (!wmwl_kill(handle, pv)) goto fail;
    if (pb->dead != 1 || pb->mapped != 0 || pb->w != 0 || pb->h != 0 ||
        pb->pixels != NULL || pb->tex_valid != 0) goto fail;

    /* Fill the fixed table; the next creation fails, and a killed slot is
     * reused without growing bar_count. */
    stage = 7;
    while (made < 32) {
        uint32_t id = wmwl_create_bar(handle, 0, 0, 1, 1);
        if (id == 0u) break;
        ids[made++] = id;
    }
    if (made == 0 || h->bar_count != WM_MAX_BARS) goto fail;
    uint32_t overflow = wmwl_create_bar(handle, 0, 0, 1, 1);
    if (overflow != 0u) goto fail;
    int before_count = h->bar_count;
    if (!wmwl_kill(handle, ids[0])) goto fail;
    uint32_t reused = wmwl_create_bar(handle, 0, 0, 2, 2);
    if (reused == 0u || h->bar_count != before_count) goto fail;
    return 1;
fail:
    fprintf(stderr, "instantwm[misc-test]: bar policy failed at stage %d\n", stage);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Compatibility protocol globals                                             */
/* ------------------------------------------------------------------------- */

typedef struct MiscDec {
    int count;
    uint32_t mode;
} MiscDec;
static void misc_dec_configure(void *data, void *proxy, uint32_t mode) {
    (void)proxy;
    MiscDec *d = data;
    d->count++;
    d->mode = mode;
}
static const struct {
    void (*configure)(void *data, void *proxy, uint32_t mode);
} misc_dec_listener_struct = { misc_dec_configure };

typedef struct MiscFrac {
    int count;
    uint32_t last;
} MiscFrac;
static void misc_frac_preferred(void *data, void *proxy, uint32_t scale) {
    (void)proxy;
    MiscFrac *f = data;
    f->count++;
    f->last = scale;
}
static const struct {
    void (*preferred_scale)(void *data, void *proxy, uint32_t scale);
} misc_frac_listener_struct = { misc_frac_preferred };

typedef struct MiscAct {
    int done;
    char token[80];
} MiscAct;
static void misc_act_done(void *data, void *proxy, const char *token) {
    (void)proxy;
    MiscAct *a = data;
    a->done++;
    if (token != NULL) snprintf(a->token, sizeof a->token, "%s", token);
}
static const struct {
    void (*done)(void *data, void *proxy, const char *token);
} misc_act_listener_struct = { misc_act_done };

static uint32_t misc_expected_preferred(const WmwlHost *h) {
    if (h->scale_milli > 0) {
        return (uint32_t)(((uint64_t)h->scale_milli * 120u + 500u) / 1000u);
    }
    int32_t s = h->scale > 0 ? h->scale : 1;
    return (uint32_t)s * 120u;
}

int32_t wmwl_misc_test_compat_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == '\0') return 0;
    int orig_enabled = h->output_enabled;
    int32_t orig_w = h->width, orig_h = h->height;
    uint32_t orig_refresh = h->output_refresh;
    int32_t orig_x = h->output_x, orig_y = h->output_y;
    int32_t orig_transform = h->output_transform;
    int32_t orig_scale_milli = h->scale_milli;
    int32_t orig_scale_int = h->scale;
    int stage = 0;
    int ok = 0;
    MiscClient c;

    if (!misc_open(h, handle, &c)) return 0;
    if (c.compositor == NULL || c.xdg == NULL || c.seat == NULL ||
        c.decoration == NULL || c.cursor_shape == NULL || c.fractional == NULL ||
        c.activation == NULL) {
        goto out;
    }

    /* xdg-decoration honors requests and defaults to WM borders. Wait until after
     * object creation (matching wlroots and avoiding pre-initial-configure
     * client fallback races such as SDL 2.32 libdecor). */
    stage = 1;
    {
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, surf);
        struct xdg_toplevel *top = xdg_surface_get_toplevel(xs);
        struct wl_proxy *dec = wl_proxy_marshal_flags(
            c.decoration, 1, &zxdg_toplevel_decoration_v1_interface,
            wl_proxy_get_version(c.decoration), 0, NULL, top);
        MiscDec dec_st;
        memset(&dec_st, 0, sizeof dec_st);
        wl_proxy_add_listener(dec, (void (**)(void))&misc_dec_listener_struct, &dec_st);
        misc_pump(&c, 6);
        if (dec_st.count != 0) goto out;
        int before = dec_st.count;
        wl_proxy_marshal_flags(dec, 1, NULL, wl_proxy_get_version(dec), 0,
                               ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        misc_pump(&c, 6);
        if (dec_st.count <= before ||
            dec_st.mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE) goto out;
        before = dec_st.count;
        wl_proxy_marshal_flags(dec, 2, NULL, wl_proxy_get_version(dec), 0);
        misc_pump(&c, 6);
        if (dec_st.count <= before ||
            dec_st.mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE) goto out;
        xdg_toplevel_destroy(top);
        xdg_surface_destroy(xs);
        wl_surface_destroy(surf);
    }

    /* cursor-shape default table is applied when no hook is installed. */
    stage = 2;
    {
        struct wl_pointer *ptr = wl_seat_get_pointer(c.seat);
        struct wl_proxy *dev = wl_proxy_marshal_flags(
            c.cursor_shape, 1, &wp_cursor_shape_device_v1_interface,
            wl_proxy_get_version(c.cursor_shape), 0, NULL, ptr);
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        misc_pump(&c, 6);
        if (wl_list_empty(&h->pointer_resources) || wl_list_empty(&h->surfaces)) goto out;
        WmwlPtr *p = wl_container_of(h->pointer_resources.next, p, link);
        WmwlSurface *surface = wl_container_of(h->surfaces.next, surface, link);
        p->focused = surface;
        p->has_enter = 1;
        p->enter_serial = 17;
        wl_proxy_marshal_flags(dev, 1, NULL, wl_proxy_get_version(dev), 0,
                               17u, (uint32_t)WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
        misc_pump(&c, 6);
        if (h->app_cursor_shape != 3u || h->app_cursor_kind != 6u) goto out;
        wl_proxy_marshal_flags(dev, 1, NULL, wl_proxy_get_version(dev), 0, 17u, 999u);
        misc_pump(&c, 6);
        if (h->app_cursor_shape != 0u || h->app_cursor_kind != 0u) goto out;
        wl_proxy_marshal_flags(dev, 1, NULL, wl_proxy_get_version(dev), 0,
                               17u, (uint32_t)WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
        misc_pump(&c, 6);
        if (!h->app_cursor_kind) goto out;
        pointer_focus_update(h, 0);
        if (p->focused || h->app_cursor_kind || h->cursor_kind) goto out;
        /* A delayed request carrying the old enter serial cannot undo leave. */
        wl_proxy_marshal_flags(dev, 1, NULL, wl_proxy_get_version(dev), 0,
                               17u, (uint32_t)WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
        misc_pump(&c, 6);
        if (h->app_cursor_kind || h->cursor_kind) goto out;
        wl_surface_destroy(surf);
        wl_pointer_release(ptr);
    }

    /* fractional-scale preferred value tracks output scale. */
    stage = 3;
    {
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct wl_proxy *fs = wl_proxy_marshal_flags(
            c.fractional, 1, &wp_fractional_scale_v1_interface,
            wl_proxy_get_version(c.fractional), 0, NULL, surf);
        MiscFrac frac_st;
        memset(&frac_st, 0, sizeof frac_st);
        wl_proxy_add_listener(fs, (void (**)(void))&misc_frac_listener_struct, &frac_st);
        misc_pump(&c, 6);
        if (frac_st.count < 1 || frac_st.last != misc_expected_preferred(h)) goto out;
        int before = frac_st.count;
        if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 2))
            goto out;
        misc_pump(&c, 6);
        if (frac_st.count <= before || frac_st.last != 240u) goto out;
        wl_proxy_marshal_flags(fs, 0, NULL, wl_proxy_get_version(fs),
                               WL_MARSHAL_FLAG_DESTROY);
        wl_surface_destroy(surf);
    }

    /* activation token commit reserves a ring slot and emits done. */
    stage = 4;
    {
        struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
        struct wl_proxy *tok = wl_proxy_marshal_flags(
            c.activation, 1, &xdg_activation_token_v1_interface,
            wl_proxy_get_version(c.activation), 0, NULL);
        MiscAct act_st;
        memset(&act_st, 0, sizeof act_st);
        wl_proxy_add_listener(tok, (void (**)(void))&misc_act_listener_struct, &act_st);
        wl_proxy_marshal_flags(tok, 1, NULL, wl_proxy_get_version(tok), 0, "compat.test");
        wl_proxy_marshal_flags(tok, 2, NULL, wl_proxy_get_version(tok), 0, surf);
        wl_proxy_marshal_flags(tok, 3, NULL, wl_proxy_get_version(tok), 0);
        misc_pump(&c, 6);
        if (act_st.done != 1 || strncmp(act_st.token, "instantwm-", 10) != 0) goto out;
        int found = 0;
        for (int i = 0; i < WM_ACTIVATION_TOKENS; i++) {
            if (h->activation_tokens[i].valid &&
                strcmp(h->activation_tokens[i].token, act_st.token) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) goto out;
        wl_surface_destroy(surf);
    }
    ok = 1;
out:
    misc_close(&c);
    if (ok) {
        /* Restore output before the duplicate-object client test. */
        int32_t restore_scale = orig_scale_milli > 16 ? orig_scale_milli : orig_scale_int;
        (void)wmwl_apply_output_config(handle, orig_enabled ? 1 : 0, orig_w, orig_h,
                                       (int32_t)orig_refresh, orig_x, orig_y,
                                       orig_transform, restore_scale);
        /* Duplicate fractional-scale object is a protocol error. */
        stage = 5;
        MiscClient d;
        if (misc_open(h, handle, &d)) {
            if (d.compositor != NULL && d.fractional != NULL) {
                struct wl_surface *surf = wl_compositor_create_surface(d.compositor);
                (void)wl_proxy_marshal_flags(
                    d.fractional, 1, &wp_fractional_scale_v1_interface,
                    wl_proxy_get_version(d.fractional), 0, NULL, surf);
                (void)wl_proxy_marshal_flags(
                    d.fractional, 1, &wp_fractional_scale_v1_interface,
                    wl_proxy_get_version(d.fractional), 0, NULL, surf);
                if (!misc_expect_error(
                        &d, &wp_fractional_scale_manager_v1_interface,
                        WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS)) {
                    ok = 0;
                }
            } else {
                ok = 0;
            }
            misc_close(&d);
        } else {
            ok = 0;
        }
    }
    if (!ok) {
        fprintf(stderr, "instantwm[misc-test]: compat policy failed at stage %d\n", stage);
        return 0;
    }
    return 1;
}
