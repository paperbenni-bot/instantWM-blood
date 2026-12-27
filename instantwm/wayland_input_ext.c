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

/* Constraint lifecycle/actions and region clamping live in
 * backend/pointer_constraints.blood. */
#define CONSTRAINT_INACTIVE 0u
#define CONSTRAINT_ACTIVE 1u
#define CONSTRAINT_DEFUNCT 2u
#define CONSTRAINT_LIFETIME_ONESHOT 1u
#define CONSTRAINT_EV_ACTIVATE 1u
#define CONSTRAINT_EV_DEACTIVATE 2u
#define CONSTRAINT_EV_SURFACE_GONE 3u
#define CONSTRAINT_ACT_SEND_EVENT 1u
#define CONSTRAINT_ACT_DETACH 2u

typedef struct ConstraintPoint {
    int32_t x, y;
} ConstraintPoint;

_Static_assert(sizeof(ConstraintPoint) == 8, "ConstraintPoint layout");
extern uint64_t wmwl_constraint_step(uint32_t phase, uint32_t lifetime, uint32_t event);
extern int32_t wmwl_constraint_region_clamp(const WmwlRegionRect *rects, size_t count,
                                            ConstraintPoint *point);

/* Shared input-host policy exports (backend/input_host_policy.blood). */
#define INPUT_CONSTRAINT_TARGET_LOCK 0u
#define INPUT_CONSTRAINT_TARGET_POPUP 1u
#define INPUT_CONSTRAINT_TARGET_FOCUS 2u
#define INPUT_CONSTRAINT_GATE_DENY 0u
#define INPUT_CONSTRAINT_GATE_DIRECT 1u
#define INPUT_CONSTRAINT_GATE_WARP 2u
#define INPUT_CONSTRAINT_REGION_ACT_NONE 0u
#define INPUT_CONSTRAINT_REGION_ACT_CLEAR 1u
#define INPUT_CONSTRAINT_REGION_ACT_PENDING 2u
#define INPUT_CONSTRAINT_REGION_ACT_LATCHED 3u
#define INPUT_INHIBIT_ALLOW 1u
#define INPUT_INHIBIT_ERROR 2u

extern uint32_t wmwl_constraint_target_route(uint32_t locked, uint32_t popup_active);
extern uint32_t wmwl_constraint_region_contains(uint32_t has_region, int32_t confine_count,
                                                uint32_t in_any_rect);
extern uint32_t wmwl_constraint_activation_gate(uint32_t phase, uint32_t has_surface,
                                                uint32_t target_matches, uint32_t pointer_focused,
                                                uint32_t has_region, int32_t confine_count,
                                                uint32_t point_in_region, uint32_t allow_warp);
extern uint32_t wmwl_constraint_still_active(uint32_t target_matches, uint32_t pointer_focused,
                                             uint32_t has_region, int32_t confine_count,
                                             uint32_t in_any_rect);
extern uint32_t wmwl_constraint_filter_allow_warp(uint32_t locked);

typedef struct ConstraintRegionState {
    int32_t has_region, confine_count, region_pending;
    int32_t pending_has_region, pending_count;
} ConstraintRegionState;
_Static_assert(sizeof(ConstraintRegionState) == 20, "ConstraintRegionState layout");
extern uint32_t wmwl_constraint_region_set(ConstraintRegionState *state,
                                           uint32_t region_present, int32_t copied_count);
extern uint32_t wmwl_constraint_region_commit(ConstraintRegionState *state);
extern void wmwl_constraint_region_surface_gone(ConstraintRegionState *state);

extern uint32_t wmwl_relative_pointer_eligible(uint32_t ptr_alive, uint32_t focused_live);
typedef struct PointerWarpPlan {
    uint32_t allowed;
    int32_t x, y;
} PointerWarpPlan;
_Static_assert(sizeof(PointerWarpPlan) == 12, "PointerWarpPlan layout");
extern void wmwl_pointer_warp_plan(uint32_t focused, uint32_t serial_matches,
                                   uint32_t locked, int32_t sx, int32_t sy,
                                   int32_t origin_x, int32_t origin_y,
                                   int32_t width, int32_t height, PointerWarpPlan *out);

extern uint32_t wmwl_inhibitor_request_allowed(uint32_t surface_live, int32_t current_count);
extern uint32_t wmwl_inhibitor_destroy_release(uint32_t surface_live, int32_t current_count);
extern uint32_t wmwl_input_key_pressed(uint32_t state);
extern uint32_t wmwl_input_button_pressed(uint32_t state);
extern uint32_t wmwl_virtual_keyboard_keymap_valid(uint32_t format, uint32_t size);
typedef struct VirtualPointerPoint {
    uint32_t allowed;
    double x, y;
} VirtualPointerPoint;
_Static_assert(sizeof(VirtualPointerPoint) == 24, "VirtualPointerPoint layout");
extern void wmwl_virtual_pointer_absolute(uint32_t x, uint32_t y, uint32_t x_extent,
                                          uint32_t y_extent, int32_t width, int32_t height,
                                          VirtualPointerPoint *out);

extern void wmwl_axis_batch_clear(WmwlAxisBatch *b);
extern void wmwl_axis_batch_add(WmwlAxisBatch *b, uint32_t axis, double amount);
extern void wmwl_axis_batch_set_source(WmwlAxisBatch *b, uint32_t source);
extern void wmwl_axis_batch_set_stop(WmwlAxisBatch *b, uint32_t axis, uint32_t time);
extern void wmwl_axis_batch_set_discrete(WmwlAxisBatch *b, uint32_t axis, int32_t discrete);
extern void wmwl_axis_batch_set_value120(WmwlAxisBatch *b, uint32_t axis, int32_t value120);
extern void wmwl_axis_batch_set_relative(WmwlAxisBatch *b, uint32_t axis, uint32_t direction);
extern void wmwl_axis_vptr_set_axis(WmwlAxisBatch *b, uint32_t axis, double amount);
extern void wmwl_axis_vptr_set_discrete(WmwlAxisBatch *b, uint32_t axis, double amount,
                                        int32_t discrete);
extern double wmwl_scroll_factor_from_x10000(int32_t factor_x10000);
typedef struct AxisDeliveryPlan {
    double wheel_delta;
    double amount[2];
    uint32_t active, any_axis, any_stop, send_source, source, send_frame;
    uint32_t emit_axis[2];
    int32_t v120[2];
    int32_t discrete[2];
    uint32_t send_v120[2];
    uint32_t send_discrete[2];
    uint32_t send_stop[2];
    uint32_t send_relative[2];
    uint32_t relative[2];
    uint32_t send_axis[2];
} AxisDeliveryPlan;
_Static_assert(sizeof(AxisDeliveryPlan) == 120, "AxisDeliveryPlan layout");
extern void wmwl_axis_delivery_plan(const WmwlAxisBatch *b, uint32_t version,
                                    double factor, AxisDeliveryPlan *out);
extern uint32_t wmwl_axis_wheel_button(double delta, uint32_t locked, uint32_t popup_active,
                                       uint32_t drag_active, uint32_t surface_hit);

_Static_assert(sizeof(WmwlAxisBatch) == 112, "WmwlAxisBatch layout");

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
    int64_t px = x, py = y, rx = r.x, ry = r.y;
    return px >= rx && px < rx + r.w && py >= ry && py < ry + r.h;
}

/* Clamp a surface-local point into the union of a rectangle list. Returns 0
 * when the list is empty (unconstrained). */
int region_clamp(WmwlRegionRect *rects, int count, int32_t *x, int32_t *y) {
    if (rects == NULL || count <= 0) return 0;
    ConstraintPoint point = { *x, *y };
    int clamped = wmwl_constraint_region_clamp(
        (const WmwlRegionRect *)rects, (size_t)count, &point);
    if (clamped == 0) return 0;
    *x = point.x;
    *y = point.y;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Pointer constraints                                                        */
/* ------------------------------------------------------------------------- */

typedef struct WmwlConstraint {
    WmwlHost *host;
    WmwlSurface *surface;
    struct wl_resource *resource;
    int locked;     /* 1 lock, 0 confine */
    uint32_t lifetime;
    uint32_t phase;
    int32_t hint_x, hint_y;
    int has_region;
    int confine_count;
    WmwlRegionRect confine_rects[16];
    int region_pending;
    int pending_has_region;
    int pending_count;
    WmwlRegionRect pending_rects[16];
    struct wl_list link;
} WmwlConstraint;

static struct wl_list g_constraints;
static int g_constraints_ready;

static void constraints_list_init(void) {
    if (!g_constraints_ready) {
        wl_list_init(&g_constraints);
        g_constraints_ready = 1;
    }
}

/* The host's lock/confine state is queried from the focused surface, so the
 * WM and the event path agree even when a constraint client is destroyed. */
static WmwlSurface *constraint_target(WmwlHost *h) {
    uint32_t route = wmwl_constraint_target_route(
        h->session_lock != NULL ? 1u : 0u,
        h->popup_grab != NULL ? 1u : 0u);
    if (route == INPUT_CONSTRAINT_TARGET_LOCK) return h->lock_focus;
    if (route == INPUT_CONSTRAINT_TARGET_POPUP) return h->popup_grab;
    return h->focused;
}

static int constraint_pointer_focused(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL) return 0;
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (p->focused == s) return 1;
    }
    return 0;
}

static void constraint_surface_origin(WmwlConstraint *c, double *ox, double *oy) {
    *ox = (double)(c->surface->sx - surface_geo_x(c->surface));
    *oy = (double)(c->surface->sy - surface_geo_y(c->surface));
}

static int constraint_point_in_any_rect(WmwlConstraint *c, double px, double py) {
    if (c == NULL || c->surface == NULL || c->confine_count <= 0) return 0;
    double ox, oy;
    constraint_surface_origin(c, &ox, &oy);
    int32_t lx = (int32_t)(px - ox);
    int32_t ly = (int32_t)(py - oy);
    for (int i = 0; i < c->confine_count; i++) {
        if (point_in_rect(lx, ly, c->confine_rects[i])) return 1;
    }
    return 0;
}

static int constraint_point_in_region(WmwlConstraint *c, double px, double py) {
    if (c == NULL || c->surface == NULL) return 0;
    int in_any = constraint_point_in_any_rect(c, px, py);
    return wmwl_constraint_region_contains(
        c->has_region != 0 ? 1u : 0u, c->confine_count,
        in_any != 0 ? 1u : 0u) != 0u;
}

static void constraint_apply_actions(WmwlHost *h, WmwlConstraint *c, uint32_t actions) {
    if ((actions & CONSTRAINT_ACT_SEND_EVENT) != 0u && c->resource != NULL) {
        if (c->locked) zwp_locked_pointer_v1_send_unlocked(c->resource);
        else zwp_confined_pointer_v1_send_unconfined(c->resource);
    }
    if ((actions & CONSTRAINT_ACT_DETACH) != 0u) {
        if (c->surface != NULL) {
            if (c->locked && c->surface->lock_res == c->resource)
                c->surface->lock_res = NULL;
            if (!c->locked && c->surface->confine_res == c->resource) {
                c->surface->confine_res = NULL;
                c->surface->confine_count = 0;
            }
        }
        c->surface = NULL;
    }
    if (h != NULL) mark_dirty(h);
}

static void constraint_deactivate(WmwlHost *h, WmwlConstraint *c, int emit_event) {
    if (c == NULL) return;
    uint64_t step = wmwl_constraint_step(c->phase, c->lifetime, CONSTRAINT_EV_DEACTIVATE);
    uint32_t actions = (uint32_t)(step >> 32u);
    if (actions == 0u) return;
    c->phase = (uint32_t)step;
    if (emit_event) constraint_apply_actions(h, c, actions);
    else constraint_apply_actions(h, c, actions & ~CONSTRAINT_ACT_SEND_EVENT);
    if (c->locked && h != NULL && h->host_pointer != NULL) host_ensure_cursor(h);
}

static int constraint_activate_at(WmwlHost *h, WmwlConstraint *c,
                                  double px, double py, int allow_warp) {
    if (h == NULL || c == NULL) return 0;
    int point_in_region = constraint_point_in_region(c, px, py);
    uint32_t gate = wmwl_constraint_activation_gate(
        c->phase, c->surface != NULL ? 1u : 0u,
        c->surface != NULL && constraint_target(h) == c->surface ? 1u : 0u,
        c->surface != NULL && constraint_pointer_focused(h, c->surface) ? 1u : 0u,
        c->has_region != 0 ? 1u : 0u, c->confine_count,
        point_in_region != 0 ? 1u : 0u, allow_warp != 0 ? 1u : 0u);
    if (gate == INPUT_CONSTRAINT_GATE_DENY) return 0;
    if (gate == INPUT_CONSTRAINT_GATE_WARP) {
        /* The protocol lets the compositor warp the pointer into the region
         * to activate a confinement. Locks require containment without a
         * synthetic jump: a lock region only activates once the pointer is
         * actually inside it. */
        if (!c->has_region || c->confine_count <= 0) return 0;
        double ox, oy;
        constraint_surface_origin(c, &ox, &oy);
        int32_t lx = (int32_t)(px - ox);
        int32_t ly = (int32_t)(py - oy);
        if (!region_clamp(c->confine_rects, c->confine_count, &lx, &ly)) return 0;
        px = (double)lx + ox;
        py = (double)ly + oy;
    }
    uint64_t step = wmwl_constraint_step(c->phase, c->lifetime, CONSTRAINT_EV_ACTIVATE);
    c->phase = (uint32_t)step;
    uint32_t actions = (uint32_t)(step >> 32u);
    if ((actions & CONSTRAINT_ACT_SEND_EVENT) == 0u) return 0;
    h->pointer_x = px;
    h->pointer_y = py;
    if (c->locked) {
        zwp_locked_pointer_v1_send_locked(c->resource);
        if (h->host_pointer != NULL && h->host_pointer_enter_serial != 0u) {
            wl_pointer_set_cursor(h->host_pointer, h->host_pointer_enter_serial, NULL, 0, 0);
        }
    } else {
        zwp_confined_pointer_v1_send_confined(c->resource);
    }
    mark_dirty(h);
    return 1;
}

static int constraint_try_activate(WmwlHost *h, WmwlConstraint *c) {
    return constraint_activate_at(h, c, h != NULL ? h->pointer_x : 0.0,
                                  h != NULL ? h->pointer_y : 0.0, !c->locked);
}

/* Re-evaluate active constraints against focus/pointer ownership and try to
 * activate satisfied ones. Called before motion filtering, on lock queries and
 * on focus changes. */
static void constraints_sync(WmwlHost *h) {
    if (h == NULL) return;
    constraints_list_init();
    WmwlConstraint *c, *tmp;
    wl_list_for_each_safe(c, tmp, &g_constraints, link) {
        if (c->host != h) continue;
        if (c->surface == NULL) continue;
        if (c->phase == CONSTRAINT_ACTIVE) {
            int in_any = constraint_point_in_any_rect(c, h->pointer_x, h->pointer_y);
            int still = wmwl_constraint_still_active(
                constraint_target(h) == c->surface ? 1u : 0u,
                constraint_pointer_focused(h, c->surface) ? 1u : 0u,
                c->has_region != 0 ? 1u : 0u, c->confine_count,
                in_any != 0 ? 1u : 0u) != 0u;
            if (!still) constraint_deactivate(h, c, 1);
        }
        if (c->phase == CONSTRAINT_INACTIVE) constraint_try_activate(h, c);
    }
}

/* wayland_xdg.c: xdg focus/configure transitions re-evaluate constraints. */
void pointer_constraint_focus_changed(WmwlHost *h) {
    constraints_sync(h);
}

static void constraint_region_load(const WmwlConstraint *c, ConstraintRegionState *out) {
    out->has_region = (int32_t)c->has_region;
    out->confine_count = (int32_t)c->confine_count;
    out->region_pending = (int32_t)c->region_pending;
    out->pending_has_region = (int32_t)c->pending_has_region;
    out->pending_count = (int32_t)c->pending_count;
}

static void constraint_region_store(WmwlConstraint *c, const ConstraintRegionState *in) {
    c->has_region = in->has_region;
    c->confine_count = in->confine_count;
    c->region_pending = in->region_pending;
    c->pending_has_region = in->pending_has_region;
    c->pending_count = in->pending_count;
}

/* Wayland surface commit: latch double-buffered set_region state. */
void pointer_constraint_commit(WmwlSurface *s) {
    if (s == NULL) return;
    constraints_list_init();
    WmwlConstraint *c;
    wl_list_for_each(c, &g_constraints, link) {
        if (c->host != s->host || c->surface != s || !c->region_pending) continue;
        ConstraintRegionState state;
        constraint_region_load(c, &state);
        uint32_t action = wmwl_constraint_region_commit(&state);
        constraint_region_store(c, &state);
        if (action != INPUT_CONSTRAINT_REGION_ACT_LATCHED) continue;
        for (int i = 0; i < 16; i++) c->confine_rects[i] = c->pending_rects[i];
        if (!c->locked) {
            s->confine_count = c->confine_count;
            for (int i = 0; i < 16; i++) s->confine_rects[i] = c->confine_rects[i];
        }
    }
    constraints_sync(s->host);
}

static void constraint_resource_destroy(struct wl_resource *res) {
    WmwlConstraint *c = wl_resource_get_user_data(res);
    if (c == NULL) return;
    constraints_list_init();
    WmwlSurface *s = c->surface;
    if (s != NULL) {
        if (c->locked && s->lock_res == res) s->lock_res = NULL;
        if (!c->locked && s->confine_res == res) {
            s->confine_res = NULL;
            s->confine_count = 0;
        }
    }
    if (c->locked && c->host != NULL && c->host->host_pointer != NULL) {
        /* Unlocking (or surface destruction) restores the host cursor. */
        host_ensure_cursor(c->host);
    }
    if (c->host != NULL) mark_dirty(c->host);
    wl_list_remove(&c->link);
    free(c);
}

static void constraint_set_cursor_hint(struct wl_client *client, struct wl_resource *res,
                                       wl_fixed_t sx, wl_fixed_t sy) {
    (void)client;
    WmwlConstraint *c = wl_resource_get_user_data(res);
    if (c == NULL || c->surface == NULL) return;
    c->hint_x = wl_fixed_to_int(sx);
    c->hint_y = wl_fixed_to_int(sy);
}

static void constraint_set_region(struct wl_client *client, struct wl_resource *res,
                                  struct wl_resource *region) {
    (void)client;
    WmwlConstraint *c = wl_resource_get_user_data(res);
    if (c == NULL || c->surface == NULL) return;
    /* Double-buffered (applied at wl_surface.commit). NULL (unset) is also
     * applied immediately as a compatibility exception: the adversarial
     * client regression calls set_region(NULL) without a following commit. */
    WmwlRegion *r = region_of(region);
    ConstraintRegionState state;
    constraint_region_load(c, &state);
    int copied = 0;
    if (region != NULL) {
        copied = region_copy(r, c->pending_rects, 16);
        for (int i = copied; i < 16; i++) c->pending_rects[i] = (WmwlRegionRect){0,0,0,0};
    }
    uint32_t action = wmwl_constraint_region_set(
        &state, region != NULL ? 1u : 0u, copied);
    constraint_region_store(c, &state);
    if (action == INPUT_CONSTRAINT_REGION_ACT_CLEAR) {
        if (!c->locked) {
            c->surface->confine_count = 0;
        }
        mark_dirty(c->host);
    }
}

static const struct zwp_locked_pointer_v1_interface locked_pointer_impl = {
    .destroy = wmwl_resource_release,
    .set_cursor_position_hint = constraint_set_cursor_hint,
    .set_region = constraint_set_region,
};

static const struct zwp_confined_pointer_v1_interface confined_pointer_impl = {
    .destroy = wmwl_resource_release,
    .set_region = constraint_set_region,
};

WmwlSurface *pointer_lock_surface(WmwlHost *h) {
    if (h == NULL) return NULL;
    constraints_sync(h);
    WmwlSurface *target = constraint_target(h);
    if (target == NULL) return NULL;
    constraints_list_init();
    WmwlConstraint *c;
    wl_list_for_each(c, &g_constraints, link) {
        if (c->host == h && c->locked && c->phase == CONSTRAINT_ACTIVE &&
            c->surface == target)
            return target;
    }
    return NULL;
}

static void constraint_common(struct wl_client *client, struct wl_resource *res, uint32_t id,
                              struct wl_resource *surface_res, struct wl_resource *pointer,
                              struct wl_resource *region, uint32_t lifetime, int locked) {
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
    constraints_list_init();
    c->host = h;
    c->surface = s;
    c->resource = r;
    c->locked = locked;
    c->lifetime = lifetime;
    c->has_region = region != NULL;
    c->confine_count = region_copy(region_of(region), c->confine_rects, 16);
    for (int i = c->confine_count; i < 16; i++) c->confine_rects[i] = (WmwlRegionRect){0,0,0,0};
    wl_list_insert(&g_constraints, &c->link);
    const void *impl = locked ? (const void *)&locked_pointer_impl : (const void *)&confined_pointer_impl;
    wl_resource_set_implementation(r, impl, c, constraint_resource_destroy);
    if (locked) s->lock_res = r;
    else {
        s->confine_res = r;
        s->confine_count = c->confine_count;
        for (int i = 0; i < 16; i++) s->confine_rects[i] = c->confine_rects[i];
    }
    /* The constraint starts inactive; locked/confined is only emitted once
     * the surface has focus/pointer enter and the pointer is in the region
     * (warping inside the region is allowed by the protocol). */
    constraints_sync(h);
}

/* Surface teardown: detach constraint objects without destroying them. The
 * client still owns the wp_locked_pointer / wp_confined_pointer resource and
 * may legally send its destroy request later; keeping the resource alive with
 * surface == NULL makes that request valid while every other request is
 * ignored. An active constraint becomes defunct and emits unlocked/unconfined
 * before the surface disappears. */
void pointer_constraint_surface_gone(WmwlSurface *s) {
    if (s == NULL) return;
    constraints_list_init();
    WmwlConstraint *c;
    wl_list_for_each(c, &g_constraints, link) {
        if (c->surface != s) continue;
        uint64_t step = wmwl_constraint_step(c->phase, c->lifetime, CONSTRAINT_EV_SURFACE_GONE);
        c->phase = (uint32_t)step;
        constraint_apply_actions(s->host, c, (uint32_t)(step >> 32u));
        ConstraintRegionState state;
        constraint_region_load(c, &state);
        wmwl_constraint_region_surface_gone(&state);
        constraint_region_store(c, &state);
        c->surface = NULL;
    }
    s->lock_res = NULL;
    s->confine_res = NULL;
    s->confine_count = 0;
    if (s->host != NULL && s->host->host_pointer != NULL) host_ensure_cursor(s->host);
}

static void constraints_lock(struct wl_client *client, struct wl_resource *res, uint32_t id,
                             struct wl_resource *surface, struct wl_resource *pointer,
                             struct wl_resource *region, uint32_t lifetime) {
    constraint_common(client, res, id, surface, pointer, region, lifetime, 1);
}

static void constraints_confine(struct wl_client *client, struct wl_resource *res, uint32_t id,
                                struct wl_resource *surface, struct wl_resource *pointer,
                                struct wl_resource *region, uint32_t lifetime) {
    constraint_common(client, res, id, surface, pointer, region, lifetime, 0);
}

static const struct zwp_pointer_constraints_v1_interface constraints_impl = {
    .destroy = wmwl_resource_release,
    .lock_pointer = constraints_lock,
    .confine_pointer = constraints_confine,
};

/* Motion filter used by wayland_hostwin.c: clamps confined coordinates and
 * reports a locked pointer (position frozen). */
void pointer_constraints_filter(WmwlHost *h, double *x, double *y, int *locked) {
    *locked = 0;
    if (h == NULL) return;
    constraints_sync(h);
    WmwlSurface *target = constraint_target(h);
    if (target == NULL) return;
    constraints_list_init();
    WmwlConstraint *c;
    /* If the pointer has moved into an inactive constraint's region on the
     * focused surface, activate it at the candidate location. Lock regions
     * do not warp; confinement may warp inside its region. */
    wl_list_for_each(c, &g_constraints, link) {
        if (c->host != h || c->surface != target || c->phase != CONSTRAINT_INACTIVE) continue;
        int allow_warp = wmwl_constraint_filter_allow_warp(
            c->locked != 0 ? 1u : 0u) != 0u ? 1 : 0;
        constraint_activate_at(h, c, *x, *y, allow_warp);
    }
    wl_list_for_each(c, &g_constraints, link) {
        if (c->host != h || c->surface != target || c->phase != CONSTRAINT_ACTIVE) continue;
        if (c->locked) { *locked = 1; return; }
        if (!c->has_region || c->confine_count <= 0) continue;
        double ox, oy;
        constraint_surface_origin(c, &ox, &oy);
        int32_t sx = (int32_t)(*x - ox);
        int32_t sy = (int32_t)(*y - oy);
        if (!region_clamp(c->confine_rects, c->confine_count, &sx, &sy)) continue;
        *x = (double)sx + ox;
        *y = (double)sy + oy;
    }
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

static const struct zwp_relative_pointer_v1_interface relative_pointer_impl = {
    .destroy = wmwl_resource_release,
};

static void rel_pointer_resource_destroy(struct wl_resource *res) {
    WmwlRelativePointer *rp = wl_resource_get_user_data(res);
    if (rp == NULL) return;
    wl_list_remove(&rp->link);
    free(rp);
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
    .destroy = wmwl_resource_release,
    .get_relative_pointer = relative_manager_get,
};

/* Send relative_motion to every relative pointer whose wl_pointer has focus.
 * While the pointer is locked this is the only motion channel (the absolute
 * one is frozen). */
void relative_motion_send(WmwlHost *h, double dx, double dy) {
    WmwlRelativePointer *rp;
    wl_list_for_each(rp, &h->relative_pointers, link) {
        int focused_live = rp->ptr != NULL && rp->ptr->focused != NULL;
        if (wmwl_relative_pointer_eligible(
                rp->ptr != NULL ? 1u : 0u, focused_live ? 1u : 0u) == 0u)
            continue;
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

static void warp_pointer_req(struct wl_client *client, struct wl_resource *res,
                             struct wl_resource *surface, struct wl_resource *pointer,
                             wl_fixed_t x, wl_fixed_t y, uint32_t serial) {
    (void)client;
    WmwlHost *h = wl_resource_get_user_data(res);
    WmwlSurface *s = wl_resource_get_user_data(surface);
    WmwlPtr *p = wl_resource_get_user_data(pointer);
    if (h == NULL || s == NULL || p == NULL) return;
    /* Only the surface that has pointer focus accepts a warp, and only for the
     * most recent pointer event (the serial check). Keep these early returns
     * so a rejected request cannot trigger constraint synchronization. */
    if (p->focused != s) return;
    if (serial != h->last_pointer_serial && serial != h->last_key_serial) return;
    int locked = pointer_lock_surface(h) != NULL;
    int32_t sx = wl_fixed_to_int(x), sy = wl_fixed_to_int(y);
    PointerWarpPlan plan;
    memset(&plan, 0, sizeof plan);
    wmwl_pointer_warp_plan(
        1u, 1u, locked ? 1u : 0u, sx, sy,
        s->sx - surface_geo_x(s), s->sy - surface_geo_y(s),
        h->width, h->height, &plan);
    if (plan.allowed == 0u) return;
    h->pointer_x = (double)plan.x;
    h->pointer_y = (double)plan.y;
    WmwlEvent ev = event_new(WM_EVENT_MOTION, 0);
    ev.x = plan.x;
    ev.y = plan.y;
    push_event(h, ev);
    pointer_focus_update(h, 1);
    mark_dirty(h);
}

static const struct wp_pointer_warp_v1_interface warp_impl = {
    .destroy = wmwl_resource_release,
    .warp_pointer = warp_pointer_req,
};

/* ------------------------------------------------------------------------- */
/* Keyboard shortcuts inhibit                                                 */
/* ------------------------------------------------------------------------- */

typedef struct WmwlShortcutInhibitor {
    uint32_t surface_id;   /* id, not a pointer: the surface may die first */
    int active;
} WmwlShortcutInhibitor;

static const struct zwp_keyboard_shortcuts_inhibitor_v1_interface inhibitor_impl = {
    .destroy = wmwl_resource_release,
};

static void inhibitor_resource_destroy(struct wl_resource *res) {
    WmwlShortcutInhibitor *i = wl_resource_get_user_data(res);
    if (i == NULL) return;
    WmwlSurface *s = surface_by_id(&g_host, i->surface_id);
    if (s != NULL &&
        wmwl_inhibitor_destroy_release(1u, s->shortcuts_inhibited) != 0u)
        s->shortcuts_inhibited--;
    free(i);
}

static void inhibit_manager_inhibit(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *surface, struct wl_resource *seat) {
    (void)seat;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (wmwl_inhibitor_request_allowed(
            s != NULL ? 1u : 0u, s != NULL ? s->shortcuts_inhibited : 0) == INPUT_INHIBIT_ERROR) {
        wl_resource_post_error(res, ZWP_KEYBOARD_SHORTCUTS_INHIBIT_MANAGER_V1_ERROR_ALREADY_INHIBITED,
                               "shortcuts already inhibited for this surface");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &zwp_keyboard_shortcuts_inhibitor_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlShortcutInhibitor *i = calloc(1, sizeof *i);
    if (i == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    i->surface_id = s != NULL ? s->id : 0u;
    i->active = 1;
    if (s != NULL) s->shortcuts_inhibited++;
    wl_resource_set_implementation(r, &inhibitor_impl, i, inhibitor_resource_destroy);
    /* Mirrors Rust WaylandState::new_inhibitor: the host has no user
     * recovery flow that deactivates an inhibitor, so it activates on
     * creation and stays active while the surface keeps focus. Per the
     * protocol no inactive event is sent on focus loss/unmap/surface destroy
     * (the inhibitor becomes irrelevant), and there is no seat-specific
     * policy: the nested host has a single logical seat. */
    zwp_keyboard_shortcuts_inhibitor_v1_send_active(r);
}

static const struct zwp_keyboard_shortcuts_inhibit_manager_v1_interface inhibit_manager_impl = {
    .destroy = wmwl_resource_release,
    .inhibit_shortcuts = inhibit_manager_inhibit,
};

/* ------------------------------------------------------------------------- */
/* Virtual keyboard                                                           */
/* ------------------------------------------------------------------------- */

static void vkbd_keymap(struct wl_client *client, struct wl_resource *res,
                        uint32_t format, int32_t fd, uint32_t size) {
    (void)client; (void)res;
    WmwlHost *h = &g_host;
    if (wmwl_virtual_keyboard_keymap_valid(format, size) == 0u) { close(fd); return; }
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
    host_key(&g_host, key, wmwl_input_key_pressed(state) != 0u);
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
    .destroy = wmwl_resource_release,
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
    VirtualPointerPoint point;
    memset(&point, 0, sizeof point);
    wmwl_virtual_pointer_absolute(x, y, x_extent, y_extent, h->width, h->height, &point);
    if (point.allowed == 0u) return;
    host_pointer_motion(h, point.x, point.y);
}

static void vptr_button(struct wl_client *client, struct wl_resource *res,
                        uint32_t time, uint32_t button, uint32_t state) {
    (void)client; (void)res; (void)time;
    host_pointer_button(&g_host, button, wmwl_input_button_pressed(state) != 0u);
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
    wmwl_axis_batch_clear(b);
}

void host_axis_add(WmwlHost *h, uint32_t axis, wl_fixed_t value) {
    if (h == NULL) return;
    wmwl_axis_batch_add(&h->host_axis, axis, wl_fixed_to_double(value));
}

void host_axis_set_source(WmwlHost *h, uint32_t source) {
    if (h == NULL) return;
    wmwl_axis_batch_set_source(&h->host_axis, source);
}

void host_axis_set_stop(WmwlHost *h, uint32_t axis, uint32_t time) {
    if (h == NULL) return;
    wmwl_axis_batch_set_stop(&h->host_axis, axis, time);
}

void host_axis_set_discrete(WmwlHost *h, uint32_t axis, int32_t discrete) {
    if (h == NULL) return;
    wmwl_axis_batch_set_discrete(&h->host_axis, axis, discrete);
}

void host_axis_set_value120(WmwlHost *h, uint32_t axis, int32_t value120) {
    if (h == NULL) return;
    wmwl_axis_batch_set_value120(&h->host_axis, axis, value120);
}

void host_axis_set_relative(WmwlHost *h, uint32_t axis, uint32_t direction) {
    if (h == NULL) return;
    wmwl_axis_batch_set_relative(&h->host_axis, axis, direction);
}

/* An axis frame whose vertical delta is over the bar or empty desktop has no
 * client target. X11 turns wheel input there into buttons 4/5 (ScrollUp/
 * ScrollDown), which the runtime maps to bar/root bindings; synthesize the
 * same press/release pair so nested mode keeps that behaviour. */
static void axis_wheel_to_wm(WmwlHost *h, double delta) {
    if (h == NULL || delta == 0.0) return;
    uint32_t locked = h->session_lock != NULL ? 1u : 0u;
    uint32_t popup = h->popup_grab != NULL ? 1u : 0u;
    uint32_t drag = h->drag_active != 0 ? 1u : 0u;
    int32_t px = (int32_t)h->pointer_x, py = (int32_t)h->pointer_y;
    uint32_t surface_hit = 0u;
    if (locked == 0u && popup == 0u && drag == 0u &&
        surface_at(h, px, py) != NULL)
        surface_hit = 1u;
    uint32_t button = wmwl_axis_wheel_button(
        delta, locked, popup, drag, surface_hit);
    if (button == 0u) return;
    uint32_t win = window_at(h, px, py);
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
    AxisDeliveryPlan base;
    memset(&base, 0, sizeof base);
    wmwl_axis_delivery_plan(b, 9u, factor, &base);
    if (base.active == 0u) {
        axis_batch_reset(b);
        return;
    }

    /* Wheel over bar/root: synthesize the X11 wheel button pair for the WM.
     * Rust's own bar-scroll path uses v120 before amount; do the same. */
    if (base.wheel_delta != 0.0) axis_wheel_to_wm(h, base.wheel_delta);

    uint32_t time = now_ms();
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (p->focused == NULL) continue;
        struct wl_resource *res = p->resource;
        uint32_t ver = wl_resource_get_version(res);
        AxisDeliveryPlan plan;
        memset(&plan, 0, sizeof plan);
        wmwl_axis_delivery_plan(b, ver, factor, &plan);

        /* wl_pointer.axis_source (v5+). WheelTilt only exists since v6. */
        if (plan.send_source != 0u)
            wl_pointer_send_axis_source(res, plan.source);

        /* High-resolution (v8+) or legacy discrete (v5..7) step data. */
        for (uint32_t a = 0; a < 2; a++) {
            if (plan.send_v120[a] != 0u)
                wl_pointer_send_axis_value120(res, a, plan.v120[a]);
            if (plan.send_discrete[a] != 0u)
                wl_pointer_send_axis_discrete(res, a, plan.discrete[a]);
        }

        /* axis_stop (v5+) for finger endings / parent stops. */
        for (uint32_t a = 0; a < 2; a++) {
            if (plan.send_stop[a] != 0u)
                wl_pointer_send_axis_stop(res, time, a);
        }

        /* Coupled relative_direction (v9+) followed by the axis event. */
        for (uint32_t a = 0; a < 2; a++) {
            if (plan.send_axis[a] == 0u) continue;
            if (plan.send_relative[a] != 0u)
                wl_pointer_send_axis_relative_direction(res, a, plan.relative[a]);
            wl_pointer_send_axis(res, time, a,
                                 wl_fixed_from_double(plan.amount[a]));
        }

        if (plan.send_frame != 0u) wl_pointer_send_frame(res);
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
    h->scroll_factor = wmwl_scroll_factor_from_x10000(factor_x10000);
    return 1;
}

/* Pad helpers for the virtual-pointer path: it has its own frame batch so a
 * parent frame and a virtual-pointer frame cannot merge. */
static void vptr_axis_batch_axis(WmwlHost *h, uint32_t axis, wl_fixed_t value) {
    wmwl_axis_vptr_set_axis(&h->vptr_axis, axis, wl_fixed_to_double(value));
}

static void vptr_axis_batch_source(WmwlHost *h, uint32_t source) {
    wmwl_axis_batch_set_source(&h->vptr_axis, source);
}

static void vptr_axis_batch_stop(WmwlHost *h, uint32_t axis, uint32_t time) {
    wmwl_axis_batch_set_stop(&h->vptr_axis, axis, time);
}

static void vptr_axis_batch_discrete(WmwlHost *h, uint32_t axis, wl_fixed_t value, int32_t discrete) {
    wmwl_axis_vptr_set_discrete(
        &h->vptr_axis, axis, wl_fixed_to_double(value), discrete);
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
    .destroy = wmwl_resource_release,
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

static const struct zwlr_virtual_pointer_manager_v1_interface virtual_pointer_manager_impl = {
    .create_virtual_pointer = vptr_manager_create,
    .create_virtual_pointer_with_output = vptr_manager_create_with_output,
    .destroy = wmwl_resource_release,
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
