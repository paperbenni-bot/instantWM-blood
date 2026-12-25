/*
 * wayland_tablet.c - zwp_tablet_manager_v2 server (tablet, tool, pad, group,
 * ring, strip, dial) plus optional binding of the parent compositor's tablet
 * manager and a host-injected device/event path for tests and DRM.
 *
 * A single global model holds up to a few tablets, tools and pads. Each bound
 * zwp_tablet_seat_v2 object receives tablet_added/tool_added/pad_added and a
 * per-client object tree; descriptors are sent in the protocol's initial
 * burst ending with done. Tool events are delivered to the client whose
 * surface currently has the tool in proximity, with surface-local coordinates
 * and the required frame events. Pad/ring/strip/dial events broadcast to the
 * bound pad object tree.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "tablet-v2-server-protocol.h"
#include "tablet-v2-client-protocol.h"

#define TABLET_MAX_DEVICES 4
#define TABLET_MAX_TOOLS 8
#define TABLET_MAX_PADS 4

typedef struct TabletResLink {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
    int idx;
} TabletResLink;

typedef struct TabletSeatRes {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
    uint32_t version;
} TabletSeatRes;

typedef struct TabletDevice {
    int used;
    int announced;
    int removed;
    int has_name, has_vid, has_path, has_bustype;
    char name[128];
    char path[256];
    uint32_t vid, pid, bustype;
    struct wl_list res;
} TabletDevice;

typedef struct TabletToolDev {
    int used;
    int announced;
    int removed;
    int has_type, has_serial, has_wacom;
    uint32_t type;
    uint64_t serial;
    uint64_t wacom_id;
    uint32_t caps_mask;
    int proximity;
    int proximity_pending;
    int tablet_idx;
    uint32_t focus_surface_id;
    struct wl_client *focus_client;
    double last_x, last_y;
    uint32_t last_time;
    struct wl_list res;
} TabletToolDev;

typedef struct TabletPadDev {
    int used;
    int announced;
    int removed;
    int has_path, has_buttons;
    char path[256];
    uint32_t buttons;
    int has_ring, has_strip, has_dial;
    uint32_t modes_count;
    uint32_t group_buttons[32];
    uint32_t group_button_count;
    int tablet_idx;
    uint32_t focus_surface_id;
    struct wl_client *focus_client;
    struct wl_list res;       /* zwp_tablet_pad_v2 */
    struct wl_list group_res; /* zwp_tablet_pad_group_v2 */
    struct wl_list ring_res;  /* zwp_tablet_pad_ring_v2 */
    struct wl_list strip_res; /* zwp_tablet_pad_strip_v2 */
    struct wl_list dial_res;  /* zwp_tablet_pad_dial_v2 */
} TabletPadDev;

typedef struct TabletState {
    WmwlHost *host;
    int ready;
    struct wl_list seats;
    TabletDevice tablets[TABLET_MAX_DEVICES];
    int tablet_count;
    TabletToolDev tools[TABLET_MAX_TOOLS];
    int tool_count;
    TabletPadDev pads[TABLET_MAX_PADS];
    int pad_count;
    /* parent compositor bridge */
    struct zwp_tablet_manager_v2 *parent_mgr;
    struct zwp_tablet_seat_v2 *parent_seat;
    uint32_t parent_version;
    struct zwp_tablet_v2 *parent_tablets[TABLET_MAX_DEVICES];
    int parent_tablet_idx[TABLET_MAX_DEVICES];
    struct zwp_tablet_tool_v2 *parent_tools[TABLET_MAX_TOOLS];
} TabletState;

static TabletState g_tablet;
static const struct zwp_tablet_v2_interface tablet_impl;
static const struct zwp_tablet_tool_v2_interface tool_impl;
static const struct zwp_tablet_pad_v2_interface pad_impl;
static const struct zwp_tablet_pad_group_v2_interface pad_group_impl;
static const struct zwp_tablet_pad_ring_v2_interface pad_ring_impl;
static const struct zwp_tablet_pad_strip_v2_interface pad_strip_impl;
static const struct zwp_tablet_pad_dial_v2_interface pad_dial_impl;

/* --- link/bookkeeping helpers -------------------------------------------- */

static void tablet_link_destroy(struct wl_resource *res) {
    TabletResLink *lk = wl_resource_get_user_data(res);
    if (lk == NULL) return;
    wl_list_remove(&lk->link);
    free(lk);
}

static void tablet_res_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void pad_feedback_req(struct wl_client *client, struct wl_resource *res,
                             uint32_t button, const char *description, uint32_t serial) {
    (void)client; (void)res; (void)button; (void)description; (void)serial;
}

static void ring_feedback_req(struct wl_client *client, struct wl_resource *res,
                              const char *description, uint32_t serial) {
    (void)client; (void)res; (void)description; (void)serial;
}

static void strip_feedback_req(struct wl_client *client, struct wl_resource *res,
                               const char *description, uint32_t serial) {
    (void)client; (void)res; (void)description; (void)serial;
}

static void dial_feedback_req(struct wl_client *client, struct wl_resource *res,
                              const char *description, uint32_t serial) {
    (void)client; (void)res; (void)description; (void)serial;
}

static void tool_set_cursor_req(struct wl_client *client, struct wl_resource *res,
                                uint32_t serial, struct wl_resource *surface,
                                int32_t hotspot_x, int32_t hotspot_y) {
    (void)client; (void)res; (void)serial; (void)surface;
    (void)hotspot_x; (void)hotspot_y;
}

static const struct zwp_tablet_v2_interface tablet_impl = {
    .destroy = tablet_res_destroy_req,
};
static const struct zwp_tablet_tool_v2_interface tool_impl = {
    .set_cursor = tool_set_cursor_req,
    .destroy = tablet_res_destroy_req,
};
static const struct zwp_tablet_pad_v2_interface pad_impl = {
    .set_feedback = pad_feedback_req,
    .destroy = tablet_res_destroy_req,
};
static const struct zwp_tablet_pad_group_v2_interface pad_group_impl = {
    .destroy = tablet_res_destroy_req,
};
static const struct zwp_tablet_pad_ring_v2_interface pad_ring_impl = {
    .set_feedback = ring_feedback_req,
    .destroy = tablet_res_destroy_req,
};
static const struct zwp_tablet_pad_strip_v2_interface pad_strip_impl = {
    .set_feedback = strip_feedback_req,
    .destroy = tablet_res_destroy_req,
};
static const struct zwp_tablet_pad_dial_v2_interface pad_dial_impl = {
    .set_feedback = dial_feedback_req,
    .destroy = tablet_res_destroy_req,
};

static TabletResLink *tablet_link_new(struct wl_client *cl, uint32_t ver,
                                      const struct wl_interface *iface,
                                      const void *impl, int idx,
                                      struct wl_list *head) {
    struct wl_resource *r = wl_resource_create(cl, iface, ver, 0);
    if (r == NULL) {
        wl_client_post_no_memory(cl);
        return NULL;
    }
    TabletResLink *lk = calloc(1, sizeof *lk);
    if (lk == NULL) {
        wl_resource_destroy(r);
        wl_client_post_no_memory(cl);
        return NULL;
    }
    lk->resource = r;
    lk->client = cl;
    lk->idx = idx;
    wl_resource_set_implementation(r, impl, lk, tablet_link_destroy);
    wl_list_insert(head, &lk->link);
    return lk;
}

static struct wl_resource *tablet_device_res_for(int idx, struct wl_client *cl) {
    if (idx < 0 || idx >= TABLET_MAX_DEVICES) return NULL;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.tablets[idx].res, link) {
        if (lk->client == cl) return lk->resource;
    }
    return NULL;
}

static struct wl_resource *tablet_pad_tablet_res(int pad_idx, struct wl_client *cl) {
    int ti = (pad_idx >= 0 && pad_idx < TABLET_MAX_PADS) ? g_tablet.pads[pad_idx].tablet_idx : 0;
    if (ti < 0 || ti >= TABLET_MAX_DEVICES) ti = 0;
    return tablet_device_res_for(ti, cl);
}

/* --- device announcements ------------------------------------------------ */

static void tablet_device_send_descriptor(int idx, struct wl_resource *res) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    if (dev->has_name) zwp_tablet_v2_send_name(res, dev->name);
    if (dev->has_vid) zwp_tablet_v2_send_id(res, dev->vid, dev->pid);
    if (dev->has_path) zwp_tablet_v2_send_path(res, dev->path);
    if (dev->has_bustype && wl_resource_get_version(res) >= 2)
        zwp_tablet_v2_send_bustype(res, dev->bustype);
    zwp_tablet_v2_send_done(res);
}

static void tablet_device_add_to_seat(int idx, TabletSeatRes *ts, int added_only) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    if (tablet_device_res_for(idx, ts->client) != NULL) return;
    uint32_t ver = ts->version > 2u ? 2u : ts->version;
    TabletResLink *lk = tablet_link_new(ts->client, ver, &zwp_tablet_v2_interface,
                                        &tablet_impl, idx, &dev->res);
    if (lk == NULL) return;
    zwp_tablet_seat_v2_send_tablet_added(ts->resource, lk->resource);
    if (!added_only) tablet_device_send_descriptor(idx, lk->resource);
}

static void tablet_device_announce(int idx, int added_only) {
    TabletSeatRes *ts;
    wl_list_for_each(ts, &g_tablet.seats, link)
        tablet_device_add_to_seat(idx, ts, added_only);
    if (!added_only) g_tablet.tablets[idx].announced = 1;
}

static void tablet_device_broadcast_name(int idx, const char *name) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    snprintf(dev->name, sizeof dev->name, "%s", name != NULL ? name : "");
    dev->has_name = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_name(lk->resource, dev->name);
}

static void tablet_device_broadcast_id(int idx, uint32_t vid, uint32_t pid) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    dev->vid = vid; dev->pid = pid; dev->has_vid = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_id(lk->resource, vid, pid);
}

static void tablet_device_broadcast_path(int idx, const char *path) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    snprintf(dev->path, sizeof dev->path, "%s", path != NULL ? path : "");
    dev->has_path = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_path(lk->resource, dev->path);
}

static void tablet_device_broadcast_bustype(int idx, uint32_t bustype) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    dev->bustype = bustype; dev->has_bustype = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) {
        if (wl_resource_get_version(lk->resource) >= 2)
            zwp_tablet_v2_send_bustype(lk->resource, bustype);
    }
}

static void tablet_device_broadcast_done(int idx) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_done(lk->resource);
    if (!dev->announced) {
        dev->announced = 1;
        tablet_device_announce(idx, 0);
    }
}

static void tablet_device_broadcast_removed(int idx) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    if (dev->removed) return;
    dev->removed = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_removed(lk->resource);
}

static void tool_send_descriptor(int idx, struct wl_resource *res) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    if (tool->has_type) zwp_tablet_tool_v2_send_type(res, tool->type);
    if (tool->has_serial)
        zwp_tablet_tool_v2_send_hardware_serial(res, (uint32_t)(tool->serial >> 32),
                                              (uint32_t)(tool->serial & 0xFFFFFFFFu));
    if (tool->has_wacom)
        zwp_tablet_tool_v2_send_hardware_id_wacom(res, (uint32_t)(tool->wacom_id >> 32),
                                                  (uint32_t)(tool->wacom_id & 0xFFFFFFFFu));
    for (uint32_t cap = 1u; cap <= 6u; cap++) {
        if (tool->caps_mask & (1u << cap))
            zwp_tablet_tool_v2_send_capability(res, cap);
    }
    zwp_tablet_tool_v2_send_done(res);
}

static void tablet_tool_add_to_seat(int idx, TabletSeatRes *ts, int added_only) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint32_t ver = ts->version > 2u ? 2u : ts->version;
    TabletResLink *lk = tablet_link_new(ts->client, ver, &zwp_tablet_tool_v2_interface,
                                        &tool_impl, idx, &tool->res);
    if (lk == NULL) return;
    zwp_tablet_seat_v2_send_tool_added(ts->resource, lk->resource);
    if (!added_only) tool_send_descriptor(idx, lk->resource);
}

static void tablet_tool_announce(int idx, int added_only) {
    TabletSeatRes *ts;
    wl_list_for_each(ts, &g_tablet.seats, link) {
        int exists = 0;
        TabletResLink *lk;
        wl_list_for_each(lk, &g_tablet.tools[idx].res, link) {
            if (lk->client == ts->client) { exists = 1; break; }
        }
        if (!exists) tablet_tool_add_to_seat(idx, ts, added_only);
    }
    if (!added_only) g_tablet.tools[idx].announced = 1;
}

static void tablet_tool_broadcast_type(int idx, uint32_t type) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    tool->type = type; tool->has_type = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) zwp_tablet_tool_v2_send_type(lk->resource, type);
}

static void tablet_tool_broadcast_serial(int idx, uint64_t serial) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    tool->serial = serial; tool->has_serial = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link)
        zwp_tablet_tool_v2_send_hardware_serial(lk->resource, (uint32_t)(serial >> 32),
                                               (uint32_t)(serial & 0xFFFFFFFFu));
}

static void tablet_tool_broadcast_wacom(int idx, uint64_t id) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    tool->wacom_id = id; tool->has_wacom = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link)
        zwp_tablet_tool_v2_send_hardware_id_wacom(lk->resource, (uint32_t)(id >> 32),
                                                  (uint32_t)(id & 0xFFFFFFFFu));
}

static void tablet_tool_broadcast_cap(int idx, uint32_t cap) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    if (cap >= 32u) return;
    tool->caps_mask |= (1u << cap);
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) zwp_tablet_tool_v2_send_capability(lk->resource, cap);
}

static void tablet_tool_broadcast_done(int idx) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) zwp_tablet_tool_v2_send_done(lk->resource);
    if (!tool->announced) {
        tool->announced = 1;
        tablet_tool_announce(idx, 0);
    }
}

static void tablet_tool_broadcast_removed(int idx) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    if (tool->removed) return;
    tool->removed = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) zwp_tablet_tool_v2_send_removed(lk->resource);
}

static void pad_send_full(int idx, struct wl_resource *pad_res) {
    TabletPadDev *pad = &g_tablet.pads[idx];
    if (pad->has_path) zwp_tablet_pad_v2_send_path(pad_res, pad->path);
    if (pad->has_buttons) zwp_tablet_pad_v2_send_buttons(pad_res, pad->buttons);
    uint32_t ver = wl_resource_get_version(pad_res);
    if (ver > 2u) ver = 2u;
    struct wl_client *cl = wl_resource_get_client(pad_res);
    struct wl_resource *group = NULL;
    TabletResLink *glk = tablet_link_new(cl, ver, &zwp_tablet_pad_group_v2_interface,
                                         &pad_group_impl, idx, &pad->group_res);
    if (glk != NULL) {
        group = glk->resource;
        zwp_tablet_pad_v2_send_group(pad_res, group);
        struct wl_array buttons;
        wl_array_init(&buttons);
        if (pad->group_button_count > 0u) {
            for (uint32_t i = 0; i < pad->group_button_count; i++) {
                uint32_t *p = wl_array_add(&buttons, sizeof *p);
                if (p != NULL) *p = pad->group_buttons[i];
            }
        } else {
            for (uint32_t i = 0; i < pad->buttons; i++) {
                uint32_t *p = wl_array_add(&buttons, sizeof *p);
                if (p != NULL) *p = i;
            }
        }
        zwp_tablet_pad_group_v2_send_buttons(group, &buttons);
        wl_array_release(&buttons);
        zwp_tablet_pad_group_v2_send_modes(group, pad->modes_count > 0u ? pad->modes_count : 1u);
        if (pad->has_ring) {
            TabletResLink *rlk = tablet_link_new(cl, ver, &zwp_tablet_pad_ring_v2_interface,
                                                 &pad_ring_impl, idx, &pad->ring_res);
            if (rlk != NULL) zwp_tablet_pad_group_v2_send_ring(group, rlk->resource);
        }
        if (pad->has_strip) {
            TabletResLink *slk = tablet_link_new(cl, ver, &zwp_tablet_pad_strip_v2_interface,
                                                 &pad_strip_impl, idx, &pad->strip_res);
            if (slk != NULL) zwp_tablet_pad_group_v2_send_strip(group, slk->resource);
        }
        if (pad->has_dial && ver >= 2u) {
            TabletResLink *dlk = tablet_link_new(cl, ver, &zwp_tablet_pad_dial_v2_interface,
                                                 &pad_dial_impl, idx, &pad->dial_res);
            if (dlk != NULL) zwp_tablet_pad_group_v2_send_dial(group, dlk->resource);
        }
        zwp_tablet_pad_group_v2_send_done(group);
    }
    zwp_tablet_pad_v2_send_done(pad_res);
}

static void tablet_pad_add_to_seat(int idx, TabletSeatRes *ts) {
    TabletPadDev *pad = &g_tablet.pads[idx];
    uint32_t ver = ts->version > 2u ? 2u : ts->version;
    TabletResLink *lk = tablet_link_new(ts->client, ver, &zwp_tablet_pad_v2_interface,
                                        &pad_impl, idx, &pad->res);
    if (lk == NULL) return;
    zwp_tablet_seat_v2_send_pad_added(ts->resource, lk->resource);
    pad_send_full(idx, lk->resource);
}

static void tablet_pad_announce(int idx) {
    TabletPadDev *pad = &g_tablet.pads[idx];
    if (pad->announced) return;
    TabletSeatRes *ts;
    wl_list_for_each(ts, &g_tablet.seats, link) {
        int exists = 0;
        TabletResLink *lk;
        wl_list_for_each(lk, &pad->res, link) {
            if (lk->client == ts->client) { exists = 1; break; }
        }
        if (!exists) tablet_pad_add_to_seat(idx, ts);
    }
    pad->announced = 1;
}

static void tablet_pad_broadcast_removed(int idx) {
    TabletPadDev *pad = &g_tablet.pads[idx];
    if (pad->removed) return;
    pad->removed = 1;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->res, link) zwp_tablet_pad_v2_send_removed(lk->resource);
}

/* --- host-injected / DRM device registration ----------------------------- */

int32_t host_tablet_add(WmwlHost *h, const char *name, uint32_t vid, uint32_t pid,
                        const char *path, uint32_t bustype) {
    if (h == NULL || g_tablet.tablet_count >= TABLET_MAX_DEVICES) return -1;
    int idx = g_tablet.tablet_count++;
    TabletDevice *dev = &g_tablet.tablets[idx];
    memset(dev, 0, sizeof *dev);
    wl_list_init(&dev->res);
    dev->used = 1;
    if (name != NULL && name[0] != 0) {
        snprintf(dev->name, sizeof dev->name, "%s", name);
        dev->has_name = 1;
    }
    if (vid != 0u || pid != 0u) {
        dev->vid = vid; dev->pid = pid; dev->has_vid = 1;
    }
    if (path != NULL && path[0] != 0) {
        snprintf(dev->path, sizeof dev->path, "%s", path);
        dev->has_path = 1;
    }
    if (bustype != 0u) {
        dev->bustype = bustype; dev->has_bustype = 1;
    }
    tablet_device_announce(idx, 0);
    return idx;
}

int32_t host_tablet_tool_add(WmwlHost *h, uint32_t type, uint64_t serial,
                             uint64_t wacom_id, uint32_t caps_mask) {
    if (h == NULL || g_tablet.tool_count >= TABLET_MAX_TOOLS) return -1;
    int idx = g_tablet.tool_count++;
    TabletToolDev *tool = &g_tablet.tools[idx];
    memset(tool, 0, sizeof *tool);
    wl_list_init(&tool->res);
    tool->used = 1;
    if (type != 0u) { tool->type = type; tool->has_type = 1; }
    if (serial != 0u) { tool->serial = serial; tool->has_serial = 1; }
    if (wacom_id != 0u) { tool->wacom_id = wacom_id; tool->has_wacom = 1; }
    tool->caps_mask = caps_mask;
    tablet_tool_announce(idx, 0);
    return idx;
}

int32_t host_tablet_pad_add(WmwlHost *h, const char *path, uint32_t buttons,
                            int has_ring, int has_strip, int has_dial) {
    if (h == NULL || g_tablet.pad_count >= TABLET_MAX_PADS) return -1;
    int idx = g_tablet.pad_count++;
    TabletPadDev *pad = &g_tablet.pads[idx];
    memset(pad, 0, sizeof *pad);
    wl_list_init(&pad->res);
    wl_list_init(&pad->group_res);
    wl_list_init(&pad->ring_res);
    wl_list_init(&pad->strip_res);
    wl_list_init(&pad->dial_res);
    pad->used = 1;
    if (path != NULL && path[0] != 0) {
        snprintf(pad->path, sizeof pad->path, "%s", path);
        pad->has_path = 1;
    }
    if (buttons > 0u) { pad->buttons = buttons; pad->has_buttons = 1; }
    pad->has_ring = has_ring != 0;
    pad->has_strip = has_strip != 0;
    pad->has_dial = has_dial != 0;
    tablet_pad_announce(idx);
    return idx;
}

void host_tablet_remove(WmwlHost *h, int idx) {
    (void)h;
    if (idx < 0 || idx >= g_tablet.tablet_count) return;
    tablet_device_broadcast_removed(idx);
}

void host_tablet_tool_remove(WmwlHost *h, int idx) {
    (void)h;
    if (idx < 0 || idx >= g_tablet.tool_count) return;
    tablet_tool_broadcast_removed(idx);
}

void host_tablet_pad_remove(WmwlHost *h, int idx) {
    (void)h;
    if (idx < 0 || idx >= g_tablet.pad_count) return;
    tablet_pad_broadcast_removed(idx);
}

/* --- tool event delivery ------------------------------------------------- */

static WmwlSurface *tablet_tool_target_surface(WmwlHost *h, double x, double y) {
    if (h->session_lock != NULL) return h->lock_focus;
    if (h->popup_grab != NULL) return h->popup_grab;
    return surface_at(h, (int32_t)x, (int32_t)y);
}

static void tablet_tool_local(WmwlSurface *s, double x, double y,
                              wl_fixed_t *fx, wl_fixed_t *fy) {
    *fx = wl_fixed_from_double(x - (double)(s->sx - surface_geo_x(s)));
    *fy = wl_fixed_from_double(y - (double)(s->sy - surface_geo_y(s)));
}

static void tablet_tool_send_proximity_in(int tool_idx, WmwlSurface *target) {
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    struct wl_client *cl = surface_client(target);
    if (cl == NULL || target->resource == NULL) return;
    uint32_t serial = wl_display_next_serial(g_tablet.host->display);
    wl_fixed_t fx, fy;
    tablet_tool_local(target, tool->last_x, tool->last_y, &fx, &fy);
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (lk->client != cl) continue;
        struct wl_resource *tres = tablet_device_res_for(tool->tablet_idx, cl);
        if (tres == NULL) continue;
        zwp_tablet_tool_v2_send_proximity_in(lk->resource, serial, tres, target->resource);
        zwp_tablet_tool_v2_send_motion(lk->resource, fx, fy);
    }
    tool->proximity = 1;
    tool->proximity_pending = 0;
    tool->focus_surface_id = target->id;
    tool->focus_client = cl;
}

static void tablet_tool_send_proximity_out(int tool_idx) {
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    if (!tool->proximity && !tool->proximity_pending) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (tool->focus_client != NULL && lk->client != tool->focus_client) continue;
        zwp_tablet_tool_v2_send_proximity_out(lk->resource);
    }
    tool->proximity = 0;
    tool->proximity_pending = 0;
    tool->focus_surface_id = 0;
    tool->focus_client = NULL;
}

void host_tablet_tool_proximity_in(WmwlHost *h, int tool_idx, int tablet_idx,
                                   double x, double y, uint32_t time) {
    if (h == NULL || tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    tool->tablet_idx = tablet_idx >= 0 && tablet_idx < TABLET_MAX_DEVICES ? tablet_idx : 0;
    tool->last_x = x;
    tool->last_y = y;
    tool->last_time = time;
    tool->proximity_pending = 0;
    WmwlSurface *target = tablet_tool_target_surface(h, x, y);
    if (target == NULL) {
        /* Keep the tool tracked until motion reaches a client surface. */
        tool->proximity_pending = 1;
        return;
    }
    tablet_tool_send_proximity_in(tool_idx, target);
}

void host_tablet_tool_proximity_out(WmwlHost *h, int tool_idx, uint32_t time) {
    (void)h; (void)time;
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    tablet_tool_send_proximity_out(tool_idx);
}

void host_tablet_tool_motion(WmwlHost *h, int tool_idx, uint32_t time, double x, double y) {
    if (h == NULL || tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    tool->last_x = x;
    tool->last_y = y;
    tool->last_time = time;
    h->pointer_x = x;
    h->pointer_y = y;
    WmwlSurface *target = tablet_tool_target_surface(h, x, y);
    if (tool->proximity_pending) {
        if (target != NULL) tablet_tool_send_proximity_in(tool_idx, target);
        return;
    }
    if (!tool->proximity) return;
    if (target == NULL) {
        tablet_tool_send_proximity_out(tool_idx);
        return;
    }
    if (tool->focus_surface_id != target->id) {
        tablet_tool_send_proximity_out(tool_idx);
        tablet_tool_send_proximity_in(tool_idx, target);
        return;
    }
    struct wl_client *cl = surface_client(target);
    wl_fixed_t fx, fy;
    tablet_tool_local(target, x, y, &fx, &fy);
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (lk->client != cl) continue;
        zwp_tablet_tool_v2_send_motion(lk->resource, fx, fy);
    }
}

void host_tablet_tool_down(WmwlHost *h, int tool_idx, uint32_t time) {
    if (h == NULL || tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    if (!tool->proximity) return;
    uint32_t serial = wl_display_next_serial(h->display);
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (tool->focus_client != NULL && lk->client != tool->focus_client) continue;
        zwp_tablet_tool_v2_send_down(lk->resource, serial);
    }
    if (h->session_lock == NULL) {
        int32_t ix = (int32_t)tool->last_x, iy = (int32_t)tool->last_y;
        uint32_t win = window_at(h, ix, iy);
        if (win != 0u) {
            WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, win);
            ev.data[0] = 2; /* WM_CLIENT_MSG_NET_ACTIVE_WINDOW */
            ev.data[1] = (int64_t)win;
            push_event(h, ev);
        }
    }
    tool->last_time = time;
}

void host_tablet_tool_up(WmwlHost *h, int tool_idx, uint32_t time) {
    (void)h;
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    tool->last_time = time;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (tool->focus_client != NULL && lk->client != tool->focus_client) continue;
        zwp_tablet_tool_v2_send_up(lk->resource);
    }
}

static void tablet_tool_send_all(int tool_idx, int kind, uint32_t a, uint32_t b,
                                 wl_fixed_t fa, wl_fixed_t fb) {
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (tool->focus_client != NULL && lk->client != tool->focus_client) continue;
        switch (kind) {
        case 0: zwp_tablet_tool_v2_send_pressure(lk->resource, a); break;
        case 1: zwp_tablet_tool_v2_send_distance(lk->resource, a); break;
        case 2: zwp_tablet_tool_v2_send_tilt(lk->resource, fa, fb); break;
        case 3: zwp_tablet_tool_v2_send_rotation(lk->resource, fa); break;
        case 4: zwp_tablet_tool_v2_send_slider(lk->resource, (int32_t)a); break;
        case 5: zwp_tablet_tool_v2_send_wheel(lk->resource, fa, (int32_t)b); break;
        case 6: zwp_tablet_tool_v2_send_button(lk->resource, a, b, fa != 0 ? 1u : 0u); break;
        case 7: zwp_tablet_tool_v2_send_frame(lk->resource, a); break;
        default: break;
        }
    }
}

void host_tablet_tool_pressure(WmwlHost *h, int tool_idx, uint32_t pressure) {
    (void)h;
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    tablet_tool_send_all(tool_idx, 0, pressure, 0, 0, 0);
}
void host_tablet_tool_distance(WmwlHost *h, int tool_idx, uint32_t distance) {
    (void)h;
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    tablet_tool_send_all(tool_idx, 1, distance, 0, 0, 0);
}
void host_tablet_tool_tilt(WmwlHost *h, int tool_idx, wl_fixed_t tx, wl_fixed_t ty) {
    (void)h;
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    tablet_tool_send_all(tool_idx, 2, 0, 0, tx, ty);
}
void host_tablet_tool_rotation(WmwlHost *h, int tool_idx, wl_fixed_t deg) {
    (void)h;
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    tablet_tool_send_all(tool_idx, 3, 0, 0, deg, 0);
}
void host_tablet_tool_slider(WmwlHost *h, int tool_idx, int32_t position) {
    (void)h;
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    tablet_tool_send_all(tool_idx, 4, (uint32_t)position, 0, 0, 0);
}
void host_tablet_tool_wheel(WmwlHost *h, int tool_idx, wl_fixed_t degrees, int32_t clicks) {
    (void)h;
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    tablet_tool_send_all(tool_idx, 5, 0, (uint32_t)clicks, degrees, 0);
}
void host_tablet_tool_button(WmwlHost *h, int tool_idx, uint32_t button, int pressed) {
    if (h == NULL || tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    uint32_t serial = wl_display_next_serial(h->display);
    tablet_tool_send_all(tool_idx, 6, serial, button, pressed ? wl_fixed_from_int(1) : 0, 0);
}
void host_tablet_tool_frame(WmwlHost *h, int tool_idx, uint32_t time) {
    (void)h;
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    tablet_tool_send_all(tool_idx, 7, time, 0, 0, 0);
}

/* --- pad event delivery -------------------------------------------------- */

void host_tablet_pad_button(WmwlHost *h, int pad_idx, uint32_t time, uint32_t button,
                            int pressed) {
    (void)h;
    if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->res, link) {
        zwp_tablet_pad_v2_send_button(lk->resource, time, button,
                                      pressed ? ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED
                                              : ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED);
    }
}

void host_tablet_pad_ring_source(WmwlHost *h, int pad_idx, uint32_t source) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].ring_res, link)
        zwp_tablet_pad_ring_v2_send_source(lk->resource, source);
}
void host_tablet_pad_ring_angle(WmwlHost *h, int pad_idx, wl_fixed_t degrees) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].ring_res, link)
        zwp_tablet_pad_ring_v2_send_angle(lk->resource, degrees);
}
void host_tablet_pad_ring_stop(WmwlHost *h, int pad_idx) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].ring_res, link)
        zwp_tablet_pad_ring_v2_send_stop(lk->resource);
}
void host_tablet_pad_ring_frame(WmwlHost *h, int pad_idx, uint32_t time) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].ring_res, link)
        zwp_tablet_pad_ring_v2_send_frame(lk->resource, time);
}
void host_tablet_pad_strip_source(WmwlHost *h, int pad_idx, uint32_t source) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].strip_res, link)
        zwp_tablet_pad_strip_v2_send_source(lk->resource, source);
}
void host_tablet_pad_strip_position(WmwlHost *h, int pad_idx, uint32_t position) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].strip_res, link)
        zwp_tablet_pad_strip_v2_send_position(lk->resource, position);
}
void host_tablet_pad_strip_stop(WmwlHost *h, int pad_idx) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].strip_res, link)
        zwp_tablet_pad_strip_v2_send_stop(lk->resource);
}
void host_tablet_pad_strip_frame(WmwlHost *h, int pad_idx, uint32_t time) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].strip_res, link)
        zwp_tablet_pad_strip_v2_send_frame(lk->resource, time);
}
void host_tablet_pad_dial_delta(WmwlHost *h, int pad_idx, int32_t value120) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].dial_res, link)
        zwp_tablet_pad_dial_v2_send_delta(lk->resource, value120);
}
void host_tablet_pad_dial_frame(WmwlHost *h, int pad_idx, uint32_t time) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].dial_res, link)
        zwp_tablet_pad_dial_v2_send_frame(lk->resource, time);
}
void host_tablet_pad_leave(WmwlHost *h, int pad_idx, uint32_t time) {
    (void)time;
    if (h == NULL) h = g_tablet.host;
    if (h == NULL || pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    WmwlSurface *s = pad->focus_surface_id != 0u
        ? surface_by_id(h, pad->focus_surface_id) : NULL;
    if (s != NULL && s->resource != NULL) {
        uint32_t serial = wl_display_next_serial(h->display);
        TabletResLink *lk;
        wl_list_for_each(lk, &pad->res, link) {
            if (lk->client != pad->focus_client) continue;
            zwp_tablet_pad_v2_send_leave(lk->resource, serial, s->resource);
        }
    }
    pad->focus_surface_id = 0;
    pad->focus_client = NULL;
}
void host_tablet_pad_enter(WmwlHost *h, int pad_idx, uint32_t time) {
    if (h == NULL || pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    WmwlSurface *s = h->focused;
    if (s == NULL || s->resource == NULL) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    struct wl_client *cl = surface_client(s);
    if (pad->focus_surface_id == s->id && pad->focus_client == cl) return;
    if (pad->focus_surface_id != 0u) host_tablet_pad_leave(h, pad_idx, time);
    uint32_t serial = wl_display_next_serial(h->display);
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->res, link) {
        if (lk->client != cl) continue;
        struct wl_resource *tres = tablet_pad_tablet_res(pad_idx, cl);
        if (tres == NULL) continue;
        zwp_tablet_pad_v2_send_enter(lk->resource, serial, tres, s->resource);
    }
    pad->focus_surface_id = s->id;
    pad->focus_client = cl;
}
void host_tablet_pad_mode(WmwlHost *h, int pad_idx, uint32_t time, uint32_t mode) {
    if (h == NULL || pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    uint32_t serial = wl_display_next_serial(h->display);
    TabletResLink *lk;
    wl_list_for_each(lk, &g_tablet.pads[pad_idx].group_res, link)
        zwp_tablet_pad_group_v2_send_mode_switch(lk->resource, time, serial, mode);
}

/* --- seat/manager resources ---------------------------------------------- */

static void tablet_seat_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void tablet_seat_resource_destroy(struct wl_resource *res) {
    TabletSeatRes *ts = wl_resource_get_user_data(res);
    if (ts == NULL) return;
    wl_list_remove(&ts->link);
    free(ts);
}

static const struct zwp_tablet_seat_v2_interface tablet_seat_impl = {
    .destroy = tablet_seat_destroy_req,
};

static void tablet_manager_get_seat(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &zwp_tablet_seat_v2_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    TabletSeatRes *ts = calloc(1, sizeof *ts);
    if (ts == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    ts->resource = r;
    ts->client = client;
    ts->version = wl_resource_get_version(res);
    wl_resource_set_implementation(r, &tablet_seat_impl, ts, tablet_seat_resource_destroy);
    wl_list_insert(&g_tablet.seats, &ts->link);
    for (int i = 0; i < g_tablet.tablet_count; i++) {
        if (g_tablet.tablets[i].announced && !g_tablet.tablets[i].removed)
            tablet_device_add_to_seat(i, ts, 0);
    }
    for (int i = 0; i < g_tablet.tool_count; i++) {
        if (g_tablet.tools[i].announced && !g_tablet.tools[i].removed)
            tablet_tool_add_to_seat(i, ts, 0);
    }
    for (int i = 0; i < g_tablet.pad_count; i++) {
        if (g_tablet.pads[i].announced && !g_tablet.pads[i].removed)
            tablet_pad_add_to_seat(i, ts);
    }
}

static void tablet_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwp_tablet_manager_v2_interface tablet_manager_impl = {
    .get_tablet_seat = tablet_manager_get_seat,
    .destroy = tablet_manager_destroy_req,
};

static void tablet_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwp_tablet_manager_v2_interface,
                                                 version > 2u ? 2u : version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &tablet_manager_impl, NULL, NULL);
}

/* --- parent compositor bridge ------------------------------------------- */

static void parent_tablet_name(void *data, struct zwp_tablet_v2 *t, const char *name) {
    (void)t;
    int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_DEVICES) tablet_device_broadcast_name(idx, name);
}
static void parent_tablet_id(void *data, struct zwp_tablet_v2 *t, uint32_t vid, uint32_t pid) {
    (void)t;
    int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_DEVICES) tablet_device_broadcast_id(idx, vid, pid);
}
static void parent_tablet_path(void *data, struct zwp_tablet_v2 *t, const char *path) {
    (void)t;
    int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_DEVICES) tablet_device_broadcast_path(idx, path);
}
static void parent_tablet_done(void *data, struct zwp_tablet_v2 *t) {
    (void)t;
    int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_DEVICES) tablet_device_broadcast_done(idx);
}
static void parent_tablet_removed(void *data, struct zwp_tablet_v2 *t) {
    (void)t;
    int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_DEVICES) tablet_device_broadcast_removed(idx);
}
static void parent_tablet_bustype(void *data, struct zwp_tablet_v2 *t, uint32_t bustype) {
    (void)t;
    int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_DEVICES) tablet_device_broadcast_bustype(idx, bustype);
}
static const struct zwp_tablet_v2_listener parent_tablet_listener = {
    .name = parent_tablet_name,
    .id = parent_tablet_id,
    .path = parent_tablet_path,
    .done = parent_tablet_done,
    .removed = parent_tablet_removed,
    .bustype = parent_tablet_bustype,
};

static void parent_tool_type(void *data, struct zwp_tablet_tool_v2 *t, uint32_t type) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) tablet_tool_broadcast_type(idx, type);
}
static void parent_tool_serial(void *data, struct zwp_tablet_tool_v2 *t, uint32_t hi, uint32_t lo) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS)
        tablet_tool_broadcast_serial(idx, ((uint64_t)hi << 32) | lo);
}
static void parent_tool_wacom(void *data, struct zwp_tablet_tool_v2 *t, uint32_t hi, uint32_t lo) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS)
        tablet_tool_broadcast_wacom(idx, ((uint64_t)hi << 32) | lo);
}
static void parent_tool_cap(void *data, struct zwp_tablet_tool_v2 *t, uint32_t cap) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) tablet_tool_broadcast_cap(idx, cap);
}
static void parent_tool_done(void *data, struct zwp_tablet_tool_v2 *t) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) tablet_tool_broadcast_done(idx);
}
static void parent_tool_removed(void *data, struct zwp_tablet_tool_v2 *t) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) tablet_tool_broadcast_removed(idx);
}
static void parent_tool_proximity_in(void *data, struct zwp_tablet_tool_v2 *t,
                                     uint32_t serial, struct zwp_tablet_v2 *tablet,
                                     struct wl_surface *surface) {
    (void)t; (void)serial; (void)surface;
    int idx = (int)(intptr_t)data;
    int tablet_idx = 0;
    for (int i = 0; i < TABLET_MAX_DEVICES; i++) {
        if (g_tablet.parent_tablets[i] == tablet) { tablet_idx = i; break; }
    }
    if (idx < 0 || idx >= TABLET_MAX_TOOLS) return;
    TabletToolDev *tool = &g_tablet.tools[idx];
    tool->tablet_idx = tablet_idx;
    tool->proximity_pending = 1;
    (void)surface;
}
static void parent_tool_proximity_out(void *data, struct zwp_tablet_tool_v2 *t) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) tablet_tool_send_proximity_out(idx);
}
static void parent_tool_down(void *data, struct zwp_tablet_tool_v2 *t, uint32_t serial) {
    (void)t; (void)serial; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS)
        host_tablet_tool_down(&g_host, idx, now_ms());
}
static void parent_tool_up(void *data, struct zwp_tablet_tool_v2 *t) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) host_tablet_tool_up(&g_host, idx, now_ms());
}
static void parent_tool_motion(void *data, struct zwp_tablet_tool_v2 *t,
                               wl_fixed_t x, wl_fixed_t y) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_TOOLS) return;
    double lx = 0.0, ly = 0.0;
    wmwl_output_raw_to_logical(&g_host, wl_fixed_to_double(x), wl_fixed_to_double(y), &lx, &ly);
    host_tablet_tool_motion(&g_host, idx, now_ms(), lx, ly);
}
static void parent_tool_pressure(void *data, struct zwp_tablet_tool_v2 *t, uint32_t p) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) host_tablet_tool_pressure(&g_host, idx, p);
}
static void parent_tool_distance(void *data, struct zwp_tablet_tool_v2 *t, uint32_t d) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) host_tablet_tool_distance(&g_host, idx, d);
}
static void parent_tool_tilt(void *data, struct zwp_tablet_tool_v2 *t, wl_fixed_t x, wl_fixed_t y) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) host_tablet_tool_tilt(&g_host, idx, x, y);
}
static void parent_tool_rotation(void *data, struct zwp_tablet_tool_v2 *t, wl_fixed_t r) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) host_tablet_tool_rotation(&g_host, idx, r);
}
static void parent_tool_slider(void *data, struct zwp_tablet_tool_v2 *t, int32_t pos) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) host_tablet_tool_slider(&g_host, idx, pos);
}
static void parent_tool_wheel(void *data, struct zwp_tablet_tool_v2 *t, wl_fixed_t deg, int32_t c) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS) host_tablet_tool_wheel(&g_host, idx, deg, c);
}
static void parent_tool_button(void *data, struct zwp_tablet_tool_v2 *t,
                               uint32_t serial, uint32_t button, uint32_t state) {
    (void)t; (void)serial; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_TOOLS)
        host_tablet_tool_button(&g_host, idx, button,
                                state == ZWP_TABLET_TOOL_V2_BUTTON_STATE_PRESSED);
}
static void parent_tool_frame(void *data, struct zwp_tablet_tool_v2 *t, uint32_t time) {
    (void)t; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_TOOLS) return;
    TabletToolDev *tool = &g_tablet.tools[idx];
    if (tool->proximity_pending) {
        host_tablet_tool_motion(&g_host, idx, time,
                                g_host.pointer_x, g_host.pointer_y);
    }
    host_tablet_tool_frame(&g_host, idx, time);
}
static const struct zwp_tablet_tool_v2_listener parent_tool_listener = {
    .type = parent_tool_type,
    .hardware_serial = parent_tool_serial,
    .hardware_id_wacom = parent_tool_wacom,
    .capability = parent_tool_cap,
    .done = parent_tool_done,
    .removed = parent_tool_removed,
    .proximity_in = parent_tool_proximity_in,
    .proximity_out = parent_tool_proximity_out,
    .down = parent_tool_down,
    .up = parent_tool_up,
    .motion = parent_tool_motion,
    .pressure = parent_tool_pressure,
    .distance = parent_tool_distance,
    .tilt = parent_tool_tilt,
    .rotation = parent_tool_rotation,
    .slider = parent_tool_slider,
    .wheel = parent_tool_wheel,
    .button = parent_tool_button,
    .frame = parent_tool_frame,
};

/* Parent pad listeners: parent pad/group/ring/strip/dial events forward into
 * the host pad model. A pad is announced to inner seats when the parent's
 * initial descriptor burst ends (pad.done). */
static void parent_pad_path(void *data, struct zwp_tablet_pad_v2 *p, const char *path) {
    (void)p; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS) return;
    if (path != NULL) snprintf(g_tablet.pads[idx].path, sizeof g_tablet.pads[idx].path, "%s", path);
    g_tablet.pads[idx].has_path = 1;
}
static void parent_pad_buttons(void *data, struct zwp_tablet_pad_v2 *p, uint32_t buttons) {
    (void)p; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS) return;
    g_tablet.pads[idx].buttons = buttons;
    g_tablet.pads[idx].has_buttons = 1;
}
static void parent_pad_done(void *data, struct zwp_tablet_pad_v2 *p) {
    (void)p; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS) return;
    tablet_pad_announce(idx);
}
static void parent_pad_removed(void *data, struct zwp_tablet_pad_v2 *p) {
    (void)p; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS) return;
    tablet_pad_broadcast_removed(idx);
}
static void parent_pad_button(void *data, struct zwp_tablet_pad_v2 *p, uint32_t time,
                              uint32_t button, uint32_t state) {
    (void)p; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS) return;
    host_tablet_pad_button(&g_host, idx, time, button,
                           state == ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED);
}
static void parent_pad_enter(void *data, struct zwp_tablet_pad_v2 *p, uint32_t serial,
                             struct zwp_tablet_v2 *tablet, struct wl_surface *surface) {
    (void)p; (void)serial; (void)tablet; (void)surface;
    int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_PADS) host_tablet_pad_enter(&g_host, idx, now_ms());
}
static void parent_pad_leave(void *data, struct zwp_tablet_pad_v2 *p, uint32_t serial,
                             struct wl_surface *surface) {
    (void)p; (void)serial; (void)surface;
    int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_PADS) host_tablet_pad_leave(&g_host, idx, now_ms());
}
static void parent_pad_group(void *data, struct zwp_tablet_pad_v2 *p,
                             struct zwp_tablet_pad_group_v2 *group);
static const struct zwp_tablet_pad_v2_listener parent_pad_listener = {
    .group = parent_pad_group,
    .path = parent_pad_path,
    .buttons = parent_pad_buttons,
    .done = parent_pad_done,
    .button = parent_pad_button,
    .enter = parent_pad_enter,
    .leave = parent_pad_leave,
    .removed = parent_pad_removed,
};

static void parent_ring_source(void *data, struct zwp_tablet_pad_ring_v2 *r, uint32_t source) {
    (void)r; int idx = (int)(intptr_t)data;
    host_tablet_pad_ring_source(&g_host, idx, source);
}
static void parent_ring_angle(void *data, struct zwp_tablet_pad_ring_v2 *r, wl_fixed_t deg) {
    (void)r; int idx = (int)(intptr_t)data;
    host_tablet_pad_ring_angle(&g_host, idx, deg);
}
static void parent_ring_stop(void *data, struct zwp_tablet_pad_ring_v2 *r) {
    (void)r; int idx = (int)(intptr_t)data;
    host_tablet_pad_ring_stop(&g_host, idx);
}
static void parent_ring_frame(void *data, struct zwp_tablet_pad_ring_v2 *r, uint32_t time) {
    (void)r; int idx = (int)(intptr_t)data;
    host_tablet_pad_ring_frame(&g_host, idx, time);
}
static const struct zwp_tablet_pad_ring_v2_listener parent_ring_listener = {
    .source = parent_ring_source, .angle = parent_ring_angle,
    .stop = parent_ring_stop, .frame = parent_ring_frame,
};

static void parent_strip_source(void *data, struct zwp_tablet_pad_strip_v2 *s, uint32_t source) {
    (void)s; int idx = (int)(intptr_t)data;
    host_tablet_pad_strip_source(&g_host, idx, source);
}
static void parent_strip_position(void *data, struct zwp_tablet_pad_strip_v2 *s, uint32_t pos) {
    (void)s; int idx = (int)(intptr_t)data;
    host_tablet_pad_strip_position(&g_host, idx, pos);
}
static void parent_strip_stop(void *data, struct zwp_tablet_pad_strip_v2 *s) {
    (void)s; int idx = (int)(intptr_t)data;
    host_tablet_pad_strip_stop(&g_host, idx);
}
static void parent_strip_frame(void *data, struct zwp_tablet_pad_strip_v2 *s, uint32_t time) {
    (void)s; int idx = (int)(intptr_t)data;
    host_tablet_pad_strip_frame(&g_host, idx, time);
}
static const struct zwp_tablet_pad_strip_v2_listener parent_strip_listener = {
    .source = parent_strip_source, .position = parent_strip_position,
    .stop = parent_strip_stop, .frame = parent_strip_frame,
};

static void parent_dial_delta(void *data, struct zwp_tablet_pad_dial_v2 *d, int32_t v120) {
    (void)d; int idx = (int)(intptr_t)data;
    host_tablet_pad_dial_delta(&g_host, idx, v120);
}
static void parent_dial_frame(void *data, struct zwp_tablet_pad_dial_v2 *d, uint32_t time) {
    (void)d; int idx = (int)(intptr_t)data;
    host_tablet_pad_dial_frame(&g_host, idx, time);
}
static const struct zwp_tablet_pad_dial_v2_listener parent_dial_listener = {
    .delta = parent_dial_delta, .frame = parent_dial_frame,
};

static void parent_group_ring(void *data, struct zwp_tablet_pad_group_v2 *g,
                              struct zwp_tablet_pad_ring_v2 *ring) {
    (void)g; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS || ring == NULL) return;
    g_tablet.pads[idx].has_ring = 1;
    zwp_tablet_pad_ring_v2_add_listener(ring, &parent_ring_listener, (void *)(intptr_t)idx);
}
static void parent_group_strip(void *data, struct zwp_tablet_pad_group_v2 *g,
                               struct zwp_tablet_pad_strip_v2 *strip) {
    (void)g; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS || strip == NULL) return;
    g_tablet.pads[idx].has_strip = 1;
    zwp_tablet_pad_strip_v2_add_listener(strip, &parent_strip_listener, (void *)(intptr_t)idx);
}
static void parent_group_dial(void *data, struct zwp_tablet_pad_group_v2 *g,
                              struct zwp_tablet_pad_dial_v2 *dial) {
    (void)g; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS || dial == NULL) return;
    g_tablet.pads[idx].has_dial = 1;
    zwp_tablet_pad_dial_v2_add_listener(dial, &parent_dial_listener, (void *)(intptr_t)idx);
}
static void parent_group_buttons(void *data, struct zwp_tablet_pad_group_v2 *g,
                                 struct wl_array *buttons) {
    (void)g; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS || buttons == NULL) return;
    TabletPadDev *pad = &g_tablet.pads[idx];
    pad->group_button_count = 0;
    uint32_t *b;
    wl_array_for_each(b, buttons) {
        if (pad->group_button_count < 32u) pad->group_buttons[pad->group_button_count++] = *b;
    }
}
static void parent_group_modes(void *data, struct zwp_tablet_pad_group_v2 *g, uint32_t modes) {
    (void)g; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS) return;
    g_tablet.pads[idx].modes_count = modes;
}
static void parent_group_done(void *data, struct zwp_tablet_pad_group_v2 *g) {
    (void)data; (void)g;
}
static void parent_group_mode_switch(void *data, struct zwp_tablet_pad_group_v2 *g,
                                     uint32_t time, uint32_t serial, uint32_t mode) {
    (void)g; (void)serial; int idx = (int)(intptr_t)data;
    if (idx >= 0 && idx < TABLET_MAX_PADS) host_tablet_pad_mode(&g_host, idx, time, mode);
}
static const struct zwp_tablet_pad_group_v2_listener parent_group_listener = {
    .buttons = parent_group_buttons,
    .ring = parent_group_ring,
    .strip = parent_group_strip,
    .modes = parent_group_modes,
    .done = parent_group_done,
    .mode_switch = parent_group_mode_switch,
    .dial = parent_group_dial,
};

static void parent_pad_group(void *data, struct zwp_tablet_pad_v2 *p,
                             struct zwp_tablet_pad_group_v2 *group) {
    (void)p;
    if (group == NULL) return;
    zwp_tablet_pad_group_v2_add_listener(group, &parent_group_listener, data);
}

static void parent_seat_tablet_added(void *data, struct zwp_tablet_seat_v2 *seat,
                                     struct zwp_tablet_v2 *id) {
    (void)data; (void)seat;
    if (id == NULL || g_tablet.tablet_count >= TABLET_MAX_DEVICES) return;
    int idx = g_tablet.tablet_count++;
    TabletDevice *dev = &g_tablet.tablets[idx];
    memset(dev, 0, sizeof *dev);
    wl_list_init(&dev->res);
    dev->used = 1;
    g_tablet.parent_tablets[idx] = id;
    g_tablet.parent_tablet_idx[idx] = idx;
    zwp_tablet_v2_add_listener(id, &parent_tablet_listener, (void *)(intptr_t)idx);
    tablet_device_announce(idx, 1);
}

static void parent_seat_tool_added(void *data, struct zwp_tablet_seat_v2 *seat,
                                   struct zwp_tablet_tool_v2 *id) {
    (void)data; (void)seat;
    if (id == NULL || g_tablet.tool_count >= TABLET_MAX_TOOLS) return;
    int idx = g_tablet.tool_count++;
    TabletToolDev *tool = &g_tablet.tools[idx];
    memset(tool, 0, sizeof *tool);
    wl_list_init(&tool->res);
    tool->used = 1;
    g_tablet.parent_tools[idx] = id;
    zwp_tablet_tool_v2_add_listener(id, &parent_tool_listener, (void *)(intptr_t)idx);
    tablet_tool_announce(idx, 1);
}

static void parent_seat_pad_added(void *data, struct zwp_tablet_seat_v2 *seat,
                                  struct zwp_tablet_pad_v2 *id) {
    (void)data; (void)seat;
    if (id == NULL || g_tablet.pad_count >= TABLET_MAX_PADS) return;
    int idx = g_tablet.pad_count++;
    TabletPadDev *pad = &g_tablet.pads[idx];
    memset(pad, 0, sizeof *pad);
    wl_list_init(&pad->res);
    wl_list_init(&pad->group_res);
    wl_list_init(&pad->ring_res);
    wl_list_init(&pad->strip_res);
    wl_list_init(&pad->dial_res);
    pad->used = 1;
    zwp_tablet_pad_v2_add_listener(id, &parent_pad_listener, (void *)(intptr_t)idx);
}

static const struct zwp_tablet_seat_v2_listener parent_seat_listener = {
    .tablet_added = parent_seat_tablet_added,
    .tool_added = parent_seat_tool_added,
    .pad_added = parent_seat_pad_added,
};

void tablet_host_attach(WmwlHost *h) {
    if (h == NULL || g_tablet.parent_mgr == NULL || h->host_seat == NULL) return;
    if (g_tablet.parent_seat == NULL) {
        g_tablet.parent_seat = zwp_tablet_manager_v2_get_tablet_seat(g_tablet.parent_mgr,
                                                                     h->host_seat);
        if (g_tablet.parent_seat != NULL)
            zwp_tablet_seat_v2_add_listener(g_tablet.parent_seat, &parent_seat_listener, h);
    }
}

void tablet_host_global(WmwlHost *h, struct wl_registry *reg, uint32_t name, uint32_t version) {
    if (h == NULL || reg == NULL || g_tablet.parent_mgr != NULL) return;
    uint32_t ver = version > 2u ? 2u : version;
    if (ver < 1u) ver = 1u;
    g_tablet.parent_version = ver;
    g_tablet.parent_mgr = wl_registry_bind(reg, name, &zwp_tablet_manager_v2_interface, ver);
    tablet_host_attach(h);
}

void tablet_host_disconnect(WmwlHost *h) {
    (void)h;
    if (g_tablet.parent_seat != NULL) {
        zwp_tablet_seat_v2_destroy(g_tablet.parent_seat);
        g_tablet.parent_seat = NULL;
    }
    if (g_tablet.parent_mgr != NULL) {
        zwp_tablet_manager_v2_destroy(g_tablet.parent_mgr);
        g_tablet.parent_mgr = NULL;
    }
    for (int i = 0; i < TABLET_MAX_DEVICES; i++) g_tablet.parent_tablets[i] = NULL;
    for (int i = 0; i < TABLET_MAX_TOOLS; i++) g_tablet.parent_tools[i] = NULL;
    g_tablet.parent_version = 0;
}

void tablet_register(WmwlHost *h) {
    memset(&g_tablet, 0, sizeof g_tablet);
    wl_list_init(&g_tablet.seats);
    for (int i = 0; i < TABLET_MAX_DEVICES; i++) wl_list_init(&g_tablet.tablets[i].res);
    for (int i = 0; i < TABLET_MAX_TOOLS; i++) wl_list_init(&g_tablet.tools[i].res);
    for (int i = 0; i < TABLET_MAX_PADS; i++) {
        wl_list_init(&g_tablet.pads[i].res);
        wl_list_init(&g_tablet.pads[i].group_res);
        wl_list_init(&g_tablet.pads[i].ring_res);
        wl_list_init(&g_tablet.pads[i].strip_res);
        wl_list_init(&g_tablet.pads[i].dial_res);
    }
    g_tablet.host = h;
    g_tablet.ready = 1;
    wl_global_create(h->display, &zwp_tablet_manager_v2_interface, 2, h, tablet_bind);
}

static void tablet_free_list(struct wl_list *head) {
    TabletResLink *lk, *tmp;
    wl_list_for_each_safe(lk, tmp, head, link) {
        wl_list_remove(&lk->link);
        free(lk);
    }
    wl_list_init(head);
}

void tablet_teardown(WmwlHost *h) {
    (void)h;
    TabletSeatRes *ts, *ttmp;
    wl_list_for_each_safe(ts, ttmp, &g_tablet.seats, link) {
        wl_list_remove(&ts->link);
        free(ts);
    }
    wl_list_init(&g_tablet.seats);
    for (int i = 0; i < TABLET_MAX_DEVICES; i++) tablet_free_list(&g_tablet.tablets[i].res);
    for (int i = 0; i < TABLET_MAX_TOOLS; i++) tablet_free_list(&g_tablet.tools[i].res);
    for (int i = 0; i < TABLET_MAX_PADS; i++) {
        tablet_free_list(&g_tablet.pads[i].res);
        tablet_free_list(&g_tablet.pads[i].group_res);
        tablet_free_list(&g_tablet.pads[i].ring_res);
        tablet_free_list(&g_tablet.pads[i].strip_res);
        tablet_free_list(&g_tablet.pads[i].dial_res);
    }
    g_tablet.ready = 0;
    g_tablet.host = NULL;
    g_tablet.tablet_count = 0;
    g_tablet.tool_count = 0;
    g_tablet.pad_count = 0;
}
