/*
 * wayland_input_ext.c - input protocol extensions: pointer constraints, relative
 * pointer, pointer warp, keyboard shortcuts inhibit, virtual keyboard and the
 * wlr virtual pointer.
 *
 * Constraints really restrict this host's pointer: a locked pointer freezes
 * the cursor position and hides the cursor (relative motion keeps flowing to
 * zwp_relative_pointer_v1 objects), a confined pointer is clamped into the
 * confine region. Shortcut inhibitors keep the WM from seeing key events while
 * the inhibited surface holds keyboard focus. The virtual devices inject into
 * the same seat path a parent-compositor event takes.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "pointer-constraints-unstable-v1-server-protocol.h"
#include "relative-pointer-unstable-v1-server-protocol.h"
#include "pointer-warp-v1-server-protocol.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-server-protocol.h"
#include "virtual-keyboard-unstable-v1-server-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-server-protocol.h"

/* ------------------------------------------------------------------------- */
/* Region helpers (wl_region rectangle lists live in wayland_surface.c)      */
/* ------------------------------------------------------------------------- */

WmwlRegion *region_of(struct wl_resource *res) {
    return res != NULL ? wl_resource_get_user_data(res) : NULL;
}

/* Copy a region's rectangles into a fixed surface array (confine regions are
 * read once, at request time, per the protocol). */
static int region_copy(WmwlRegion *r, WmwlRegionRect *out, int cap) {
    if (r == NULL || out == NULL || cap <= 0) return 0;
    int n = r->count < cap ? r->count : cap;
    for (int i = 0; i < n; i++) out[i] = r->rects[i];
    return n;
}

static int point_in_rect(int32_t x, int32_t y, WmwlRegionRect r) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

/* Clamp a surface-local point into the union of a rectangle list. Returns 0
 * when the list is empty (unconstrained). */
int region_clamp(WmwlRegionRect *rects, int count, int32_t *x, int32_t *y) {
    if (rects == NULL || count <= 0) return 0;
    for (int i = 0; i < count; i++) {
        if (point_in_rect(*x, *y, rects[i])) return 1;
    }
    /* Outside: snap to the nearest rectangle edge, keeping the other axis. */
    int best = 0;
    int64_t best_d = INT64_MAX;
    for (int i = 0; i < count; i++) {
        int32_t cx = *x, cy = *y;
        if (cx < rects[i].x) cx = rects[i].x;
        if (cx > rects[i].x + rects[i].w - 1) cx = rects[i].x + rects[i].w - 1;
        if (cy < rects[i].y) cy = rects[i].y;
        if (cy > rects[i].y + rects[i].h - 1) cy = rects[i].y + rects[i].h - 1;
        int64_t dx = (int64_t)cx - *x, dy = (int64_t)cy - *y;
        int64_t d = dx * dx + dy * dy;
        if (d < best_d) { best_d = d; best = i; }
    }
    WmwlRegionRect r = rects[best];
    if (*x < r.x) *x = r.x;
    if (*x > r.x + r.w - 1) *x = r.x + r.w - 1;
    if (*y < r.y) *y = r.y;
    if (*y > r.y + r.h - 1) *y = r.y + r.h - 1;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Pointer constraints                                                        */
/* ------------------------------------------------------------------------- */

typedef struct WmwlConstraint {
    WmwlHost *host;
    WmwlSurface *surface;
    int locked;     /* 1 lock, 0 confine */
    int32_t hint_x, hint_y;
} WmwlConstraint;

static void constraint_resource_destroy(struct wl_resource *res) {
    WmwlConstraint *c = wl_resource_get_user_data(res);
    if (c == NULL) return;
    WmwlSurface *s = c->surface;
    if (s != NULL) {
        if (c->locked && s->lock_res == res) s->lock_res = NULL;
        if (!c->locked && s->confine_res == res) {
            s->confine_res = NULL;
            s->confine_count = 0;
        }
        if (c->locked && s->lock_res == NULL && c->host != NULL && c->host->host_pointer != NULL) {
            host_ensure_cursor(c->host); /* unhide */
        }
    }
    free(c);
}

static void constraint_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void constraint_set_cursor_hint(struct wl_client *client, struct wl_resource *res,
                                       wl_fixed_t sx, wl_fixed_t sy) {
    (void)client;
    WmwlConstraint *c = wl_resource_get_user_data(res);
    if (c == NULL) return;
    c->hint_x = wl_fixed_to_int(sx);
    c->hint_y = wl_fixed_to_int(sy);
}

static void constraint_set_region(struct wl_client *client, struct wl_resource *res,
                                  struct wl_resource *region) {
    (void)client;
    WmwlConstraint *c = wl_resource_get_user_data(res);
    if (c == NULL || c->surface == NULL) return;
    if (!c->locked) c->surface->confine_count = region_copy(region_of(region),
                                                           c->surface->confine_rects, 16);
}

static const struct zwp_locked_pointer_v1_interface locked_pointer_impl = {
    .destroy = constraint_destroy_req,
    .set_cursor_position_hint = constraint_set_cursor_hint,
    .set_region = constraint_set_region,
};

static const struct zwp_confined_pointer_v1_interface confined_pointer_impl = {
    .destroy = constraint_destroy_req,
    .set_region = constraint_set_region,
};

static void constraints_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

/* The host's lock/confine state is queried from the focused surface, so the
 * WM and the event path agree even when a constraint client is destroyed. */
static WmwlSurface *constraint_target(WmwlHost *h) {
    if (h->session_lock != NULL) return h->lock_focus;
    if (h->popup_grab != NULL) return h->popup_grab;
    return h->focused;
}

WmwlSurface *pointer_lock_surface(WmwlHost *h) {
    WmwlSurface *s = constraint_target(h);
    return s != NULL && s->lock_res != NULL ? s : NULL;
}

static void constraint_common(struct wl_client *client, struct wl_resource *res, uint32_t id,
                              struct wl_resource *surface_res, struct wl_resource *pointer,
                              struct wl_resource *region, int locked) {
    (void)pointer;
    WmwlHost *h = wl_resource_get_user_data(res);
    WmwlSurface *s = wl_resource_get_user_data(surface_res);
    if (h == NULL || s == NULL) return;
    if ((locked && s->lock_res != NULL) || (!locked && s->confine_res != NULL)) {
        wl_resource_post_error(res, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                               "surface already constrained");
        return;
    }
    struct wl_resource *r = wl_resource_create(client,
        locked ? &zwp_locked_pointer_v1_interface : &zwp_confined_pointer_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlConstraint *c = calloc(1, sizeof *c);
    if (c == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    c->host = h;
    c->surface = s;
    c->locked = locked;
    const void *impl = locked ? (const void *)&locked_pointer_impl : (const void *)&confined_pointer_impl;
    wl_resource_set_implementation(r, impl, c, constraint_resource_destroy);
    if (locked) {
        s->lock_res = r;
        zwp_locked_pointer_v1_send_locked(r);
        /* Hide the host cursor while locked (NULL cursor surface). */
        if (h->host_pointer != NULL && h->host_pointer_enter_serial != 0u) {
            wl_pointer_set_cursor(h->host_pointer, h->host_pointer_enter_serial, NULL, 0, 0);
        }
    } else {
        s->confine_res = r;
        s->confine_count = region_copy(region_of(region), s->confine_rects, 16);
        zwp_confined_pointer_v1_send_confined(r);
    }
    mark_dirty(h);
}

static void constraints_lock(struct wl_client *client, struct wl_resource *res, uint32_t id,
                             struct wl_resource *surface, struct wl_resource *pointer,
                             struct wl_resource *region, uint32_t lifetime) {
    (void)lifetime;
    constraint_common(client, res, id, surface, pointer, region, 1);
}

static void constraints_confine(struct wl_client *client, struct wl_resource *res, uint32_t id,
                                struct wl_resource *surface, struct wl_resource *pointer,
                                struct wl_resource *region, uint32_t lifetime) {
    (void)lifetime;
    constraint_common(client, res, id, surface, pointer, region, 0);
}

static const struct zwp_pointer_constraints_v1_interface constraints_impl = {
    .destroy = constraints_destroy_req,
    .lock_pointer = constraints_lock,
    .confine_pointer = constraints_confine,
};

/* Motion filter used by wayland_hostwin.c: clamps confined coordinates and
 * reports a locked pointer (position frozen). */
void pointer_constraints_filter(WmwlHost *h, double *x, double *y, int *locked) {
    *locked = 0;
    WmwlSurface *s = pointer_lock_surface(h);
    if (s != NULL) { *locked = 1; return; }
    WmwlSurface *c = constraint_target(h);
    if (c == NULL || c->confine_res == NULL || c->confine_count <= 0) return;
    int32_t sx = (int32_t)(*x - (c->sx - surface_geo_x(c)));
    int32_t sy = (int32_t)(*y - (c->sy - surface_geo_y(c)));
    if (!region_clamp(c->confine_rects, c->confine_count, &sx, &sy)) return;
    *x = (double)(sx + (c->sx - surface_geo_x(c)));
    *y = (double)(sy + (c->sy - surface_geo_y(c)));
}

/* ------------------------------------------------------------------------- */
/* Relative pointer                                                           */
/* ------------------------------------------------------------------------- */

typedef struct WmwlRelativePointer {
    struct wl_resource *resource;
    WmwlPtr *ptr;
    double last_x, last_y;
    struct wl_list link;
} WmwlRelativePointer;

static void rel_pointer_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwp_relative_pointer_v1_interface relative_pointer_impl = {
    .destroy = rel_pointer_destroy_req,
};

static void rel_pointer_resource_destroy(struct wl_resource *res) {
    WmwlRelativePointer *rp = wl_resource_get_user_data(res);
    if (rp == NULL) return;
    wl_list_remove(&rp->link);
    free(rp);
}

static void relative_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void relative_manager_get(struct wl_client *client, struct wl_resource *res,
                                 uint32_t id, struct wl_resource *pointer) {
    (void)res;
    struct wl_resource *r = wl_resource_create(client, &zwp_relative_pointer_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlRelativePointer *rp = calloc(1, sizeof *rp);
    if (rp == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    rp->resource = r;
    rp->ptr = wl_resource_get_user_data(pointer);
    wl_list_insert(&g_host.relative_pointers, &rp->link);
    wl_resource_set_implementation(r, &relative_pointer_impl, rp, rel_pointer_resource_destroy);
}

static const struct zwp_relative_pointer_manager_v1_interface relative_manager_impl = {
    .destroy = relative_manager_destroy_req,
    .get_relative_pointer = relative_manager_get,
};

/* Send relative_motion to every relative pointer whose wl_pointer has focus.
 * While the pointer is locked this is the only motion channel (the absolute
 * one is frozen). */
void relative_motion_send(WmwlHost *h, double dx, double dy) {
    WmwlRelativePointer *rp;
    wl_list_for_each(rp, &h->relative_pointers, link) {
        if (rp->ptr == NULL || rp->ptr->focused == NULL) continue;
        uint32_t t = now_ms();
        wl_fixed_t fdx = wl_fixed_from_double(dx);
        wl_fixed_t fdy = wl_fixed_from_double(dy);
        zwp_relative_pointer_v1_send_relative_motion(rp->resource, (uint32_t)(t >> 16), t & 0xFFFFu,
                                                    fdx, fdy, fdx, fdy);
    }
}

/* Drop references to a wl_pointer that is being destroyed. */
void relative_ptrs_pointer_gone(WmwlPtr *p) {
    WmwlRelativePointer *rp;
    wl_list_for_each(rp, &g_host.relative_pointers, link) {
        if (rp->ptr == p) rp->ptr = NULL;
    }
}

/* ------------------------------------------------------------------------- */
/* Pointer warp                                                               */
/* ------------------------------------------------------------------------- */

static void warp_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void warp_pointer_req(struct wl_client *client, struct wl_resource *res,
                             struct wl_resource *surface, struct wl_resource *pointer,
                             wl_fixed_t x, wl_fixed_t y, uint32_t serial) {
    (void)client;
    WmwlHost *h = wl_resource_get_user_data(res);
    WmwlSurface *s = wl_resource_get_user_data(surface);
    WmwlPtr *p = wl_resource_get_user_data(pointer);
    if (h == NULL || s == NULL || p == NULL) return;
    /* Only the surface that has pointer focus accepts a warp, and only for the
     * most recent pointer event (the serial check). */
    if (p->focused != s) return;
    if (serial != h->last_pointer_serial && serial != h->last_key_serial) return;
    if (pointer_lock_surface(h) != NULL) return;
    int32_t sx = wl_fixed_to_int(x), sy = wl_fixed_to_int(y);
    double gx = (double)(sx + (s->sx - surface_geo_x(s)));
    double gy = (double)(sy + (s->sy - surface_geo_y(s)));
    if (gx < 0) gx = 0;
    if (gy < 0) gy = 0;
    if (gx > h->width - 1) gx = h->width - 1;
    if (gy > h->height - 1) gy = h->height - 1;
    h->pointer_x = gx;
    h->pointer_y = gy;
    WmwlEvent ev = event_new(WM_EVENT_MOTION, 0);
    ev.x = (int32_t)gx;
    ev.y = (int32_t)gy;
    push_event(h, ev);
    pointer_focus_update(h, 1);
    mark_dirty(h);
}

static const struct wp_pointer_warp_v1_interface warp_impl = {
    .destroy = warp_destroy_req,
    .warp_pointer = warp_pointer_req,
};

/* ------------------------------------------------------------------------- */
/* Keyboard shortcuts inhibit                                                 */
/* ------------------------------------------------------------------------- */

typedef struct WmwlShortcutInhibitor {
    uint32_t surface_id;   /* id, not a pointer: the surface may die first */
} WmwlShortcutInhibitor;

static void inhibit_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwp_keyboard_shortcuts_inhibitor_v1_interface inhibitor_impl = {
    .destroy = inhibit_destroy_req,
};

static void inhibitor_resource_destroy(struct wl_resource *res) {
    WmwlShortcutInhibitor *i = wl_resource_get_user_data(res);
    if (i == NULL) return;
    WmwlSurface *s = surface_by_id(&g_host, i->surface_id);
    if (s != NULL && s->shortcuts_inhibited > 0) s->shortcuts_inhibited--;
    free(i);
}

static void inhibit_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void inhibit_manager_inhibit(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *surface, struct wl_resource *seat) {
    (void)res; (void)seat;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    struct wl_resource *r = wl_resource_create(client, &zwp_keyboard_shortcuts_inhibitor_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlShortcutInhibitor *i = calloc(1, sizeof *i);
    if (i == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    i->surface_id = s != NULL ? s->id : 0u;
    if (s != NULL) s->shortcuts_inhibited++;
    wl_resource_set_implementation(r, &inhibitor_impl, i, inhibitor_resource_destroy);
}

static const struct zwp_keyboard_shortcuts_inhibit_manager_v1_interface inhibit_manager_impl = {
    .destroy = inhibit_manager_destroy_req,
    .inhibit_shortcuts = inhibit_manager_inhibit,
};

/* ------------------------------------------------------------------------- */
/* Virtual keyboard                                                           */
/* ------------------------------------------------------------------------- */

static void vkbd_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void vkbd_keymap(struct wl_client *client, struct wl_resource *res,
                        uint32_t format, int32_t fd, uint32_t size) {
    (void)client; (void)res;
    WmwlHost *h = &g_host;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0) { close(fd); return; }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *km = xkb_keymap_new_from_string(h->xkb_ctx, map,
                                                       XKB_KEYMAP_FORMAT_TEXT_V1,
                                                       XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (km == NULL) return;
    keymap_set(h, km);
    WmwlKbd *k;
    wl_list_for_each(k, &h->keyboard_resources, link) send_keymap_to(h, k->resource);
}

static void vkbd_key(struct wl_client *client, struct wl_resource *res,
                     uint32_t time, uint32_t key, uint32_t state) {
    (void)client; (void)res; (void)time;
    host_key(&g_host, key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
}

static void vkbd_modifiers(struct wl_client *client, struct wl_resource *res,
                           uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    (void)client; (void)res;
    WmwlHost *h = &g_host;
    h->mods_depressed = depressed;
    h->mods_latched = latched;
    h->mods_locked = locked;
    h->mods_group = group;
    if (h->xkb_state != NULL) xkb_state_update_mask(h->xkb_state, depressed, latched, locked, 0, 0, group);
    modifiers_send(h);
}

static const struct zwp_virtual_keyboard_v1_interface virtual_keyboard_impl = {
    .keymap = vkbd_keymap,
    .key = vkbd_key,
    .modifiers = vkbd_modifiers,
    .destroy = vkbd_destroy_req,
};

static void vkbd_manager_create(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *seat, uint32_t id) {
    (void)res; (void)seat;
    struct wl_resource *r = wl_resource_create(client, &zwp_virtual_keyboard_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &virtual_keyboard_impl, NULL, NULL);
}

static const struct zwp_virtual_keyboard_manager_v1_interface virtual_keyboard_manager_impl = {
    .create_virtual_keyboard = vkbd_manager_create,
};

/* ------------------------------------------------------------------------- */
/* wlr virtual pointer                                                        */
/* ------------------------------------------------------------------------- */

static void vptr_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void vptr_motion(struct wl_client *client, struct wl_resource *res,
                        uint32_t time, wl_fixed_t dx, wl_fixed_t dy) {
    (void)client; (void)res; (void)time;
    WmwlHost *h = &g_host;
    host_pointer_motion(h, h->pointer_x + wl_fixed_to_double(dx),
                        h->pointer_y + wl_fixed_to_double(dy));
}

static void vptr_motion_absolute(struct wl_client *client, struct wl_resource *res,
                                uint32_t time, uint32_t x, uint32_t y,
                                uint32_t x_extent, uint32_t y_extent) {
    (void)client; (void)res; (void)time;
    WmwlHost *h = &g_host;
    if (x_extent == 0 || y_extent == 0) return;
    double px = (double)x / (double)x_extent * (double)(h->width > 0 ? h->width : 1);
    double py = (double)y / (double)y_extent * (double)(h->height > 0 ? h->height : 1);
    host_pointer_motion(h, px, py);
}

static void vptr_button(struct wl_client *client, struct wl_resource *res,
                        uint32_t time, uint32_t button, uint32_t state) {
    (void)client; (void)res; (void)time;
    host_pointer_button(&g_host, button, state == WL_POINTER_BUTTON_STATE_PRESSED);
}

/* Axis events go to the focused pointer clients (the WM gets no axis event
 * today, real or virtual). */
static void pointer_axis_send(WmwlHost *h, uint32_t axis, wl_fixed_t value, int32_t discrete) {
    uint32_t serial = wl_display_next_serial(h->display);
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (p->focused == NULL) continue;
        if (discrete != 0 && wl_resource_get_version(p->resource) >= 5) {
            wl_pointer_send_axis_discrete(p->resource, axis, discrete);
        }
        wl_pointer_send_axis(p->resource, now_ms(), axis, value);
        if (wl_resource_get_version(p->resource) >= 5) wl_pointer_send_frame(p->resource);
    }
    (void)serial;
}

static void vptr_axis(struct wl_client *client, struct wl_resource *res,
                      uint32_t time, uint32_t axis, wl_fixed_t value) {
    (void)client; (void)res; (void)time;
    pointer_axis_send(&g_host, axis, value, 0);
}

static void vptr_frame(struct wl_client *client, struct wl_resource *res) { (void)client; (void)res; }
static void vptr_axis_source(struct wl_client *client, struct wl_resource *res, uint32_t src) { (void)client; (void)res; (void)src; }
static void vptr_axis_stop(struct wl_client *client, struct wl_resource *res, uint32_t time, uint32_t axis) {
    (void)client; (void)res; (void)time; (void)axis;
}
static void vptr_axis_discrete(struct wl_client *client, struct wl_resource *res,
                               uint32_t time, uint32_t axis, wl_fixed_t value, int32_t discrete) {
    (void)client; (void)res; (void)time;
    pointer_axis_send(&g_host, axis, value, discrete);
}

static const struct zwlr_virtual_pointer_v1_interface virtual_pointer_impl = {
    .motion = vptr_motion,
    .motion_absolute = vptr_motion_absolute,
    .button = vptr_button,
    .axis = vptr_axis,
    .frame = vptr_frame,
    .axis_source = vptr_axis_source,
    .axis_stop = vptr_axis_stop,
    .axis_discrete = vptr_axis_discrete,
    .destroy = vptr_destroy_req,
};

static void vptr_manager_create(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *seat, uint32_t id) {
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &zwlr_virtual_pointer_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &virtual_pointer_impl, NULL, NULL);
}

static void vptr_manager_create_with_output(struct wl_client *client, struct wl_resource *res,
                                            struct wl_resource *seat, struct wl_resource *output,
                                            uint32_t id) {
    (void)output;
    vptr_manager_create(client, res, seat, id);
}

static void vptr_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwlr_virtual_pointer_manager_v1_interface virtual_pointer_manager_impl = {
    .create_virtual_pointer = vptr_manager_create,
    .create_virtual_pointer_with_output = vptr_manager_create_with_output,
    .destroy = vptr_manager_destroy_req,
};

/* ------------------------------------------------------------------------- */
/* Globals                                                                    */
/* ------------------------------------------------------------------------- */

static void constraints_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zwp_pointer_constraints_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &constraints_impl, data, NULL);
}

static void relative_pointer_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zwp_relative_pointer_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &relative_manager_impl, data, NULL);
}

static void pointer_warp_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &wp_pointer_warp_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &warp_impl, data, NULL);
}

static void shortcuts_inhibit_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &inhibit_manager_impl, data, NULL);
}

static void virtual_keyboard_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zwp_virtual_keyboard_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &virtual_keyboard_manager_impl, data, NULL);
}

static void virtual_pointer_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zwlr_virtual_pointer_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &virtual_pointer_manager_impl, data, NULL);
}

void input_ext_register(WmwlHost *h) {
    wl_global_create(h->display, &zwp_pointer_constraints_v1_interface, 1, h, constraints_bind);
    wl_global_create(h->display, &zwp_relative_pointer_manager_v1_interface, 1, h, relative_pointer_bind);
    wl_global_create(h->display, &wp_pointer_warp_v1_interface, 1, h, pointer_warp_bind);
    wl_global_create(h->display, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1, h, shortcuts_inhibit_bind);
    wl_global_create(h->display, &zwp_virtual_keyboard_manager_v1_interface, 1, h, virtual_keyboard_bind);
    wl_global_create(h->display, &zwlr_virtual_pointer_manager_v1_interface, 1, h, virtual_pointer_bind);
}
