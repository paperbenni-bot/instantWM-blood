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

/* tablet-v2 state decisions live in backend/tablet_state.blood. These
 * records mirror its @repr(C) state structs; the C host keeps live
 * wl_resource/wl_client pointers, wl_lists, strings, coordinates and wire
 * event sends. */
typedef struct TabletLifecycleState {
    uint32_t used, announced, removed, pad;
} TabletLifecycleState;

typedef struct TabletDeviceState {
    TabletLifecycleState obj;
    uint32_t has_name, has_vid, has_path, has_bustype;
} TabletDeviceState;

typedef struct TabletToolState {
    TabletLifecycleState obj;
    uint64_t focus_client;
    uint32_t caps_mask;
    uint32_t has_type, has_serial, has_wacom;
    uint32_t proximity, proximity_pending, tip_down;
    int32_t tablet_idx;
    uint32_t focus_surface_id;
    uint32_t proximity_serial;
    uint32_t cursor_active;
    uint32_t cursor_surface_id;
    int32_t cursor_hot_x, cursor_hot_y;
    uint32_t pad;
} TabletToolState;

typedef struct TabletPadState {
    TabletLifecycleState obj;
    uint64_t focus_client;
    uint32_t has_path, has_buttons, has_ring, has_strip, has_dial;
    uint32_t buttons;
    uint32_t modes_count;
    uint32_t group_button_count;
    uint32_t mode;
    int32_t tablet_idx;
    uint32_t focus_surface_id;
    uint32_t ring_source, strip_source;
    uint32_t ring_active, strip_active, dial_active;
    uint32_t pad;
} TabletPadState;

_Static_assert(sizeof(TabletLifecycleState) == 16, "TabletLifecycleState layout");
_Static_assert(sizeof(TabletDeviceState) == 32, "TabletDeviceState layout");
_Static_assert(sizeof(TabletToolState) == 88, "TabletToolState layout");
_Static_assert(sizeof(TabletPadState) == 96, "TabletPadState layout");

extern uint32_t wmwl_tablet_manager_version(uint32_t version);
extern uint32_t wmwl_tablet_parent_version(uint32_t version);
extern uint32_t wmwl_tablet_child_version(uint32_t seat_version);
extern uint32_t wmwl_tablet_bustype_visible(uint32_t version);
extern uint32_t wmwl_tablet_dial_visible(uint32_t has_dial, uint32_t version);
extern int32_t wmwl_tablet_slot_index(uint32_t count, uint32_t limit);
extern int32_t wmwl_tablet_group_button_slot(uint32_t count);
extern uint32_t wmwl_tablet_button_state(uint32_t pressed);
extern uint32_t wmwl_tablet_lifecycle_step(TabletLifecycleState *state,
                                           uint32_t event, uint32_t added_only);
extern uint32_t wmwl_tablet_seat_bind(const TabletLifecycleState *obj,
                                      uint32_t already_bound, uint32_t added_only);
extern void wmwl_tablet_device_init(TabletDeviceState *state, uint32_t has_name,
                                    uint32_t has_vid, uint32_t has_path,
                                    uint32_t has_bustype);
extern uint32_t wmwl_tablet_device_descriptor_plan(const TabletDeviceState *state,
                                                   uint32_t resource_version);
extern uint32_t wmwl_tablet_device_set_attr(TabletDeviceState *state, uint32_t attr);
extern void wmwl_tablet_tool_init(TabletToolState *state, uint32_t flags,
                                  uint32_t caps_mask);
extern uint32_t wmwl_tablet_tool_descriptor_plan(const TabletToolState *state);
extern uint32_t wmwl_tablet_tool_step(TabletToolState *state, uint32_t event,
                                      uint32_t arg, uint32_t target_id,
                                      uint64_t target_client, uint32_t flags);
extern uint32_t wmwl_tablet_tool_cursor_step(
    TabletToolState *state, uint64_t client, uint32_t serial,
    uint32_t surface_present, uint32_t surface_id, uint32_t owner_ok,
    uint32_t role_ok, uint32_t other_tool, uint32_t pointer_current,
    int32_t hot_x, int32_t hot_y);
extern void wmwl_tablet_pad_init(TabletPadState *state, uint32_t has_path,
                                 uint32_t has_buttons, uint32_t buttons,
                                 uint32_t has_ring, uint32_t has_strip,
                                 uint32_t has_dial);
extern uint32_t wmwl_tablet_pad_set_attr(TabletPadState *state, uint32_t attr);
extern uint32_t wmwl_tablet_pad_set_buttons(TabletPadState *state, uint32_t buttons);
extern uint32_t wmwl_tablet_pad_set_modes(TabletPadState *state, uint32_t modes);
extern void wmwl_tablet_pad_reset_group_buttons(TabletPadState *state);
extern int32_t wmwl_tablet_pad_add_group_button(TabletPadState *state);
extern uint32_t wmwl_tablet_pad_descriptor_plan(const TabletPadState *state,
                                                uint32_t resource_version);
extern uint32_t wmwl_tablet_pad_step(TabletPadState *state, uint32_t event,
                                     uint32_t arg, uint32_t target_id,
                                     uint64_t target_client, uint32_t flags);
extern uint32_t wmwl_tablet_pad_axis_step(TabletPadState *state, uint32_t axis,
                                          uint32_t event, int32_t value);

/* Keep in sync with backend/tablet_state.blood. */
enum {
    TABLET_OBJ_EV_INIT = 1,
    TABLET_OBJ_EV_ANNOUNCE = 2,
    TABLET_OBJ_EV_DONE = 3,
    TABLET_OBJ_EV_REMOVE = 4,
    TABLET_OBJ_ACT_LIST = 1,
    TABLET_OBJ_ACT_SEND_DONE = 2,
    TABLET_OBJ_ACT_SEND_REMOVED = 4,
};
enum {
    TABLET_BIND_ACT_NONE = 0,
    TABLET_BIND_ACT_CREATE = 1,
    TABLET_BIND_ACT_ADDED = 2,
    TABLET_BIND_ACT_DESCRIPTOR = 4,
};
enum {
    TABLET_DEV_DESC_NAME = 1,
    TABLET_DEV_DESC_ID = 2,
    TABLET_DEV_DESC_PATH = 4,
    TABLET_DEV_DESC_BUSTYPE = 8,
    TABLET_DEV_DESC_DONE = 16,
    TABLET_DEV_ATTR_NAME = 1,
    TABLET_DEV_ATTR_ID = 2,
    TABLET_DEV_ATTR_PATH = 3,
    TABLET_DEV_ATTR_BUSTYPE = 4,
};
enum {
    TABLET_TOOL_DESC_TYPE = 1,
    TABLET_TOOL_DESC_SERIAL = 2,
    TABLET_TOOL_DESC_WACOM = 4,
    TABLET_TOOL_DESC_DONE = 8,
    TABLET_TOOL_DESC_CAP_SHIFT = 8,
    TABLET_TOOL_EV_ANNOUNCE = 1,
    TABLET_TOOL_EV_DONE = 2,
    TABLET_TOOL_EV_REMOVE = 3,
    TABLET_TOOL_EV_PROXIMITY_IN = 4,
    TABLET_TOOL_EV_PROXIMITY_OUT = 5,
    TABLET_TOOL_EV_MOTION = 6,
    TABLET_TOOL_EV_PARENT_PROX_IN = 7,
    TABLET_TOOL_EV_DOWN = 8,
    TABLET_TOOL_EV_UP = 9,
    TABLET_TOOL_EV_EVENT = 10,
    TABLET_TOOL_EV_FOCUS_GONE = 11,
    TABLET_TOOL_EV_RESOURCE_GONE = 12,
    TABLET_TOOL_EV_SET_SERIAL = 13,
    TABLET_TOOL_EV_SET_ATTR = 14,
    TABLET_TOOL_EV_ADD_CAP = 15,
    TABLET_TOOL_ACT_NONE = 0,
    TABLET_TOOL_ACT_LIST = 1,
    TABLET_TOOL_ACT_SEND_DONE = 2,
    TABLET_TOOL_ACT_SEND_REMOVED = 4,
    TABLET_TOOL_ACT_SEND_PROX_OUT = 8,
    TABLET_TOOL_ACT_SEND_PROX_IN = 16,
    TABLET_TOOL_ACT_SEND_MOTION = 32,
    TABLET_TOOL_ACT_SEND_DOWN = 64,
    TABLET_TOOL_ACT_SEND_UP = 128,
    TABLET_TOOL_ACT_SEND_EVENT = 256,
    TABLET_TOOL_ACT_SEND_ACTIVE_WINDOW = 512,
    TABLET_TOOL_ACT_SEND_ATTR = 1024,
    TABLET_TOOL_ACT_SEND_CAP = 2048,
    TABLET_TOOL_ACT_CLEAR_FOCUS = 4096,
    TABLET_TOOL_ATTR_TYPE = 1,
    TABLET_TOOL_ATTR_SERIAL = 2,
    TABLET_TOOL_ATTR_WACOM = 3,
    TABLET_CURSOR_ACT_NONE = 0,
    TABLET_CURSOR_ACT_ERROR_ROLE = 1,
    TABLET_CURSOR_ACT_SET = 2,
    TABLET_CURSOR_ACT_CLEAR = 4,
};
enum {
    TABLET_PAD_ATTR_PATH = 1,
    TABLET_PAD_ATTR_RING = 2,
    TABLET_PAD_ATTR_STRIP = 3,
    TABLET_PAD_ATTR_DIAL = 4,
    TABLET_PAD_DESC_PATH = 1,
    TABLET_PAD_DESC_BUTTONS = 2,
    TABLET_PAD_DESC_GROUP = 4,
    TABLET_PAD_DESC_RING = 8,
    TABLET_PAD_DESC_STRIP = 16,
    TABLET_PAD_DESC_DIAL = 32,
    TABLET_PAD_DESC_GROUP_DONE = 64,
    TABLET_PAD_DESC_PAD_DONE = 128,
    TABLET_PAD_EV_ANNOUNCE = 1,
    TABLET_PAD_EV_REMOVE = 2,
    TABLET_PAD_EV_ENTER = 3,
    TABLET_PAD_EV_LEAVE = 4,
    TABLET_PAD_EV_FOCUS_GONE = 5,
    TABLET_PAD_EV_RESOURCE_GONE = 6,
    TABLET_PAD_EV_BUTTON = 7,
    TABLET_PAD_EV_MODE = 8,
    TABLET_PAD_ACT_NONE = 0,
    TABLET_PAD_ACT_LIST = 1,
    TABLET_PAD_ACT_SEND_REMOVED = 2,
    TABLET_PAD_ACT_SEND_ENTER = 4,
    TABLET_PAD_ACT_SEND_LEAVE = 8,
    TABLET_PAD_ACT_SEND_BUTTON = 16,
    TABLET_PAD_ACT_SEND_MODE = 32,
    TABLET_PAD_ACT_CLEAR_FOCUS = 64,
    TABLET_PAD_AXIS_RING = 0,
    TABLET_PAD_AXIS_STRIP = 1,
    TABLET_PAD_AXIS_DIAL = 2,
    TABLET_PAD_AXIS_EV_SOURCE = 1,
    TABLET_PAD_AXIS_EV_POSITION = 2,
    TABLET_PAD_AXIS_EV_STOP = 3,
    TABLET_PAD_AXIS_EV_FRAME = 4,
    TABLET_PAD_AXIS_EV_DIAL_DELTA = 5,
    TABLET_PAD_AXIS_ACT_SOURCE = 1,
    TABLET_PAD_AXIS_ACT_POSITION = 2,
    TABLET_PAD_AXIS_ACT_STOP = 4,
    TABLET_PAD_AXIS_ACT_FRAME = 8,
    TABLET_PAD_AXIS_ACT_DIAL_DELTA = 16,
};
enum {
    TABLET_LINK_DEVICE = 0,
    TABLET_LINK_TOOL = 1,
    TABLET_LINK_PAD = 2,
    TABLET_LINK_PAD_GROUP = 3,
    TABLET_LINK_PAD_RING = 4,
    TABLET_LINK_PAD_STRIP = 5,
    TABLET_LINK_PAD_DIAL = 6,
};

static struct wl_client *tablet_client_from_token(uint64_t token) {
    return (struct wl_client *)(uintptr_t)token;
}

static uint64_t tablet_client_token(struct wl_client *client) {
    return (uint64_t)(uintptr_t)client;
}

typedef struct TabletResLink {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
    int idx;
    int kind;
} TabletResLink;

typedef struct TabletSeatRes {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
    uint32_t version;
} TabletSeatRes;

typedef struct TabletDevice {
    TabletDeviceState state;
    char name[128];
    char path[256];
    uint32_t vid, pid, bustype;
    struct wl_list res;
} TabletDevice;

typedef struct TabletToolDev {
    TabletToolState state;
    uint32_t type;
    uint64_t serial;
    uint64_t wacom_id;
    double last_x, last_y;
    uint32_t last_time;
    struct wl_list res;
} TabletToolDev;

typedef struct TabletPadDev {
    TabletPadState state;
    char path[256];
    uint32_t group_buttons[32];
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
    int remaining = 0;
    if (g_tablet.ready) {
        struct wl_list *head = NULL;
        if (lk->kind == TABLET_LINK_TOOL && lk->idx >= 0 && lk->idx < TABLET_MAX_TOOLS)
            head = &g_tablet.tools[lk->idx].res;
        else if (lk->kind == TABLET_LINK_PAD && lk->idx >= 0 && lk->idx < TABLET_MAX_PADS)
            head = &g_tablet.pads[lk->idx].res;
        if (head != NULL) {
            TabletResLink *it;
            wl_list_for_each(it, head, link) {
                if (it != lk && it->client == lk->client) remaining++;
            }
        }
        wl_list_remove(&lk->link);
        if (lk->kind == TABLET_LINK_TOOL && lk->idx >= 0 && lk->idx < g_tablet.tool_count) {
            TabletToolDev *tool = &g_tablet.tools[lk->idx];
            (void)wmwl_tablet_tool_step(&tool->state, TABLET_TOOL_EV_RESOURCE_GONE,
                0u, 0u, tablet_client_token(lk->client), remaining > 0 ? 1u : 0u);
        } else if (lk->kind == TABLET_LINK_PAD && lk->idx >= 0 && lk->idx < g_tablet.pad_count) {
            TabletPadDev *pad = &g_tablet.pads[lk->idx];
            (void)wmwl_tablet_pad_step(&pad->state, TABLET_PAD_EV_RESOURCE_GONE,
                0u, 0u, tablet_client_token(lk->client), remaining > 0 ? 1u : 0u);
        }
        free(lk);
        return;
    }
    wl_list_remove(&lk->link);
    free(lk);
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

static int tablet_surface_role_available(WmwlSurface *s) {
    if (s == NULL) return 0;
    if (s->role != WM_ROLE_NONE && s->role != WM_ROLE_CURSOR) return 0;
    if (s->xdg_surface != NULL || s->layer_surface != NULL || s->subsurface_res != NULL
        || s->input_popup_role || s->xdg_toplevel != NULL || s->xdg_popup != NULL)
        return 0;
    return 1;
}

static void tool_set_cursor_req(struct wl_client *client, struct wl_resource *res,
                                uint32_t serial, struct wl_resource *surface,
                                int32_t hotspot_x, int32_t hotspot_y) {
    if (client == NULL || res == NULL || g_tablet.host == NULL) return;
    TabletResLink *lk = wl_resource_get_user_data(res);
    if (lk == NULL || lk->idx < 0 || lk->idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[lk->idx];
    WmwlHost *h = g_tablet.host;
    WmwlSurface *s = NULL;
    uint32_t surface_id = 0u;
    uint32_t owner_ok = 0u;
    uint32_t role_ok = 0u;
    uint32_t other_tool = 0u;
    uint32_t pointer_current = 0u;
    if (surface != NULL) {
        s = wl_resource_get_user_data(surface);
        if (s != NULL && s->host == h && s->resource != NULL
            && surface_client(s) == client) {
            owner_ok = 1u;
            surface_id = s->id;
            role_ok = tablet_surface_role_available(s) ? 1u : 0u;
            for (int i = 0; i < g_tablet.tool_count; i++) {
                if (i == lk->idx) continue;
                TabletToolState *other = &g_tablet.tools[i].state;
                if (other->obj.used && !other->obj.removed && other->cursor_active
                    && other->cursor_surface_id == surface_id) {
                    other_tool = 1u;
                    break;
                }
            }
            if (h->client_cursor_mode == 1 && h->client_cursor_client == client
                && h->client_cursor_surface == s)
                pointer_current = 1u;
        }
    } else if (h->client_cursor_mode != 0 && h->client_cursor_client == client) {
        pointer_current = 1u;
    }
    uint32_t action = wmwl_tablet_tool_cursor_step(&tool->state,
        tablet_client_token(client), serial, surface != NULL ? 1u : 0u,
        surface_id, owner_ok, role_ok, other_tool, pointer_current,
        hotspot_x, hotspot_y);
    if (action & TABLET_CURSOR_ACT_ERROR_ROLE) {
        wl_resource_post_error(res, ZWP_TABLET_TOOL_V2_ERROR_ROLE,
                               "surface already has another role");
        return;
    }
    if ((action & TABLET_CURSOR_ACT_SET) && s != NULL) {
        s->role = WM_ROLE_CURSOR;
    }
}

static const struct zwp_tablet_v2_interface tablet_impl = {
    .destroy = wmwl_resource_release,
};
static const struct zwp_tablet_tool_v2_interface tool_impl = {
    .set_cursor = tool_set_cursor_req,
    .destroy = wmwl_resource_release,
};
static const struct zwp_tablet_pad_v2_interface pad_impl = {
    .set_feedback = pad_feedback_req,
    .destroy = wmwl_resource_release,
};
static const struct zwp_tablet_pad_group_v2_interface pad_group_impl = {
    .destroy = wmwl_resource_release,
};
static const struct zwp_tablet_pad_ring_v2_interface pad_ring_impl = {
    .set_feedback = ring_feedback_req,
    .destroy = wmwl_resource_release,
};
static const struct zwp_tablet_pad_strip_v2_interface pad_strip_impl = {
    .set_feedback = strip_feedback_req,
    .destroy = wmwl_resource_release,
};
static const struct zwp_tablet_pad_dial_v2_interface pad_dial_impl = {
    .set_feedback = dial_feedback_req,
    .destroy = wmwl_resource_release,
};

static TabletResLink *tablet_link_new(struct wl_client *cl, uint32_t ver,
                                      const struct wl_interface *iface,
                                      const void *impl, int idx, int kind,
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
    lk->kind = kind;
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
    int ti = (pad_idx >= 0 && pad_idx < TABLET_MAX_PADS) ? g_tablet.pads[pad_idx].state.tablet_idx : 0;
    if (ti < 0 || ti >= TABLET_MAX_DEVICES) ti = 0;
    return tablet_device_res_for(ti, cl);
}

/* --- device announcements ------------------------------------------------ */

static int tablet_client_bound(struct wl_list *head, struct wl_client *cl) {
    TabletResLink *lk;
    wl_list_for_each(lk, head, link) {
        if (lk->client == cl) return 1;
    }
    return 0;
}

static void tablet_device_send_descriptor(int idx, struct wl_resource *res) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    uint32_t plan = wmwl_tablet_device_descriptor_plan(&dev->state,
                                                       wl_resource_get_version(res));
    if ((plan & TABLET_DEV_DESC_NAME) != 0u) zwp_tablet_v2_send_name(res, dev->name);
    if ((plan & TABLET_DEV_DESC_ID) != 0u) zwp_tablet_v2_send_id(res, dev->vid, dev->pid);
    if ((plan & TABLET_DEV_DESC_PATH) != 0u) zwp_tablet_v2_send_path(res, dev->path);
    if ((plan & TABLET_DEV_DESC_BUSTYPE) != 0u)
        zwp_tablet_v2_send_bustype(res, dev->bustype);
    if ((plan & TABLET_DEV_DESC_DONE) != 0u) zwp_tablet_v2_send_done(res);
}

static void tablet_device_add_to_seat(int idx, TabletSeatRes *ts, int added_only) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    uint32_t bound = tablet_device_res_for(idx, ts->client) != NULL ? 1u : 0u;
    uint32_t actions = wmwl_tablet_seat_bind(&dev->state.obj, bound,
                                             added_only != 0 ? 1u : 0u);
    if ((actions & TABLET_BIND_ACT_CREATE) == 0u) return;
    uint32_t ver = wmwl_tablet_child_version(ts->version);
    TabletResLink *lk = tablet_link_new(ts->client, ver, &zwp_tablet_v2_interface,
                                        &tablet_impl, idx, TABLET_LINK_DEVICE,
                                        &dev->res);
    if (lk == NULL) return;
    if ((actions & TABLET_BIND_ACT_ADDED) != 0u)
        zwp_tablet_seat_v2_send_tablet_added(ts->resource, lk->resource);
    if ((actions & TABLET_BIND_ACT_DESCRIPTOR) != 0u)
        tablet_device_send_descriptor(idx, lk->resource);
}

static void tablet_device_announce_seats(int idx, int added_only) {
    TabletSeatRes *ts;
    wl_list_for_each(ts, &g_tablet.seats, link)
        tablet_device_add_to_seat(idx, ts, added_only);
}

static void tablet_device_announce(int idx, int added_only) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    uint32_t actions = wmwl_tablet_lifecycle_step(&dev->state.obj,
        TABLET_OBJ_EV_ANNOUNCE, added_only != 0 ? 1u : 0u);
    if ((actions & TABLET_OBJ_ACT_LIST) != 0u)
        tablet_device_announce_seats(idx, added_only);
}

static void tablet_device_broadcast_name(int idx, const char *name) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    uint32_t ok = wmwl_tablet_device_set_attr(&dev->state, TABLET_DEV_ATTR_NAME);
    if (ok == 0u) return;
    snprintf(dev->name, sizeof dev->name, "%s", name != NULL ? name : "");
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_name(lk->resource, dev->name);
}

static void tablet_device_broadcast_id(int idx, uint32_t vid, uint32_t pid) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    uint32_t ok = wmwl_tablet_device_set_attr(&dev->state, TABLET_DEV_ATTR_ID);
    if (ok == 0u) return;
    dev->vid = vid; dev->pid = pid;
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_id(lk->resource, vid, pid);
}

static void tablet_device_broadcast_path(int idx, const char *path) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    uint32_t ok = wmwl_tablet_device_set_attr(&dev->state, TABLET_DEV_ATTR_PATH);
    if (ok == 0u) return;
    snprintf(dev->path, sizeof dev->path, "%s", path != NULL ? path : "");
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_path(lk->resource, dev->path);
}

static void tablet_device_broadcast_bustype(int idx, uint32_t bustype) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    uint32_t ok = wmwl_tablet_device_set_attr(&dev->state, TABLET_DEV_ATTR_BUSTYPE);
    if (ok == 0u) return;
    dev->bustype = bustype;
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) {
        if (wmwl_tablet_bustype_visible(wl_resource_get_version(lk->resource)) != 0u)
            zwp_tablet_v2_send_bustype(lk->resource, bustype);
    }
}

static void tablet_device_broadcast_done(int idx) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    uint32_t actions = wmwl_tablet_lifecycle_step(&dev->state.obj,
        TABLET_OBJ_EV_DONE, 0u);
    if ((actions & TABLET_OBJ_ACT_SEND_DONE) != 0u) {
        TabletResLink *lk;
        wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_done(lk->resource);
    }
    if ((actions & TABLET_OBJ_ACT_LIST) != 0u)
        tablet_device_announce_seats(idx, 0);
}

static void tablet_device_broadcast_removed(int idx) {
    TabletDevice *dev = &g_tablet.tablets[idx];
    uint32_t actions = wmwl_tablet_lifecycle_step(&dev->state.obj,
        TABLET_OBJ_EV_REMOVE, 0u);
    if ((actions & TABLET_OBJ_ACT_SEND_REMOVED) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &dev->res, link) zwp_tablet_v2_send_removed(lk->resource);
}

/* --- tool announcements -------------------------------------------------- */

static void tablet_tool_send_proximity_out_client(int tool_idx, uint64_t client_token);

static void tool_send_descriptor(int idx, struct wl_resource *res) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint32_t plan = wmwl_tablet_tool_descriptor_plan(&tool->state);
    if ((plan & TABLET_TOOL_DESC_TYPE) != 0u)
        zwp_tablet_tool_v2_send_type(res, tool->type);
    if ((plan & TABLET_TOOL_DESC_SERIAL) != 0u)
        zwp_tablet_tool_v2_send_hardware_serial(res, (uint32_t)(tool->serial >> 32),
                                               (uint32_t)(tool->serial & 0xFFFFFFFFu));
    if ((plan & TABLET_TOOL_DESC_WACOM) != 0u)
        zwp_tablet_tool_v2_send_hardware_id_wacom(res, (uint32_t)(tool->wacom_id >> 32),
                                                  (uint32_t)(tool->wacom_id & 0xFFFFFFFFu));
    for (uint32_t cap = 1u; cap <= 6u; cap++) {
        if ((plan & (1u << (TABLET_TOOL_DESC_CAP_SHIFT + cap))) != 0u)
            zwp_tablet_tool_v2_send_capability(res, cap);
    }
    if ((plan & TABLET_TOOL_DESC_DONE) != 0u) zwp_tablet_tool_v2_send_done(res);
}

static void tablet_tool_add_to_seat(int idx, TabletSeatRes *ts, int added_only) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint32_t bound = tablet_client_bound(&tool->res, ts->client) ? 1u : 0u;
    uint32_t actions = wmwl_tablet_seat_bind(&tool->state.obj, bound,
                                             added_only != 0 ? 1u : 0u);
    if ((actions & TABLET_BIND_ACT_CREATE) == 0u) return;
    uint32_t ver = wmwl_tablet_child_version(ts->version);
    TabletResLink *lk = tablet_link_new(ts->client, ver, &zwp_tablet_tool_v2_interface,
                                        &tool_impl, idx, TABLET_LINK_TOOL, &tool->res);
    if (lk == NULL) return;
    if ((actions & TABLET_BIND_ACT_ADDED) != 0u)
        zwp_tablet_seat_v2_send_tool_added(ts->resource, lk->resource);
    if ((actions & TABLET_BIND_ACT_DESCRIPTOR) != 0u)
        tool_send_descriptor(idx, lk->resource);
}

static void tablet_tool_announce_seats(int idx, int added_only) {
    TabletSeatRes *ts;
    wl_list_for_each(ts, &g_tablet.seats, link)
        tablet_tool_add_to_seat(idx, ts, added_only);
}

static void tablet_tool_announce(int idx, int added_only) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_ANNOUNCE, 0u, 0u, 0u, added_only != 0 ? 1u : 0u);
    if ((actions & TABLET_TOOL_ACT_LIST) != 0u)
        tablet_tool_announce_seats(idx, added_only);
}

static void tablet_tool_broadcast_type(int idx, uint32_t type) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_SET_ATTR, TABLET_TOOL_ATTR_TYPE, 0u, 0u, 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_ATTR) == 0u) return;
    tool->type = type;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) zwp_tablet_tool_v2_send_type(lk->resource, type);
}

static void tablet_tool_broadcast_serial(int idx, uint64_t serial) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_SET_ATTR, TABLET_TOOL_ATTR_SERIAL, 0u, 0u, 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_ATTR) == 0u) return;
    tool->serial = serial;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link)
        zwp_tablet_tool_v2_send_hardware_serial(lk->resource, (uint32_t)(serial >> 32),
                                               (uint32_t)(serial & 0xFFFFFFFFu));
}

static void tablet_tool_broadcast_wacom(int idx, uint64_t id) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_SET_ATTR, TABLET_TOOL_ATTR_WACOM, 0u, 0u, 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_ATTR) == 0u) return;
    tool->wacom_id = id;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link)
        zwp_tablet_tool_v2_send_hardware_id_wacom(lk->resource, (uint32_t)(id >> 32),
                                                  (uint32_t)(id & 0xFFFFFFFFu));
}

static void tablet_tool_broadcast_cap(int idx, uint32_t cap) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_ADD_CAP, cap, 0u, 0u, 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_CAP) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) zwp_tablet_tool_v2_send_capability(lk->resource, cap);
}

static void tablet_tool_broadcast_done(int idx) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_DONE, 0u, 0u, 0u, 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_DONE) != 0u) {
        TabletResLink *lk;
        wl_list_for_each(lk, &tool->res, link) zwp_tablet_tool_v2_send_done(lk->resource);
    }
    if ((actions & TABLET_TOOL_ACT_LIST) != 0u)
        tablet_tool_announce_seats(idx, 0);
}

static void tablet_tool_broadcast_removed(int idx) {
    TabletToolDev *tool = &g_tablet.tools[idx];
    uint64_t old_focus = tool->state.focus_client;
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_REMOVE, 0u, 0u, 0u, 0u);
    if (actions == TABLET_TOOL_ACT_NONE) return;
    if ((actions & TABLET_TOOL_ACT_SEND_PROX_OUT) != 0u)
        tablet_tool_send_proximity_out_client(idx, old_focus);
    if ((actions & TABLET_TOOL_ACT_SEND_REMOVED) != 0u) {
        TabletResLink *lk;
        wl_list_for_each(lk, &tool->res, link)
            zwp_tablet_tool_v2_send_removed(lk->resource);
    }
}

/* --- pad announcements --------------------------------------------------- */

static void pad_send_full(int idx, struct wl_resource *pad_res) {
    TabletPadDev *pad = &g_tablet.pads[idx];
    uint32_t ver = wmwl_tablet_child_version(wl_resource_get_version(pad_res));
    uint32_t plan = wmwl_tablet_pad_descriptor_plan(&pad->state, ver);
    if ((plan & TABLET_PAD_DESC_PATH) != 0u)
        zwp_tablet_pad_v2_send_path(pad_res, pad->path);
    if ((plan & TABLET_PAD_DESC_BUTTONS) != 0u)
        zwp_tablet_pad_v2_send_buttons(pad_res, pad->state.buttons);
    struct wl_client *cl = wl_resource_get_client(pad_res);
    if ((plan & TABLET_PAD_DESC_GROUP) != 0u) {
        TabletResLink *glk = tablet_link_new(cl, ver, &zwp_tablet_pad_group_v2_interface,
                                             &pad_group_impl, idx,
                                             TABLET_LINK_PAD_GROUP, &pad->group_res);
        if (glk != NULL) {
            struct wl_resource *group = glk->resource;
            zwp_tablet_pad_v2_send_group(pad_res, group);
            struct wl_array buttons;
            wl_array_init(&buttons);
            if (pad->state.group_button_count > 0u) {
                for (uint32_t i = 0; i < pad->state.group_button_count; i++) {
                    uint32_t *p = wl_array_add(&buttons, sizeof *p);
                    if (p != NULL) *p = pad->group_buttons[i];
                }
            } else {
                for (uint32_t i = 0; i < pad->state.buttons; i++) {
                    uint32_t *p = wl_array_add(&buttons, sizeof *p);
                    if (p != NULL) *p = i;
                }
            }
            zwp_tablet_pad_group_v2_send_buttons(group, &buttons);
            wl_array_release(&buttons);
            zwp_tablet_pad_group_v2_send_modes(group,
                pad->state.modes_count > 0u ? pad->state.modes_count : 1u);
            if ((plan & TABLET_PAD_DESC_RING) != 0u) {
                TabletResLink *rlk = tablet_link_new(cl, ver,
                    &zwp_tablet_pad_ring_v2_interface, &pad_ring_impl, idx,
                    TABLET_LINK_PAD_RING, &pad->ring_res);
                if (rlk != NULL)
                    zwp_tablet_pad_group_v2_send_ring(group, rlk->resource);
            }
            if ((plan & TABLET_PAD_DESC_STRIP) != 0u) {
                TabletResLink *slk = tablet_link_new(cl, ver,
                    &zwp_tablet_pad_strip_v2_interface, &pad_strip_impl, idx,
                    TABLET_LINK_PAD_STRIP, &pad->strip_res);
                if (slk != NULL)
                    zwp_tablet_pad_group_v2_send_strip(group, slk->resource);
            }
            if ((plan & TABLET_PAD_DESC_DIAL) != 0u) {
                TabletResLink *dlk = tablet_link_new(cl, ver,
                    &zwp_tablet_pad_dial_v2_interface, &pad_dial_impl, idx,
                    TABLET_LINK_PAD_DIAL, &pad->dial_res);
                if (dlk != NULL)
                    zwp_tablet_pad_group_v2_send_dial(group, dlk->resource);
            }
            if ((plan & TABLET_PAD_DESC_GROUP_DONE) != 0u)
                zwp_tablet_pad_group_v2_send_done(group);
        }
    }
    if ((plan & TABLET_PAD_DESC_PAD_DONE) != 0u)
        zwp_tablet_pad_v2_send_done(pad_res);
}

static void tablet_pad_add_to_seat(int idx, TabletSeatRes *ts) {
    TabletPadDev *pad = &g_tablet.pads[idx];
    uint32_t bound = tablet_client_bound(&pad->res, ts->client) ? 1u : 0u;
    uint32_t actions = wmwl_tablet_seat_bind(&pad->state.obj, bound, 0u);
    if ((actions & TABLET_BIND_ACT_CREATE) == 0u) return;
    uint32_t ver = wmwl_tablet_child_version(ts->version);
    TabletResLink *lk = tablet_link_new(ts->client, ver, &zwp_tablet_pad_v2_interface,
                                        &pad_impl, idx, TABLET_LINK_PAD, &pad->res);
    if (lk == NULL) return;
    if ((actions & TABLET_BIND_ACT_ADDED) != 0u)
        zwp_tablet_seat_v2_send_pad_added(ts->resource, lk->resource);
    if ((actions & TABLET_BIND_ACT_DESCRIPTOR) != 0u)
        pad_send_full(idx, lk->resource);
}

static void tablet_pad_announce(int idx) {
    TabletPadDev *pad = &g_tablet.pads[idx];
    uint32_t actions = wmwl_tablet_pad_step(&pad->state,
        TABLET_PAD_EV_ANNOUNCE, 0u, 0u, 0u, 0u);
    if ((actions & TABLET_PAD_ACT_LIST) == 0u) return;
    TabletSeatRes *ts;
    wl_list_for_each(ts, &g_tablet.seats, link)
        tablet_pad_add_to_seat(idx, ts);
}

static void tablet_pad_broadcast_removed(int idx) {
    TabletPadDev *pad = &g_tablet.pads[idx];
    uint32_t actions = wmwl_tablet_pad_step(&pad->state,
        TABLET_PAD_EV_REMOVE, 0u, 0u, 0u, 0u);
    if ((actions & TABLET_PAD_ACT_SEND_REMOVED) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->res, link) zwp_tablet_pad_v2_send_removed(lk->resource);
}

/* --- host-injected / DRM device registration ----------------------------- */

int32_t host_tablet_add(WmwlHost *h, const char *name, uint32_t vid, uint32_t pid,
                        const char *path, uint32_t bustype) {
    if (h == NULL) return -1;
    int32_t idx = wmwl_tablet_slot_index((uint32_t)g_tablet.tablet_count,
                                         TABLET_MAX_DEVICES);
    if (idx < 0) return -1;
    g_tablet.tablet_count++;
    TabletDevice *dev = &g_tablet.tablets[idx];
    memset(dev, 0, sizeof *dev);
    wl_list_init(&dev->res);
    uint32_t has_name = 0u, has_vid = 0u, has_path = 0u, has_bustype = 0u;
    if (name != NULL && name[0] != 0) {
        snprintf(dev->name, sizeof dev->name, "%s", name);
        has_name = 1u;
    }
    if (vid != 0u || pid != 0u) {
        dev->vid = vid; dev->pid = pid;
        has_vid = 1u;
    }
    if (path != NULL && path[0] != 0) {
        snprintf(dev->path, sizeof dev->path, "%s", path);
        has_path = 1u;
    }
    if (bustype != 0u) {
        dev->bustype = bustype;
        has_bustype = 1u;
    }
    wmwl_tablet_device_init(&dev->state, has_name, has_vid, has_path, has_bustype);
    tablet_device_announce(idx, 0);
    return idx;
}

int32_t host_tablet_tool_add(WmwlHost *h, uint32_t type, uint64_t serial,
                             uint64_t wacom_id, uint32_t caps_mask) {
    if (h == NULL) return -1;
    int32_t idx = wmwl_tablet_slot_index((uint32_t)g_tablet.tool_count,
                                         TABLET_MAX_TOOLS);
    if (idx < 0) return -1;
    g_tablet.tool_count++;
    TabletToolDev *tool = &g_tablet.tools[idx];
    memset(tool, 0, sizeof *tool);
    wl_list_init(&tool->res);
    uint32_t flags = 0u;
    tool->type = type;
    tool->serial = serial;
    tool->wacom_id = wacom_id;
    if (type != 0u) flags |= 1u;
    if (serial != 0u) flags |= 2u;
    if (wacom_id != 0u) flags |= 4u;
    wmwl_tablet_tool_init(&tool->state, flags, caps_mask);
    tablet_tool_announce(idx, 0);
    return idx;
}

int32_t host_tablet_pad_add(WmwlHost *h, const char *path, uint32_t buttons,
                            int has_ring, int has_strip, int has_dial) {
    if (h == NULL) return -1;
    int32_t idx = wmwl_tablet_slot_index((uint32_t)g_tablet.pad_count,
                                         TABLET_MAX_PADS);
    if (idx < 0) return -1;
    g_tablet.pad_count++;
    TabletPadDev *pad = &g_tablet.pads[idx];
    memset(pad, 0, sizeof *pad);
    wl_list_init(&pad->res);
    wl_list_init(&pad->group_res);
    wl_list_init(&pad->ring_res);
    wl_list_init(&pad->strip_res);
    wl_list_init(&pad->dial_res);
    uint32_t has_path = 0u;
    if (path != NULL && path[0] != 0) {
        snprintf(pad->path, sizeof pad->path, "%s", path);
        has_path = 1u;
    }
    wmwl_tablet_pad_init(&pad->state, has_path, buttons > 0u ? 1u : 0u, buttons,
                         has_ring != 0 ? 1u : 0u, has_strip != 0 ? 1u : 0u,
                         has_dial != 0 ? 1u : 0u);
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

static int tablet_tool_target_valid(WmwlSurface *target, struct wl_client **out_cl) {
    struct wl_client *cl = NULL;
    if (target != NULL) cl = surface_client(target);
    if (out_cl != NULL) *out_cl = cl;
    return target != NULL && target->resource != NULL && cl != NULL;
}

static void tablet_tool_send_proximity_in_target(int tool_idx, WmwlSurface *target) {
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    struct wl_client *cl = surface_client(target);
    if (cl == NULL || target->resource == NULL) return;
    uint32_t serial = wl_display_next_serial(g_tablet.host->display);
    (void)wmwl_tablet_tool_step(&tool->state, TABLET_TOOL_EV_SET_SERIAL,
                                serial, 0u, 0u, 0u);
    wl_fixed_t fx, fy;
    tablet_tool_local(target, tool->last_x, tool->last_y, &fx, &fy);
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (lk->client != cl) continue;
        struct wl_resource *tres = tablet_device_res_for(tool->state.tablet_idx, cl);
        if (tres == NULL) continue;
        zwp_tablet_tool_v2_send_proximity_in(lk->resource, serial, tres, target->resource);
        zwp_tablet_tool_v2_send_motion(lk->resource, fx, fy);
    }
}

static void tablet_tool_send_proximity_out_client(int tool_idx, uint64_t client_token) {
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    struct wl_client *focus = tablet_client_from_token(client_token);
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (focus != NULL && lk->client != focus) continue;
        zwp_tablet_tool_v2_send_proximity_out(lk->resource);
    }
}

static void tablet_tool_send_proximity_out(int tool_idx) {
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    uint64_t old_focus = tool->state.focus_client;
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_PROXIMITY_OUT, 0u, 0u, 0u, 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_PROX_OUT) != 0u)
        tablet_tool_send_proximity_out_client(tool_idx, old_focus);
}

void host_tablet_tool_proximity_in(WmwlHost *h, int tool_idx, int tablet_idx,
                                   double x, double y, uint32_t time) {
    if (h == NULL || tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    tool->last_x = x;
    tool->last_y = y;
    tool->last_time = time;
    WmwlSurface *target = tablet_tool_target_surface(h, x, y);
    struct wl_client *cl = NULL;
    int valid = tablet_tool_target_valid(target, &cl);
    uint64_t old_focus = tool->state.focus_client;
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_PROXIMITY_IN, (uint32_t)tablet_idx,
        valid ? target->id : 0u, valid ? tablet_client_token(cl) : 0u,
        valid ? 1u : 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_PROX_OUT) != 0u)
        tablet_tool_send_proximity_out_client(tool_idx, old_focus);
    if ((actions & TABLET_TOOL_ACT_SEND_PROX_IN) != 0u && target != NULL)
        tablet_tool_send_proximity_in_target(tool_idx, target);
}

void host_tablet_tool_proximity_out(WmwlHost *h, int tool_idx, uint32_t time) {
    (void)h; (void)time;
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
    struct wl_client *cl = NULL;
    int valid = tablet_tool_target_valid(target, &cl);
    uint64_t old_focus = tool->state.focus_client;
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_MOTION, 0u, valid ? target->id : 0u,
        valid ? tablet_client_token(cl) : 0u, valid ? 1u : 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_PROX_OUT) != 0u)
        tablet_tool_send_proximity_out_client(tool_idx, old_focus);
    if ((actions & TABLET_TOOL_ACT_SEND_PROX_IN) != 0u && target != NULL) {
        tablet_tool_send_proximity_in_target(tool_idx, target);
        return;
    }
    if ((actions & TABLET_TOOL_ACT_SEND_MOTION) == 0u || !valid) return;
    wl_fixed_t fx, fy;
    tablet_tool_local(target, x, y, &fx, &fy);
    uint64_t focus_token = tool->state.focus_client;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (focus_token != 0u
            && tablet_client_token(lk->client) != focus_token) continue;
        zwp_tablet_tool_v2_send_motion(lk->resource, fx, fy);
    }
}

void host_tablet_tool_down(WmwlHost *h, int tool_idx, uint32_t time) {
    if (h == NULL || tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    uint32_t flags = h->session_lock == NULL ? 1u : 0u;
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_DOWN, 0u, 0u, 0u, flags);
    if ((actions & TABLET_TOOL_ACT_SEND_DOWN) == 0u) return;
    uint32_t serial = wl_display_next_serial(h->display);
    uint64_t focus_token = tool->state.focus_client;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (focus_token != 0u
            && tablet_client_token(lk->client) != focus_token) continue;
        zwp_tablet_tool_v2_send_down(lk->resource, serial);
    }
    if ((actions & TABLET_TOOL_ACT_SEND_ACTIVE_WINDOW) != 0u
        && h->session_lock == NULL) {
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
    if (h == NULL || tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    tool->last_time = time;
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_UP, 0u, 0u, 0u, 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_UP) == 0u) return;
    uint64_t focus_token = tool->state.focus_client;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (focus_token != 0u
            && tablet_client_token(lk->client) != focus_token) continue;
        zwp_tablet_tool_v2_send_up(lk->resource);
    }
}

static void tablet_tool_send_all(int tool_idx, int kind, uint32_t a, uint32_t b,
                                 wl_fixed_t fa, wl_fixed_t fb) {
    if (tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    uint32_t flags = (kind == 6 && (fa != 0 || a != 0u)) ? 1u : 0u;
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_EVENT, (uint32_t)kind, 0u, 0u, flags);
    if ((actions & TABLET_TOOL_ACT_SEND_EVENT) == 0u) return;
    uint64_t focus_token = tool->state.focus_client;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (focus_token != 0u
            && tablet_client_token(lk->client) != focus_token) continue;
        switch (kind) {
        case 0: zwp_tablet_tool_v2_send_pressure(lk->resource, a); break;
        case 1: zwp_tablet_tool_v2_send_distance(lk->resource, a); break;
        case 2: zwp_tablet_tool_v2_send_tilt(lk->resource, fa, fb); break;
        case 3: zwp_tablet_tool_v2_send_rotation(lk->resource, fa); break;
        case 4: zwp_tablet_tool_v2_send_slider(lk->resource, (int32_t)a); break;
        case 5: zwp_tablet_tool_v2_send_wheel(lk->resource, fa, (int32_t)b); break;
        case 6: {
            uint32_t state = wmwl_tablet_button_state(fa != 0 ? 1u : 0u);
            zwp_tablet_tool_v2_send_button(lk->resource, a, b, state);
            break;
        }
        case 7: zwp_tablet_tool_v2_send_frame(lk->resource, a); break;
        default: break;
        }
    }
}

void host_tablet_tool_pressure(WmwlHost *h, int tool_idx, uint32_t pressure) {
    (void)h;
    tablet_tool_send_all(tool_idx, 0, pressure, 0, 0, 0);
}
void host_tablet_tool_distance(WmwlHost *h, int tool_idx, uint32_t distance) {
    (void)h;
    tablet_tool_send_all(tool_idx, 1, distance, 0, 0, 0);
}
void host_tablet_tool_tilt(WmwlHost *h, int tool_idx, wl_fixed_t tx, wl_fixed_t ty) {
    (void)h;
    tablet_tool_send_all(tool_idx, 2, 0, 0, tx, ty);
}
void host_tablet_tool_rotation(WmwlHost *h, int tool_idx, wl_fixed_t deg) {
    (void)h;
    tablet_tool_send_all(tool_idx, 3, 0, 0, deg, 0);
}
void host_tablet_tool_slider(WmwlHost *h, int tool_idx, int32_t position) {
    (void)h;
    tablet_tool_send_all(tool_idx, 4, (uint32_t)position, 0, 0, 0);
}
void host_tablet_tool_wheel(WmwlHost *h, int tool_idx, wl_fixed_t degrees, int32_t clicks) {
    (void)h;
    tablet_tool_send_all(tool_idx, 5, 0, (uint32_t)clicks, degrees, 0);
}
void host_tablet_tool_button(WmwlHost *h, int tool_idx, uint32_t button, int pressed) {
    if (h == NULL || tool_idx < 0 || tool_idx >= g_tablet.tool_count) return;
    TabletToolDev *tool = &g_tablet.tools[tool_idx];
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_EVENT, 6u, 0u, 0u, pressed != 0 ? 1u : 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_EVENT) == 0u) return;
    uint32_t serial = wl_display_next_serial(h->display);
    uint32_t state = wmwl_tablet_button_state(pressed != 0 ? 1u : 0u);
    uint64_t focus_token = tool->state.focus_client;
    TabletResLink *lk;
    wl_list_for_each(lk, &tool->res, link) {
        if (focus_token != 0u
            && tablet_client_token(lk->client) != focus_token) continue;
        zwp_tablet_tool_v2_send_button(lk->resource, serial, button, state);
    }
}
void host_tablet_tool_frame(WmwlHost *h, int tool_idx, uint32_t time) {
    (void)h;
    tablet_tool_send_all(tool_idx, 7, time, 0, 0, 0);
}

/* --- pad event delivery -------------------------------------------------- */

void host_tablet_pad_button(WmwlHost *h, int pad_idx, uint32_t time, uint32_t button,
                            int pressed) {
    (void)h;
    if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_step(&pad->state,
        TABLET_PAD_EV_BUTTON, 0u, 0u, 0u, 0u);
    if ((actions & TABLET_PAD_ACT_SEND_BUTTON) == 0u) return;
    uint32_t state = wmwl_tablet_button_state(pressed != 0 ? 1u : 0u);
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->res, link) {
        zwp_tablet_pad_v2_send_button(lk->resource, time, button, state);
    }
}

void host_tablet_pad_ring_source(WmwlHost *h, int pad_idx, uint32_t source) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_RING, TABLET_PAD_AXIS_EV_SOURCE, (int32_t)source);
    if ((actions & TABLET_PAD_AXIS_ACT_SOURCE) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->ring_res, link)
        zwp_tablet_pad_ring_v2_send_source(lk->resource, source);
}
void host_tablet_pad_ring_angle(WmwlHost *h, int pad_idx, wl_fixed_t degrees) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_RING, TABLET_PAD_AXIS_EV_POSITION, 0);
    if ((actions & TABLET_PAD_AXIS_ACT_POSITION) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->ring_res, link)
        zwp_tablet_pad_ring_v2_send_angle(lk->resource, degrees);
}
void host_tablet_pad_ring_stop(WmwlHost *h, int pad_idx) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_RING, TABLET_PAD_AXIS_EV_STOP, 0);
    if ((actions & TABLET_PAD_AXIS_ACT_STOP) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->ring_res, link)
        zwp_tablet_pad_ring_v2_send_stop(lk->resource);
}
void host_tablet_pad_ring_frame(WmwlHost *h, int pad_idx, uint32_t time) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_RING, TABLET_PAD_AXIS_EV_FRAME, 0);
    if ((actions & TABLET_PAD_AXIS_ACT_FRAME) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->ring_res, link)
        zwp_tablet_pad_ring_v2_send_frame(lk->resource, time);
}
void host_tablet_pad_strip_source(WmwlHost *h, int pad_idx, uint32_t source) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_STRIP, TABLET_PAD_AXIS_EV_SOURCE, (int32_t)source);
    if ((actions & TABLET_PAD_AXIS_ACT_SOURCE) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->strip_res, link)
        zwp_tablet_pad_strip_v2_send_source(lk->resource, source);
}
void host_tablet_pad_strip_position(WmwlHost *h, int pad_idx, uint32_t position) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_STRIP, TABLET_PAD_AXIS_EV_POSITION, 0);
    if ((actions & TABLET_PAD_AXIS_ACT_POSITION) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->strip_res, link)
        zwp_tablet_pad_strip_v2_send_position(lk->resource, position);
}
void host_tablet_pad_strip_stop(WmwlHost *h, int pad_idx) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_STRIP, TABLET_PAD_AXIS_EV_STOP, 0);
    if ((actions & TABLET_PAD_AXIS_ACT_STOP) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->strip_res, link)
        zwp_tablet_pad_strip_v2_send_stop(lk->resource);
}
void host_tablet_pad_strip_frame(WmwlHost *h, int pad_idx, uint32_t time) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_STRIP, TABLET_PAD_AXIS_EV_FRAME, 0);
    if ((actions & TABLET_PAD_AXIS_ACT_FRAME) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->strip_res, link)
        zwp_tablet_pad_strip_v2_send_frame(lk->resource, time);
}
void host_tablet_pad_dial_delta(WmwlHost *h, int pad_idx, int32_t value120) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_DIAL, TABLET_PAD_AXIS_EV_DIAL_DELTA, value120);
    if ((actions & TABLET_PAD_AXIS_ACT_DIAL_DELTA) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->dial_res, link)
        zwp_tablet_pad_dial_v2_send_delta(lk->resource, value120);
}
void host_tablet_pad_dial_frame(WmwlHost *h, int pad_idx, uint32_t time) {
    (void)h; if (pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_axis_step(&pad->state,
        TABLET_PAD_AXIS_DIAL, TABLET_PAD_AXIS_EV_FRAME, 0);
    if ((actions & TABLET_PAD_AXIS_ACT_FRAME) == 0u) return;
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->dial_res, link)
        zwp_tablet_pad_dial_v2_send_frame(lk->resource, time);
}

static void tablet_pad_send_leave_client(int pad_idx, uint64_t client_token,
                                         WmwlSurface *s) {
    if (s == NULL || s->resource == NULL) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    if (g_tablet.host == NULL) return;
    uint32_t serial = wl_display_next_serial(g_tablet.host->display);
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->res, link) {
        if (tablet_client_token(lk->client) != client_token) continue;
        zwp_tablet_pad_v2_send_leave(lk->resource, serial, s->resource);
    }
}

void host_tablet_pad_leave(WmwlHost *h, int pad_idx, uint32_t time) {
    (void)time;
    if (h == NULL) h = g_tablet.host;
    if (h == NULL || pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint64_t old_focus = pad->state.focus_client;
    WmwlSurface *s = pad->state.focus_surface_id != 0u
        ? surface_by_id(h, pad->state.focus_surface_id) : NULL;
    int valid = s != NULL && s->resource != NULL;
    uint32_t actions = wmwl_tablet_pad_step(&pad->state,
        TABLET_PAD_EV_LEAVE, 0u, 0u, 0u, valid ? 1u : 0u);
    if ((actions & TABLET_PAD_ACT_SEND_LEAVE) != 0u && valid)
        tablet_pad_send_leave_client(pad_idx, old_focus, s);
}

void host_tablet_pad_enter(WmwlHost *h, int pad_idx, uint32_t time) {
    (void)time;
    if (h == NULL || pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    WmwlSurface *s = h->focused;
    if (s == NULL || s->resource == NULL) return;
    struct wl_client *cl = surface_client(s);
    if (cl == NULL) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint64_t cl_token = tablet_client_token(cl);
    if (pad->state.focus_surface_id == s->id
        && pad->state.focus_client == cl_token) return;
    uint64_t old_focus = pad->state.focus_client;
    uint32_t old_surface_id = pad->state.focus_surface_id;
    uint32_t has_tablet = tablet_pad_tablet_res(pad_idx, cl) != NULL ? 1u : 0u;
    uint32_t actions = wmwl_tablet_pad_step(&pad->state,
        TABLET_PAD_EV_ENTER, 0u, s->id, cl_token, has_tablet);
    if ((actions & TABLET_PAD_ACT_SEND_LEAVE) != 0u && old_surface_id != 0u) {
        WmwlSurface *old_s = surface_by_id(h, old_surface_id);
        tablet_pad_send_leave_client(pad_idx, old_focus, old_s);
    }
    if ((actions & TABLET_PAD_ACT_SEND_ENTER) != 0u) {
        uint32_t serial = wl_display_next_serial(h->display);
        TabletResLink *lk;
        wl_list_for_each(lk, &pad->res, link) {
            if (lk->client != cl) continue;
            struct wl_resource *tres = tablet_pad_tablet_res(pad_idx, cl);
            if (tres == NULL) continue;
            zwp_tablet_pad_v2_send_enter(lk->resource, serial, tres, s->resource);
        }
    }
}

void host_tablet_pad_mode(WmwlHost *h, int pad_idx, uint32_t time, uint32_t mode) {
    if (h == NULL || pad_idx < 0 || pad_idx >= g_tablet.pad_count) return;
    TabletPadDev *pad = &g_tablet.pads[pad_idx];
    uint32_t actions = wmwl_tablet_pad_step(&pad->state,
        TABLET_PAD_EV_MODE, mode, 0u, 0u, 0u);
    if ((actions & TABLET_PAD_ACT_SEND_MODE) == 0u) return;
    uint32_t serial = wl_display_next_serial(h->display);
    TabletResLink *lk;
    wl_list_for_each(lk, &pad->group_res, link)
        zwp_tablet_pad_group_v2_send_mode_switch(lk->resource, time, serial, mode);
}

/* Surface focus loss hook: clear tool/pad focus while the wl_surface
 * resource is still live so pending proximity_out/leave events can be sent
 * before surface destruction completes. */
void tablet_surface_gone(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL || !g_tablet.ready || g_tablet.host != h) return;
    for (int i = 0; i < g_tablet.tool_count; i++) {
        TabletToolDev *tool = &g_tablet.tools[i];
        uint64_t old_focus = tool->state.focus_client;
        uint32_t actions = wmwl_tablet_tool_step(&tool->state,
            TABLET_TOOL_EV_FOCUS_GONE, s->id, 0u, 0u, 0u);
        if ((actions & TABLET_TOOL_ACT_SEND_PROX_OUT) != 0u)
            tablet_tool_send_proximity_out_client(i, old_focus);
    }
    for (int i = 0; i < g_tablet.pad_count; i++) {
        TabletPadDev *pad = &g_tablet.pads[i];
        uint64_t old_focus = pad->state.focus_client;
        uint32_t actions = wmwl_tablet_pad_step(&pad->state,
            TABLET_PAD_EV_FOCUS_GONE, s->id, 0u, 0u, 0u);
        if ((actions & TABLET_PAD_ACT_SEND_LEAVE) != 0u)
            tablet_pad_send_leave_client(i, old_focus, s);
    }
}

/* --- seat/manager resources ---------------------------------------------- */

static void tablet_seat_resource_destroy(struct wl_resource *res) {
    TabletSeatRes *ts = wl_resource_get_user_data(res);
    if (ts == NULL) return;
    wl_list_remove(&ts->link);
    free(ts);
}

static const struct zwp_tablet_seat_v2_interface tablet_seat_impl = {
    .destroy = wmwl_resource_release,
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
    for (int i = 0; i < g_tablet.tablet_count; i++)
        tablet_device_add_to_seat(i, ts, 0);
    for (int i = 0; i < g_tablet.tool_count; i++)
        tablet_tool_add_to_seat(i, ts, 0);
    for (int i = 0; i < g_tablet.pad_count; i++)
        tablet_pad_add_to_seat(i, ts);
}

static const struct zwp_tablet_manager_v2_interface tablet_manager_impl = {
    .get_tablet_seat = tablet_manager_get_seat,
    .destroy = wmwl_resource_release,
};

static void tablet_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwp_tablet_manager_v2_interface,
                                                 wmwl_tablet_manager_version(version), id);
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
    uint64_t old_focus = tool->state.focus_client;
    uint32_t actions = wmwl_tablet_tool_step(&tool->state,
        TABLET_TOOL_EV_PARENT_PROX_IN, (uint32_t)tablet_idx, 0u, 0u, 0u);
    if ((actions & TABLET_TOOL_ACT_SEND_PROX_OUT) != 0u)
        tablet_tool_send_proximity_out_client(idx, old_focus);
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
    if (tool->state.proximity_pending) {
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
    if (wmwl_tablet_pad_set_attr(&g_tablet.pads[idx].state, TABLET_PAD_ATTR_PATH) == 0u)
        return;
    if (path != NULL) snprintf(g_tablet.pads[idx].path, sizeof g_tablet.pads[idx].path, "%s", path);
}
static void parent_pad_buttons(void *data, struct zwp_tablet_pad_v2 *p, uint32_t buttons) {
    (void)p; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS) return;
    (void)wmwl_tablet_pad_set_buttons(&g_tablet.pads[idx].state, buttons);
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
    (void)wmwl_tablet_pad_set_attr(&g_tablet.pads[idx].state, TABLET_PAD_ATTR_RING);
    zwp_tablet_pad_ring_v2_add_listener(ring, &parent_ring_listener, (void *)(intptr_t)idx);
}
static void parent_group_strip(void *data, struct zwp_tablet_pad_group_v2 *g,
                               struct zwp_tablet_pad_strip_v2 *strip) {
    (void)g; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS || strip == NULL) return;
    (void)wmwl_tablet_pad_set_attr(&g_tablet.pads[idx].state, TABLET_PAD_ATTR_STRIP);
    zwp_tablet_pad_strip_v2_add_listener(strip, &parent_strip_listener, (void *)(intptr_t)idx);
}
static void parent_group_dial(void *data, struct zwp_tablet_pad_group_v2 *g,
                              struct zwp_tablet_pad_dial_v2 *dial) {
    (void)g; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS || dial == NULL) return;
    (void)wmwl_tablet_pad_set_attr(&g_tablet.pads[idx].state, TABLET_PAD_ATTR_DIAL);
    zwp_tablet_pad_dial_v2_add_listener(dial, &parent_dial_listener, (void *)(intptr_t)idx);
}
static void parent_group_buttons(void *data, struct zwp_tablet_pad_group_v2 *g,
                                 struct wl_array *buttons) {
    (void)g; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS || buttons == NULL) return;
    TabletPadDev *pad = &g_tablet.pads[idx];
    wmwl_tablet_pad_reset_group_buttons(&pad->state);
    uint32_t *b;
    wl_array_for_each(b, buttons) {
        int32_t slot = wmwl_tablet_pad_add_group_button(&pad->state);
        if (slot < 0) break;
        pad->group_buttons[slot] = *b;
    }
}
static void parent_group_modes(void *data, struct zwp_tablet_pad_group_v2 *g, uint32_t modes) {
    (void)g; int idx = (int)(intptr_t)data;
    if (idx < 0 || idx >= TABLET_MAX_PADS) return;
    (void)wmwl_tablet_pad_set_modes(&g_tablet.pads[idx].state, modes);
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
    if (id == NULL) return;
    int32_t slot = wmwl_tablet_slot_index((uint32_t)g_tablet.tablet_count,
                                          TABLET_MAX_DEVICES);
    if (slot < 0) return;
    int idx = slot;
    g_tablet.tablet_count++;
    TabletDevice *dev = &g_tablet.tablets[idx];
    memset(dev, 0, sizeof *dev);
    wl_list_init(&dev->res);
    wmwl_tablet_device_init(&dev->state, 0u, 0u, 0u, 0u);
    g_tablet.parent_tablets[idx] = id;
    g_tablet.parent_tablet_idx[idx] = idx;
    zwp_tablet_v2_add_listener(id, &parent_tablet_listener, (void *)(intptr_t)idx);
    tablet_device_announce(idx, 1);
}

static void parent_seat_tool_added(void *data, struct zwp_tablet_seat_v2 *seat,
                                   struct zwp_tablet_tool_v2 *id) {
    (void)data; (void)seat;
    if (id == NULL) return;
    int32_t slot = wmwl_tablet_slot_index((uint32_t)g_tablet.tool_count,
                                          TABLET_MAX_TOOLS);
    if (slot < 0) return;
    int idx = slot;
    g_tablet.tool_count++;
    TabletToolDev *tool = &g_tablet.tools[idx];
    memset(tool, 0, sizeof *tool);
    wl_list_init(&tool->res);
    wmwl_tablet_tool_init(&tool->state, 0u, 0u);
    g_tablet.parent_tools[idx] = id;
    zwp_tablet_tool_v2_add_listener(id, &parent_tool_listener, (void *)(intptr_t)idx);
    tablet_tool_announce(idx, 1);
}

static void parent_seat_pad_added(void *data, struct zwp_tablet_seat_v2 *seat,
                                  struct zwp_tablet_pad_v2 *id) {
    (void)data; (void)seat;
    if (id == NULL) return;
    int32_t slot = wmwl_tablet_slot_index((uint32_t)g_tablet.pad_count,
                                          TABLET_MAX_PADS);
    if (slot < 0) return;
    int idx = slot;
    g_tablet.pad_count++;
    TabletPadDev *pad = &g_tablet.pads[idx];
    memset(pad, 0, sizeof *pad);
    wl_list_init(&pad->res);
    wl_list_init(&pad->group_res);
    wl_list_init(&pad->ring_res);
    wl_list_init(&pad->strip_res);
    wl_list_init(&pad->dial_res);
    wmwl_tablet_pad_init(&pad->state, 0u, 0u, 0u, 0u, 0u, 0u);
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
    uint32_t ver = wmwl_tablet_parent_version(version);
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
