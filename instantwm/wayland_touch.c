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
    WmwlEvent ev = event_new(WM_EVENT_TOUCH_BEGIN, win);
    ev.x = ix;
    ev.y = iy;
    ev.code = (uint32_t)id;
    ev.serial = (uint64_t)wl_display_next_serial(h->display);
    push_event(h, ev);

    WmwlTouchPoint *pt = touch_alloc(h, id);
    if (pt == NULL) return;
    pt->active = 1;
    pt->surface_id = target != NULL ? target->id : 0u;
    pt->x = x;
    pt->y = y;
    pt->time = time;
    pt->pointer_emulated = 0;
    if (target == NULL || target->resource == NULL) return;

    struct wl_client *cl = surface_client(target);
    if (touch_client_has_native(h, cl)) {
        wl_fixed_t lx, ly;
        touch_local_coords(target, x, y, &lx, &ly);
        touch_send_native(h, cl, target->resource, id, ev.serial, time, lx, ly, 0);
    } else {
        touch_emulate_down(h, target, x, y, time);
        pt->pointer_emulated = 1;
    }
    mark_dirty(h);
}

void host_touch_motion(WmwlHost *h, int32_t id, uint32_t time, double x, double y) {
    if (h == NULL) return;
    WmwlTouchPoint *pt = touch_find(h, id);
    if (pt == NULL) return;
    WmwlSurface *s = surface_by_id(h, pt->surface_id);
    pt->x = x;
    pt->y = y;
    pt->time = time;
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
        if (!pt->active) continue;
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

void host_touch_cancel(WmwlHost *h) {
    if (h == NULL) return;
    uint32_t now = now_ms();
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        WmwlTouchPoint *pt = &h->touch_points[i];
        if (!pt->active) continue;
        if (pt->pointer_emulated) {
            WmwlSurface *s = surface_by_id(h, pt->surface_id);
            if (s != NULL) touch_emulate_up(h, pt, s, now);
        }
        pt->active = 0;
    }
    WmwlTouch *t;
    wl_list_for_each(t, &h->touch_resources, link) {
        wl_touch_send_cancel(t->resource);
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
        if (pt->pointer_emulated) {
            WmwlSurface *s = surface_by_id(h, pt->surface_id);
            if (s != NULL) touch_emulate_up(h, pt, s, now);
        }
        pt->active = 0;
    }
}

int32_t wmwl_test_set_touch_capable(uint64_t handle, int32_t on) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    h->touch_available = on != 0;
    seat_capabilities_update(h);
    return 1;
}
