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
    return (int64_t)x >= (int64_t)r.x && (int64_t)x < (int64_t)r.x + (int64_t)r.w
        && (int64_t)y >= (int64_t)r.y && (int64_t)y < (int64_t)r.y + (int64_t)r.h;
}

/* Clamp a surface-local point into the union of a rectangle list. Returns 0
 * when the list is empty (unconstrained). */
int region_clamp(WmwlRegionRect *rects, int count, int32_t *x, int32_t *y) {
    if (rects == NULL || count <= 0) return 0;
    for (int i = 0; i < count; i++) {
        int64_t rx = rects[i].x, ry = rects[i].y;
        if ((int64_t)*x >= rx && (int64_t)*x < rx + rects[i].w
            && (int64_t)*y >= ry && (int64_t)*y < ry + rects[i].h) return 1;
    }
    /* Outside: snap to the nearest rectangle edge, keeping the other axis.
     * Compute in int64: adversarial region rectangles can have extreme
     * coordinates whose x+w overflows int32. */
    int best = 0;
    int64_t best_d = INT64_MAX;
    for (int i = 0; i < count; i++) {
        int64_t r0x = rects[i].x, r0y = rects[i].y;
        int64_t r1x = r0x + rects[i].w - 1, r1y = r0y + rects[i].h - 1;
        int64_t cx = *x, cy = *y;
        if (cx < r0x) cx = r0x;
        if (cx > r1x) cx = r1x;
        if (cy < r0y) cy = r0y;
        if (cy > r1y) cy = r1y;
        int64_t dx = cx - (int64_t)*x, dy = cy - (int64_t)*y;
        int64_t d = dx * dx + dy * dy;
        if (d < best_d) { best_d = d; best = i; }
    }
    int64_t r0x = rects[best].x, r0y = rects[best].y;
    int64_t r1x = r0x + rects[best].w - 1, r1y = r0y + rects[best].h - 1;
    int64_t nx = *x, ny = *y;
    if (nx < r0x) nx = r0x;
    if (nx > r1x) nx = r1x;
    if (ny < r0y) ny = r0y;
    if (ny > r1y) ny = r1y;
    if (nx > INT32_MAX) nx = INT32_MAX;
    if (nx < INT32_MIN) nx = INT32_MIN;
    if (ny > INT32_MAX) ny = INT32_MAX;
    if (ny < INT32_MIN) ny = INT32_MIN;
    *x = (int32_t)nx;
    *y = (int32_t)ny;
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
    }
    if (c->locked && c->host != NULL && c->host->host_pointer != NULL) {
        /* Unlock (or surface destruction) restores the host cursor. */
        host_ensure_cursor(c->host);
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
    /* At most one pointer constraint of any kind per surface (the protocol's
     * already_constrained error covers lock+confine as well as duplicates). */
    if (s->lock_res != NULL || s->confine_res != NULL) {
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

/* Surface teardown: detach constraint objects without destroying them. The
 * client still owns the wp_locked_pointer / wp_confined_pointer resource and
 * may legally send its destroy request later; keeping the resource alive with
 * surface == NULL makes that request valid while every other request is
 * ignored. */
void pointer_constraint_surface_gone(WmwlSurface *s) {
    if (s == NULL) return;
    if (s->lock_res != NULL) {
        WmwlConstraint *c = wl_resource_get_user_data(s->lock_res);
        if (c != NULL) c->surface = NULL;
        s->lock_res = NULL;
        if (s->host != NULL && s->host->host_pointer != NULL) host_ensure_cursor(s->host);
    }
    if (s->confine_res != NULL) {
        WmwlConstraint *c = wl_resource_get_user_data(s->confine_res);
        if (c != NULL) c->surface = NULL;
        s->confine_res = NULL;
        s->confine_count = 0;
    }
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
    (void)seat;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s != NULL && s->shortcuts_inhibited > 0) {
        wl_resource_post_error(res, ZWP_KEYBOARD_SHORTCUTS_INHIBIT_MANAGER_V1_ERROR_ALREADY_INHIBITED,
                               "shortcuts already inhibited for this surface");
        return;
    }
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
    im_keyboard_grab_keymap(h);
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

/* ------------------------------------------------------------------------- */
/* Batched pointer axis forwarding                                            */
/* ------------------------------------------------------------------------- */
/*
 * wl_pointer axis events are grouped by wl_pointer.frame. Parent-compositor
 * (and wlr virtual pointer) axis input is accumulated in a WmwlAxisBatch and
 * delivered on frame to the focused inner wl_pointer resources, respecting
 * each resource's version:
 *   axis v1; axis_source/stop/discrete/frame v5;
 *   axis_value120 v8; axis_relative_direction v9.
 * The configured scroll factor scales axis amounts and v120/discrete steps
 * like the Rust original's handle_pointer_axis/resolve_scroll_factor.
 */

static void axis_batch_reset(WmwlAxisBatch *b) {
    memset(b, 0, sizeof *b);
}

static int axis_valid(uint32_t axis) {
    return axis == WL_POINTER_AXIS_VERTICAL_SCROLL
        || axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL;
}

static int32_t axis_clamp_i32(double v) {
    if (v > 2147483647.0) return 2147483647;
    if (v < -2147483648.0) return (-2147483647 - 1);
    return (int32_t)v;
}

void host_axis_add(WmwlHost *h, uint32_t axis, wl_fixed_t value) {
    if (h == NULL || !axis_valid(axis)) return;
    WmwlAxisBatch *b = &h->host_axis;
    b->has_axis[axis] = 1;
    b->amount[axis] += wl_fixed_to_double(value);
    b->active = 1;
}

void host_axis_set_source(WmwlHost *h, uint32_t source) {
    if (h == NULL) return;
    h->host_axis.has_source = 1;
    h->host_axis.source = source;
}

void host_axis_set_stop(WmwlHost *h, uint32_t axis, uint32_t time) {
    if (h == NULL || !axis_valid(axis)) return;
    WmwlAxisBatch *b = &h->host_axis;
    b->has_stop[axis] = 1;
    b->stop_time[axis] = time;
    b->active = 1;
}

void host_axis_set_discrete(WmwlHost *h, uint32_t axis, int32_t discrete) {
    if (h == NULL || !axis_valid(axis)) return;
    WmwlAxisBatch *b = &h->host_axis;
    b->has_discrete[axis] = 1;
    b->discrete[axis] += discrete;
}

void host_axis_set_value120(WmwlHost *h, uint32_t axis, int32_t value120) {
    if (h == NULL || !axis_valid(axis)) return;
    WmwlAxisBatch *b = &h->host_axis;
    b->has_v120[axis] = 1;
    b->v120[axis] += value120;
}

void host_axis_set_relative(WmwlHost *h, uint32_t axis, uint32_t direction) {
    if (h == NULL || !axis_valid(axis)) return;
    WmwlAxisBatch *b = &h->host_axis;
    b->has_relative[axis] = 1;
    b->relative[axis] = direction;
}

/* An axis frame whose vertical delta is over the bar or empty desktop has no
 * client target. X11 turns wheel input there into buttons 4/5 (ScrollUp/
 * ScrollDown), which the runtime maps to bar/root bindings; synthesize the
 * same press/release pair so nested mode keeps that behaviour. */
static void axis_wheel_to_wm(WmwlHost *h, double delta) {
    if (delta == 0.0) return;
    if (h->session_lock != NULL || h->popup_grab != NULL || h->drag_active) return;
    int32_t px = (int32_t)h->pointer_x, py = (int32_t)h->pointer_y;
    if (surface_at(h, px, py) != NULL) return; /* client owns the point */
    uint32_t win = window_at(h, px, py);
    /* Negative vertical delta scrolls up (X11 button 4), positive down (5). */
    uint32_t button = delta < 0.0 ? 4u : 5u;
    uint32_t mods = x11_mods_of(h->xkb_state);
    uint32_t serial = wl_display_next_serial(h->display);
    WmwlEvent press = event_new(WM_EVENT_BUTTON_PRESS, win);
    press.x = px; press.y = py;
    press.code = button;
    press.mods = mods;
    press.serial = serial;
    push_event(h, press);
    WmwlEvent release = event_new(WM_EVENT_BUTTON_RELEASE, win);
    release.x = px; release.y = py;
    release.code = button;
    release.mods = mods;
    release.serial = wl_display_next_serial(h->display);
    push_event(h, release);
    NESTED_DEBUG("axis wheel delta %.2f -> button %u at %d,%d win=%u\n",
                 delta, button, px, py, win);
    mark_dirty(h);
}

static void pointer_axis_batch_deliver(WmwlHost *h, WmwlAxisBatch *b) {
    if (h == NULL || b == NULL) return;
    if (!b->active) { axis_batch_reset(b); return; }
    idle_activity(h);
    double factor = h->scroll_factor;
    if (factor < 0.0) factor = 0.0;

    int emit_axis[2] = { 0, 0 };
    double amount[2] = { 0.0, 0.0 };
    int32_t v120[2] = { 0, 0 };
    int32_t discrete[2] = { 0, 0 };
    int any_axis = 0;
    for (uint32_t a = 0; a < 2; a++) {
        if (!b->has_axis[a]) continue;
        double v = b->amount[a] * factor;
        if (v > -1e-9 && v < 1e-9) continue; /* scaled to zero: no axis event */
        amount[a] = v;
        emit_axis[a] = 1;
        any_axis = 1;
        if (b->has_v120[a]) {
            v120[a] = axis_clamp_i32((double)b->v120[a] * factor);
            discrete[a] = v120[a] / 120;
        } else if (b->has_discrete[a]) {
            discrete[a] = axis_clamp_i32((double)b->discrete[a] * factor);
            v120[a] = axis_clamp_i32((double)discrete[a] * 120.0);
        }
    }
    int any_stop = b->has_stop[0] || b->has_stop[1];
    if (!any_axis && !any_stop) {
        axis_batch_reset(b);
        return;
    }

    /* Wheel over bar/root: synthesize the X11 wheel button pair for the WM.
     * Rust's own bar-scroll path uses v120 before amount; do the same. */
    double wheel_delta = 0.0;
    if (b->has_v120[WL_POINTER_AXIS_VERTICAL_SCROLL]) {
        wheel_delta = (double)b->v120[WL_POINTER_AXIS_VERTICAL_SCROLL];
    } else if (b->has_discrete[WL_POINTER_AXIS_VERTICAL_SCROLL]) {
        wheel_delta = (double)b->discrete[WL_POINTER_AXIS_VERTICAL_SCROLL];
    } else if (b->has_axis[WL_POINTER_AXIS_VERTICAL_SCROLL]) {
        wheel_delta = b->amount[WL_POINTER_AXIS_VERTICAL_SCROLL];
    }
    if (wheel_delta != 0.0) axis_wheel_to_wm(h, wheel_delta);

    uint32_t time = now_ms();
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (p->focused == NULL) continue;
        struct wl_resource *res = p->resource;
        uint32_t ver = wl_resource_get_version(res);
        int sent = 0;

        /* wl_pointer.axis_source (v5+). WheelTilt only exists since v6. */
        if (ver >= 5 && b->has_source && (any_axis || any_stop)) {
            uint32_t src = b->source;
            if (ver < 6 && src == WL_POINTER_AXIS_SOURCE_WHEEL_TILT)
                src = WL_POINTER_AXIS_SOURCE_WHEEL;
            wl_pointer_send_axis_source(res, src);
            sent = 1;
        }

        /* High-resolution (v8+) or legacy discrete (v5..7) step data. */
        if (ver >= 8) {
            for (uint32_t a = 0; a < 2; a++) {
                if (!emit_axis[a] || v120[a] == 0) continue;
                wl_pointer_send_axis_value120(res, a, v120[a]);
                sent = 1;
            }
        } else if (ver >= 5) {
            for (uint32_t a = 0; a < 2; a++) {
                if (!emit_axis[a] || discrete[a] == 0) continue;
                wl_pointer_send_axis_discrete(res, a, discrete[a]);
                sent = 1;
            }
        }

        /* axis_stop (v5+) for finger endings / parent stops. */
        if (ver >= 5) {
            for (uint32_t a = 0; a < 2; a++) {
                if (!b->has_stop[a]) continue;
                wl_pointer_send_axis_stop(res, time, a);
                sent = 1;
            }
        }

        /* Coupled relative_direction (v9+) followed by the axis event. */
        for (uint32_t a = 0; a < 2; a++) {
            if (!emit_axis[a]) continue;
            if (ver >= 9) {
                uint32_t dir = b->has_relative[a]
                    ? b->relative[a] : WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL;
                wl_pointer_send_axis_relative_direction(res, a, dir);
            }
            wl_pointer_send_axis(res, time, a, wl_fixed_from_double(amount[a]));
            sent = 1;
        }

        if (ver >= 5 && sent) wl_pointer_send_frame(res);
    }
    axis_batch_reset(b);
}

void host_axis_frame(WmwlHost *h) {
    if (h == NULL) return;
    pointer_axis_batch_deliver(h, &h->host_axis);
}

int32_t wmwl_set_scroll_factor(uint64_t handle, int32_t factor_x10000) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    double f = (double)factor_x10000 / 10000.0;
    if (f < 0.0) f = 0.0;
    if (f > 1000.0) f = 1000.0;
    h->scroll_factor = f;
    return 1;
}

/* Pad helpers for the virtual-pointer path: it has its own frame batch so a
 * parent frame and a virtual-pointer frame cannot merge. */
static void vptr_axis_batch_axis(WmwlHost *h, uint32_t axis, wl_fixed_t value) {
    if (!axis_valid(axis)) return;
    WmwlAxisBatch *b = &h->vptr_axis;
    b->has_axis[axis] = 1;
    b->amount[axis] = wl_fixed_to_double(value);
    b->active = 1;
}

static void vptr_axis_batch_source(WmwlHost *h, uint32_t source) {
    WmwlAxisBatch *b = &h->vptr_axis;
    b->has_source = 1;
    b->source = source;
}

static void vptr_axis_batch_stop(WmwlHost *h, uint32_t axis, uint32_t time) {
    if (!axis_valid(axis)) return;
    WmwlAxisBatch *b = &h->vptr_axis;
    b->has_stop[axis] = 1;
    b->stop_time[axis] = time;
    b->active = 1;
}

static void vptr_axis_batch_discrete(WmwlHost *h, uint32_t axis, wl_fixed_t value, int32_t discrete) {
    if (!axis_valid(axis)) return;
    WmwlAxisBatch *b = &h->vptr_axis;
    b->has_axis[axis] = 1;
    b->amount[axis] = wl_fixed_to_double(value);
    b->has_discrete[axis] = 1;
    b->discrete[axis] = discrete;
    /* Mirror Smithay's virtual pointer: a discrete step also carries v120. */
    b->has_v120[axis] = 1;
    b->v120[axis] = axis_clamp_i32((double)discrete * 120.0);
    b->active = 1;
}

static void vptr_axis_batch_frame(WmwlHost *h) {
    pointer_axis_batch_deliver(h, &h->vptr_axis);
}

static void vptr_axis(struct wl_client *client, struct wl_resource *res,
                      uint32_t time, uint32_t axis, wl_fixed_t value) {
    (void)client; (void)res; (void)time;
    vptr_axis_batch_axis(&g_host, axis, value);
}

static void vptr_frame(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
    vptr_axis_batch_frame(&g_host);
}

static void vptr_axis_source(struct wl_client *client, struct wl_resource *res, uint32_t src) {
    (void)client; (void)res;
    vptr_axis_batch_source(&g_host, src);
}

static void vptr_axis_stop(struct wl_client *client, struct wl_resource *res, uint32_t time, uint32_t axis) {
    (void)client; (void)res;
    vptr_axis_batch_stop(&g_host, axis, time);
}

static void vptr_axis_discrete(struct wl_client *client, struct wl_resource *res,
                               uint32_t time, uint32_t axis, wl_fixed_t value, int32_t discrete) {
    (void)client; (void)res; (void)time;
    vptr_axis_batch_discrete(&g_host, axis, value, discrete);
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
