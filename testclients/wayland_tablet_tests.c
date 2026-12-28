/*
 * wayland_tablet_tests.c - native protocol regression clients for the
 * tablet-v2 state transitions in wayland_tablet.c and
 * backend/wayland/tablet/tablet_state.blood. Test-only; not linked into the WM.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "wayland-client.h"
#include "../instantwm/protocols/xdg-shell-client-protocol.h"
#include "../instantwm/protocols/tablet-v2-client-protocol.h"

#define TT_MAX_GLOBALS 128
#define TT_NAME_MAX 80
#define TT_MAX_OBJECTS 16

typedef struct TTTool TTTool;
typedef struct TTPad TTPad;
typedef struct TTClient TTClient;

typedef struct TTTablet {
    struct zwp_tablet_v2 *proxy;
    char name[128];
    char path[256];
    uint32_t vid, pid;
    uint32_t bustype, bustype_count;
    int done, removed;
} TTTablet;

struct TTTool {
    struct zwp_tablet_tool_v2 *proxy;
    uint32_t type;
    uint64_t serial, wacom;
    uint32_t caps;
    int done, removed;
    int proximity_in, proximity_out, down, up, motion, frame;
    uint32_t prox_serial;
    struct wl_surface *prox_surface;
    struct zwp_tablet_v2 *prox_tablet;
    wl_fixed_t motion_x, motion_y;
    int pressure, distance, tilt, rotation, slider, wheel;
    uint32_t pressure_value, distance_value;
    int button_press, button_release;
    uint32_t button_code, button_state;
};

struct TTPad {
    struct zwp_tablet_pad_v2 *proxy;
    char path[256];
    uint32_t buttons;
    int done, removed, group;
    int group_buttons, group_modes, group_done;
    int has_ring, has_strip, has_dial;
    int enter, leave, button;
    uint32_t button_state;
    struct wl_surface *enter_surface;
    int mode_switch;
    uint32_t mode;
    int ring_source, ring_angle, ring_stop, ring_frame;
    uint32_t ring_source_value;
    wl_fixed_t ring_angle_value;
    int strip_source, strip_position, strip_stop, strip_frame;
    uint32_t strip_source_value, strip_position_value;
    int dial_delta, dial_frame;
    int32_t dial_value120;
};

struct TTClient {
    WmwlHost *host;
    uint64_t handle;
    int alive;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *xdg;
    int seen_count;
    char seen_name[TT_MAX_GLOBALS][TT_NAME_MAX];
    uint32_t seen_id[TT_MAX_GLOBALS];
    uint32_t seen_version[TT_MAX_GLOBALS];
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    uint32_t win;
    int configured;
    struct zwp_tablet_manager_v2 *tm;
    struct zwp_tablet_seat_v2 *ts;
    int tablet_added, tool_added, pad_added;
    TTTablet tablets[TT_MAX_OBJECTS];
    TTTool tools[TT_MAX_OBJECTS];
    TTPad pads[TT_MAX_OBJECTS];
};

static int tt_pump(TTClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(h);
        if (wl_display_dispatch_pending(c->display) < 0) { c->alive = 0; return 0; }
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

static void tt_close(TTClient *c) {
    if (c == NULL || c->display == NULL) return;
    wl_display_flush(c->display);
    wl_display_disconnect(c->display);
    c->display = NULL;
    for (int i = 0; i < 4; i++) host_pump_events(c->host);
}

static void tt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    TTClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < TT_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], TT_NAME_MAX, "%s", iface);
        c->seen_id[c->seen_count] = name;
        c->seen_version[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   version < 9u ? version : 9u);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
    }
}

static void tt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener tt_registry_listener = {
    .global = tt_registry_global,
    .global_remove = tt_registry_remove,
};

static int tt_open(TTClient *c, WmwlHost *h, uint64_t handle) {
    memset(c, 0, sizeof *c);
    if (h == NULL || h->socket[0] == 0) return 0;
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) return 0;
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) { wl_display_disconnect(c->display); c->display = NULL; return 0; }
    wl_registry_add_listener(c->registry, &tt_registry_listener, c);
    return tt_pump(c, 6);
}

static void *tt_bind(TTClient *c, const char *iface_name,
                     const struct wl_interface *iface, uint32_t max_version) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], iface_name) != 0) continue;
        uint32_t v = c->seen_version[i];
        if (v > max_version) v = max_version;
        return wl_registry_bind(c->registry, c->seen_id[i], iface, v);
    }
    return NULL;
}

static void *tt_shm_create(TTClient *c, int32_t w, int32_t ht) {
    if (c->shm == NULL) return NULL;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)ht;
    int fd = memfd_create("instantwm-tablet-test", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return NULL; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    memset(data, 0x80, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, ht, (int32_t)stride,
                                                      WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    munmap(data, size);
    close(fd);
    return buf;
}

static void tt_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    xdg_surface_ack_configure(xs, serial);
    ((TTClient *)data)->configured = 1;
}
static const struct xdg_surface_listener tt_xs_listener = { .configure = tt_xs_configure };
static void tt_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t ht,
                            struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)ht; (void)states;
}
static void tt_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void tt_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t ht) {
    (void)data; (void)tl; (void)w; (void)ht;
}
static void tt_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener tt_tl_listener = {
    .configure = tt_tl_configure, .close = tt_tl_close,
    .configure_bounds = tt_tl_bounds, .wm_capabilities = tt_tl_caps,
};

static int tt_map_toplevel(TTClient *c, int32_t x, int32_t y, int32_t w, int32_t ht) {
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    c->surface = wl_compositor_create_surface(c->compositor);
    if (c->surface == NULL) return 0;
    c->xdg_surface = xdg_wm_base_get_xdg_surface(c->xdg, c->surface);
    if (c->xdg_surface == NULL) return 0;
    xdg_surface_add_listener(c->xdg_surface, &tt_xs_listener, c);
    c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
    if (c->toplevel == NULL) return 0;
    xdg_toplevel_add_listener(c->toplevel, &tt_tl_listener, c);
    wl_surface_commit(c->surface);
    if (!tt_pump(c, 6)) return 0;
    WmwlEvent ev;
    int found = 0;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) {
            c->win = ev.win;
            found = 1;
            break;
        }
    }
    if (!found || c->win == 0u) return 0;
    if (!wmwl_configure(c->handle, c->win, x, y, w, ht)) return 0;
    if (!wmwl_map(c->handle, c->win)) return 0;
    if (!tt_pump(c, 6)) return 0;
    struct wl_buffer *buf = tt_shm_create(c, w, ht);
    if (buf != NULL) {
        wl_surface_attach(c->surface, buf, 0, 0);
        wl_surface_damage(c->surface, 0, 0, w, ht);
        wl_surface_commit(c->surface);
        if (!tt_pump(c, 4)) return 0;
    }
    return 1;
}

/* --- tablet listeners ---------------------------------------------------- */

static void tt_tablet_name(void *d, struct zwp_tablet_v2 *t, const char *name) {
    (void)t;
    if (name != NULL) snprintf(((TTTablet *)d)->name, sizeof ((TTTablet *)d)->name, "%s", name);
}
static void tt_tablet_id(void *d, struct zwp_tablet_v2 *t, uint32_t vid, uint32_t pid) {
    (void)t;
    TTTablet *tab = d;
    tab->vid = vid; tab->pid = pid;
}
static void tt_tablet_path(void *d, struct zwp_tablet_v2 *t, const char *path) {
    (void)t;
    if (path != NULL) snprintf(((TTTablet *)d)->path, sizeof ((TTTablet *)d)->path, "%s", path);
}
static void tt_tablet_done(void *d, struct zwp_tablet_v2 *t) {
    (void)t; ((TTTablet *)d)->done++;
}
static void tt_tablet_removed(void *d, struct zwp_tablet_v2 *t) {
    (void)t; ((TTTablet *)d)->removed++;
}
static void tt_tablet_bustype(void *d, struct zwp_tablet_v2 *t, uint32_t bustype) {
    (void)t;
    TTTablet *tab = d;
    tab->bustype = bustype;
    tab->bustype_count++;
}
static const struct zwp_tablet_v2_listener tt_tablet_listener = {
    .name = tt_tablet_name, .id = tt_tablet_id, .path = tt_tablet_path,
    .done = tt_tablet_done, .removed = tt_tablet_removed,
    .bustype = tt_tablet_bustype,
};

static void tt_tool_type(void *d, struct zwp_tablet_tool_v2 *t, uint32_t type) {
    (void)t; ((TTTool *)d)->type = type;
}
static void tt_tool_serial(void *d, struct zwp_tablet_tool_v2 *t, uint32_t hi, uint32_t lo) {
    (void)t; ((TTTool *)d)->serial = ((uint64_t)hi << 32) | lo;
}
static void tt_tool_wacom(void *d, struct zwp_tablet_tool_v2 *t, uint32_t hi, uint32_t lo) {
    (void)t; ((TTTool *)d)->wacom = ((uint64_t)hi << 32) | lo;
}
static void tt_tool_cap(void *d, struct zwp_tablet_tool_v2 *t, uint32_t cap) {
    (void)t;
    if (cap < 32u) ((TTTool *)d)->caps |= (1u << cap);
}
static void tt_tool_done(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((TTTool *)d)->done++;
}
static void tt_tool_removed(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((TTTool *)d)->removed++;
}
static void tt_tool_prox_in(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial,
                            struct zwp_tablet_v2 *tablet, struct wl_surface *surface) {
    (void)t;
    TTTool *tool = d;
    tool->proximity_in++;
    tool->prox_serial = serial;
    tool->prox_tablet = tablet;
    tool->prox_surface = surface;
}
static void tt_tool_prox_out(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((TTTool *)d)->proximity_out++;
}
static void tt_tool_down(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial) {
    (void)t; (void)serial; ((TTTool *)d)->down++;
}
static void tt_tool_up(void *d, struct zwp_tablet_tool_v2 *t) {
    (void)t; ((TTTool *)d)->up++;
}
static void tt_tool_motion(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t x, wl_fixed_t y) {
    (void)t;
    TTTool *tool = d;
    tool->motion++;
    tool->motion_x = x;
    tool->motion_y = y;
}
static void tt_tool_pressure(void *d, struct zwp_tablet_tool_v2 *t, uint32_t v) {
    (void)t;
    TTTool *tool = d;
    tool->pressure++;
    tool->pressure_value = v;
}
static void tt_tool_distance(void *d, struct zwp_tablet_tool_v2 *t, uint32_t v) {
    (void)t;
    TTTool *tool = d;
    tool->distance++;
    tool->distance_value = v;
}
static void tt_tool_tilt(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t x, wl_fixed_t y) {
    (void)t; (void)x; (void)y; ((TTTool *)d)->tilt++;
}
static void tt_tool_rotation(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t r) {
    (void)t; (void)r; ((TTTool *)d)->rotation++;
}
static void tt_tool_slider(void *d, struct zwp_tablet_tool_v2 *t, int32_t pos) {
    (void)t; (void)pos; ((TTTool *)d)->slider++;
}
static void tt_tool_wheel(void *d, struct zwp_tablet_tool_v2 *t, wl_fixed_t deg, int32_t clicks) {
    (void)t; (void)deg; (void)clicks; ((TTTool *)d)->wheel++;
}
static void tt_tool_button(void *d, struct zwp_tablet_tool_v2 *t, uint32_t serial,
                           uint32_t button, uint32_t state) {
    (void)t; (void)serial;
    TTTool *tool = d;
    if (state == ZWP_TABLET_TOOL_V2_BUTTON_STATE_PRESSED) tool->button_press++;
    else tool->button_release++;
    tool->button_code = button;
    tool->button_state = state;
}
static void tt_tool_frame(void *d, struct zwp_tablet_tool_v2 *t, uint32_t time) {
    (void)t; (void)time; ((TTTool *)d)->frame++;
}
static const struct zwp_tablet_tool_v2_listener tt_tool_listener = {
    .type = tt_tool_type, .hardware_serial = tt_tool_serial,
    .hardware_id_wacom = tt_tool_wacom, .capability = tt_tool_cap,
    .done = tt_tool_done, .removed = tt_tool_removed,
    .proximity_in = tt_tool_prox_in, .proximity_out = tt_tool_prox_out,
    .down = tt_tool_down, .up = tt_tool_up, .motion = tt_tool_motion,
    .pressure = tt_tool_pressure, .distance = tt_tool_distance,
    .tilt = tt_tool_tilt, .rotation = tt_tool_rotation, .slider = tt_tool_slider,
    .wheel = tt_tool_wheel, .button = tt_tool_button, .frame = tt_tool_frame,
};

static void tt_ring_source(void *d, struct zwp_tablet_pad_ring_v2 *r, uint32_t src) {
    (void)r;
    TTPad *pad = d;
    pad->ring_source++;
    pad->ring_source_value = src;
}
static void tt_ring_angle(void *d, struct zwp_tablet_pad_ring_v2 *r, wl_fixed_t deg) {
    (void)r;
    TTPad *pad = d;
    pad->ring_angle++;
    pad->ring_angle_value = deg;
}
static void tt_ring_stop(void *d, struct zwp_tablet_pad_ring_v2 *r) {
    (void)r; ((TTPad *)d)->ring_stop++;
}
static void tt_ring_frame(void *d, struct zwp_tablet_pad_ring_v2 *r, uint32_t time) {
    (void)r; (void)time; ((TTPad *)d)->ring_frame++;
}
static const struct zwp_tablet_pad_ring_v2_listener tt_ring_listener = {
    .source = tt_ring_source, .angle = tt_ring_angle,
    .stop = tt_ring_stop, .frame = tt_ring_frame,
};

static void tt_strip_source(void *d, struct zwp_tablet_pad_strip_v2 *s, uint32_t src) {
    (void)s;
    TTPad *pad = d;
    pad->strip_source++;
    pad->strip_source_value = src;
}
static void tt_strip_position(void *d, struct zwp_tablet_pad_strip_v2 *s, uint32_t pos) {
    (void)s;
    TTPad *pad = d;
    pad->strip_position++;
    pad->strip_position_value = pos;
}
static void tt_strip_stop(void *d, struct zwp_tablet_pad_strip_v2 *s) {
    (void)s; ((TTPad *)d)->strip_stop++;
}
static void tt_strip_frame(void *d, struct zwp_tablet_pad_strip_v2 *s, uint32_t time) {
    (void)s; (void)time; ((TTPad *)d)->strip_frame++;
}
static const struct zwp_tablet_pad_strip_v2_listener tt_strip_listener = {
    .source = tt_strip_source, .position = tt_strip_position,
    .stop = tt_strip_stop, .frame = tt_strip_frame,
};

static void tt_dial_delta(void *d, struct zwp_tablet_pad_dial_v2 *di, int32_t v120) {
    (void)di;
    TTPad *pad = d;
    pad->dial_delta++;
    pad->dial_value120 = v120;
}
static void tt_dial_frame(void *d, struct zwp_tablet_pad_dial_v2 *di, uint32_t time) {
    (void)di; (void)time; ((TTPad *)d)->dial_frame++;
}
static const struct zwp_tablet_pad_dial_v2_listener tt_dial_listener = {
    .delta = tt_dial_delta, .frame = tt_dial_frame,
};

static void tt_group_buttons(void *d, struct zwp_tablet_pad_group_v2 *g,
                             struct wl_array *buttons) {
    (void)g;
    TTPad *pad = d;
    pad->group_buttons = (buttons != NULL) ? (int)(buttons->size / sizeof(uint32_t)) : 0;
}
static void tt_group_ring(void *d, struct zwp_tablet_pad_group_v2 *g,
                          struct zwp_tablet_pad_ring_v2 *ring) {
    (void)g;
    TTPad *pad = d;
    pad->has_ring = 1;
    if (ring != NULL) zwp_tablet_pad_ring_v2_add_listener(ring, &tt_ring_listener, pad);
}
static void tt_group_strip(void *d, struct zwp_tablet_pad_group_v2 *g,
                           struct zwp_tablet_pad_strip_v2 *strip) {
    (void)g;
    TTPad *pad = d;
    pad->has_strip = 1;
    if (strip != NULL) zwp_tablet_pad_strip_v2_add_listener(strip, &tt_strip_listener, pad);
}
static void tt_group_modes(void *d, struct zwp_tablet_pad_group_v2 *g, uint32_t modes) {
    (void)g; ((TTPad *)d)->group_modes = (int)modes;
}
static void tt_group_done(void *d, struct zwp_tablet_pad_group_v2 *g) {
    (void)g; ((TTPad *)d)->group_done++;
}
static void tt_group_mode_switch(void *d, struct zwp_tablet_pad_group_v2 *g, uint32_t time,
                                 uint32_t serial, uint32_t mode) {
    (void)g; (void)time; (void)serial;
    TTPad *pad = d;
    pad->mode_switch++;
    pad->mode = mode;
}
static void tt_group_dial(void *d, struct zwp_tablet_pad_group_v2 *g,
                          struct zwp_tablet_pad_dial_v2 *dial) {
    (void)g;
    TTPad *pad = d;
    pad->has_dial = 1;
    if (dial != NULL) zwp_tablet_pad_dial_v2_add_listener(dial, &tt_dial_listener, pad);
}
static const struct zwp_tablet_pad_group_v2_listener tt_group_listener = {
    .buttons = tt_group_buttons, .ring = tt_group_ring, .strip = tt_group_strip,
    .modes = tt_group_modes, .done = tt_group_done,
    .mode_switch = tt_group_mode_switch, .dial = tt_group_dial,
};

static void tt_pad_group(void *d, struct zwp_tablet_pad_v2 *p,
                         struct zwp_tablet_pad_group_v2 *g) {
    (void)p;
    TTPad *pad = d;
    pad->group++;
    if (g != NULL) zwp_tablet_pad_group_v2_add_listener(g, &tt_group_listener, pad);
}
static void tt_pad_path(void *d, struct zwp_tablet_pad_v2 *p, const char *path) {
    (void)p;
    if (path != NULL) snprintf(((TTPad *)d)->path, sizeof ((TTPad *)d)->path, "%s", path);
}
static void tt_pad_buttons(void *d, struct zwp_tablet_pad_v2 *p, uint32_t buttons) {
    (void)p; ((TTPad *)d)->buttons = buttons;
}
static void tt_pad_done(void *d, struct zwp_tablet_pad_v2 *p) {
    (void)p; ((TTPad *)d)->done++;
}
static void tt_pad_button(void *d, struct zwp_tablet_pad_v2 *p, uint32_t time,
                          uint32_t button, uint32_t state) {
    (void)p; (void)time; (void)button;
    TTPad *pad = d;
    pad->button++;
    pad->button_state = state;
}
static void tt_pad_enter(void *d, struct zwp_tablet_pad_v2 *p, uint32_t serial,
                         struct zwp_tablet_v2 *tablet, struct wl_surface *s) {
    (void)p; (void)serial; (void)tablet;
    TTPad *pad = d;
    pad->enter++;
    pad->enter_surface = s;
}
static void tt_pad_leave(void *d, struct zwp_tablet_pad_v2 *p, uint32_t serial,
                         struct wl_surface *s) {
    (void)p; (void)serial; (void)s;
    ((TTPad *)d)->leave++;
}
static void tt_pad_removed(void *d, struct zwp_tablet_pad_v2 *p) {
    (void)p; ((TTPad *)d)->removed++;
}
static const struct zwp_tablet_pad_v2_listener tt_pad_listener = {
    .group = tt_pad_group, .path = tt_pad_path, .buttons = tt_pad_buttons,
    .done = tt_pad_done, .button = tt_pad_button, .enter = tt_pad_enter,
    .leave = tt_pad_leave, .removed = tt_pad_removed,
};

static void tt_seat_tablet_added(void *d, struct zwp_tablet_seat_v2 *s,
                                 struct zwp_tablet_v2 *id) {
    (void)s;
    TTClient *c = d;
    if (id == NULL) return;
    int idx = c->tablet_added;
    if (idx < TT_MAX_OBJECTS) {
        TTTablet *tab = &c->tablets[idx];
        memset(tab, 0, sizeof *tab);
        tab->proxy = id;
        zwp_tablet_v2_add_listener(id, &tt_tablet_listener, tab);
    }
    c->tablet_added++;
}
static void tt_seat_tool_added(void *d, struct zwp_tablet_seat_v2 *s,
                               struct zwp_tablet_tool_v2 *id) {
    (void)s;
    TTClient *c = d;
    if (id == NULL) return;
    int idx = c->tool_added;
    if (idx < TT_MAX_OBJECTS) {
        TTTool *tool = &c->tools[idx];
        memset(tool, 0, sizeof *tool);
        tool->proxy = id;
        zwp_tablet_tool_v2_add_listener(id, &tt_tool_listener, tool);
    }
    c->tool_added++;
}
static void tt_seat_pad_added(void *d, struct zwp_tablet_seat_v2 *s,
                              struct zwp_tablet_pad_v2 *id) {
    (void)s;
    TTClient *c = d;
    if (id == NULL) return;
    int idx = c->pad_added;
    if (idx < TT_MAX_OBJECTS) {
        TTPad *pad = &c->pads[idx];
        memset(pad, 0, sizeof *pad);
        pad->proxy = id;
        zwp_tablet_pad_v2_add_listener(id, &tt_pad_listener, pad);
    }
    c->pad_added++;
}
static const struct zwp_tablet_seat_v2_listener tt_seat_listener = {
    .tablet_added = tt_seat_tablet_added,
    .tool_added = tt_seat_tool_added,
    .pad_added = tt_seat_pad_added,
};

static struct zwp_tablet_seat_v2 *tt_get_seat(TTClient *c,
                                              struct zwp_tablet_manager_v2 *tm) {
    if (tm == NULL || c->seat == NULL) return NULL;
    struct zwp_tablet_seat_v2 *seat = zwp_tablet_manager_v2_get_tablet_seat(tm, c->seat);
    if (seat != NULL) zwp_tablet_seat_v2_add_listener(seat, &tt_seat_listener, c);
    if (c->ts == NULL) c->ts = seat;
    return seat;
}

static int tt_find_host_event(WmwlHost *h, uint32_t kind, WmwlEvent *out) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind == kind) {
            if (out != NULL) *out = ev;
            return 1;
        }
    }
    return 0;
}

/* --- 1. lifecycle, capacity, duplicate bindings and version gating ------- */

int32_t wmwl_test_tablet_lifecycle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    TTClient c1, c2, c3;
    memset(&c1, 0, sizeof c1);
    memset(&c2, 0, sizeof c2);
    memset(&c3, 0, sizeof c3);
    int32_t rc = 0;
    int stage = 0;
    if (!tt_open(&c1, h, handle)) return 0;
    if (!tt_open(&c2, h, handle)) { tt_close(&c1); return 0; }
    stage = 1;
    struct zwp_tablet_manager_v2 *tm1 = tt_bind(&c1, "zwp_tablet_manager_v2",
                                                &zwp_tablet_manager_v2_interface, 1u);
    struct zwp_tablet_manager_v2 *tm2 = tt_bind(&c2, "zwp_tablet_manager_v2",
                                                &zwp_tablet_manager_v2_interface, 2u);
    if (tm1 == NULL || tm2 == NULL || c1.seat == NULL || c2.seat == NULL)
        goto out;
    if (tt_get_seat(&c1, tm1) == NULL || tt_get_seat(&c2, tm2) == NULL) goto out;
    if (!tt_pump(&c1, 4) || !tt_pump(&c2, 4)) goto out;
    stage = 2;
    int ti = host_tablet_add(h, "TestPen", 0x056a, 0x1234, "/dev/test-tablet", 3);
    int oi = host_tablet_tool_add(h, 0x140, 0x1122334455667788ull, 0x802ull,
                                  (1u << 1) | (1u << 2));
    int pi = host_tablet_pad_add(h, "/dev/test-pad", 4, 1, 1, 1);
    if (ti < 0 || oi < 0 || pi < 0) goto out;
    if (!tt_pump(&c1, 8) || !tt_pump(&c2, 8)) goto out;
    stage = 3;
    /* v1 client: descriptor fields except bustype and no dial object. */
    TTTablet *t1 = &c1.tablets[0];
    TTTool *o1 = &c1.tools[0];
    TTPad *p1 = &c1.pads[0];
    if (c1.tablet_added != 1 || c1.tool_added != 1 || c1.pad_added != 1
        || t1->done != 1 || t1->removed != 0 || t1->bustype_count != 0
        || strcmp(t1->name, "TestPen") != 0 || t1->vid != 0x056a || t1->pid != 0x1234
        || strcmp(t1->path, "/dev/test-tablet") != 0
        || o1->done != 1 || o1->type != 0x140u
        || o1->serial != 0x1122334455667788ull || o1->wacom != 0x802ull
        || o1->caps != ((1u << 1) | (1u << 2))
        || p1->done != 1 || p1->group != 1 || p1->group_buttons != 4
        || p1->group_modes != 1 || p1->group_done != 1
        || strcmp(p1->path, "/dev/test-pad") != 0 || p1->buttons != 4u
        || !p1->has_ring || !p1->has_strip || p1->has_dial) {
        fprintf(stderr, "instantwm[tablet-test]: v1 lifecycle mismatch\n");
        goto out;
    }
    /* v2 client receives bustype and dial. */
    TTTablet *t2 = &c2.tablets[0];
    TTTool *o2 = &c2.tools[0];
    TTPad *p2 = &c2.pads[0];
    if (c2.tablet_added != 1 || c2.tool_added != 1 || c2.pad_added != 1
        || t2->done != 1 || t2->bustype != 3u || t2->bustype_count != 1
        || o2->done != 1 || p2->done != 1 || p2->group != 1
        || !p2->has_ring || !p2->has_strip || !p2->has_dial) {
        fprintf(stderr, "instantwm[tablet-test]: v2 lifecycle mismatch\n");
        goto out;
    }
    stage = 4;
    /* Repeated get_tablet_seat must not duplicate tool/pad/tablet objects. */
    if (tt_get_seat(&c2, tm2) == NULL) goto out;
    if (!tt_pump(&c2, 8)) goto out;
    if (c2.tablet_added != 1 || c2.tool_added != 1 || c2.pad_added != 1) {
        fprintf(stderr, "instantwm[tablet-test]: duplicate seat binding added=%d/%d/%d\n",
                c2.tablet_added, c2.tool_added, c2.pad_added);
        goto out;
    }
    stage = 5;
    /* Removal is idempotent and suppresses later events. */
    host_tablet_tool_remove(h, oi);
    host_tablet_tool_remove(h, oi);
    host_tablet_tool_pressure(h, oi, 100u);
    host_tablet_tool_frame(h, oi, 1000u);
    host_tablet_pad_remove(h, pi);
    host_tablet_pad_remove(h, pi);
    host_tablet_pad_button(h, pi, 1001u, 1u, 1);
    host_tablet_remove(h, ti);
    host_tablet_remove(h, ti);
    if (!tt_pump(&c1, 8) || !tt_pump(&c2, 8)) goto out;
    if (o1->removed != 1 || o2->removed != 1
        || p1->removed != 1 || p2->removed != 1
        || t1->removed != 1 || t2->removed != 1
        || o1->pressure != 0 || p1->button != 0) {
        fprintf(stderr, "instantwm[tablet-test]: remove lifecycle mismatch o=%d/%d p=%d/%d t=%d/%d\n",
                o1->removed, o2->removed, p1->removed, p2->removed,
                t1->removed, t2->removed);
        goto out;
    }
    stage = 6;
    /* A late seat sees no removed devices. */
    if (!tt_open(&c3, h, handle)) goto out;
    struct zwp_tablet_manager_v2 *tm3 = tt_bind(&c3, "zwp_tablet_manager_v2",
                                                &zwp_tablet_manager_v2_interface, 2u);
    if (tm3 == NULL || tt_get_seat(&c3, tm3) == NULL) goto out;
    if (!tt_pump(&c3, 6)) goto out;
    if (c3.tablet_added != 0 || c3.tool_added != 0 || c3.pad_added != 0) {
        fprintf(stderr, "instantwm[tablet-test]: removed device re-announced\n");
        goto out;
    }
    tt_close(&c3);
    memset(&c3, 0, sizeof c3);
    stage = 7;
    /* Capacity: slots count removed objects too, matching the fixed arrays. */
    for (int i = 1; i < 4; i++) {
        if (host_tablet_add(h, "Extra", 0, 0, "", 0) < 0) goto out;
    }
    if (host_tablet_add(h, "Extra", 0, 0, "", 0) != -1) goto out;
    for (int i = 1; i < 8; i++) {
        if (host_tablet_tool_add(h, 0x140, 0, 0, 0) < 0) goto out;
    }
    if (host_tablet_tool_add(h, 0x140, 0, 0, 0) != -1) goto out;
    for (int i = 1; i < 4; i++) {
        if (host_tablet_pad_add(h, "pad", 0, 0, 0, 0) < 0) goto out;
    }
    if (host_tablet_pad_add(h, "pad", 0, 0, 0, 0) != -1) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[tablet-test]: lifecycle failed at stage %d\n", stage);
    if (c3.display != NULL) tt_close(&c3);
    tt_close(&c2);
    tt_close(&c1);
    return rc;
}

/* --- 2. proximity/focus, down/up, focus loss and stale tool resource ----- */

int32_t wmwl_test_tablet_proximity(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    TTClient a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    int32_t rc = 0;
    int stage = 0;
    if (!tt_open(&a, h, handle) || !tt_open(&b, h, handle)) goto out;
    if (!tt_map_toplevel(&a, 20, 20, 120, 100)
        || !tt_map_toplevel(&b, 160, 20, 120, 100)) goto out;
    stage = 1;
    struct zwp_tablet_manager_v2 *tma = tt_bind(&a, "zwp_tablet_manager_v2",
                                                &zwp_tablet_manager_v2_interface, 2u);
    struct zwp_tablet_manager_v2 *tmb = tt_bind(&b, "zwp_tablet_manager_v2",
                                                &zwp_tablet_manager_v2_interface, 2u);
    if (tma == NULL || tmb == NULL || tt_get_seat(&a, tma) == NULL
        || tt_get_seat(&b, tmb) == NULL) goto out;
    if (!tt_pump(&a, 4) || !tt_pump(&b, 4)) goto out;
    int ti = host_tablet_add(h, "Pen", 1, 2, "test", 3);
    int oi = host_tablet_tool_add(h, 0x140, 0x55ull, 0x802ull, (1u << 1) | (1u << 2));
    if (ti < 0 || oi < 0) goto out;
    if (!tt_pump(&a, 8) || !tt_pump(&b, 8)) goto out;
    if (a.tool_added != 1 || b.tool_added != 1) goto out;
    TTTool *ta = &a.tools[0];
    TTTool *tb = &b.tools[0];
    stage = 2;
    host_tablet_tool_proximity_in(h, oi, ti, 60.0, 60.0, 1000u);
    if (!tt_pump(&a, 8) || !tt_pump(&b, 8)) goto out;
    if (ta->proximity_in != 1 || ta->prox_surface != a.surface
        || ta->prox_tablet == NULL || ta->motion < 1 || tb->proximity_in != 0
        || wl_fixed_to_int(ta->motion_x) != 40 || wl_fixed_to_int(ta->motion_y) != 40) {
        fprintf(stderr, "instantwm[tablet-test]: proximity begin mismatch\n");
        goto out;
    }
    stage = 3;
    host_tablet_tool_pressure(h, oi, 500u);
    host_tablet_tool_button(h, oi, 0x14au, 1);
    host_tablet_tool_button(h, oi, 0x14au, 0);
    host_tablet_tool_frame(h, oi, 1010u);
    if (!tt_pump(&a, 8) || !tt_pump(&b, 8)) goto out;
    if (ta->pressure != 1 || ta->pressure_value != 500u
        || ta->button_press != 1 || ta->button_release != 1
        || ta->button_code != 0x14au || ta->frame != 1
        || tb->pressure != 0 || tb->button_press != 0 || tb->frame != 0) {
        fprintf(stderr, "instantwm[tablet-test]: tool event focus mismatch\n");
        goto out;
    }
    stage = 4;
    host_tablet_tool_down(h, oi, 1020u);
    WmwlEvent ev;
    if (!tt_find_host_event(h, WM_EVENT_CLIENT_MESSAGE, &ev)
        || ev.win != a.win || ev.data[0] != 2) {
        fprintf(stderr, "instantwm[tablet-test]: down active window event missing\n");
        goto out;
    }
    host_tablet_tool_up(h, oi, 1030u);
    if (!tt_pump(&a, 6) || !tt_pump(&b, 6)) goto out;
    if (ta->down != 1 || ta->up != 1) goto out;
    stage = 5;
    int a_motion_before = ta->motion;
    host_tablet_tool_motion(h, oi, 1040u, 200.0, 60.0);
    if (!tt_pump(&a, 8) || !tt_pump(&b, 8)) goto out;
    if (ta->proximity_out != 1 || ta->motion != a_motion_before
        || tb->proximity_in != 1 || tb->prox_surface != b.surface
        || tb->motion < 1) {
        fprintf(stderr, "instantwm[tablet-test]: focus switch mismatch\n");
        goto out;
    }
    stage = 6;
    /* Focus loss: destroying B's surface sends proximity_out while alive
     * and clears focus before further pressure/frame/up events. */
    xdg_toplevel_destroy(b.toplevel);
    xdg_surface_destroy(b.xdg_surface);
    wl_surface_destroy(b.surface);
    b.toplevel = NULL; b.xdg_surface = NULL; b.surface = NULL;
    if (!tt_pump(&b, 8)) goto out;
    if (tb->proximity_out != 1) {
        fprintf(stderr, "instantwm[tablet-test]: focus loss did not emit prox_out\n");
        goto out;
    }
    int b_pressure = tb->pressure, b_frame = tb->frame, b_up = tb->up;
    host_tablet_tool_pressure(h, oi, 100u);
    host_tablet_tool_frame(h, oi, 1050u);
    host_tablet_tool_up(h, oi, 1051u);
    if (!tt_pump(&b, 6)) goto out;
    if (tb->pressure != b_pressure || tb->frame != b_frame || tb->up != b_up) {
        fprintf(stderr, "instantwm[tablet-test]: stale focus events after loss\n");
        goto out;
    }
    stage = 7;
    /* Motion without proximity does not deliver; explicit proximity begins
     * again on A. Pending outside any surface suppresses events and resumes
     * on the next motion over a surface. */
    int a_in = ta->proximity_in, a_out = ta->proximity_out;
    host_tablet_tool_motion(h, oi, 1060u, 60.0, 60.0);
    if (!tt_pump(&a, 6)) goto out;
    if (ta->proximity_in != a_in) goto out;
    host_tablet_tool_proximity_in(h, oi, ti, 60.0, 60.0, 1070u);
    if (!tt_pump(&a, 8)) goto out;
    if (ta->proximity_in != a_in + 1) goto out;
    a_out = ta->proximity_out;
    host_tablet_tool_proximity_in(h, oi, ti, 300.0, 220.0, 1080u);
    if (!tt_pump(&a, 6)) goto out;
    if (ta->proximity_out != a_out + 1) goto out;
    int a_pressure = ta->pressure, a_frame = ta->frame, a_up_now = ta->up;
    host_tablet_tool_pressure(h, oi, 200u);
    host_tablet_tool_frame(h, oi, 1081u);
    host_tablet_tool_up(h, oi, 1082u);
    if (!tt_pump(&a, 6)) goto out;
    if (ta->pressure != a_pressure || ta->frame != a_frame
        || ta->up != a_up_now) {
        fprintf(stderr, "instantwm[tablet-test]: pending events leaked\n");
        goto out;
    }
    int a_in_before = ta->proximity_in;
    host_tablet_tool_motion(h, oi, 1090u, 60.0, 60.0);
    if (!tt_pump(&a, 8)) goto out;
    if (ta->proximity_in != a_in_before + 1) goto out;
    host_tablet_tool_proximity_out(h, oi, 1095u);
    if (!tt_pump(&a, 6)) goto out;
    int a_in_after_out = ta->proximity_in;
    host_tablet_tool_motion(h, oi, 1096u, 60.0, 60.0);
    if (!tt_pump(&a, 6)) goto out;
    if (ta->proximity_in != a_in_after_out) goto out;
    stage = 8;
    /* Tool destroy while focused clears stale focus; re-adding a seat gives
     * a new tool object that must wait for a fresh proximity_in. */
    host_tablet_tool_proximity_in(h, oi, ti, 60.0, 60.0, 1100u);
    if (!tt_pump(&a, 8)) goto out;
    int a_tool_old_in = ta->proximity_in;
    if (a_tool_old_in < 1 || ta->prox_surface != a.surface) goto out;
    zwp_tablet_tool_v2_destroy(ta->proxy);
    ta->proxy = NULL;
    if (!tt_pump(&a, 6)) goto out;
    int a_pressure2 = ta->pressure;
    host_tablet_tool_pressure(h, oi, 333u);
    host_tablet_tool_frame(h, oi, 1110u);
    if (!tt_pump(&a, 6)) goto out;
    if (ta->pressure != a_pressure2) goto out;
    if (tt_get_seat(&a, tma) == NULL) goto out;
    if (!tt_pump(&a, 8)) goto out;
    if (a.tool_added < 2) goto out;
    TTTool *ta2 = &a.tools[1];
    if (ta2->done != 1 || ta2->proximity_in != 0) goto out;
    int a_motion_before2 = ta2->motion;
    host_tablet_tool_motion(h, oi, 1120u, 60.0, 60.0);
    if (!tt_pump(&a, 6)) goto out;
    if (ta2->motion != a_motion_before2 || ta2->proximity_in != 0) {
        fprintf(stderr, "instantwm[tablet-test]: stale motion after tool re-add\n");
        goto out;
    }
    host_tablet_tool_proximity_in(h, oi, ti, 60.0, 60.0, 1130u);
    if (!tt_pump(&a, 8)) goto out;
    if (ta2->proximity_in != 1 || ta2->prox_surface != a.surface) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[tablet-test]: proximity failed at stage %d\n", stage);
    tt_close(&b);
    tt_close(&a);
    return rc;
}

/* --- 3. pad events, duplicate sources, dial gating and focus loss -------- */

int32_t wmwl_test_tablet_pad(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    TTClient c;
    memset(&c, 0, sizeof c);
    int32_t rc = 0;
    int stage = 0;
    if (!tt_open(&c, h, handle)) goto out;
    if (!tt_map_toplevel(&c, 20, 20, 160, 140)) goto out;
    if (!wmwl_focus(handle, c.win)) goto out;
    struct zwp_tablet_manager_v2 *tm = tt_bind(&c, "zwp_tablet_manager_v2",
                                               &zwp_tablet_manager_v2_interface, 2u);
    if (tm == NULL || tt_get_seat(&c, tm) == NULL) goto out;
    if (!tt_pump(&c, 4)) goto out;
    int ti = host_tablet_add(h, "PadPen", 1, 2, "t", 3);
    int pi = host_tablet_pad_add(h, "/dev/pad", 4u, 1, 1, 1);
    if (ti < 0 || pi < 0) goto out;
    if (!tt_pump(&c, 8)) goto out;
    TTPad *pad = &c.pads[0];
    if (c.pad_added != 1 || pad->done != 1 || pad->group != 1
        || pad->group_buttons != 4 || pad->group_modes != 1 || pad->group_done != 1
        || !pad->has_ring || !pad->has_strip || !pad->has_dial
        || pad->buttons != 4u || strcmp(pad->path, "/dev/pad") != 0) {
        fprintf(stderr, "instantwm[tablet-test]: pad descriptor mismatch\n");
        goto out;
    }
    stage = 1;
    host_tablet_pad_enter(h, pi, 2000u);
    if (!tt_pump(&c, 4)) goto out;
    if (pad->enter != 1 || pad->enter_surface != c.surface) goto out;
    host_tablet_pad_button(h, pi, 2001u, 1u, 1);
    host_tablet_pad_button(h, pi, 2002u, 1u, 0);
    host_tablet_pad_mode(h, pi, 2003u, 1u);
    if (!tt_pump(&c, 6)) goto out;
    if (pad->button != 2 || pad->button_state != 0u
        || pad->mode_switch != 1 || pad->mode != 1u) {
        fprintf(stderr, "instantwm[tablet-test]: pad button/mode mismatch\n");
        goto out;
    }
    stage = 2;
    /* Ring duplicate source suppression and stop gating. */
    host_tablet_pad_ring_source(h, pi, 1u);
    host_tablet_pad_ring_source(h, pi, 1u);
    host_tablet_pad_ring_angle(h, pi, wl_fixed_from_int(120));
    host_tablet_pad_ring_frame(h, pi, 2004u);
    if (!tt_pump(&c, 6)) goto out;
    if (pad->ring_source != 1 || pad->ring_source_value != 1u
        || pad->ring_angle != 1 || wl_fixed_to_int(pad->ring_angle_value) != 120
        || pad->ring_frame != 1) {
        fprintf(stderr, "instantwm[tablet-test]: ring duplicate source mismatch src=%d\n",
                pad->ring_source);
        goto out;
    }
    host_tablet_pad_ring_stop(h, pi);
    host_tablet_pad_ring_stop(h, pi);
    if (!tt_pump(&c, 4)) goto out;
    if (pad->ring_stop != 1) goto out;
    host_tablet_pad_ring_source(h, pi, 1u);
    if (!tt_pump(&c, 4)) goto out;
    if (pad->ring_source != 2) goto out;
    stage = 3;
    host_tablet_pad_strip_source(h, pi, 1u);
    host_tablet_pad_strip_source(h, pi, 1u);
    host_tablet_pad_strip_position(h, pi, 12345u);
    host_tablet_pad_strip_frame(h, pi, 2005u);
    if (!tt_pump(&c, 6)) goto out;
    if (pad->strip_source != 1 || pad->strip_source_value != 1u
        || pad->strip_position != 1 || pad->strip_position_value != 12345u
        || pad->strip_frame != 1) {
        fprintf(stderr, "instantwm[tablet-test]: strip mismatch\n");
        goto out;
    }
    host_tablet_pad_strip_stop(h, pi);
    host_tablet_pad_strip_stop(h, pi);
    if (!tt_pump(&c, 4)) goto out;
    if (pad->strip_stop != 1) goto out;
    stage = 4;
    /* Dial zero delta is invalid and suppressed; nonzero deltas/frames connect. */
    host_tablet_pad_dial_delta(h, pi, 0);
    host_tablet_pad_dial_frame(h, pi, 2006u);
    if (!tt_pump(&c, 4)) goto out;
    if (pad->dial_delta != 0 || pad->dial_frame != 1) {
        fprintf(stderr, "instantwm[tablet-test]: dial zero mismatch d=%d f=%d\n",
                pad->dial_delta, pad->dial_frame);
        goto out;
    }
    host_tablet_pad_dial_delta(h, pi, -120);
    host_tablet_pad_dial_delta(h, pi, 120);
    host_tablet_pad_dial_frame(h, pi, 2007u);
    if (!tt_pump(&c, 6)) goto out;
    if (pad->dial_delta != 2 || pad->dial_value120 != 120 || pad->dial_frame != 2) goto out;
    stage = 5;
    host_tablet_pad_leave(h, pi, 2008u);
    host_tablet_pad_leave(h, pi, 2009u);
    if (!tt_pump(&c, 4)) goto out;
    if (pad->leave != 1) goto out;
    host_tablet_pad_enter(h, pi, 2010u);
    if (!tt_pump(&c, 4)) goto out;
    if (pad->enter != 2) goto out;
    /* Focus loss through surface destroy emits leave while surface live. */
    xdg_toplevel_destroy(c.toplevel);
    xdg_surface_destroy(c.xdg_surface);
    wl_surface_destroy(c.surface);
    c.toplevel = NULL; c.xdg_surface = NULL; c.surface = NULL;
    if (!tt_pump(&c, 8)) goto out;
    if (pad->leave != 2) {
        fprintf(stderr, "instantwm[tablet-test]: pad focus loss leave=%d\n", pad->leave);
        goto out;
    }
    host_tablet_pad_leave(h, pi, 2011u);
    if (!tt_pump(&c, 4)) goto out;
    if (pad->leave != 2) goto out;
    stage = 6;
    /* Pad removal broadcasts once and suppresses later events. */
    host_tablet_pad_remove(h, pi);
    host_tablet_pad_remove(h, pi);
    int entered = pad->enter;
    host_tablet_pad_button(h, pi, 2012u, 2u, 1);
    host_tablet_pad_ring_source(h, pi, 1u);
    host_tablet_pad_dial_delta(h, pi, 120);
    host_tablet_pad_enter(h, pi, 2013u);
    if (!tt_pump(&c, 6)) goto out;
    if (pad->removed != 1 || pad->button != 2 || pad->ring_source != 2
        || pad->dial_delta != 2 || pad->enter != entered) {
        fprintf(stderr, "instantwm[tablet-test]: removed pad leaked events\n");
        goto out;
    }
    stage = 7;
    for (int i = 1; i < 4; i++) {
        if (host_tablet_pad_add(h, "pad", 0, 0, 0, 0) < 0) goto out;
    }
    if (host_tablet_pad_add(h, "pad", 0, 0, 0, 0) != -1) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[tablet-test]: pad failed at stage %d\n", stage);
    tt_close(&c);
    return rc;
}

/* --- 4. cursor request gating and protocol role errors ------------------- */

static int tt_expect_protocol_error(TTClient *c, const struct wl_interface *want_iface,
                                    uint32_t want_code) {
    if (c->alive) return 0;
    if (wl_display_get_error(c->display) != EPROTO) return 0;
    const struct wl_interface *iface = NULL;
    uint32_t id = 0;
    uint32_t code = wl_display_get_protocol_error(c->display, &iface, &id);
    return iface == want_iface && code == want_code;
}

int32_t wmwl_test_tablet_cursor(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    int32_t rc = 0;
    int stage = 0;
    /* Phase 1: wrong serial is ignored (surface may take xdg role). */
    TTClient c;
    memset(&c, 0, sizeof c);
    if (!tt_open(&c, h, handle) || !tt_map_toplevel(&c, 20, 20, 160, 140)) goto out;
    struct zwp_tablet_manager_v2 *tm = tt_bind(&c, "zwp_tablet_manager_v2",
                                               &zwp_tablet_manager_v2_interface, 2u);
    if (tm == NULL || tt_get_seat(&c, tm) == NULL) goto out;
    if (!tt_pump(&c, 4)) goto out;
    int ti = host_tablet_add(h, "CurPen", 1, 2, "t", 3);
    int oi = host_tablet_tool_add(h, 0x140, 1ull, 1ull, 1u << 1);
    if (ti < 0 || oi < 0) goto out;
    if (!tt_pump(&c, 8)) goto out;
    if (c.tool_added != 1) goto out;
    host_tablet_tool_proximity_in(h, oi, ti, 60.0, 60.0, 3000u);
    if (!tt_pump(&c, 8)) goto out;
    TTTool *tool = &c.tools[0];
    if (tool->proximity_in != 1 || tool->prox_serial == 0u) goto out;
    stage = 1;
    struct wl_surface *cand = wl_compositor_create_surface(c.compositor);
    if (cand == NULL) goto out;
    zwp_tablet_tool_v2_set_cursor(tool->proxy, tool->prox_serial + 7u, cand, 1, 2);
    if (!tt_pump(&c, 4)) {
        fprintf(stderr, "instantwm[tablet-test]: wrong serial caused error\n");
        goto out;
    }
    struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c.xdg, cand);
    if (xs == NULL) goto out;
    /* If the wrong-serial request had assigned cursor role, xdg would error. */
    if (!tt_pump(&c, 4)) {
        fprintf(stderr, "instantwm[tablet-test]: wrong serial set cursor role\n");
        goto out;
    }
    xdg_surface_destroy(xs);
    wl_surface_destroy(cand);
    if (!tt_pump(&c, 4)) goto out;
    stage = 2;
    tt_close(&c);
    memset(&c, 0, sizeof c);
    stage = 3;
    /* Phase 2: cursor request on a toplevel surface raises role error. */
    TTClient b;
    memset(&b, 0, sizeof b);
    if (!tt_open(&b, h, handle) || !tt_map_toplevel(&b, 20, 20, 160, 140)) goto out_b;
    struct zwp_tablet_manager_v2 *tmb = tt_bind(&b, "zwp_tablet_manager_v2",
                                                &zwp_tablet_manager_v2_interface, 2u);
    if (tmb == NULL || tt_get_seat(&b, tmb) == NULL) goto out_b;
    if (!tt_pump(&b, 4)) goto out_b;
    host_tablet_tool_proximity_in(h, oi, ti, 60.0, 60.0, 3100u);
    if (!tt_pump(&b, 8)) goto out_b;
    if (b.tool_added != 1) goto out_b;
    TTTool *bt = &b.tools[0];
    if (bt->proximity_in != 1 || bt->prox_serial == 0u) goto out_b;
    zwp_tablet_tool_v2_set_cursor(bt->proxy, bt->prox_serial, b.surface, 0, 0);
    if (!tt_pump(&b, 8)) { /* pump returns 0 once protocol error disconnects */ }
    if (!tt_expect_protocol_error(&b, &zwp_tablet_tool_v2_interface,
                                  ZWP_TABLET_TOOL_V2_ERROR_ROLE)) {
        fprintf(stderr, "instantwm[tablet-test]: cursor role conflict error mismatch\n");
        goto out_b;
    }
    tt_close(&b);
    memset(&b, 0, sizeof b);
    stage = 4;
    /* Phase 3: valid cursor request assigns cursor role, so a later xdg role
     * request on that surface raises xdg role error. */
    TTClient d;
    memset(&d, 0, sizeof d);
    if (!tt_open(&d, h, handle) || !tt_map_toplevel(&d, 20, 20, 160, 140)) goto out_d;
    struct zwp_tablet_manager_v2 *tmd = tt_bind(&d, "zwp_tablet_manager_v2",
                                                &zwp_tablet_manager_v2_interface, 2u);
    if (tmd == NULL || tt_get_seat(&d, tmd) == NULL) goto out_d;
    if (!tt_pump(&d, 4)) goto out_d;
    host_tablet_tool_proximity_in(h, oi, ti, 60.0, 60.0, 3200u);
    if (!tt_pump(&d, 8)) goto out_d;
    if (d.tool_added != 1) goto out_d;
    TTTool *dt = &d.tools[0];
    if (dt->proximity_in != 1 || dt->prox_serial == 0u) goto out_d;
    struct wl_surface *cand2 = wl_compositor_create_surface(d.compositor);
    if (cand2 == NULL) goto out_d;
    zwp_tablet_tool_v2_set_cursor(dt->proxy, dt->prox_serial, cand2, 2, 3);
    if (!tt_pump(&d, 4)) goto out_d;
    (void)xdg_wm_base_get_xdg_surface(d.xdg, cand2);
    if (!tt_pump(&d, 8)) { /* expected protocol error */ }
    if (!tt_expect_protocol_error(&d, &xdg_wm_base_interface,
                                  XDG_WM_BASE_ERROR_ROLE)) {
        fprintf(stderr, "instantwm[tablet-test]: cursor surface took xdg role\n");
        goto out_d;
    }
    tt_close(&d);
    rc = 1;
    goto out;
out_d:
    tt_close(&d);
    goto out;
out_b:
    tt_close(&b);
out:
    if (rc != 1) fprintf(stderr, "instantwm[tablet-test]: cursor failed at stage %d\n", stage);
    if (c.display != NULL) tt_close(&c);
    return rc;
}
