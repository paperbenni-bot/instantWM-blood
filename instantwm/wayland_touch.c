/*
 * wayland_touch.c - wl_touch delivery for the nested host and DRM backend.
 *
 * Touch points arrive from the parent compositor's wl_touch (nested) or from
 * libinput (DRM through wayland_drm.c), and are delivered to inner wl_touch
 * resources. Focus is the surface under the touch-down point and stays there
 * for the lifetime of the contact (Wayland touch focus semantics). Clients
 * that never bound wl_touch get pointer emulation (wl_pointer motion + left
 * button), matching the Rust backend's supports_native_touch fallback.
 *
 * Touch protocol state decisions live in backend/touch_delivery.blood: point
 * slot allocation/reuse, focus-lock surface ids, native vs pointer-emulation
 * selection, WM pending ring/verdict transitions, pseudo release codes,
 * cancellation/teardown transitions and shape/orientation version checks.
 * This host keeps live wl_resource/wl_client pointers, wl_lists, pointer
 * emulation event emission, coordinate conversion and wire sends.
 *
 * WM touch mode: when the Blood input policy layer enables it
 * (wmwl_touch_enable), a down on a compositor-owned target (bar, border ring,
 * overview card, root gesture area) is held pending until the runtime hands
 * back a verdict through wmwl_touch_verdict: deliver to the client, consume,
 * or capture as a WM drag/gesture. Captured contacts are translated into
 * pseudo pointer motion and 251/252 release codes, so the runtime's normal
 * drag/gesture machinery drives them while wl_touch clients see nothing.
 * Additional contacts stay native while one slot owns the WM gesture.
 *
 * wl_touch.shape/orientation are forwarded to clients with wl_touch >= v6;
 * every contact also produces a WM_EVENT_TOUCH_BEGIN focus event.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

/* Action bits shared with backend/touch_delivery.blood. */
#define TOUCH_MODE_NONE 0u
#define TOUCH_MODE_NATIVE 1u
#define TOUCH_MODE_EMULATE 2u
#define TOUCH_ACT_MARK_DIRTY 1u
#define TOUCH_ACT_DELIVER_DOWN 2u
#define TOUCH_ACT_SEND_MOTION 4u
#define TOUCH_ACT_SEND_UP 8u
#define TOUCH_ACT_PSEUDO_MOTION 16u
#define TOUCH_ACT_PSEUDO_RELEASE 32u
#define TOUCH_ACT_RING_FULL 64u
#define TOUCH_SLOT_ACTION_EMULATE_UP 1u
#define TOUCH_SLOT_ACTION_PSEUDO_RELEASE 2u
#define TOUCH_SLOT_ACTION_CANCEL_CLIENT 4u

/* Mirrors the transition output records in backend/touch_delivery.blood. */
typedef struct TouchDecision {
    uint32_t action;
    uint32_t mode;
    int32_t slot;
    uint32_t result;
    uint32_t code;
    uint32_t pad;
} TouchDecision;

typedef struct TouchPendingDecision {
    uint32_t ok;
    int32_t slot;
    int32_t x;
    int32_t y;
    uint32_t win;
    uint32_t flags;
} TouchPendingDecision;

typedef struct TouchSlotAction {
    int32_t slot;
    uint32_t action;
    uint32_t code;
    uint32_t surface_id;
    uint32_t win;
} TouchSlotAction;

typedef struct TouchBatchDecision {
    uint32_t count;
    uint32_t touched;
    uint32_t cancel_all;
    uint32_t pad;
    TouchSlotAction actions[WM_TOUCH_MAX_POINTS];
} TouchBatchDecision;

_Static_assert(sizeof(TouchPointState) == 96, "TouchPointState layout");
_Static_assert(offsetof(TouchPointState, x) == 16, "TouchPointState x offset");
_Static_assert(offsetof(TouchPointState, down_x) == 64, "TouchPointState down_x offset");
_Static_assert(offsetof(TouchPointState, win) == 92, "TouchPointState win offset");
_Static_assert(sizeof(TouchPendingEntry) == 20, "TouchPendingEntry layout");
_Static_assert(sizeof(TouchDeliveryState) == 2832, "TouchDeliveryState layout");
_Static_assert(offsetof(TouchDeliveryState, points) == 16, "TouchDeliveryState points offset");
_Static_assert(offsetof(TouchDeliveryState, pending) == 1552, "TouchDeliveryState pending offset");
_Static_assert(sizeof(TouchDecision) == 24, "TouchDecision layout");
_Static_assert(sizeof(TouchPendingDecision) == 24, "TouchPendingDecision layout");
_Static_assert(sizeof(TouchSlotAction) == 20, "TouchSlotAction layout");
_Static_assert(sizeof(TouchBatchDecision) == 336, "TouchBatchDecision layout");

extern void wmwl_touch_enable_step(TouchDeliveryState *state, uint32_t on);
extern int32_t wmwl_touch_find_slot(const TouchDeliveryState *state, int32_t id,
                                    uint32_t point_cap);
extern void wmwl_touch_down_step(
    TouchDeliveryState *state, int32_t id, uint32_t time, double x, double y,
    int32_t ix, int32_t iy, uint32_t serial, uint32_t surface_id, uint32_t win,
    uint32_t target_live, uint32_t has_native, uint32_t over_border,
    uint32_t bar_hit, uint32_t layer_target, uint32_t auto_client,
    uint32_t point_cap, uint32_t ring_cap, TouchDecision *out);
extern void wmwl_touch_motion_step(
    TouchDeliveryState *state, int32_t id, uint32_t time, double x, double y,
    uint32_t surface_live, uint32_t point_cap, TouchDecision *out);
extern void wmwl_touch_up_step(
    TouchDeliveryState *state, int32_t id, uint32_t time, uint32_t surface_live,
    uint32_t point_cap, TouchDecision *out);
extern uint32_t wmwl_touch_verdict_step(
    TouchDeliveryState *state, int32_t id, int32_t outcome,
    uint32_t target_live, uint32_t has_native, uint32_t point_cap,
    TouchDecision *out);
extern uint32_t wmwl_touch_pending_take_step(
    TouchDeliveryState *state, uint32_t win, uint32_t point_cap, uint32_t ring_cap,
    TouchPendingDecision *out);
extern void wmwl_touch_cancel_step(
    TouchDeliveryState *state, uint32_t point_cap, TouchBatchDecision *out);
extern void wmwl_touch_surface_gone_step(
    TouchDeliveryState *state, uint32_t surface_id, uint32_t point_cap,
    TouchBatchDecision *out);
extern void wmwl_touch_lock_reset_step(
    TouchDeliveryState *state, uint32_t point_cap, TouchBatchDecision *out);
extern uint32_t wmwl_touch_frame_eligible(const TouchPointState *point);
extern uint32_t wmwl_touch_shape_version_ok(uint32_t version);

static int touch_client_has_native(WmwlHost *h, struct wl_client *cl) {
    if (h == NULL || cl == NULL) return 0;
    WmwlTouch *t;
    wl_list_for_each(t, &h->touch_resources, link) {
        if (wl_resource_get_client(t->resource) == cl) return 1;
    }
    return 0;
}

static void touch_local_coords(WmwlSurface *s, double gx, double gy,
                               wl_fixed_t *fx, wl_fixed_t *fy) {
    double lx = gx - (double)(s->sx - surface_geo_x(s));
    double ly = gy - (double)(s->sy - surface_geo_y(s));
    *fx = wl_fixed_from_double(lx);
    *fy = wl_fixed_from_double(ly);
}

static WmwlSurface *touch_target_at(WmwlHost *h, double x, double y) {
    if (h->session_lock != NULL) return h->lock_focus;
    if (h->popup_grab != NULL) return h->popup_grab;
    int32_t ix = (int32_t)x, iy = (int32_t)y;
    if (wmwl_border_ring_surface_at(h, ix, iy) != NULL) return NULL;
    return surface_at(h, ix, iy);
}

static uint32_t touch_bar_at_point(WmwlHost *h, double x, double y) {
    int32_t ix = (int32_t)x, iy = (int32_t)y;
    for (int i = 0; i < h->bar_count; i++) {
        WmwlBar *b = &h->bars[i];
        if (b->id == 0 || b->dead) continue;
        if (ix >= b->x && ix < b->x + b->w && iy >= b->y && iy < b->y + b->h)
            return b->id;
    }
    return 0;
}

static void touch_send_native(WmwlHost *h, struct wl_client *cl,
                              struct wl_resource *surface_res, int32_t id,
                              uint32_t serial, uint32_t time,
                              wl_fixed_t fx, wl_fixed_t fy, int event_kind) {
    if (h == NULL || cl == NULL || surface_res == NULL) return;
    WmwlTouch *t;
    wl_list_for_each(t, &h->touch_resources, link) {
        if (wl_resource_get_client(t->resource) != cl) continue;
        switch (event_kind) {
        case 0:
            wl_touch_send_down(t->resource, serial, time, surface_res, id, fx, fy);
            break;
        case 1:
            wl_touch_send_motion(t->resource, time, id, fx, fy);
            break;
        case 2:
            wl_touch_send_up(t->resource, serial, time, id);
            break;
        default:
            break;
        }
    }
}

static void touch_shape_send(WmwlHost *h, struct wl_client *cl, int32_t id,
                             wl_fixed_t major, wl_fixed_t minor) {
    if (cl == NULL) return;
    WmwlTouch *t;
    wl_list_for_each(t, &h->touch_resources, link) {
        if (wl_resource_get_client(t->resource) != cl) continue;
        if (wmwl_touch_shape_version_ok(wl_resource_get_version(t->resource)) != 0u)
            wl_touch_send_shape(t->resource, id, major, minor);
    }
}

static void touch_orientation_send(WmwlHost *h, struct wl_client *cl,
                                   int32_t id, wl_fixed_t orientation) {
    if (cl == NULL) return;
    WmwlTouch *t;
    wl_list_for_each(t, &h->touch_resources, link) {
        if (wl_resource_get_client(t->resource) != cl) continue;
        if (wmwl_touch_shape_version_ok(wl_resource_get_version(t->resource)) != 0u)
            wl_touch_send_orientation(t->resource, id, orientation);
    }
}

static void touch_push_motion(WmwlHost *h, double x, double y) {
    h->pointer_x = x;
    h->pointer_y = y;
    WmwlEvent ev = event_new(WM_EVENT_MOTION, 0);
    ev.x = (int32_t)x;
    ev.y = (int32_t)y;
    push_event(h, ev);
}

static void touch_push_release(WmwlHost *h, uint32_t win, double x, double y,
                               uint32_t code) {
    h->pointer_x = x;
    h->pointer_y = y;
    WmwlEvent ev = event_new(WM_EVENT_BUTTON_RELEASE, win);
    ev.x = (int32_t)x;
    ev.y = (int32_t)y;
    ev.code = code;
    ev.mods = x11_mods_of(h->xkb_state);
    ev.serial = wl_display_next_serial(h->display);
    push_event(h, ev);
}

/* --- pointer emulation for clients that never bound wl_touch ------------ */

static void touch_emulate_down(WmwlHost *h, WmwlSurface *s, double x, double y,
                               uint32_t time) {
    struct wl_client *cl = surface_client(s);
    if (cl == NULL) return;
    wl_fixed_t lx, ly;
    touch_local_coords(s, x, y, &lx, &ly);
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (wl_resource_get_client(p->resource) != cl) continue;
        uint32_t serial = wl_display_next_serial(h->display);
        if (p->focused != s) {
            if (p->focused != NULL && p->focused->resource != NULL)
                wl_pointer_send_leave(p->resource, serial, p->focused->resource);
            p->focused = s;
            p->sx = x - (double)(s->sx - surface_geo_x(s));
            p->sy = y - (double)(s->sy - surface_geo_y(s));
            wl_pointer_send_enter(p->resource, serial, s->resource, lx, ly);
            if (wl_resource_get_version(p->resource) >= 5)
                wl_pointer_send_frame(p->resource);
        } else {
            p->sx = x - (double)(s->sx - surface_geo_x(s));
            p->sy = y - (double)(s->sy - surface_geo_y(s));
            wl_pointer_send_motion(p->resource, time, lx, ly);
            if (wl_resource_get_version(p->resource) >= 5)
                wl_pointer_send_frame(p->resource);
        }
        uint32_t bserial = wl_display_next_serial(h->display);
        h->last_pointer_serial = bserial;
        wl_pointer_send_button(p->resource, bserial, time, BTN_LEFT,
                               WL_POINTER_BUTTON_STATE_PRESSED);
        if (wl_resource_get_version(p->resource) >= 5)
            wl_pointer_send_frame(p->resource);
    }
    h->pointer_x = x;
    h->pointer_y = y;
}

static void touch_emulate_motion(WmwlHost *h, WmwlSurface *s, double x, double y,
                                 uint32_t time) {
    struct wl_client *cl = surface_client(s);
    if (cl == NULL) return;
    wl_fixed_t lx, ly;
    touch_local_coords(s, x, y, &lx, &ly);
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (wl_resource_get_client(p->resource) != cl) continue;
        if (p->focused != s) continue;
        p->sx = x - (double)(s->sx - surface_geo_x(s));
        p->sy = y - (double)(s->sy - surface_geo_y(s));
        wl_pointer_send_motion(p->resource, time, lx, ly);
        if (wl_resource_get_version(p->resource) >= 5)
            wl_pointer_send_frame(p->resource);
    }
    h->pointer_x = x;
    h->pointer_y = y;
}

static void touch_emulate_up(WmwlHost *h, WmwlSurface *s, uint32_t time) {
    struct wl_client *cl = s != NULL ? surface_client(s) : NULL;
    if (cl == NULL) return;
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (wl_resource_get_client(p->resource) != cl) continue;
        if (p->focused != s) continue;
        uint32_t serial = wl_display_next_serial(h->display);
        wl_pointer_send_button(p->resource, serial, time, BTN_LEFT,
                               WL_POINTER_BUTTON_STATE_RELEASED);
        if (wl_resource_get_version(p->resource) >= 5)
            wl_pointer_send_frame(p->resource);
    }
}

/* --- delivery execution (C side of the Blood decisions) ------------------ */

static void touch_execute_down(WmwlHost *h, int32_t slot, uint32_t mode) {
    if (slot < 0 || slot >= WM_TOUCH_MAX_POINTS) return;
    TouchPointState *pt = &h->touch.points[slot];
    WmwlSurface *s = pt->surface_id != 0u ? surface_by_id(h, pt->surface_id) : NULL;
    if (s == NULL || s->resource == NULL) return;
    if (mode == TOUCH_MODE_NATIVE) {
        struct wl_client *cl = surface_client(s);
        if (cl == NULL) return;
        wl_fixed_t lx, ly;
        touch_local_coords(s, pt->down_x, pt->down_y, &lx, &ly);
        touch_send_native(h, cl, s->resource, pt->id, pt->down_serial,
                          pt->down_time, lx, ly, 0);
    } else if (mode == TOUCH_MODE_EMULATE) {
        touch_emulate_down(h, s, pt->down_x, pt->down_y, pt->down_time);
    }
}

static void touch_execute_motion(WmwlHost *h, int32_t slot, uint32_t mode) {
    if (slot < 0 || slot >= WM_TOUCH_MAX_POINTS) return;
    TouchPointState *pt = &h->touch.points[slot];
    WmwlSurface *s = pt->surface_id != 0u ? surface_by_id(h, pt->surface_id) : NULL;
    if (s == NULL || s->resource == NULL) return;
    if (mode == TOUCH_MODE_EMULATE) {
        touch_emulate_motion(h, s, pt->x, pt->y, pt->time);
    } else if (mode == TOUCH_MODE_NATIVE) {
        wl_fixed_t lx, ly;
        touch_local_coords(s, pt->x, pt->y, &lx, &ly);
        touch_send_native(h, surface_client(s), s->resource, pt->id, 0u,
                          pt->time, lx, ly, 1);
    }
}

static void touch_execute_up(WmwlHost *h, int32_t slot, uint32_t mode,
                             uint32_t time) {
    if (slot < 0 || slot >= WM_TOUCH_MAX_POINTS) return;
    TouchPointState *pt = &h->touch.points[slot];
    WmwlSurface *s = pt->surface_id != 0u ? surface_by_id(h, pt->surface_id) : NULL;
    if (s == NULL || s->resource == NULL) return;
    if (mode == TOUCH_MODE_EMULATE) {
        touch_emulate_up(h, s, time);
    } else if (mode == TOUCH_MODE_NATIVE) {
        uint32_t serial = wl_display_next_serial(h->display);
        touch_send_native(h, surface_client(s), s->resource, pt->id, serial,
                          time, 0, 0, 2);
    }
}

static void touch_execute_pseudo_release(WmwlHost *h, int32_t slot, uint32_t code) {
    if (slot < 0 || slot >= WM_TOUCH_MAX_POINTS) return;
    TouchPointState *pt = &h->touch.points[slot];
    touch_push_release(h, pt->win, pt->x, pt->y, code);
}

/* --- internal event senders --------------------------------------------- */

void host_touch_down(WmwlHost *h, int32_t id, uint32_t time, double x, double y) {
    if (h == NULL) return;
    idle_activity(h);
    int32_t ix = (int32_t)x, iy = (int32_t)y;
    WmwlSurface *target = touch_target_at(h, x, y);
    if (target != NULL && target->role == WM_ROLE_LAYER)
        layer_focus_user_request(h, target);
    WmwlSurface *ring = wmwl_border_ring_surface_at(h, ix, iy);
    uint32_t win = ring != NULL ? ring->id : window_at(h, ix, iy);
    uint32_t bar_win = touch_bar_at_point(h, x, y);
    uint32_t serial = wl_display_next_serial(h->display);
    WmwlEvent ev = event_new(WM_EVENT_TOUCH_BEGIN, win);
    ev.x = ix;
    ev.y = iy;
    ev.code = (uint32_t)id;
    ev.serial = serial;
    push_event(h, ev);

    struct wl_client *cl = target != NULL ? surface_client(target) : NULL;
    uint32_t target_live = target != NULL && target->resource != NULL ? 1u : 0u;
    uint32_t has_native = cl != NULL && touch_client_has_native(h, cl) ? 1u : 0u;
    uint32_t over_border = ring != NULL ? 1u : 0u;
    uint32_t bar_hit = bar_win != 0u ? 1u : 0u;
    uint32_t layer_target = target != NULL && target->role == WM_ROLE_LAYER ? 1u : 0u;
    uint32_t auto_client = h->session_lock != NULL || h->popup_grab != NULL ||
        (target != NULL && target->role != WM_ROLE_TOPLEVEL) ? 1u : 0u;
    uint32_t surface_id = target != NULL ? target->id : 0u;

    TouchDecision decision;
    memset(&decision, 0, sizeof decision);
    wmwl_touch_down_step(
        &h->touch, id, time, x, y, ix, iy, serial, surface_id, win,
        target_live, has_native, over_border, bar_hit, layer_target,
        auto_client, WM_TOUCH_MAX_POINTS, WM_TOUCH_PENDING_CAP, &decision);
    if ((decision.action & TOUCH_ACT_DELIVER_DOWN) != 0u)
        touch_execute_down(h, decision.slot, decision.mode);
    if ((decision.action & TOUCH_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
}

void host_touch_motion(WmwlHost *h, int32_t id, uint32_t time, double x, double y) {
    if (h == NULL) return;
    int32_t slot = wmwl_touch_find_slot(&h->touch, id, WM_TOUCH_MAX_POINTS);
    WmwlSurface *s = NULL;
    if (slot >= 0) {
        uint32_t sid = h->touch.points[slot].surface_id;
        if (sid != 0u) s = surface_by_id(h, sid);
    }
    uint32_t surface_live = s != NULL && s->resource != NULL ? 1u : 0u;
    TouchDecision decision;
    memset(&decision, 0, sizeof decision);
    wmwl_touch_motion_step(
        &h->touch, id, time, x, y, surface_live, WM_TOUCH_MAX_POINTS, &decision);
    if ((decision.action & TOUCH_ACT_PSEUDO_MOTION) != 0u)
        touch_push_motion(h, x, y);
    if ((decision.action & TOUCH_ACT_SEND_MOTION) != 0u)
        touch_execute_motion(h, decision.slot, decision.mode);
    if ((decision.action & TOUCH_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
}

void host_touch_up(WmwlHost *h, int32_t id, uint32_t time) {
    if (h == NULL) return;
    int32_t slot = wmwl_touch_find_slot(&h->touch, id, WM_TOUCH_MAX_POINTS);
    WmwlSurface *s = NULL;
    if (slot >= 0) {
        uint32_t sid = h->touch.points[slot].surface_id;
        if (sid != 0u) s = surface_by_id(h, sid);
    }
    uint32_t surface_live = s != NULL && s->resource != NULL ? 1u : 0u;
    TouchDecision decision;
    memset(&decision, 0, sizeof decision);
    wmwl_touch_up_step(
        &h->touch, id, time, surface_live, WM_TOUCH_MAX_POINTS, &decision);
    WmwlEvent ev = event_new(WM_EVENT_TOUCH_END, 0);
    ev.code = (uint32_t)id;
    ev.x = (int32_t)(decision.slot >= 0 ? h->touch.points[decision.slot].x : 0.0);
    ev.y = (int32_t)(decision.slot >= 0 ? h->touch.points[decision.slot].y : 0.0);
    push_event(h, ev);
    if ((decision.action & TOUCH_ACT_PSEUDO_RELEASE) != 0u)
        touch_execute_pseudo_release(h, decision.slot, decision.code);
    if ((decision.action & TOUCH_ACT_SEND_UP) != 0u)
        touch_execute_up(h, decision.slot, decision.mode, time);
    if ((decision.action & TOUCH_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
}

static int touch_client_has_active_point(WmwlHost *h, struct wl_client *cl) {
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        TouchPointState *pt = &h->touch.points[i];
        if (wmwl_touch_frame_eligible(pt) == 0u) continue;
        WmwlSurface *s = surface_by_id(h, pt->surface_id);
        if (s != NULL && surface_client(s) == cl) return 1;
    }
    return 0;
}

void host_touch_frame(WmwlHost *h) {
    if (h == NULL) return;
    WmwlTouch *t;
    wl_list_for_each(t, &h->touch_resources, link) {
        struct wl_client *cl = wl_resource_get_client(t->resource);
        if (touch_client_has_active_point(h, cl))
            wl_touch_send_frame(t->resource);
    }
    mark_dirty(h);
}

static void touch_cancel_collect(struct wl_client **clients, int *count,
                                 struct wl_client *cl) {
    if (cl == NULL) return;
    for (int i = 0; i < *count; i++) {
        if (clients[i] == cl) return;
    }
    if (*count < WM_TOUCH_MAX_POINTS) clients[(*count)++] = cl;
}

void host_touch_cancel(WmwlHost *h) {
    if (h == NULL) return;
    uint32_t now = now_ms();
    TouchBatchDecision batch;
    memset(&batch, 0, sizeof batch);
    wmwl_touch_cancel_step(&h->touch, WM_TOUCH_MAX_POINTS, &batch);
    struct wl_client *cancel_clients[WM_TOUCH_MAX_POINTS];
    int cancel_count = 0;
    for (uint32_t a = 0; a < batch.count; a++) {
        TouchSlotAction *act = &batch.actions[a];
        if (act->slot < 0 || act->slot >= WM_TOUCH_MAX_POINTS) continue;
        TouchPointState *pt = &h->touch.points[act->slot];
        if ((act->action & TOUCH_SLOT_ACTION_EMULATE_UP) != 0u) {
            WmwlSurface *s = pt->surface_id != 0u ? surface_by_id(h, pt->surface_id) : NULL;
            if (s != NULL) touch_emulate_up(h, s, now);
        }
        if ((act->action & TOUCH_SLOT_ACTION_PSEUDO_RELEASE) != 0u)
            touch_push_release(h, pt->win, pt->x, pt->y, act->code);
        if ((act->action & TOUCH_SLOT_ACTION_CANCEL_CLIENT) != 0u) {
            WmwlSurface *s = act->surface_id != 0u ? surface_by_id(h, act->surface_id) : NULL;
            if (s != NULL) touch_cancel_collect(cancel_clients, &cancel_count, surface_client(s));
        }
    }
    if (batch.cancel_all == 0u) {
        for (int c = 0; c < cancel_count; c++) {
            WmwlTouch *t;
            wl_list_for_each(t, &h->touch_resources, link) {
                if (wl_resource_get_client(t->resource) == cancel_clients[c])
                    wl_touch_send_cancel(t->resource);
            }
        }
    } else {
        WmwlTouch *t;
        wl_list_for_each(t, &h->touch_resources, link)
            wl_touch_send_cancel(t->resource);
    }
    mark_dirty(h);
}

void host_touch_shape(WmwlHost *h, int32_t id, wl_fixed_t major, wl_fixed_t minor) {
    if (h == NULL) return;
    int32_t slot = wmwl_touch_find_slot(&h->touch, id, WM_TOUCH_MAX_POINTS);
    if (slot < 0) return;
    uint32_t sid = h->touch.points[slot].surface_id;
    WmwlSurface *s = sid != 0u ? surface_by_id(h, sid) : NULL;
    if (s == NULL) return;
    touch_shape_send(h, surface_client(s), id, major, minor);
}

void host_touch_orientation(WmwlHost *h, int32_t id, wl_fixed_t orientation) {
    if (h == NULL) return;
    int32_t slot = wmwl_touch_find_slot(&h->touch, id, WM_TOUCH_MAX_POINTS);
    if (slot < 0) return;
    uint32_t sid = h->touch.points[slot].surface_id;
    WmwlSurface *s = sid != 0u ? surface_by_id(h, sid) : NULL;
    if (s == NULL) return;
    touch_orientation_send(h, surface_client(s), id, orientation);
}

void touch_surface_gone(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL) return;
    struct wl_client *cl = surface_client(s);
    TouchBatchDecision batch;
    memset(&batch, 0, sizeof batch);
    wmwl_touch_surface_gone_step(&h->touch, s->id, WM_TOUCH_MAX_POINTS, &batch);
    for (uint32_t a = 0; a < batch.count; a++) {
        TouchSlotAction *act = &batch.actions[a];
        if (act->slot < 0 || act->slot >= WM_TOUCH_MAX_POINTS) continue;
        TouchPointState *pt = &h->touch.points[act->slot];
        if ((act->action & TOUCH_SLOT_ACTION_EMULATE_UP) != 0u)
            touch_emulate_up(h, s, now_ms());
        if ((act->action & TOUCH_SLOT_ACTION_PSEUDO_RELEASE) != 0u)
            touch_push_release(h, pt->win, pt->x, pt->y, act->code);
    }
    if (batch.touched != 0u && cl != NULL) {
        WmwlTouch *t;
        wl_list_for_each(t, &h->touch_resources, link) {
            if (wl_resource_get_client(t->resource) == cl)
                wl_touch_send_cancel(t->resource);
        }
    }
}

/* Session lock already sent wl_touch.cancel to every touch resource; drop
 * our active point state and release any emulated pointer button so touches
 * do not resume after unlock. Called from keyboard_focus_update when the lock
 * focus change is applied. */
void touch_lock_reset(WmwlHost *h) {
    if (h == NULL) return;
    uint32_t now = now_ms();
    TouchBatchDecision batch;
    memset(&batch, 0, sizeof batch);
    wmwl_touch_lock_reset_step(&h->touch, WM_TOUCH_MAX_POINTS, &batch);
    for (uint32_t a = 0; a < batch.count; a++) {
        TouchSlotAction *act = &batch.actions[a];
        if (act->slot < 0 || act->slot >= WM_TOUCH_MAX_POINTS) continue;
        TouchPointState *pt = &h->touch.points[act->slot];
        if ((act->action & TOUCH_SLOT_ACTION_EMULATE_UP) != 0u) {
            WmwlSurface *s = pt->surface_id != 0u ? surface_by_id(h, pt->surface_id) : NULL;
            if (s != NULL) touch_emulate_up(h, s, now);
        }
        if ((act->action & TOUCH_SLOT_ACTION_PSEUDO_RELEASE) != 0u)
            touch_push_release(h, pt->win, pt->x, pt->y, act->code);
    }
}

/* --- WM touch handshake (Blood input policy layer) ---------------------- */

int32_t wmwl_touch_enable(uint64_t handle, int32_t on) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    wmwl_touch_enable_step(&h->touch, on != 0 ? 1u : 0u);
    return 1;
}

int32_t wmwl_touch_pending_take(uint64_t handle, uint32_t win, WmwlTouchPending *out) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL) return 0;
    TouchPendingDecision decision;
    memset(&decision, 0, sizeof decision);
    if (wmwl_touch_pending_take_step(
            &h->touch, win, WM_TOUCH_MAX_POINTS, WM_TOUCH_PENDING_CAP,
            &decision) == 0u) {
        return 0;
    }
    out->slot = decision.slot;
    out->x = decision.x;
    out->y = decision.y;
    out->win = decision.win;
    out->flags = decision.flags;
    return 1;
}

int32_t wmwl_touch_verdict(uint64_t handle, int32_t slot, int32_t outcome) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    int32_t index = wmwl_touch_find_slot(&h->touch, slot, WM_TOUCH_MAX_POINTS);
    WmwlSurface *s = NULL;
    uint32_t target_live = 0u;
    uint32_t has_native = 0u;
    if (index >= 0) {
        uint32_t sid = h->touch.points[index].surface_id;
        if (sid != 0u) s = surface_by_id(h, sid);
        if (s != NULL && s->resource != NULL) {
            target_live = 1u;
            struct wl_client *cl = surface_client(s);
            if (cl != NULL && touch_client_has_native(h, cl)) has_native = 1u;
        }
    }
    TouchDecision decision;
    memset(&decision, 0, sizeof decision);
    uint32_t ok = wmwl_touch_verdict_step(
        &h->touch, slot, outcome, target_live, has_native, WM_TOUCH_MAX_POINTS,
        &decision);
    if (ok == 0u) return 0;
    if ((decision.action & TOUCH_ACT_DELIVER_DOWN) != 0u)
        touch_execute_down(h, decision.slot, decision.mode);
    if ((decision.action & TOUCH_ACT_SEND_MOTION) != 0u)
        touch_execute_motion(h, decision.slot, decision.mode);
    if ((decision.action & TOUCH_ACT_SEND_UP) != 0u) {
        uint32_t up_time = decision.slot >= 0 ? h->touch.points[decision.slot].up_time : 0u;
        touch_execute_up(h, decision.slot, decision.mode, up_time);
    }
    if ((decision.action & TOUCH_ACT_PSEUDO_RELEASE) != 0u)
        touch_execute_pseudo_release(h, decision.slot, decision.code);
    if ((decision.action & TOUCH_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
    return 1;
}

int32_t wmwl_test_set_touch_capable(uint64_t handle, int32_t on) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    h->touch_available = on != 0;
    seat_capabilities_update(h);
    return 1;
}
