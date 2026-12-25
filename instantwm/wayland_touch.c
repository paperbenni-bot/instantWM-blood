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

static WmwlTouchPoint *touch_find(WmwlHost *h, int32_t id) {
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        if (h->touch_points[i].active && h->touch_points[i].id == id)
            return &h->touch_points[i];
    }
    return NULL;
}

static WmwlTouchPoint *touch_alloc(WmwlHost *h, int32_t id) {
    WmwlTouchPoint *pt = touch_find(h, id);
    if (pt != NULL) return pt;
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        if (!h->touch_points[i].active) {
            memset(&h->touch_points[i], 0, sizeof h->touch_points[i]);
            h->touch_points[i].active = 1;
            h->touch_points[i].id = id;
            return &h->touch_points[i];
        }
    }
    return NULL;
}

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

static void touch_push_pending(WmwlHost *h, int32_t slot, double x, double y,
                               uint32_t win, uint32_t flags) {
    uint32_t next = (h->touch_pending_head + 1u) % WM_TOUCH_PENDING_CAP;
    if (next == h->touch_pending_tail) return;
    WmwlTouchPending *p = &h->touch_pending[h->touch_pending_head];
    p->slot = slot;
    p->x = (int32_t)x;
    p->y = (int32_t)y;
    p->win = win;
    p->flags = flags;
    h->touch_pending_head = next;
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
        if (wl_resource_get_version(t->resource) >= 6)
            wl_touch_send_shape(t->resource, id, major, minor);
    }
}

static void touch_orientation_send(WmwlHost *h, struct wl_client *cl,
                                   int32_t id, wl_fixed_t orientation) {
    if (cl == NULL) return;
    WmwlTouch *t;
    wl_list_for_each(t, &h->touch_resources, link) {
        if (wl_resource_get_client(t->resource) != cl) continue;
        if (wl_resource_get_version(t->resource) >= 6)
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

static void touch_emulate_motion(WmwlHost *h, WmwlTouchPoint *pt,
                                 WmwlSurface *s, double x, double y,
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
    pt->x = x;
    pt->y = y;
    h->pointer_x = x;
    h->pointer_y = y;
}

static void touch_emulate_up(WmwlHost *h, WmwlTouchPoint *pt,
                             WmwlSurface *s, uint32_t time) {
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
    pt->pointer_emulated = 0;
}

/* Deliver the deferred down for a point after the runtime chose native touch. */
static void touch_deliver_down(WmwlHost *h, WmwlTouchPoint *pt) {
    WmwlSurface *s = pt->surface_id != 0u ? surface_by_id(h, pt->surface_id) : NULL;
    if (s == NULL || s->resource == NULL) return;
    struct wl_client *cl = surface_client(s);
    if (cl == NULL) return;
    if (touch_client_has_native(h, cl)) {
        wl_fixed_t lx, ly;
        touch_local_coords(s, pt->down_x, pt->down_y, &lx, &ly);
        touch_send_native(h, cl, s->resource, pt->id, pt->down_serial,
                          pt->down_time, lx, ly, 0);
    } else {
        touch_emulate_down(h, s, pt->down_x, pt->down_y, pt->down_time);
        pt->pointer_emulated = 1;
    }
    pt->delivered = 1;
    pt->x = pt->down_x;
    pt->y = pt->down_y;
    pt->time = pt->down_time;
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

    WmwlTouchPoint *pt = touch_alloc(h, id);
    if (pt == NULL) return;
    memset(pt, 0, sizeof *pt);
    pt->active = 1;
    pt->id = id;
    pt->surface_id = target != NULL ? target->id : 0u;
    pt->x = x;
    pt->y = y;
    pt->down_x = x;
    pt->down_y = y;
    pt->time = time;
    pt->down_time = time;
    pt->down_serial = serial;
    pt->win = win;

    if (!h->touch_wm_mode) {
        if (target == NULL || target->resource == NULL) {
            mark_dirty(h);
            return;
        }
        struct wl_client *cl = surface_client(target);
        if (touch_client_has_native(h, cl)) {
            wl_fixed_t lx, ly;
            touch_local_coords(target, x, y, &lx, &ly);
            touch_send_native(h, cl, target->resource, id, ev.serial, time, lx, ly, 0);
        } else {
            touch_emulate_down(h, target, x, y, time);
            pt->pointer_emulated = 1;
        }
        pt->delivered = 1;
        mark_dirty(h);
        return;
    }

    /* Layer, popup and lock surfaces are client-owned: deliver immediately
     * and keep a skip entry so the TouchBegin event stays aligned. */
    int auto_client = h->session_lock != NULL || h->popup_grab != NULL
        || (target != NULL && target->role != WM_ROLE_TOPLEVEL);
    uint32_t flags = 0u;
    if (ring != NULL) flags |= WM_TOUCH_PENDING_OVER_BORDER;
    if (bar_win != 0u) flags |= WM_TOUCH_PENDING_BAR;
    if (target != NULL && target->role == WM_ROLE_LAYER) flags |= WM_TOUCH_PENDING_LAYER;
    if (auto_client) {
        flags |= WM_TOUCH_PENDING_AUTO_DELIVER;
        touch_push_pending(h, id, x, y, win, flags);
        if (target != NULL && target->resource != NULL) {
            struct wl_client *cl = surface_client(target);
            if (touch_client_has_native(h, cl)) {
                wl_fixed_t lx, ly;
                touch_local_coords(target, x, y, &lx, &ly);
                touch_send_native(h, cl, target->resource, id, serial, time, lx, ly, 0);
            } else {
                touch_emulate_down(h, target, x, y, time);
                pt->pointer_emulated = 1;
            }
            pt->delivered = 1;
        }
        mark_dirty(h);
        return;
    }

    pt->pending = 1;
    touch_push_pending(h, id, x, y, win, flags);
    mark_dirty(h);
}

void host_touch_motion(WmwlHost *h, int32_t id, uint32_t time, double x, double y) {
    if (h == NULL) return;
    WmwlTouchPoint *pt = touch_find(h, id);
    if (pt == NULL) return;
    if (pt->pending) {
        pt->x = x;
        pt->y = y;
        pt->time = time;
        pt->motion_seen = 1;
        return;
    }
    if (pt->wm_claimed) {
        pt->x = x;
        pt->y = y;
        pt->time = time;
        if (pt->wm_claimed == 2) {
            touch_push_motion(h, x, y);
            mark_dirty(h);
        }
        return;
    }
    WmwlSurface *s = surface_by_id(h, pt->surface_id);
    pt->x = x;
    pt->y = y;
    pt->time = time;
    pt->motion_seen = 1;
    if (s == NULL || s->resource == NULL) return;
    if (pt->pointer_emulated) {
        touch_emulate_motion(h, pt, s, x, y, time);
    } else {
        wl_fixed_t lx, ly;
        touch_local_coords(s, x, y, &lx, &ly);
        touch_send_native(h, surface_client(s), s->resource, id, 0u, time, lx, ly, 1);
    }
    mark_dirty(h);
}

void host_touch_up(WmwlHost *h, int32_t id, uint32_t time) {
    if (h == NULL) return;
    WmwlTouchPoint *pt = touch_find(h, id);
    WmwlEvent ev = event_new(WM_EVENT_TOUCH_END, 0);
    ev.code = (uint32_t)id;
    ev.x = (int32_t)(pt != NULL ? pt->x : 0.0);
    ev.y = (int32_t)(pt != NULL ? pt->y : 0.0);
    push_event(h, ev);
    if (pt == NULL) return;
    if (pt->pending) {
        pt->ended = 1;
        pt->up_time = time;
        pt->time = time;
        return;
    }
    if (pt->wm_claimed) {
        if (pt->wm_claimed == 2)
            touch_push_release(h, pt->win, pt->x, pt->y, WM_TOUCH_RELEASE_UP_CODE);
        pt->active = 0;
        mark_dirty(h);
        return;
    }
    WmwlSurface *s = surface_by_id(h, pt->surface_id);
    if (s != NULL && s->resource != NULL) {
        if (pt->pointer_emulated) {
            touch_emulate_up(h, pt, s, time);
        } else {
            uint32_t serial = wl_display_next_serial(h->display);
            touch_send_native(h, surface_client(s), s->resource, id, serial, time, 0, 0, 2);
        }
    }
    pt->active = 0;
    mark_dirty(h);
}

static int touch_client_has_active_point(WmwlHost *h, struct wl_client *cl) {
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        WmwlTouchPoint *pt = &h->touch_points[i];
        if (!pt->active || !pt->delivered || pt->pending || pt->wm_claimed) continue;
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
    struct wl_client *cancel_clients[WM_TOUCH_MAX_POINTS];
    int cancel_count = 0;
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        WmwlTouchPoint *pt = &h->touch_points[i];
        if (!pt->active) continue;
        if (pt->pending) {
            pt->cancelled = 1;
            continue;
        }
        if (pt->wm_claimed) {
            if (pt->wm_claimed == 2)
                touch_push_release(h, pt->win, pt->x, pt->y, WM_TOUCH_RELEASE_CANCEL_CODE);
            pt->active = 0;
            continue;
        }
        WmwlSurface *s = surface_by_id(h, pt->surface_id);
        if (pt->pointer_emulated && s != NULL) touch_emulate_up(h, pt, s, now);
        if (s != NULL) touch_cancel_collect(cancel_clients, &cancel_count, surface_client(s));
        pt->active = 0;
    }
    if (!h->touch_wm_mode) {
        /* Legacy mode keeps the protocol-wide cancel behaviour. */
        WmwlTouch *t;
        wl_list_for_each(t, &h->touch_resources, link)
            wl_touch_send_cancel(t->resource);
    } else {
        for (int c = 0; c < cancel_count; c++) {
            WmwlTouch *t;
            wl_list_for_each(t, &h->touch_resources, link) {
                if (wl_resource_get_client(t->resource) == cancel_clients[c])
                    wl_touch_send_cancel(t->resource);
            }
        }
    }
    mark_dirty(h);
}

void host_touch_shape(WmwlHost *h, int32_t id, wl_fixed_t major, wl_fixed_t minor) {
    if (h == NULL) return;
    WmwlTouchPoint *pt = touch_find(h, id);
    if (pt == NULL) return;
    WmwlSurface *s = surface_by_id(h, pt->surface_id);
    if (s == NULL) return;
    touch_shape_send(h, surface_client(s), id, major, minor);
}

void host_touch_orientation(WmwlHost *h, int32_t id, wl_fixed_t orientation) {
    if (h == NULL) return;
    WmwlTouchPoint *pt = touch_find(h, id);
    if (pt == NULL) return;
    WmwlSurface *s = surface_by_id(h, pt->surface_id);
    if (s == NULL) return;
    touch_orientation_send(h, surface_client(s), id, orientation);
}

void touch_surface_gone(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL) return;
    int touched = 0;
    struct wl_client *cl = surface_client(s);
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        WmwlTouchPoint *pt = &h->touch_points[i];
        if (!pt->active || pt->surface_id != s->id) continue;
        if (pt->pending) {
            pt->surface_id = 0u;
            pt->cancelled = 1;
            continue;
        }
        if (pt->wm_claimed) {
            if (pt->wm_claimed == 2)
                touch_push_release(h, pt->win, pt->x, pt->y, WM_TOUCH_RELEASE_CANCEL_CODE);
            pt->active = 0;
            continue;
        }
        touched = 1;
        if (pt->pointer_emulated) {
            touch_emulate_up(h, pt, s, now_ms());
            pt->pointer_emulated = 0;
        }
        pt->active = 0;
    }
    if (touched && cl != NULL) {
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
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        WmwlTouchPoint *pt = &h->touch_points[i];
        if (!pt->active) continue;
        if (pt->pending) {
            pt->cancelled = 1;
            continue;
        }
        if (pt->wm_claimed) {
            if (pt->wm_claimed == 2)
                touch_push_release(h, pt->win, pt->x, pt->y, WM_TOUCH_RELEASE_CANCEL_CODE);
            pt->active = 0;
            continue;
        }
        if (pt->pointer_emulated) {
            WmwlSurface *s = surface_by_id(h, pt->surface_id);
            if (s != NULL) touch_emulate_up(h, pt, s, now);
        }
        pt->active = 0;
    }
}

/* --- WM touch handshake (Blood input policy layer) ---------------------- */

int32_t wmwl_touch_enable(uint64_t handle, int32_t on) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    h->touch_wm_mode = on != 0;
    if (!h->touch_wm_mode) {
        h->touch_pending_head = h->touch_pending_tail = 0;
    }
    return 1;
}

int32_t wmwl_touch_pending_take(uint64_t handle, uint32_t win, WmwlTouchPending *out) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL) return 0;
    if (h->touch_pending_head == h->touch_pending_tail) return 0;
    WmwlTouchPending *p = &h->touch_pending[h->touch_pending_tail];
    if (p->win != win) return 0;
    h->touch_pending_tail = (h->touch_pending_tail + 1u) % WM_TOUCH_PENDING_CAP;
    *out = *p;
    int other_claimed = 0;
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        WmwlTouchPoint *pt = &h->touch_points[i];
        if (!pt->active || pt->id == p->slot) continue;
        if (pt->wm_claimed) { other_claimed = 1; break; }
    }
    if (other_claimed) out->flags |= WM_TOUCH_PENDING_OTHER_CLAIMED;
    return 1;
}

static void touch_finish_pending_delivery(WmwlHost *h, WmwlTouchPoint *pt) {
    if (pt->cancelled || pt->surface_id == 0u) {
        pt->active = 0;
        return;
    }
    touch_deliver_down(h, pt);
    if (!pt->delivered) {
        pt->active = 0;
        return;
    }
    WmwlSurface *s = surface_by_id(h, pt->surface_id);
    if (s != NULL && s->resource != NULL) {
        if (pt->motion_seen) {
            if (pt->pointer_emulated) {
                touch_emulate_motion(h, pt, s, pt->x, pt->y, pt->time);
            } else {
                wl_fixed_t lx, ly;
                touch_local_coords(s, pt->x, pt->y, &lx, &ly);
                touch_send_native(h, surface_client(s), s->resource, pt->id, 0u,
                                  pt->time, lx, ly, 1);
            }
        }
        if (pt->ended) {
            if (pt->pointer_emulated) {
                touch_emulate_up(h, pt, s, pt->up_time);
            } else {
                uint32_t up_serial = wl_display_next_serial(h->display);
                touch_send_native(h, surface_client(s), s->resource, pt->id,
                                  up_serial, pt->up_time, 0, 0, 2);
            }
            pt->active = 0;
        }
    } else {
        pt->active = 0;
    }
}

int32_t wmwl_touch_verdict(uint64_t handle, int32_t slot, int32_t outcome) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    WmwlTouchPoint *pt = touch_find(h, slot);
    if (pt == NULL || !pt->pending) return 0;
    pt->pending = 0;
    if (outcome <= 0) {
        touch_finish_pending_delivery(h, pt);
        mark_dirty(h);
        return 1;
    }
    pt->wm_claimed = outcome >= 2 ? 2 : 1;
    if (pt->cancelled) {
        if (pt->wm_claimed == 2)
            touch_push_release(h, pt->win, pt->x, pt->y, WM_TOUCH_RELEASE_CANCEL_CODE);
        pt->active = 0;
    } else if (pt->ended) {
        if (pt->wm_claimed == 2)
            touch_push_release(h, pt->win, pt->x, pt->y, WM_TOUCH_RELEASE_UP_CODE);
        pt->active = 0;
    }
    mark_dirty(h);
    return 1;
}

int32_t wmwl_test_set_touch_capable(uint64_t handle, int32_t on) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    h->touch_available = on != 0;
    seat_capabilities_update(h);
    return 1;
}
