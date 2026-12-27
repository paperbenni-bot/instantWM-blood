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
