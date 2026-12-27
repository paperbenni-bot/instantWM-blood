/*
 * wayland_desktop.c - layer-shell, idle inhibit/notify, session lock, screencopy.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"
#include <math.h>
/* Defined with the idle machinery below. */
void idle_surface_gone(struct wl_resource *surface);

/* Layer-shell, session-lock, idle and screencopy transitions live in
 * backend/desktop_layers.blood. The C host keeps live resources/lists, timer
 * event sources, buffer reads and wire event delivery. */
#define LAYER_CREATE_OK 0u
#define LAYER_CREATE_ERR_ROLE 1u
#define LAYER_CREATE_ERR_INVALID_LAYER 2u
#define LAYER_CREATE_ERR_ALREADY_CONSTRUCTED 3u
#define LAYER_EV_SET 1u
#define LAYER_EV_COMMIT 2u
#define LAYER_EV_CLEAR 3u
#define LAYER_ACT_APPLY 1u

typedef struct LayerPendingState {
    uint32_t current, pending, has_pending, pad;
} LayerPendingState;
_Static_assert(sizeof(LayerPendingState) == 16, "LayerPendingState layout");

#define LOCK_ACT_NONE 0u
#define LOCK_ACT_GRANT 1u
#define LOCK_ACT_REFUSE 2u
#define LOCK_ACT_LEAVE 3u
#define LOCK_ACT_ADD_SURFACE 4u
#define LOCK_ACT_ERR_INVALID_UNLOCK 5u
#define LOCK_ACT_ERR_ROLE 6u
#define LOCK_ACT_ERR_DUPLICATE_OUTPUT 7u
#define LOCK_ACT_SURFACE_REMOVED 8u
#define LOCK_ACT_FOCUS 9u
#define LOCK_EV_REQUEST 1u
#define LOCK_EV_RELEASE 2u
#define LOCK_EV_GET_SURFACE 3u
#define LOCK_EV_SURFACE_DESTROY 4u
#define LOCK_EV_FOCUS 6u

typedef struct LockState {
    uint32_t active, has_surface, usable_surface, pad;
    uint64_t token;
    uint32_t surface_id, focus;
} LockState;
_Static_assert(sizeof(LockState) == 32, "LockState layout");

#define IDLE_EVENT_CREATE 1u
#define IDLE_EVENT_ACTIVITY 2u
#define IDLE_EVENT_TIMEOUT 3u
#define IDLE_EVENT_INHIBIT 4u
#define IDLE_EVENT_DISABLE 5u
#define IDLE_ACT_NONE 0u
#define IDLE_ACT_SEND_IDLED 1u
#define IDLE_ACT_SEND_RESUMED 2u
#define IDLE_ACT_ARM_TIMER 4u
#define IDLE_ACT_DISARM_TIMER 8u

typedef struct IdleState {
    uint32_t active, idled, pad, pad2;
} IdleState;
_Static_assert(sizeof(IdleState) == 16, "IdleState layout");

#define SCREENCOPY_ACT_ALREADY_USED 1u
#define SCREENCOPY_ACT_FAILED 2u
#define SCREENCOPY_ACT_COPY 3u

typedef struct ScreencopyFrameState {
    uint32_t used, pad;
} ScreencopyFrameState;
_Static_assert(sizeof(ScreencopyFrameState) == 8, "ScreencopyFrameState layout");

extern uint32_t wmwl_layer_surface_create_check(uint32_t role, uint32_t has_subsurface,
                                                uint32_t layer, uint32_t ever_committed,
                                                uint32_t has_buffer);
extern uint32_t wmwl_layer_pending_step(LayerPendingState *state, uint32_t event,
                                        uint32_t requested);
extern uint32_t wmwl_lock_step(LockState *state, uint32_t event, uint64_t token,
                               uint32_t role_free, uint32_t surface_id,
                               uint32_t requested_focus);
extern uint64_t wmwl_idle_step(IdleState *state, uint32_t event, uint32_t inhibited,
                               uint64_t now_ms, uint64_t last_activity_ms,
                               uint64_t timeout_ms);
extern uint64_t wmwl_idle_inhibit_step(uint32_t active_inhibitors, uint32_t was_inhibited);
extern int32_t wmwl_screencopy_clamp_region(int32_t capture_w, int32_t capture_h,
                                            int32_t x, int32_t y, int32_t w, int32_t h,
                                            WmwlRect *out);
extern int32_t wmwl_screencopy_region_plan(int32_t capture_w, int32_t capture_h,
                                           double scale, int32_t x, int32_t y,
                                           int32_t w, int32_t h, WmwlRect *out);
extern int32_t wmwl_screencopy_buffer_ok(int32_t frame_w, int32_t frame_h,
                                         int32_t buffer_w, int32_t buffer_h,
                                         int32_t stride, uint32_t format,
                                         int32_t offset, int64_t pool_size,
                                         uint32_t pool_has_data);
extern uint32_t wmwl_screencopy_copy_step(ScreencopyFrameState *state, uint32_t buffer_ok);

/* ------------------------------------------------------------------------- */
/* Layer shell (server side)                                                  */
/* ------------------------------------------------------------------------- */

static void layer_surface_set_size(struct wl_client *client, struct wl_resource *res, uint32_t w, uint32_t h) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    /* Store sane int32 sizes; huge uint32 values must not become negative
     * and accidentally mean "compositor decides". */
    if (w > 2147483647u) w = 2147483647u;
    if (h > 2147483647u) h = 2147483647u;
    s->sw = (int32_t)w;
    s->sh = (int32_t)h;
}

static void layer_surface_set_anchor(struct wl_client *client, struct wl_resource *res, uint32_t anchor) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if ((anchor & ~15u) != 0u) {
        wl_resource_post_error(res, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR,
                               "unknown anchor bits 0x%x", anchor);
        return;
    }
    s->anchor = anchor;
}

/* ------------------------------------------------------------------------- */
/* Layer arrangement                                                         */
/* ------------------------------------------------------------------------- */
/*
 * A layer surface's requested size only becomes real through a configure.
 * The first configure is sent at the first commit (wayland_surface.c); a later
 * set_size (instantmenu resizes its menu once the items have streamed in) must
 * be answered with a fresh configure too, or the surface stays clipped to its
 * bootstrap size. wlroots re-arranges layers on every commit; this host has no
 * hook in the commit path, so the per-tick reconcile (layer_focus_reconcile in
 * wayland_input.c) calls layer_arrange instead.
 *
 * layer_place_update mirrors layer_surface_place in wayland_surface.c (the
 * map-time placement): anchors, margins and size can change after mapping and
 * nothing else re-applies them.
 */
static void layer_place_update(WmwlSurface *s) {
    WmwlHost *h = s->host;
    int32_t w = s->sw > 0 ? s->sw : (h->width > 0 ? h->width : 1);
    int32_t ht = s->sh > 0 ? s->sh : (h->height > 0 ? h->height : 1);
    int64_t x;
    /* anchor bits: top=1, bottom=2, left=4, right=8 (wlr protocol) */
    if ((s->anchor & 4u) && (s->anchor & 8u)) x = s->margin_left;
    else if (s->anchor & 8u) x = (int64_t)h->width - w - s->margin_right;
    else if (s->anchor & 4u) x = s->margin_left;
    else x = ((int64_t)h->width - w) / 2;
    int64_t y;
    if ((s->anchor & 1u) && (s->anchor & 2u)) y = s->margin_top;
    else if (s->anchor & 2u) y = (int64_t)h->height - ht - s->margin_bottom;
    else if (s->anchor & 1u) y = s->margin_top;
    else y = ((int64_t)h->height - ht) / 2;
    int32_t cx = layer_clamp_coord(x);
    int32_t cy = layer_clamp_coord(y);
    /* The compositor's bar is drawn above every layer (wayland_render.c draws
     * the bar overlay last), so a top-anchored surface placed at the top edge
     * would be hidden behind it. Until the scene order can change, keep
     * upper-layer surfaces below a top bar: the menu drops down from the bar
     * instead of disappearing under it. Full-height surfaces (anchored to both
     * top and bottom, e.g. the click shield) are not moved. */
    if (s->layer >= 2u && (s->anchor & 1u) && !(s->anchor & 2u)) {
        int32_t bar_bottom = 0;
        for (int i = 0; i < h->bar_count; i++) {
            WmwlBar *b = &h->bars[i];
            if (b->w <= 0 || b->h <= 0 || b->y > 0) continue;
            if (b->y + b->h > bar_bottom) bar_bottom = b->y + b->h;
        }
        if (cy < bar_bottom) cy = bar_bottom;
    }
    s->sx = cx;
    s->sy = cy;
}

/* A client may redraw into the buffer it has already attached and commit it
 * again (instantmenu's menu, GTK4 and ghostty all re-attach the current
 * buffer). The attach path in wayland_surface.c keeps that buffer current
 * without invalidating its texture, so the renderer would keep sampling the
 * old pixels - a hover highlight or a resized menu never appears. There is no
 * commit hook here, so reconcile once per event-loop tick (layer_arrange runs
 * from the per-tick reconcile): a surface whose commit generation moved past
 * the one the texture was uploaded for gets its texture invalidated and is
 * re-uploaded by the next draw. */
static void scene_textures_refresh(WmwlHost *h) {
    WmwlBuffer *b;
    wl_list_for_each(b, &h->buffers, link) {
        if (!b->tex_valid || b->attached_to == NULL) continue;
        if (b->tex_commit_gen == b->attached_to->commit_gen) continue;
        b->tex_valid = 0;
        b->tex_commit_gen = b->attached_to->commit_gen;
    }
}

/* Re-arrange layer surfaces: answer changed sizes with a configure and
 * re-apply placement. Runs once per event-loop tick. */
void layer_arrange(WmwlHost *h) {
    scene_textures_refresh(h);
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role != WM_ROLE_LAYER || s->layer_surface == NULL) continue;
        if (s->layer_configured && (s->sw != s->configure_w || s->sh != s->configure_h)) {
            /* A zero dimension means "the compositor decides", resolved the
             * same way the first commit resolves it (wayland_surface.c). */
            if (s->sw <= 0) {
                if ((s->anchor & 4u) && (s->anchor & 8u))
                    s->sw = layer_resolved_size(h->width, s->margin_left, s->margin_right);
                else s->sw = h->width > 0 ? h->width : 1;
            }
            if (s->sh <= 0) {
                if ((s->anchor & 1u) && (s->anchor & 2u))
                    s->sh = layer_resolved_size(h->height, s->margin_top, s->margin_bottom);
                else s->sh = h->height > 0 ? h->height : 1;
            }
            if (s->sw < 1) s->sw = 1;
            if (s->sh < 1) s->sh = 1;
            if (s->sw != s->configure_w || s->sh != s->configure_h)
                layer_surface_configure_send(s);
        }
        if (s->layer_mapped) layer_place_update(s);
    }
}

static void layer_surface_set_exclusive_zone(struct wl_client *client, struct wl_resource *res, int32_t zone) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) s->exclusive = zone; /* TODO: reserve the zone for tiled windows */
}

static void layer_surface_set_margin(struct wl_client *client, struct wl_resource *res,
                                    int32_t top, int32_t right, int32_t bottom, int32_t left) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->margin_top = top;
    s->margin_right = right;
    s->margin_bottom = bottom;
    s->margin_left = left;
}

static void layer_surface_set_keyboard_interactivity(struct wl_client *client, struct wl_resource *res, uint32_t ki) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if (ki > 2u) {
        wl_resource_post_error(res, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY,
                               "invalid keyboard interactivity %u", ki);
        return;
    }
    s->kb_interactivity = ki;
}

static void layer_surface_get_popup(struct wl_client *client, struct wl_resource *res, struct wl_resource *popup) {
    (void)client;
    WmwlSurface *layer = wl_resource_get_user_data(res);
    WmwlSurface *ps = popup != NULL ? wl_resource_get_user_data(popup) : NULL;
    if (layer == NULL || ps == NULL) return;
    if (ps->role != WM_ROLE_POPUP) return;
    ps->popup_parent = layer;
    popup_place(ps);
}

static void layer_surface_ack_configure(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client; (void)serial;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) s->configured = 1;
}

/* set_layer is double-buffered (applied on the next wl_surface.commit). The
 * pending layer lives in a side table keyed by surface so no wayland_host.h
 * changes are needed; commit calls layer_surface_commit from
 * wayland_surface.c. */
typedef struct WmwlLayerPending {
    struct wl_list link;
    WmwlSurface *surface;
    LayerPendingState state;
} WmwlLayerPending;

static struct wl_list g_layer_pending;
static int g_layer_pending_ready;

static void layer_pending_init(void) {
    if (!g_layer_pending_ready) {
        wl_list_init(&g_layer_pending);
        g_layer_pending_ready = 1;
    }
}

static WmwlLayerPending *layer_pending_find(WmwlSurface *s, int create) {
    if (s == NULL) return NULL;
    layer_pending_init();
    WmwlLayerPending *e;
    wl_list_for_each(e, &g_layer_pending, link) {
        if (e->surface == s) return e;
    }
    if (!create) return NULL;
    e = calloc(1, sizeof *e);
    if (e == NULL) return NULL;
    e->surface = s;
    e->state.current = (uint32_t)s->layer;
    wl_list_insert(&g_layer_pending, &e->link);
    return e;
}

static void layer_pending_free(WmwlSurface *s) {
    WmwlLayerPending *e = layer_pending_find(s, 0);
    if (e == NULL) return;
    LayerPendingState state = e->state;
    (void)wmwl_layer_pending_step(&state, LAYER_EV_CLEAR, 0u);
    e->state = state;
    wl_list_remove(&e->link);
    free(e);
}

void layer_surface_commit(WmwlSurface *s) {
    if (s == NULL || s->role != WM_ROLE_LAYER) return;
    WmwlLayerPending *e = layer_pending_find(s, 0);
    if (e == NULL) return;
    LayerPendingState state = e->state;
    if (state.current != (uint32_t)s->layer) state.current = (uint32_t)s->layer;
    uint32_t action = wmwl_layer_pending_step(&state, LAYER_EV_COMMIT, 0u);
    e->state = state;
    if ((action & LAYER_ACT_APPLY) == 0u) return;
    uint32_t next = state.current;
    WmwlHost *h = s->host;
    int was_mapped = s->layer_mapped;
    if (was_mapped) layer_remove(s);
    s->layer = (int)next;
    if (was_mapped) {
        layer_place_update(s);
        wl_list_insert(&h->layers[next], &s->link_layer);
        s->layer_mapped = 1;
    }
    mark_dirty(h);
}

static void layer_surface_set_layer(struct wl_client *client, struct wl_resource *res, uint32_t layer) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    LayerPendingState state = (LayerPendingState){ .current = (uint32_t)s->layer };
    WmwlLayerPending *e = layer_pending_find(s, 0);
    if (e != NULL) state = e->state;
    (void)wmwl_layer_pending_step(&state, LAYER_EV_SET, layer);
    if (e == NULL) {
        if (state.has_pending == 0u) return;
        e = layer_pending_find(s, 1);
        if (e == NULL) return;
    }
    e->state = state;
}

/* Test-only entry used while the layer-shell global is still advertised at
 * v1 (wayland_core.c display_setup): libwayland-server rejects the v2
 * set_layer opcode from a v1 resource, so this invokes the same handler the
 * v2+ request dispatches to against the newest layer surface. */
int32_t wmwl_test_layer_set_layer_request(uint64_t handle, uint32_t layer) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    WmwlSurface *found = NULL;
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role == WM_ROLE_LAYER && s->layer_surface != NULL) found = s;
    }
    if (found == NULL) return 0;
    layer_surface_set_layer(NULL, found->layer_surface, layer);
    return 1;
}

static const struct zwlr_layer_surface_v1_interface layer_surface_impl = {
    .set_size = layer_surface_set_size,
    .set_anchor = layer_surface_set_anchor,
    .set_exclusive_zone = layer_surface_set_exclusive_zone,
    .set_margin = layer_surface_set_margin,
    .set_keyboard_interactivity = layer_surface_set_keyboard_interactivity,
    .get_popup = layer_surface_get_popup,
    .ack_configure = layer_surface_ack_configure,
    .destroy = wmwl_resource_release,
    .set_layer = layer_surface_set_layer,
};

static void layer_surface_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    layer_pending_free(s);
    s->layer_surface = NULL;
    layer_remove(s);
    if (s->role == WM_ROLE_LAYER) s->role = WM_ROLE_NONE;
}

static void layer_shell_get_layer_surface(struct wl_client *client, struct wl_resource *res,
                                         uint32_t id, struct wl_resource *surface_res,
                                         struct wl_resource *output_res, uint32_t layer,
                                         const char *namespace_) {
    (void)output_res; (void)namespace_;
    WmwlSurface *s = wl_resource_get_user_data(surface_res);
    if (s == NULL) return;
    uint32_t check = wmwl_layer_surface_create_check(
        (uint32_t)s->role, s->subsurface_res != NULL ? 1u : 0u, layer,
        s->ever_committed ? 1u : 0u, s->buffer != NULL ? 1u : 0u);
    if (check == LAYER_CREATE_ERR_ROLE) {
        wl_resource_post_error(res, ZWLR_LAYER_SHELL_V1_ERROR_ROLE, "surface already has a role");
        return;
    }
    if (check == LAYER_CREATE_ERR_INVALID_LAYER) {
        wl_resource_post_error(res, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
                               "invalid layer %u", layer);
        return;
    }
    if (check == LAYER_CREATE_ERR_ALREADY_CONSTRUCTED) {
        wl_resource_post_error(res, ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED,
                               "surface already has a buffer or was committed");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &zwlr_layer_surface_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    s->role = WM_ROLE_LAYER;
    s->id = g_host.next_win++;
    s->layer = layer;
    s->layer_surface = r;
    wl_resource_set_implementation(r, &layer_surface_impl, s, layer_surface_resource_destroy);
}

static const struct zwlr_layer_shell_v1_interface layer_shell_impl = {
    .get_layer_surface = layer_shell_get_layer_surface,
    .destroy = wmwl_resource_release,
};

void layer_shell_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwlr_layer_shell_v1_interface, version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &layer_shell_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* Idle inhibit (zwp_idle_inhibit_manager_v1) and idle notify                 */
/* (ext_idle_notifier_v1)                                                     */
/* ------------------------------------------------------------------------- */
/*
 * An inhibitor marks a surface as "in use" (video, presentation) and
 * suppresses idle notifications. The notifier tracks the last input activity
 * and each notification's timeout; the decision is the pure idle_step in
 * wayland.blood, mirrored here for the timer callback. Like the Rust original
 * (compositor/state.rs::sync_idle_inhibitors), inhibitors are mirrored into
 * the notifier: while any live inhibitor exists, notification timers are
 * disarmed and no idled event is sent.
 */

typedef struct WmwlIdleInhibitor {
    struct wl_resource *resource;
    struct wl_list link;
    struct wl_resource *surface; /* NULL once the surface is gone */
} WmwlIdleInhibitor;

typedef struct WmwlIdleNotification {
    struct wl_resource *resource;
    struct wl_list link;
    uint32_t timeout_ms;
    struct wl_event_source *timer;
    IdleState state;
} WmwlIdleNotification;

/* The idle decision/state transition is Blood's (desktop_layers.blood, built
 * on idle_step/idle_remaining in wayland.blood): the host reports the raw
 * clock and the notification state, then applies the packed
 * (remaining << 32 | actions) answer. Without the installed hook the timer
 * path stays inert, preserving headless fallback behaviour. */

static void idle_apply(struct WmwlHost *h, WmwlIdleNotification *n,
                       uint32_t actions, uint64_t remaining) {
    if ((actions & IDLE_ACT_SEND_IDLED) != 0u && n->resource != NULL)
        ext_idle_notification_v1_send_idled(n->resource);
    if ((actions & IDLE_ACT_SEND_RESUMED) != 0u && n->resource != NULL)
        ext_idle_notification_v1_send_resumed(n->resource);
    if (n->timer == NULL) return;
    if ((actions & IDLE_ACT_DISARM_TIMER) != 0u) {
        wl_event_source_timer_update(n->timer, 0);
    } else if ((actions & IDLE_ACT_ARM_TIMER) != 0u && !h->idle_inhibited &&
               g_wmwl_idle_decide != NULL) {
        wl_event_source_timer_update(n->timer, (int)(remaining > 0u ? remaining : 1u));
    }
}

static uint32_t idle_event(WmwlHost *h, WmwlIdleNotification *n, uint32_t event) {
    uint64_t packed = wmwl_idle_step(
        &n->state, event, h->idle_inhibited ? 1u : 0u, now_ms(),
        h->idle_last_activity, (uint64_t)n->timeout_ms);
    uint32_t actions = (uint32_t)packed;
    idle_apply(h, n, actions, packed >> 32u);
    return actions;
}

static int idle_timer_cb(void *data) {
    WmwlIdleNotification *n = data;
    WmwlHost *h = &g_host;
    if (n->resource == NULL || h->idle_inhibited || g_wmwl_idle_decide == NULL)
        return 0;
    (void)idle_event(h, n, IDLE_EVENT_TIMEOUT);
    return 0;
}

/* Any input: reset activity, resume idled notifications, rearm timers. */
void idle_activity(WmwlHost *h) {
    h->idle_last_activity = now_ms();
    WmwlIdleNotification *n;
    wl_list_for_each(n, &h->idle_notifications, link) {
        (void)idle_event(h, n, IDLE_EVENT_ACTIVITY);
    }
}

static void idle_sync(WmwlHost *h) {
    uint32_t count = 0;
    WmwlIdleInhibitor *in;
    wl_list_for_each(in, &h->idle_inhibitors, link) {
        if (in->surface != NULL) count++;
    }
    uint64_t step = wmwl_idle_inhibit_step(count, h->idle_inhibited ? 1u : 0u);
    int inhibited = (int)(step & 1u);
    int changed = (int)((step & 2u) != 0u);
    if (!changed) return;
    h->idle_inhibited = inhibited;
    WmwlIdleNotification *n;
    wl_list_for_each(n, &h->idle_notifications, link) {
        (void)idle_event(h, n, IDLE_EVENT_INHIBIT);
    }
}

/* A wl_surface went away: its inhibitors stop counting (clients may die
 * without destroying the inhibitor object, which the protocol allows). */
void idle_surface_gone(struct wl_resource *surface) {
    WmwlHost *h = &g_host;
    if (!h->open) return;
    int changed = 0;
    WmwlIdleInhibitor *in;
    wl_list_for_each(in, &h->idle_inhibitors, link) {
        if (in->surface == surface) { in->surface = NULL; changed = 1; }
    }
    if (changed) idle_sync(h);
}

static const struct zwp_idle_inhibitor_v1_interface idle_inhibitor_impl = {
    .destroy = wmwl_resource_release,
};

static void idle_inhibitor_resource_destroy(struct wl_resource *res) {
    WmwlIdleInhibitor *in = wl_resource_get_user_data(res);
    if (in == NULL) return;
    wl_list_remove(&in->link);
    free(in);
    idle_sync(&g_host);
}

static void idle_inhibit_create(struct wl_client *client, struct wl_resource *res,
                                uint32_t id, struct wl_resource *surface) {
    struct wl_resource *r = wl_resource_create(client, &zwp_idle_inhibitor_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlIdleInhibitor *in = calloc(1, sizeof *in);
    if (in == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    in->resource = r;
    in->surface = surface;
    wl_list_insert(&g_host.idle_inhibitors, &in->link);
    wl_resource_set_implementation(r, &idle_inhibitor_impl, in, idle_inhibitor_resource_destroy);
    idle_sync(&g_host);
}

static const struct zwp_idle_inhibit_manager_v1_interface idle_inhibit_impl = {
    .create_inhibitor = idle_inhibit_create,
    .destroy = wmwl_resource_release,
};

void idle_inhibit_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwp_idle_inhibit_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &idle_inhibit_impl, NULL, NULL);
}

static const struct ext_idle_notification_v1_interface idle_notification_impl = {
    .destroy = wmwl_resource_release,
};

static void idle_notification_resource_destroy(struct wl_resource *res) {
    WmwlIdleNotification *n = wl_resource_get_user_data(res);
    if (n == NULL) return;
    (void)idle_event(&g_host, n, IDLE_EVENT_DISABLE);
    if (n->timer != NULL) wl_event_source_remove(n->timer);
    wl_list_remove(&n->link);
    free(n);
}

static void idle_notifier_get_notification(struct wl_client *client, struct wl_resource *res,
                                           uint32_t id, uint32_t timeout_ms, struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &ext_idle_notification_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlIdleNotification *n = calloc(1, sizeof *n);
    if (n == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    n->resource = r;
    n->timeout_ms = timeout_ms;
    n->timer = wl_event_loop_add_timer(g_host.loop, idle_timer_cb, n);
    wl_list_insert(&g_host.idle_notifications, &n->link);
    wl_resource_set_implementation(r, &idle_notification_impl, n, idle_notification_resource_destroy);
    (void)idle_event(&g_host, n, IDLE_EVENT_CREATE);
}

/* v2 adds get_input_idle_notification; the global is bound at v1, so only the
 * v1 request set is implemented (the interface struct still needs the field). */
static const struct ext_idle_notifier_v1_interface idle_notifier_impl = {
    .destroy = wmwl_resource_release,
    .get_idle_notification = idle_notifier_get_notification,
};

void idle_notifier_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &ext_idle_notifier_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &idle_notifier_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* Session lock (ext_session_lock_v1)                                        */
/* ------------------------------------------------------------------------- */
/*
 * A lock client takes over the session: only its lock surfaces are rendered
 * and focused, the WM's focus requests are rejected, and touch sequences are
 * cancelled. The lock stays active until the client unlocks or dies; a
 * replacement client is refused with `finished` while one is active. Structs
 * live in the Structures section (the renderer needs them).
 */

/* Blood owns the lock-focus policy (lock_keyboard_target in wayland.blood):
 * the host reports whether a lock is active and the first usable lock
 * surface; the hook decides the target. A NULL hook keeps the C rule. */
WmwlLockFocusFn g_wmwl_lock_focus = NULL;

void wmwl_set_lock_hooks(WmwlLockFocusFn lock) {
    g_wmwl_lock_focus = lock;
}

static uint32_t lock_focus_ref(uint32_t locked, uint32_t lock_surface, uint32_t requested) {
    return locked != 0u ? lock_surface : requested;
}

static uint32_t lock_focus_decide(uint32_t locked, uint32_t lock_surface, uint32_t requested) {
    if (g_wmwl_lock_focus != NULL) return g_wmwl_lock_focus(locked, lock_surface, requested);
    return lock_focus_ref(locked, lock_surface, requested);
}

uint32_t wmwl_test_lock_focus(uint32_t locked, uint32_t lock_surface, uint32_t requested) {
    return lock_focus_decide(locked, lock_surface, requested);
}

uint32_t wmwl_test_lock_focus_fallback(uint32_t locked, uint32_t lock_surface, uint32_t requested) {
    return lock_focus_ref(locked, lock_surface, requested);
}

static LockState lock_state_snapshot(WmwlHost *h) {
    LockState state = (LockState){0};
    if (h->session_lock != NULL && h->session_lock->active) {
        state.active = 1u;
        state.token = (uint64_t)(uintptr_t)h->session_lock;
        WmwlLockSurface *ls;
        wl_list_for_each(ls, &h->session_lock->surfaces, link) {
            state.has_surface = 1u;
            if (ls->surface != NULL && ls->surface->resource != NULL) {
                state.usable_surface = 1u;
                state.surface_id = ls->surface->id;
                break;
            }
        }
    }
    return state;
}

static void lock_update_focus(WmwlHost *h) {
    WmwlSurface *candidate = NULL;
    if (h->session_lock != NULL && h->session_lock->active) {
        WmwlLockSurface *ls;
        wl_list_for_each(ls, &h->session_lock->surfaces, link) {
            if (ls->surface != NULL && ls->surface->resource != NULL) {
                candidate = ls->surface;
                break;
            }
        }
    }
    LockState state = lock_state_snapshot(h);
    (void)wmwl_lock_step(&state, LOCK_EV_FOCUS, 0u, 0u, 0u, 0u);
    uint32_t target = state.focus;
    WmwlSurface *want = NULL;
    if (target != 0u) {
        if (candidate != NULL && candidate->id == target) want = candidate;
        else want = surface_by_id(h, target);
    }
    h->lock_focus = want;
    keyboard_focus_update(h);
    pointer_focus_update(h, 0);
}

static void touch_cancel_all(WmwlHost *h) {
    WmwlTouch *t;
    wl_list_for_each(t, &h->touch_resources, link) {
        wl_touch_send_cancel(t->resource);
    }
}

static void session_lock_enter(WmwlHost *h) {
    /* A popup grab and a drag never survive a lock. */
    popup_grab_end(h, 1);
    if (h->drag_active) {
        if (h->drag_source != NULL) {
            if (h->drag_source->primary) zwp_primary_selection_source_v1_send_cancelled(h->drag_source->resource);
            else wl_data_source_send_cancelled(h->drag_source->resource);
        }
        drag_offer_end(h, 0);
        h->drag_active = 0;
        h->drag_source = NULL;
        h->drag_focus = NULL;
    }
    touch_cancel_all(h);
    lock_update_focus(h);
    NESTED_DEBUG("session locked\n");
}

static void session_lock_leave(WmwlHost *h, WmwlSessionLock *lock) {
    if (!lock->active) return;
    LockState state = lock_state_snapshot(h);
    uint32_t action = wmwl_lock_step(
        &state, LOCK_EV_RELEASE, (uint64_t)(uintptr_t)lock, 0u, 0u, 0u);
    if (action != LOCK_ACT_LEAVE) return;
    lock->active = 0;
    if (h->session_lock == lock) h->session_lock = NULL;
    WmwlLockSurface *ls, *tmp;
    wl_list_for_each_safe(ls, tmp, &lock->surfaces, link) {
        wl_resource_destroy(ls->resource);
    }
    touch_cancel_all(h);
    lock_update_focus(h);
    NESTED_DEBUG("session unlocked\n");
}

static void lock_surface_ack_configure(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client;
    WmwlLockSurface *ls = wl_resource_get_user_data(res);
    if (ls == NULL) return;
    if (serial != ls->serial) {
        wl_resource_post_error(res, EXT_SESSION_LOCK_SURFACE_V1_ERROR_INVALID_SERIAL, "invalid configure serial");
        return;
    }
    ls->configured = 1;
}

static const struct ext_session_lock_surface_v1_interface lock_surface_impl = {
    .ack_configure = lock_surface_ack_configure,
    .destroy = wmwl_resource_release,
};

static void lock_surface_resource_destroy(struct wl_resource *res) {
    WmwlLockSurface *ls = wl_resource_get_user_data(res);
    if (ls == NULL) return;
    WmwlHost *h = &g_host;
    LockState state = lock_state_snapshot(h);
    uint32_t surface_id = ls->surface != NULL ? ls->surface->id : 0u;
    (void)wmwl_lock_step(
        &state, LOCK_EV_SURFACE_DESTROY, state.token, 1u, surface_id, 0u);
    wl_list_remove(&ls->link);
    if (ls->surface != NULL && ls->surface->role == WM_ROLE_LOCK) {
        ls->surface->role = WM_ROLE_NONE;
    }
    free(ls);
    lock_update_focus(h);
}

static void session_lock_get_surface(struct wl_client *client, struct wl_resource *res,
                                     uint32_t id, struct wl_resource *surface_res,
                                     struct wl_resource *output_res) {
    (void)output_res;
    WmwlHost *h = &g_host;
    WmwlSessionLock *lock = wl_resource_get_user_data(res);
    WmwlSurface *s = wl_resource_get_user_data(surface_res);
    LockState state = lock_state_snapshot(h);
    uint64_t token = lock != NULL ? (uint64_t)(uintptr_t)lock : 0u;
    uint32_t role_free = (s == NULL || s->role == WM_ROLE_NONE) ? 1u : 0u;
    uint32_t action = wmwl_lock_step(
        &state, LOCK_EV_GET_SURFACE, token, role_free,
        (uint32_t)h->next_win, 0u);
    if (action == LOCK_ACT_ERR_INVALID_UNLOCK) {
        wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_INVALID_UNLOCK, "lock is not active");
        return;
    }
    if (s == NULL) return;
    if (action == LOCK_ACT_ERR_ROLE) {
        wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_ROLE, "surface already has a role");
        return;
    }
    if (action == LOCK_ACT_ERR_DUPLICATE_OUTPUT) {
        /* One lock surface per output, and this host has one output. */
        wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_DUPLICATE_OUTPUT,
                               "a lock surface already exists for this output");
        return;
    }
    if (action != LOCK_ACT_ADD_SURFACE) return;
    struct wl_resource *r = wl_resource_create(client, &ext_session_lock_surface_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlLockSurface *ls = calloc(1, sizeof *ls);
    if (ls == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    s->role = WM_ROLE_LOCK;
    s->id = state.surface_id;
    h->next_win++;
    ls->resource = r;
    ls->surface = s;
    wl_list_insert(&lock->surfaces, &ls->link);
    wl_resource_set_implementation(r, &lock_surface_impl, ls, lock_surface_resource_destroy);
    ls->serial = wl_display_next_serial(h->display);
    ext_session_lock_surface_v1_send_configure(r, ls->serial, (uint32_t)h->width, (uint32_t)h->height);
    lock_update_focus(h);
}

static void session_lock_unlock_and_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSessionLock *lock = wl_resource_get_user_data(res);
    if (lock != NULL) session_lock_leave(&g_host, lock);
    wl_resource_destroy(res);
}

static const struct ext_session_lock_v1_interface session_lock_impl = {
    .destroy = wmwl_resource_release,
    .get_lock_surface = session_lock_get_surface,
    .unlock_and_destroy = session_lock_unlock_and_destroy,
};

static void session_lock_resource_destroy(struct wl_resource *res) {
    WmwlSessionLock *lock = wl_resource_get_user_data(res);
    if (lock == NULL) return;
    if (lock->active) session_lock_leave(&g_host, lock);
    free(lock);
}

static void session_lock_manager_lock(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    WmwlHost *h = &g_host;
    struct wl_resource *r = wl_resource_create(client, &ext_session_lock_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlSessionLock *lock = calloc(1, sizeof *lock);
    if (lock == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    lock->resource = r;
    wl_list_init(&lock->surfaces);
    wl_resource_set_implementation(r, &session_lock_impl, lock, session_lock_resource_destroy);
    LockState state = lock_state_snapshot(h);
    uint32_t action = wmwl_lock_step(
        &state, LOCK_EV_REQUEST, (uint64_t)(uintptr_t)lock, 0u, 0u, 0u);
    if (action == LOCK_ACT_REFUSE) {
        /* One lock at a time: refuse the newcomer. */
        ext_session_lock_v1_send_finished(r);
        return;
    }
    if (action != LOCK_ACT_GRANT) return;
    h->session_lock = lock;
    lock->active = 1;
    ext_session_lock_v1_send_locked(r);
    session_lock_enter(h);
}

static const struct ext_session_lock_manager_v1_interface session_lock_manager_impl = {
    .destroy = wmwl_resource_release,
    .lock = session_lock_manager_lock,
};

void session_lock_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &ext_session_lock_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &session_lock_manager_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* Screencopy (zwlr_screencopy_manager_v1)                                    */
/* ------------------------------------------------------------------------- */
/*
 * Captures the composited scene (or a region of it) into a client shm buffer,
 * so screenshots and region selection work inside the nested session. The
 * WM's own path is wmwl_capture_rgba, which returns RGBA directly.
 *
 * Request the cursor pass before cropping so transformed regions align.
 */

typedef struct WmwlCopyFrame {
    struct wl_resource *resource;
    struct wl_list link;
    int32_t x, y, w, h;
    ScreencopyFrameState state;
    int with_damage;
    int overlay_cursor;
} WmwlCopyFrame;

static const struct zwlr_screencopy_frame_v1_interface screencopy_frame_impl;

static void screencopy_copy_common(struct wl_resource *res, struct wl_resource *buffer_res, int with_damage) {
    WmwlCopyFrame *f = wl_resource_get_user_data(res);
    WmwlHost *h = &g_host;
    if (f == NULL) return;
    WmwlBuffer *b = buffer_res != NULL ? wl_resource_get_user_data(buffer_res) : NULL;
    int pool_ok = b != NULL && b->pool != NULL && b->pool->data != NULL;
    uint32_t buffer_ok = 0u;
    if (pool_ok) {
        buffer_ok = (uint32_t)wmwl_screencopy_buffer_ok(
            f->w, f->h, b->w, b->h, b->stride, b->format,
            b->offset, (int64_t)b->pool->size, 1u);
    }
    uint32_t action = wmwl_screencopy_copy_step(&f->state, buffer_ok);
    if (action == SCREENCOPY_ACT_ALREADY_USED) {
        wl_resource_post_error(res, ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED, "frame already used");
        return;
    }
    if (action != SCREENCOPY_ACT_COPY) {
        zwlr_screencopy_frame_v1_send_failed(res);
        return;
    }
    size_t len = (size_t)f->w * (size_t)f->h * 4u;
    uint8_t *rgba = malloc(len);
    if (rgba == NULL || !capture_scene_with_cursor(h, f->x, f->y, f->w, f->h, rgba,
            f->overlay_cursor ? CURSOR_PASS_ALL : CURSOR_PASS_NONE)) {
        free(rgba);
        zwlr_screencopy_frame_v1_send_failed(res);
        return;
    }
    /* RGBA rows -> the client's ARGB8888 shm rows (memory order B,G,R,A). */
    uint8_t *dst = (uint8_t *)b->pool->data + b->offset;
    for (int32_t row = 0; row < f->h; row++) {
        const uint8_t *src = rgba + (size_t)row * (size_t)f->w * 4u;
        uint8_t *drow = dst + (size_t)row * (size_t)b->stride;
        for (int32_t col = 0; col < f->w; col++) {
            drow[col * 4 + 0] = src[col * 4 + 2];
            drow[col * 4 + 1] = src[col * 4 + 1];
            drow[col * 4 + 2] = src[col * 4 + 0];
            drow[col * 4 + 3] = src[col * 4 + 3];
        }
    }
    free(rgba);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    if (with_damage) zwlr_screencopy_frame_v1_send_damage(res, 0, 0, (uint32_t)f->w, (uint32_t)f->h);
    zwlr_screencopy_frame_v1_send_ready(res, (uint32_t)((uint64_t)ts.tv_sec >> 32),
                                       (uint32_t)((uint64_t)ts.tv_sec & 0xFFFFFFFFu),
                                       (uint32_t)ts.tv_nsec);
}

static void screencopy_copy(struct wl_client *client, struct wl_resource *res, struct wl_resource *buffer) {
    (void)client;
    screencopy_copy_common(res, buffer, 0);
}

static void screencopy_copy_with_damage(struct wl_client *client, struct wl_resource *res, struct wl_resource *buffer) {
    (void)client;
    screencopy_copy_common(res, buffer, 1);
}

static const struct zwlr_screencopy_frame_v1_interface screencopy_frame_impl = {
    .copy = screencopy_copy,
    .destroy = wmwl_resource_release,
    .copy_with_damage = screencopy_copy_with_damage,
};

static void screencopy_frame_resource_destroy(struct wl_resource *res) {
    WmwlCopyFrame *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    wl_list_remove(&f->link);
    free(f);
}

static void screencopy_start(struct wl_client *client, struct wl_resource *manager,
                             uint32_t id, int32_t overlay_cursor, int32_t x, int32_t y, int32_t w, int32_t h) {
    WmwlHost *host = &g_host;
    WmwlRect rect = { 0, 0, 0, 0 };
    if (!wmwl_screencopy_clamp_region(
            capture_width(host), capture_height(host), x, y, w, h, &rect)) {
        wl_resource_post_error(manager, WL_DISPLAY_ERROR_INVALID_OBJECT, "empty capture region");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &zwlr_screencopy_frame_v1_interface,
                                              wl_resource_get_version(manager), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlCopyFrame *f = calloc(1, sizeof *f);
    if (f == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    f->resource = r;
    f->overlay_cursor = overlay_cursor;
    f->x = rect.x;
    f->y = rect.y;
    f->w = rect.w;
    f->h = rect.h;
    wl_list_insert(&host->copy_frames, &f->link);
    wl_resource_set_implementation(r, &screencopy_frame_impl, f, screencopy_frame_resource_destroy);
    zwlr_screencopy_frame_v1_send_buffer(r, WL_SHM_FORMAT_ARGB8888, (uint32_t)rect.w,
                                        (uint32_t)rect.h, (uint32_t)(rect.w * 4));
    /* Contents are top-down, so no Y_INVERT flag. */
    zwlr_screencopy_frame_v1_send_flags(r, 0);
    if (wl_resource_get_version(manager) >= 3) {
        zwlr_screencopy_frame_v1_send_buffer_done(r);
    }
}

static void screencopy_capture_output(struct wl_client *client, struct wl_resource *res,
                                      uint32_t id, int32_t overlay_cursor, struct wl_resource *output) {
    (void)output;
    screencopy_start(client, res, id, overlay_cursor, 0, 0, capture_width(&g_host), capture_height(&g_host));
}

static void screencopy_capture_output_region(struct wl_client *client, struct wl_resource *res,
                                             uint32_t id, int32_t overlay_cursor, struct wl_resource *output,
                                             int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)output;
    /* Region requests use output-local logical units. Round outward. A zero
     * width or height captures from (x, y) to the output edge (0,0,0,0 is
     * the whole output), matching wlr-screencopy. */
    WmwlRect rect = { 0, 0, 0, 0 };
    if (!wmwl_screencopy_region_plan(
            capture_width(&g_host), capture_height(&g_host),
            output_scale_of(&g_host), x, y, w, h, &rect)) {
        wl_resource_post_error(res, WL_DISPLAY_ERROR_INVALID_OBJECT, "empty capture region");
        return;
    }
    screencopy_start(client, res, id, overlay_cursor, rect.x, rect.y, rect.w, rect.h);
}

static const struct zwlr_screencopy_manager_v1_interface screencopy_manager_impl = {
    .capture_output = screencopy_capture_output,
    .capture_output_region = screencopy_capture_output_region,
    .destroy = wmwl_resource_release,
};

void screencopy_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwlr_screencopy_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &screencopy_manager_impl, NULL, NULL);
}
/* Defined with the idle machinery below. */
void idle_activity(WmwlHost *h);
uint32_t wmwl_layer_infos(uint64_t handle, WmwlLayerInfo *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || out_len == 0) return 0;
    uint32_t n = 0;
    for (int l = 0; l < 4 && n < out_len; l++) {
        WmwlSurface *s;
        wl_list_for_each(s, &h->layers[l], link_layer) {
            if (n >= out_len) break;
            if (!s->layer_mapped) continue;
            /* Raw fields only: edge priority, amount and margins are decided
             * by layer_reserve in wayland.blood. */
            out[n] = (WmwlLayerInfo){
                .anchor = s->anchor, .exclusive = s->exclusive, .w = s->sw, .h = s->sh,
                .margin_top = s->margin_top, .margin_bottom = s->margin_bottom,
                .margin_left = s->margin_left, .margin_right = s->margin_right,
            };
            n++;
        }
    }
    return n;
}

int32_t wmwl_session_locked(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->session_lock == NULL) return 0;
    return h->session_lock->active ? 1 : 0;
}

int32_t wmwl_idle_inhibited(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    return h->idle_inhibited;
}


/* ------------------------------------------------------------------------- */
/* Native regression hooks for desktop_layers.blood                           */
/* ------------------------------------------------------------------------- */
/*
 * These test hooks open real in-process Wayland clients against this host's
 * socket and drive the layer-shell, session-lock, idle and screencopy
 * protocol paths. Return 1 on success, 0 on failure, -1 when the host has no
 * socket. The Blood integration tests assert rc == 1.
 */

enum {
    DL_LAYER_GET_SURFACE = 0,
    DL_LAYER_SET_SIZE = 0,
    DL_LAYER_SET_ANCHOR = 1,
    DL_LAYER_SET_EXCLUSIVE = 2,
    DL_LAYER_SET_KEYBOARD = 4,
    DL_LAYER_ACK = 6,
    DL_LAYER_DESTROY = 7,
    DL_LAYER_SET_LAYER = 8,
    DL_LOCK_MANAGER_LOCK = 1,
    DL_LOCK_GET_SURFACE = 1,
    DL_LOCK_UNLOCK = 2,
    DL_LOCK_SURFACE_DESTROY = 0,
    DL_LOCK_SURFACE_ACK = 1,
    DL_IDLE_INHIBIT_CREATE = 1,
    DL_IDLE_INHIBIT_DESTROY = 0,
    DL_IDLE_NOTIFIER_GET = 1,
    DL_IDLE_NOTIFICATION_DESTROY = 0,
    DL_SCREENCOPY_CAPTURE_OUTPUT = 0,
    DL_SCREENCOPY_CAPTURE_REGION = 1,
    DL_SCREENCOPY_FRAME_COPY = 0,
    DL_SCREENCOPY_FRAME_DESTROY = 1,
};

typedef struct DlClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_output *output;
    struct wl_proxy *layer_shell;
    struct wl_proxy *idle_inhibit;
    struct wl_proxy *idle_notifier;
    struct wl_proxy *lock_manager;
    struct wl_proxy *screencopy;
    int alive;
} DlClient;

static void dl_registry_global(void *data, struct wl_registry *reg,
                               uint32_t name, const char *iface, uint32_t version) {
    DlClient *c = data;
    if (iface == NULL) return;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                        version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   version < 5u ? version : 5u);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL) {
        c->output = wl_registry_bind(reg, name, &wl_output_interface,
                                     version < 4u ? version : 4u);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        c->layer_shell = (struct wl_proxy *)wl_registry_bind(
            reg, name, &zwlr_layer_shell_v1_interface, version < 4u ? version : 4u);
    } else if (strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name) == 0) {
        c->idle_inhibit = (struct wl_proxy *)wl_registry_bind(
            reg, name, &zwp_idle_inhibit_manager_v1_interface, 1u);
    } else if (strcmp(iface, ext_idle_notifier_v1_interface.name) == 0) {
        c->idle_notifier = (struct wl_proxy *)wl_registry_bind(
            reg, name, &ext_idle_notifier_v1_interface, 1u);
    } else if (strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
        c->lock_manager = (struct wl_proxy *)wl_registry_bind(
            reg, name, &ext_session_lock_manager_v1_interface, 1u);
    } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        c->screencopy = (struct wl_proxy *)wl_registry_bind(
            reg, name, &zwlr_screencopy_manager_v1_interface, 3u);
    }
}

static void dl_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener dl_registry_listener = {
    .global = dl_registry_global,
    .global_remove = dl_registry_remove,
};

static int dl_pump(DlClient *c, int rounds) {
    WmwlHost *h = c->host;
    for (int i = 0; i < rounds && c->alive; i++) {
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

static int dl_pump_wait(DlClient *c, int timeout_ms) {
    WmwlHost *h = c->host;
    int chunk = timeout_ms / 4 > 0 ? timeout_ms / 4 : 1;
    for (int i = 0; i < 4 && c->alive; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, chunk);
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

static int dl_open(WmwlHost *h, DlClient *c) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->alive = 1;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { c->alive = 0; return 0; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        c->alive = 0;
        return 0;
    }
    wl_registry_add_listener(c->registry, &dl_registry_listener, c);
    dl_pump(c, 6);
    return c->alive;
}

static void dl_close(DlClient *c) {
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    if (c->host != NULL && c->host->display != NULL && c->host->loop != NULL) {
        for (int i = 0; i < 6; i++) {
            wl_event_loop_dispatch(c->host->loop, 0);
            wl_display_flush_clients(c->host->display);
        }
    }
    c->alive = 0;
}

static int dl_expect_error(DlClient *c, const struct wl_interface *iface,
                           uint32_t want_code) {
    for (int i = 0; i < 12; i++) {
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

static struct wl_buffer *dl_shm_buffer(DlClient *c, int32_t w, int32_t h,
                                       int32_t stride, uint32_t format,
                                       int32_t offset, int32_t pool_bytes) {
    if (c->shm == NULL || w <= 0 || h <= 0 || stride <= 0) return NULL;
    int64_t needed = (int64_t)stride * (int64_t)h + (int64_t)offset;
    if (pool_bytes <= 0 || (int64_t)pool_bytes < needed) {
        if (needed > 2147483647ll) return NULL;
        pool_bytes = (int32_t)needed;
    }
    int fd = memfd_create("instantwm-dl-shm", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)pool_bytes) != 0) { close(fd); return NULL; }
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, pool_bytes);
    if (pool == NULL) { close(fd); return NULL; }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, offset, w, h, stride, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

/* --- layer-shell tests ---------------------------------------------------- */

typedef struct DlLayerCfg {
    int configured, closed;
    uint32_t serial, w, h;
} DlLayerCfg;

static void dl_layer_configure(void *data, struct wl_proxy *p, uint32_t serial,
                               uint32_t w, uint32_t h) {
    DlLayerCfg *cfg = data;
    cfg->serial = serial;
    cfg->w = w;
    cfg->h = h;
    cfg->configured = 1;
    wl_proxy_marshal_flags(p, DL_LAYER_ACK, NULL, wl_proxy_get_version(p),
                           0, serial);
}
static void dl_layer_closed(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlLayerCfg *)data)->closed = 1;
}
static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, struct wl_proxy *);
} dl_layer_listener = { dl_layer_configure, dl_layer_closed };

static WmwlSurface *dl_newest_layer(WmwlHost *h) {
    WmwlSurface *s, *found = NULL;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role == WM_ROLE_LAYER && s->layer_surface != NULL) found = s;
    }
    return found;
}

static int dl_layer_error_case(WmwlHost *h, int mode, uint32_t layer,
                               uint32_t want) {
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    int ok = 0;
    if (c.compositor == NULL || c.layer_shell == NULL || c.output == NULL) goto out;
    struct wl_surface *surf = wl_compositor_create_surface(c.compositor);
    if (surf == NULL) goto out;
    if (mode == 2) {
        struct wl_buffer *prebuf = dl_shm_buffer(
            &c, 8, 8, 32, WL_SHM_FORMAT_ARGB8888, 0, 0);
        if (prebuf == NULL) goto out;
        wl_surface_attach(surf, prebuf, 0, 0);
        if (!dl_pump(&c, 4)) goto out;
        wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                               &zwlr_layer_surface_v1_interface,
                               wl_proxy_get_version(c.layer_shell), 0, NULL,
                               surf, c.output, 0u, "dl-constructed");
    } else {
        wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                               &zwlr_layer_surface_v1_interface,
                               wl_proxy_get_version(c.layer_shell), 0, NULL,
                               surf, c.output, layer, "dl-layer");
        if (mode == 1) {
            /* Surface already has the layer role. */
            wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                                   &zwlr_layer_surface_v1_interface,
                                   wl_proxy_get_version(c.layer_shell), 0, NULL,
                                   surf, c.output, 0u, "dl-layer-role");
        }
    }
    ok = dl_expect_error(&c, &zwlr_layer_shell_v1_interface, want);
out:
    dl_close(&c);
    return ok;
}

int32_t wmwl_test_desktop_layers_shell(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    struct wl_buffer *buf = NULL;
    struct wl_surface *surf = NULL;
    struct wl_proxy *ls = NULL;
    if (c.compositor == NULL || c.shm == NULL || c.output == NULL ||
        c.layer_shell == NULL) goto out;
    surf = wl_compositor_create_surface(c.compositor);
    if (surf == NULL) goto out;
    DlLayerCfg cfg;
    memset(&cfg, 0, sizeof cfg);
    ls = wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                                &zwlr_layer_surface_v1_interface,
                                wl_proxy_get_version(c.layer_shell), 0, NULL,
                                surf, c.output, 1u, "dl-test");
    if (ls == NULL) goto out;
    wl_proxy_add_listener(ls, (void (**)(void))&dl_layer_listener, &cfg);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_SIZE, NULL, wl_proxy_get_version(ls),
                           0, 64u, 32u);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_ANCHOR, NULL, wl_proxy_get_version(ls),
                           0, 1u | 4u);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_EXCLUSIVE, NULL,
                           wl_proxy_get_version(ls), 0, 0);
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_KEYBOARD, NULL,
                           wl_proxy_get_version(ls), 0, 0u);
    wl_surface_commit(surf);
    if (!dl_pump(&c, 8) || !cfg.configured) goto out;
    buf = dl_shm_buffer(&c, 64, 32, 256, WL_SHM_FORMAT_ARGB8888, 0, 0);
    if (buf == NULL) goto out;
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage(surf, 0, 0, 64, 32);
    wl_surface_commit(surf);
    if (!dl_pump(&c, 8)) goto out;
    WmwlSurface *s = dl_newest_layer(h);
    if (s == NULL || s->layer != 1 || s->layer_mapped == 0) goto out;
    if (wl_list_empty(&h->layers[1])) goto out;
    /* Invalid layer request is ignored and must not touch pending state. */
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls),
                           0, 9u);
    if (!dl_pump(&c, 4)) goto out;
    wl_surface_commit(surf);
    if (!dl_pump(&c, 6)) goto out;
    if (s->layer != 1 || wl_list_empty(&h->layers[1]) ||
        !wl_list_empty(&h->layers[3])) goto out;
    /* Same-layer set_layer is consumed without moving. */
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls),
                           0, 1u);
    if (!dl_pump(&c, 4)) goto out;
    wl_surface_commit(surf);
    if (!dl_pump(&c, 6)) goto out;
    if (s->layer != 1 || wl_list_empty(&h->layers[1])) goto out;
    /* Valid pending layer applies only on wl_surface.commit. */
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls),
                           0, 3u);
    if (!dl_pump(&c, 4)) goto out;
    if (s->layer != 1 || wl_list_empty(&h->layers[1]) ||
        !wl_list_empty(&h->layers[3])) goto out;
    wl_surface_commit(surf);
    if (!dl_pump(&c, 6)) goto out;
    if (s->layer != 3 || !wl_list_empty(&h->layers[1]) ||
        wl_list_empty(&h->layers[3])) goto out;
    /* Pending layer is cleared when the layer surface is destroyed. */
    wl_proxy_marshal_flags(ls, DL_LAYER_SET_LAYER, NULL, wl_proxy_get_version(ls),
                           0, 0u);
    if (!dl_pump(&c, 4)) goto out;
    if (s->layer != 3) goto out;
    wl_proxy_marshal_flags(ls, DL_LAYER_DESTROY, NULL, wl_proxy_get_version(ls),
                           WL_MARSHAL_FLAG_DESTROY);
    ls = NULL;
    if (!dl_pump(&c, 6)) goto out;
    if (s->role != WM_ROLE_NONE || s->layer_surface != NULL ||
        s->layer_mapped != 0 || !wl_list_empty(&h->layers[0]) ||
        !wl_list_empty(&h->layers[1]) || !wl_list_empty(&h->layers[3])) goto out;
    rc = 1;
out:
    if (surf != NULL) wl_surface_destroy(surf);
    if (buf != NULL) wl_buffer_destroy(buf);
    dl_close(&c);
    if (rc != 1) return 0;
    if (!dl_layer_error_case(h, 0, 4u, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER)) return 0;
    if (!dl_layer_error_case(h, 1, 0u, ZWLR_LAYER_SHELL_V1_ERROR_ROLE)) return 0;
    if (!dl_layer_error_case(h, 2, 0u, ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED)) return 0;
    return 1;
}

/* --- session-lock tests --------------------------------------------------- */

typedef struct DlLock {
    int locked, finished;
} DlLock;

static void dl_lock_locked(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlLock *)data)->locked = 1;
}
static void dl_lock_finished(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlLock *)data)->finished = 1;
}
static const struct {
    void (*locked)(void *, struct wl_proxy *);
    void (*finished)(void *, struct wl_proxy *);
} dl_lock_listener = { dl_lock_locked, dl_lock_finished };

typedef struct DlLockSurface {
    int configured;
    uint32_t serial, w, h;
} DlLockSurface;

static void dl_lock_surface_configure(void *data, struct wl_proxy *p,
                                      uint32_t serial, uint32_t w, uint32_t h) {
    DlLockSurface *ls = data;
    ls->serial = serial;
    ls->w = w;
    ls->h = h;
    ls->configured = 1;
    wl_proxy_marshal_flags(p, DL_LOCK_SURFACE_ACK, NULL,
                           wl_proxy_get_version(p), 0, serial);
}
static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
} dl_lock_surface_listener = { dl_lock_surface_configure };

static int dl_lock_error_case(WmwlHost *h, int duplicate,
                              const struct wl_interface *want_iface,
                              uint32_t want_code) {
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    int ok = 0;
    struct wl_surface *s1 = NULL, *s2 = NULL;
    if (c.lock_manager == NULL || c.compositor == NULL || c.output == NULL)
        goto out;
    if (!duplicate) {
        if (c.layer_shell == NULL) goto out;
        s1 = wl_compositor_create_surface(c.compositor);
        if (s1 == NULL) goto out;
        wl_proxy_marshal_flags(c.layer_shell, DL_LAYER_GET_SURFACE,
                               &zwlr_layer_surface_v1_interface,
                               wl_proxy_get_version(c.layer_shell), 0, NULL,
                               s1, c.output, 1u, "dl-role");
        if (!dl_pump(&c, 4)) goto out;
    }
    struct wl_proxy *lk = wl_proxy_marshal_flags(
        c.lock_manager, DL_LOCK_MANAGER_LOCK, &ext_session_lock_v1_interface,
        wl_proxy_get_version(c.lock_manager), 0, NULL);
    if (lk == NULL) goto out;
    DlLock lock;
    memset(&lock, 0, sizeof lock);
    wl_proxy_add_listener(lk, (void (**)(void))&dl_lock_listener, &lock);
    if (!dl_pump(&c, 6) || !lock.locked) goto out;
    if (duplicate) {
        s1 = wl_compositor_create_surface(c.compositor);
        s2 = wl_compositor_create_surface(c.compositor);
        if (s1 == NULL || s2 == NULL) goto out;
        struct wl_proxy *ls1 = wl_proxy_marshal_flags(
            lk, DL_LOCK_GET_SURFACE, &ext_session_lock_surface_v1_interface,
            wl_proxy_get_version(lk), 0, NULL, s1, c.output);
        if (ls1 == NULL) goto out;
        if (!dl_pump(&c, 6)) goto out;
        wl_proxy_marshal_flags(lk, DL_LOCK_GET_SURFACE,
                               &ext_session_lock_surface_v1_interface,
                               wl_proxy_get_version(lk), 0, NULL, s2, c.output);
    } else {
        wl_proxy_marshal_flags(lk, DL_LOCK_GET_SURFACE,
                               &ext_session_lock_surface_v1_interface,
                               wl_proxy_get_version(lk), 0, NULL, s1, c.output);
    }
    ok = dl_expect_error(&c, want_iface, want_code);
out:
    dl_close(&c);
    return ok;
}

int32_t wmwl_test_desktop_layers_lock(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DlClient a, b;
    memset(&b, 0, sizeof b);
    if (!dl_open(h, &a)) return 0;
    struct wl_surface *s1 = NULL, *s2 = NULL;
    struct wl_proxy *lka = NULL, *lk_b = NULL, *lsa = NULL, *lsb = NULL;
    if (a.lock_manager == NULL || a.compositor == NULL || a.output == NULL)
        goto out_a;
    if (wmwl_session_locked(handle) != 0) goto out_a;
    DlLock locka;
    memset(&locka, 0, sizeof locka);
    lka = wl_proxy_marshal_flags(
        a.lock_manager, DL_LOCK_MANAGER_LOCK, &ext_session_lock_v1_interface,
        wl_proxy_get_version(a.lock_manager), 0, NULL);
    if (lka == NULL) goto out_a;
    wl_proxy_add_listener(lka, (void (**)(void))&dl_lock_listener, &locka);
    if (!dl_pump(&a, 8) || !locka.locked || locka.finished ||
        wmwl_session_locked(handle) != 1 || h->lock_focus != NULL) goto out_a;
    /* A second client's lock is refused with finished and does not disturb A. */
    if (!dl_open(h, &b)) goto out_a;
    if (b.lock_manager == NULL || b.compositor == NULL || b.output == NULL)
        goto out_a;
    DlLock lockb;
    memset(&lockb, 0, sizeof lockb);
    lk_b = wl_proxy_marshal_flags(
        b.lock_manager, DL_LOCK_MANAGER_LOCK, &ext_session_lock_v1_interface,
        wl_proxy_get_version(b.lock_manager), 0, NULL);
    if (lk_b == NULL) goto out_a;
    wl_proxy_add_listener(lk_b, (void (**)(void))&dl_lock_listener, &lockb);
    if (!dl_pump(&b, 8) || !lockb.finished || lockb.locked ||
        wmwl_session_locked(handle) != 1) goto out_a;
    struct wl_surface *bsurf = wl_compositor_create_surface(b.compositor);
    if (bsurf == NULL) goto out_a;
    wl_proxy_marshal_flags(lk_b, DL_LOCK_GET_SURFACE,
                           &ext_session_lock_surface_v1_interface,
                           wl_proxy_get_version(lk_b), 0, NULL, bsurf, b.output);
    if (!dl_expect_error(&b, &ext_session_lock_v1_interface,
                         EXT_SESSION_LOCK_V1_ERROR_INVALID_UNLOCK)) goto out_a;
    dl_close(&b);
    memset(&b, 0, sizeof b);
    if (wmwl_session_locked(handle) != 1) goto out_a;
    /* Add the lock surface, check configure/focus/keyboard target. */
    s1 = wl_compositor_create_surface(a.compositor);
    if (s1 == NULL) goto out_a;
    DlLockSurface lsa_cfg;
    memset(&lsa_cfg, 0, sizeof lsa_cfg);
    lsa = wl_proxy_marshal_flags(lka, DL_LOCK_GET_SURFACE,
                                 &ext_session_lock_surface_v1_interface,
                                 wl_proxy_get_version(lka), 0, NULL, s1, a.output);
    if (lsa == NULL) goto out_a;
    wl_proxy_add_listener(lsa, (void (**)(void))&dl_lock_surface_listener, &lsa_cfg);
    if (!dl_pump(&a, 8) || !lsa_cfg.configured ||
        lsa_cfg.w != (uint32_t)h->width || lsa_cfg.h != (uint32_t)h->height)
        goto out_a;
    if (h->session_lock == NULL || wl_list_empty(&h->session_lock->surfaces))
        goto out_a;
    WmwlLockSurface *hls = wl_container_of(
        h->session_lock->surfaces.next, hls, link);
    if (!hls->configured) goto out_a;
    if (h->lock_focus == NULL || h->lock_focus->role != WM_ROLE_LOCK) goto out_a;
    WmwlSurface *lock_surface1 = hls->surface;
    if (lock_surface1 == NULL) goto out_a;
    if (wmwl_focus(handle, 12345u) != 0) goto out_a;
    /* Removing the lock-surface resource frees the slot and clears focus. */
    wl_proxy_marshal_flags(lsa, DL_LOCK_SURFACE_DESTROY, NULL,
                           wl_proxy_get_version(lsa), WL_MARSHAL_FLAG_DESTROY);
    lsa = NULL;
    if (!dl_pump(&a, 8) || h->lock_focus != NULL ||
        wmwl_session_locked(handle) != 1 ||
        lock_surface1->role != WM_ROLE_NONE) goto out_a;
    /* Reusing the same wl_surface reacquires the lock-surface role. */
    DlLockSurface lsa_cfg2;
    memset(&lsa_cfg2, 0, sizeof lsa_cfg2);
    lsa = wl_proxy_marshal_flags(lka, DL_LOCK_GET_SURFACE,
                                 &ext_session_lock_surface_v1_interface,
                                 wl_proxy_get_version(lka), 0, NULL, s1, a.output);
    if (lsa == NULL) goto out_a;
    wl_proxy_add_listener(lsa, (void (**)(void))&dl_lock_surface_listener, &lsa_cfg2);
    if (!dl_pump(&a, 8) || !lsa_cfg2.configured ||
        h->lock_focus == NULL || h->lock_focus->role != WM_ROLE_LOCK) goto out_a;
    /* Destroying the wl_surface first clears focus but keeps the slot until
     * the stale lock-surface resource is destroyed. */
    wl_surface_destroy(s1);
    s1 = NULL;
    if (!dl_pump(&a, 8) || h->lock_focus != NULL ||
        wmwl_session_locked(handle) != 1) goto out_a;
    wl_proxy_marshal_flags(lsa, DL_LOCK_SURFACE_DESTROY, NULL,
                           wl_proxy_get_version(lsa), WL_MARSHAL_FLAG_DESTROY);
    lsa = NULL;
    if (!dl_pump(&a, 8) || h->lock_focus != NULL ||
        wmwl_session_locked(handle) != 1) goto out_a;
    /* A fresh surface fills the freed slot again. */
    s2 = wl_compositor_create_surface(a.compositor);
    if (s2 == NULL) goto out_a;
    DlLockSurface lsa_cfg3;
    memset(&lsa_cfg3, 0, sizeof lsa_cfg3);
    struct wl_proxy *lsa3 = wl_proxy_marshal_flags(
        lka, DL_LOCK_GET_SURFACE, &ext_session_lock_surface_v1_interface,
        wl_proxy_get_version(lka), 0, NULL, s2, a.output);
    if (lsa3 == NULL) goto out_a;
    wl_proxy_add_listener(lsa3, (void (**)(void))&dl_lock_surface_listener, &lsa_cfg3);
    if (!dl_pump(&a, 8) || !lsa_cfg3.configured ||
        h->lock_focus == NULL || h->lock_focus->role != WM_ROLE_LOCK) goto out_a;
    /* Unlock tears down the lock surface and releases the session. */
    wl_proxy_marshal_flags(lka, DL_LOCK_UNLOCK, NULL, wl_proxy_get_version(lka),
                           WL_MARSHAL_FLAG_DESTROY);
    lka = NULL;
    if (!dl_pump(&a, 8) || wmwl_session_locked(handle) != 0 ||
        h->session_lock != NULL || h->lock_focus != NULL) goto out_a;
    rc = 1;
out_a:
    if (s1 != NULL) wl_surface_destroy(s1);
    if (s2 != NULL) wl_surface_destroy(s2);
    if (b.alive) dl_close(&b);
    dl_close(&a);
    if (rc != 1) return 0;
    /* Duplicate output raises DUPLICATE_OUTPUT and disconnect tears down. */
    if (!dl_lock_error_case(h, 1, &ext_session_lock_v1_interface,
                            EXT_SESSION_LOCK_V1_ERROR_DUPLICATE_OUTPUT))
        return 0;
    if (wmwl_session_locked(handle) != 0 || h->session_lock != NULL ||
        h->lock_focus != NULL) return 0;
    if (!dl_lock_error_case(h, 0, &ext_session_lock_v1_interface,
                            EXT_SESSION_LOCK_V1_ERROR_ROLE))
        return 0;
    if (wmwl_session_locked(handle) != 0 || h->session_lock != NULL ||
        h->lock_focus != NULL) return 0;
    return 1;
}

/* --- idle inhibit/notify tests ------------------------------------------- */

typedef struct DlIdle {
    int idled, resumed;
} DlIdle;

static void dl_idle_idled(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlIdle *)data)->idled++;
}
static void dl_idle_resumed(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlIdle *)data)->resumed++;
}
static const struct {
    void (*idled)(void *, struct wl_proxy *);
    void (*resumed)(void *, struct wl_proxy *);
} dl_idle_listener = { dl_idle_idled, dl_idle_resumed };

int32_t wmwl_test_desktop_layers_idle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    struct wl_surface *s1 = NULL, *s2 = NULL;
    struct wl_proxy *inhibitor = NULL, *notif = NULL;
    if (c.compositor == NULL || c.seat == NULL || c.idle_inhibit == NULL ||
        c.idle_notifier == NULL) goto out;
    s1 = wl_compositor_create_surface(c.compositor);
    if (s1 == NULL) goto out;
    inhibitor = wl_proxy_marshal_flags(
        c.idle_inhibit, DL_IDLE_INHIBIT_CREATE, &zwp_idle_inhibitor_v1_interface,
        wl_proxy_get_version(c.idle_inhibit), 0, NULL, s1);
    if (inhibitor == NULL) goto out;
    DlIdle idle;
    memset(&idle, 0, sizeof idle);
    notif = wl_proxy_marshal_flags(
        c.idle_notifier, DL_IDLE_NOTIFIER_GET, &ext_idle_notification_v1_interface,
        wl_proxy_get_version(c.idle_notifier), 0, NULL, 25u, c.seat);
    if (notif == NULL) goto out;
    wl_proxy_add_listener(notif, (void (**)(void))&dl_idle_listener, &idle);
    if (!dl_pump(&c, 4) || wmwl_idle_inhibited(handle) != 1) goto out;
    /* Inhibited: timeout must not send idled. */
    if (!dl_pump_wait(&c, 70)) goto out;
    if (idle.idled != 0) goto out;
    /* Destroying the inhibitor surface stops counting even though the
     * inhibitor resource is still alive; timeout then delivers idled. */
    wl_surface_destroy(s1);
    s1 = NULL;
    if (!dl_pump(&c, 6) || wmwl_idle_inhibited(handle) != 0) goto out;
    if (!dl_pump_wait(&c, 80) || idle.idled < 1) goto out;
    /* Input activity resumes the idled notification. */
    (void)wmwl_test_inject_key(handle, 30u, 1);
    (void)wmwl_test_inject_key(handle, 30u, 0);
    if (!dl_pump_wait(&c, 50) || idle.resumed < 1) goto out;
    /* A fresh surface inhibitor suppresses notifications; destroying the
     * notifier while suppressed is a clean disable. */
    s2 = wl_compositor_create_surface(c.compositor);
    if (s2 == NULL) goto out;
    struct wl_proxy *inhibitor2 = wl_proxy_marshal_flags(
        c.idle_inhibit, DL_IDLE_INHIBIT_CREATE, &zwp_idle_inhibitor_v1_interface,
        wl_proxy_get_version(c.idle_inhibit), 0, NULL, s2);
    if (inhibitor2 == NULL) goto out;
    if (!dl_pump(&c, 4) || wmwl_idle_inhibited(handle) != 1) goto out;
    int idled_before = idle.idled;
    if (!dl_pump_wait(&c, 70) || idle.idled != idled_before) goto out;
    wl_proxy_marshal_flags(notif, DL_IDLE_NOTIFICATION_DESTROY, NULL,
                           wl_proxy_get_version(notif), WL_MARSHAL_FLAG_DESTROY);
    notif = NULL;
    wl_proxy_marshal_flags(inhibitor2, DL_IDLE_INHIBIT_DESTROY, NULL,
                           wl_proxy_get_version(inhibitor2), WL_MARSHAL_FLAG_DESTROY);
    if (!dl_pump(&c, 6) || wmwl_idle_inhibited(handle) != 0) goto out;
    if (!dl_pump_wait(&c, 40)) goto out;
    rc = 1;
out:
    if (notif != NULL)
        wl_proxy_marshal_flags(notif, DL_IDLE_NOTIFICATION_DESTROY, NULL,
                               wl_proxy_get_version(notif), WL_MARSHAL_FLAG_DESTROY);
    if (inhibitor != NULL)
        wl_proxy_marshal_flags(inhibitor, DL_IDLE_INHIBIT_DESTROY, NULL,
                               wl_proxy_get_version(inhibitor), WL_MARSHAL_FLAG_DESTROY);
    if (s1 != NULL) wl_surface_destroy(s1);
    if (s2 != NULL) wl_surface_destroy(s2);
    dl_close(&c);
    return rc == 1 ? 1 : 0;
}

/* --- screencopy tests ----------------------------------------------------- */

typedef struct DlFrame {
    DlClient *client;
    uint32_t format, w, h, stride, flags;
    int have_buffer, have_flags, buffer_done, ready, failed;
} DlFrame;

static void dl_frame_buffer(void *data, struct wl_proxy *p, uint32_t format,
                            uint32_t w, uint32_t h, uint32_t stride) {
    (void)p;
    DlFrame *f = data;
    f->format = format;
    f->w = w;
    f->h = h;
    f->stride = stride;
    f->have_buffer = 1;
}
static void dl_frame_flags(void *data, struct wl_proxy *p, uint32_t flags) {
    (void)p;
    DlFrame *f = data;
    f->flags = flags;
    f->have_flags = 1;
}
static void dl_frame_ready(void *data, struct wl_proxy *p, uint32_t hi,
                           uint32_t lo, uint32_t nsec) {
    (void)p; (void)hi; (void)lo; (void)nsec;
    ((DlFrame *)data)->ready = 1;
}
static void dl_frame_failed(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlFrame *)data)->failed = 1;
}
static void dl_frame_damage(void *data, struct wl_proxy *p, uint32_t x,
                            uint32_t y, uint32_t w, uint32_t h) {
    (void)data; (void)p; (void)x; (void)y; (void)w; (void)h;
}
static void dl_frame_dmabuf(void *data, struct wl_proxy *p, uint32_t format,
                            uint32_t plane) {
    (void)data; (void)p; (void)format; (void)plane;
}
static void dl_frame_buffer_done(void *data, struct wl_proxy *p) {
    (void)p;
    ((DlFrame *)data)->buffer_done = 1;
}
static const struct {
    void (*buffer)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*flags)(void *, struct wl_proxy *, uint32_t);
    void (*ready)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*failed)(void *, struct wl_proxy *);
    void (*damage)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*linux_dmabuf)(void *, struct wl_proxy *, uint32_t, uint32_t);
    void (*buffer_done)(void *, struct wl_proxy *);
} dl_frame_listener = {
    dl_frame_buffer, dl_frame_flags, dl_frame_ready, dl_frame_failed,
    dl_frame_damage, dl_frame_dmabuf, dl_frame_buffer_done,
};

static struct wl_proxy *dl_screencopy_frame(DlClient *c, int region,
                                            int32_t x, int32_t y, int32_t w,
                                            int32_t h, DlFrame *fr) {
    memset(fr, 0, sizeof *fr);
    fr->client = c;
    struct wl_proxy *frame;
    if (region) {
        frame = wl_proxy_marshal_flags(
            c->screencopy, DL_SCREENCOPY_CAPTURE_REGION,
            &zwlr_screencopy_frame_v1_interface,
            wl_proxy_get_version(c->screencopy), 0, NULL, 0, c->output,
            x, y, w, h);
    } else {
        frame = wl_proxy_marshal_flags(
            c->screencopy, DL_SCREENCOPY_CAPTURE_OUTPUT,
            &zwlr_screencopy_frame_v1_interface,
            wl_proxy_get_version(c->screencopy), 0, NULL, 0, c->output);
    }
    if (frame != NULL)
        wl_proxy_add_listener(frame, (void (**)(void))&dl_frame_listener, fr);
    return frame;
}

int32_t wmwl_test_desktop_layers_screencopy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int32_t rc = 0;
    DlClient c;
    if (!dl_open(h, &c)) return 0;
    struct wl_buffer *buf_mismatch = NULL, *buf_stride = NULL;
    if (c.screencopy == NULL || c.output == NULL || c.shm == NULL ||
        c.compositor == NULL) goto out;
    const int32_t W = h->width, H = h->height;
    DlFrame fr;
    struct wl_proxy *frame = NULL;
    /* capture_output reports the full clamped output and ARGB8888 stride. */
    frame = dl_screencopy_frame(&c, 0, 0, 0, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    if (!fr.have_buffer || !fr.have_flags || !fr.buffer_done ||
        fr.format != 0u || fr.w != (uint32_t)W || fr.h != (uint32_t)H ||
        fr.stride != (uint32_t)(W * 4) || fr.flags != 0u) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* Negative origin and zero size clamp to the whole output. */
    frame = dl_screencopy_frame(&c, 1, -10, -5, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    if (!fr.have_buffer || fr.w != (uint32_t)W || fr.h != (uint32_t)H) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* Region scales/clips to the output edges (scale 1 in headless). */
    frame = dl_screencopy_frame(&c, 1, 10, 20, 100, 50, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    if (!fr.have_buffer || fr.w != 100u || fr.h != 50u || fr.stride != 400u)
        goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    frame = dl_screencopy_frame(&c, 1, W - 20, H - 20, 100, 100, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    if (!fr.have_buffer || fr.w != 20u || fr.h != 20u || fr.stride != 80u)
        goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* A mismatched buffer is rejected with failed, not a protocol error. */
    frame = dl_screencopy_frame(&c, 0, 0, 0, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    buf_mismatch = dl_shm_buffer(&c, 16, 16, 64, WL_SHM_FORMAT_ARGB8888, 0, 0);
    if (buf_mismatch == NULL) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_COPY, NULL,
                           wl_proxy_get_version(frame), 0, buf_mismatch);
    if (!dl_pump(&c, 6) || !fr.failed || fr.ready) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* Wrong stride is also rejected with failed. */
    frame = dl_screencopy_frame(&c, 0, 0, 0, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    buf_stride = dl_shm_buffer(&c, W, H, W * 4 + 4, WL_SHM_FORMAT_ARGB8888, 0, 0);
    if (buf_stride == NULL) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_COPY, NULL,
                           wl_proxy_get_version(frame), 0, buf_stride);
    if (!dl_pump(&c, 6) || !fr.failed || fr.ready) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_DESTROY, NULL,
                           wl_proxy_get_version(frame), WL_MARSHAL_FLAG_DESTROY);
    frame = NULL;
    /* A second copy on the same frame raises already_used. */
    frame = dl_screencopy_frame(&c, 0, 0, 0, 0, 0, &fr);
    if (frame == NULL || !dl_pump(&c, 6)) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_COPY, NULL,
                           wl_proxy_get_version(frame), 0, buf_mismatch);
    if (!dl_pump(&c, 6) || !fr.failed) goto out;
    wl_proxy_marshal_flags(frame, DL_SCREENCOPY_FRAME_COPY, NULL,
                           wl_proxy_get_version(frame), 0, buf_mismatch);
    if (!dl_expect_error(&c, &zwlr_screencopy_frame_v1_interface,
                         ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED)) goto out;
    frame = NULL;
    rc = 1;
out:
    if (buf_mismatch != NULL) wl_buffer_destroy(buf_mismatch);
    if (buf_stride != NULL) wl_buffer_destroy(buf_stride);
    dl_close(&c);
    if (rc != 1) return 0;
    for (int i = 0; i < 8; i++) {
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
    }
    if (!wl_list_empty(&h->copy_frames)) return 0;
    /* Empty/out-of-range region raises an invalid_object protocol error. */
    DlClient d;
    if (!dl_open(h, &d)) return 0;
    int ok = 0;
    if (d.screencopy != NULL && d.output != NULL) {
        wl_proxy_marshal_flags(
            d.screencopy, DL_SCREENCOPY_CAPTURE_REGION,
            &zwlr_screencopy_frame_v1_interface,
            wl_proxy_get_version(d.screencopy), 0, NULL, 0, d.output,
            W + 50, H + 50, 10, 10);
        ok = dl_expect_error(&d, &zwlr_screencopy_manager_v1_interface,
                             WL_DISPLAY_ERROR_INVALID_OBJECT);
    }
    dl_close(&d);
    return ok ? 1 : 0;
}
