/*
 * wayland_desktop_ext.c - protocol surface around surfaces and outputs:
 * presentation-time, viewporter, single-pixel-buffer, alpha-modifier,
 * content-type, fifo, commit-timing, tearing-control, xdg-output, xdg-dialog,
 * xdg-foreign (v1/v2) and xdg-toplevel-drag.
 *
 * Most of these are double-buffered surface state: the requests stage into
 * the surface, wl_surface.commit latches it (surface_ext_commit), and the
 * renderer reads the latched values. fifo/commit-timing delay a commit's
 * buffer until the refresh/timestamp constraint is satisfied; presentation
 * feedback is answered at the next present (or discarded by a newer commit).
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "presentation-time-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "single-pixel-buffer-v1-server-protocol.h"
#include "alpha-modifier-v1-server-protocol.h"
#include "content-type-v1-server-protocol.h"
#include "fifo-v1-server-protocol.h"
#include "commit-timing-v1-server-protocol.h"
#include "tearing-control-v1-server-protocol.h"
#include "xdg-output-unstable-v1-server-protocol.h"
#include "xdg-dialog-v1-server-protocol.h"
#include "xdg-foreign-unstable-v1-server-protocol.h"
#include "xdg-foreign-unstable-v2-server-protocol.h"
#include "xdg-toplevel-drag-v1-server-protocol.h"

/* Viewport/timestamp validation policy is shared with backend/desktop_ext.blood. */
#define VIEWPORT_BAD_SIZE 1u
#define VIEWPORT_OUT_OF_BUFFER 2u

extern uint32_t wmwl_viewport_commit_check(uint32_t src_set, uint32_t dst_set,
    double sx, double sy, double sw, double sh, uint32_t buffer_present,
    int32_t bw, int32_t bh, uint32_t swaps, int32_t scale);

/* Toplevel-drag, xdg-foreign, surface-extension, tearing and presentation
 * transitions live in backend/desktop_ext_lifecycle.blood. The host keeps
 * live wl_resources/lists/strings, buffers, timers and GL state. */
#define DRAG_EV_ATTACH 1u
#define DRAG_EV_STARTED 2u
#define DRAG_EV_ENDED 3u
#define DRAG_EV_SURFACE_UNMAPPED 4u
#define DRAG_EV_SOURCE_GONE 5u
#define DRAG_EV_DESTROY 6u
#define DRAG_EV_SYNC 7u
#define DRAG_EV_ACK 8u
#define DRAG_EV_RESOURCE_DESTROY 9u
#define DRAG_ACT_NONE 0u
#define DRAG_ACT_ERR_ATTACHED 1u
#define DRAG_ACT_ERR_ONGOING 2u
#define DRAG_ACT_ATTACHED 4u
#define DRAG_ACT_CLEARED 8u
#define DRAG_ACT_CANCEL 16u
#define DRAG_ACT_DROP 32u
#define DRAG_ACT_NOTIFY 64u
#define DRAG_ACT_MOVE 128u
#define DRAG_ACT_ACK_FOUND 256u
#define DRAG_ACT_DESTROY 512u
#define DRAG_ACT_UNRESERVE 1024u

typedef struct ToplevelDragState {
    uint32_t started, ended, wm_notified, wm_acked, wm_ack, wm_finished;
    uint32_t attached, source_live;
    int32_t offset_x, offset_y;
    uint32_t pad, pad2;
} ToplevelDragState;
_Static_assert(sizeof(ToplevelDragState) == 48, "ToplevelDragState layout");

typedef struct ToplevelDragPosition {
    int32_t x, y;
} ToplevelDragPosition;
_Static_assert(sizeof(ToplevelDragPosition) == 8, "ToplevelDragPosition layout");

#define FOREIGN_EXPORT_EV_DESTROY 1u
#define FOREIGN_EXPORT_EV_SURFACE_GONE 2u
#define FOREIGN_EXPORT_ACT_NONE 0u
#define FOREIGN_EXPORT_ACT_REVOKE 1u
#define FOREIGN_EXPORT_ACT_NOTIFY_IMPORTS 2u
#define FOREIGN_EXPORT_LIVE 0u
#define FOREIGN_EXPORT_REVOKED 1u

typedef struct ForeignExportState {
    uint32_t phase, surface_id;
} ForeignExportState;
_Static_assert(sizeof(ForeignExportState) == 8, "ForeignExportState layout");

#define FOREIGN_IMPORT_INERT 0u
#define FOREIGN_IMPORT_ACTIVE 1u
#define FOREIGN_IMPORT_DESTROYED 2u
#define FOREIGN_IMPORT_EV_CLIENT_DESTROY 1u
#define FOREIGN_IMPORT_EV_SOURCE_INVALIDATED 2u
#define FOREIGN_IMPORT_EV_SET_PARENT 3u
#define FOREIGN_IMPORT_ACT_NONE 0u
#define FOREIGN_IMPORT_ACT_ERROR_INVALID_SURFACE 1u
#define FOREIGN_IMPORT_ACT_SEND_DESTROYED 2u
#define FOREIGN_IMPORT_ACT_SET_PARENT 4u

typedef struct ForeignImportState {
    uint32_t phase, version, parent_id, pad;
} ForeignImportState;
_Static_assert(sizeof(ForeignImportState) == 16, "ForeignImportState layout");

#define EXT_REQ_ALPHA 1u
#define EXT_REQ_CONTENT 2u
#define EXT_REQ_FIFO_SET 3u
#define EXT_REQ_FIFO_WAIT 4u
#define EXT_ACT_NONE 0u
#define EXT_ACT_MARK_DIRTY 1u
#define EXT_ACT_ARM_TIMER 2u
#define EXT_ACT_RELEASE_PENDING 4u
#define EXT_ACT_KEEP_HELD 8u
#define EXT_TS_ACCEPT 1u
#define EXT_TS_INVALID 2u
#define EXT_TS_EXISTS 4u

typedef struct SurfaceExtState {
    uint64_t pending_deadline;
    uint64_t commit_time_ns;
    uint32_t alpha_modifier;
    uint32_t alpha_pending_value;
    uint32_t alpha_pending;
    uint32_t content_type;
    uint32_t content_type_pending_value;
    uint32_t content_type_pending;
    uint32_t fifo_set_pending;
    uint32_t fifo_wait_pending;
    uint32_t fifo_barrier;
    uint32_t timestamp_pending;
    uint32_t commit_waits;
    uint32_t commit_timed;
} SurfaceExtState;
_Static_assert(sizeof(SurfaceExtState) == 64, "SurfaceExtState layout");

extern void wmwl_toplevel_drag_init(ToplevelDragState *state);
extern uint32_t wmwl_toplevel_drag_step(ToplevelDragState *state, uint32_t event,
    int32_t arg_a, int32_t arg_b, int32_t arg_c);
extern uint32_t wmwl_toplevel_drag_source_valid(uint32_t source_present,
    uint32_t resource_live, uint32_t primary, uint32_t kind_wl, uint32_t reserved,
    uint32_t is_selection, uint32_t is_primary, uint32_t active_match);
extern void wmwl_toplevel_drag_target_position(int32_t offset_x, int32_t offset_y,
    int32_t pointer_x, int32_t pointer_y, ToplevelDragPosition *out);
extern uint32_t wmwl_toplevel_drag_excluded(ToplevelDragState *state, uint32_t active);

extern void wmwl_foreign_export_init(ForeignExportState *state, uint32_t surface_id);
extern uint32_t wmwl_foreign_export_step(ForeignExportState *state, uint32_t event);
extern uint32_t wmwl_foreign_import_create(ForeignImportState *state, uint32_t version,
    uint32_t parent_id);
extern uint32_t wmwl_foreign_import_step(ForeignImportState *state, uint32_t event,
    uint32_t dest_valid);

extern void wmwl_surface_ext_request_step(SurfaceExtState *state, uint32_t event,
    uint32_t value);
extern uint32_t wmwl_surface_ext_timestamp_step(SurfaceExtState *state, uint32_t sec_hi,
    uint32_t sec_lo, uint32_t tv_nsec);
extern uint32_t wmwl_surface_ext_commit_step(SurfaceExtState *state,
    uint32_t attach_pending, uint32_t attach_same, uint64_t now_ns);
extern uint32_t wmwl_surface_ext_presented_step(SurfaceExtState *state);
extern uint32_t wmwl_surface_ext_timer_step(SurfaceExtState *state, uint64_t now_ns);
extern uint32_t wmwl_tearing_hint_async(uint32_t hint);
extern int32_t wmwl_presentation_gen_next(int32_t gen);
extern int32_t wmwl_presentation_feedback_gen(int32_t commit_gen);
extern uint32_t wmwl_presentation_feedback_discard(int32_t entry_gen, int32_t new_gen);
extern uint32_t wmwl_presentation_feedback_present(int32_t entry_gen, int32_t commit_gen,
    uint32_t ready, uint32_t waits);

static void foreign_surface_gone(WmwlSurface *s);
extern uint32_t wmwl_commit_timestamp_error(uint32_t pending, uint32_t tv_nsec);
extern uint64_t wmwl_commit_timestamp_ns(uint32_t sec_hi, uint32_t sec_lo, uint32_t tv_nsec);
extern uint32_t wmwl_surface_release_pending_plan(uint32_t pending_detach,
    uint32_t has_pending, uint32_t pending_same, uint32_t has_buffer);
#define SURFACE_RELEASE_ACT_DETACH 1u
#define SURFACE_RELEASE_ACT_SAME 2u
#define SURFACE_RELEASE_ACT_APPLY 4u
#define SURFACE_RELEASE_ACT_DROP_OLD 8u

/* ------------------------------------------------------------------------- */
/* Shared double-buffered surface state                                        */
/* ------------------------------------------------------------------------- */

typedef struct WmwlPresentFeedback {
    struct wl_list link;
    struct wl_resource *resource;
    int commit_gen;
} WmwlPresentFeedback;

/* Per-object contexts for extension objects that may outlive their surface.
 * Their handlers check `surface == NULL` and post the protocol's
 * surface-destroyed/no-surface error instead of touching freed memory. */
typedef struct WmwlViewportRes {
    struct wl_resource *resource;
    WmwlSurface *surface;
} WmwlViewportRes;

typedef struct WmwlAlphaSurfaceRes {
    struct wl_resource *resource;
    WmwlSurface *surface;
} WmwlAlphaSurfaceRes;

typedef struct WmwlFifoRes {
    struct wl_resource *resource;
    WmwlSurface *surface;
} WmwlFifoRes;

typedef struct WmwlCommitTimerRes {
    struct wl_resource *resource;
    WmwlSurface *surface;
} WmwlCommitTimerRes;

void surface_ext_surface_gone(WmwlSurface *s) {
    if (s == NULL) return;
    foreign_surface_gone(s);
    if (s->viewport_res != NULL) {
        WmwlViewportRes *v = wl_resource_get_user_data(s->viewport_res);
        if (v != NULL) v->surface = NULL;
        s->viewport_res = NULL;
    }
    if (s->alpha_res != NULL) {
        WmwlAlphaSurfaceRes *a = wl_resource_get_user_data(s->alpha_res);
        if (a != NULL) a->surface = NULL;
        s->alpha_res = NULL;
    }
    if (s->fifo_res != NULL) {
        WmwlFifoRes *f = wl_resource_get_user_data(s->fifo_res);
        if (f != NULL) f->surface = NULL;
        s->fifo_res = NULL;
    }
    if (s->commit_timer_res != NULL) {
        WmwlCommitTimerRes *t = wl_resource_get_user_data(s->commit_timer_res);
        if (t != NULL) t->surface = NULL;
        s->commit_timer_res = NULL;
    }
}

static void surface_ext_state_load(WmwlSurface *s, SurfaceExtState *state) {
    state->pending_deadline = s->pending_deadline;
    state->commit_time_ns = s->commit_time_ns;
    state->alpha_modifier = s->alpha_modifier;
    state->alpha_pending_value = s->alpha_pending_value;
    state->alpha_pending = s->alpha_pending != 0 ? 1u : 0u;
    state->content_type = s->content_type;
    state->content_type_pending_value = s->content_type_pending_value;
    state->content_type_pending = s->content_type_pending != 0 ? 1u : 0u;
    state->fifo_set_pending = s->fifo_set_pending != 0 ? 1u : 0u;
    state->fifo_wait_pending = s->fifo_wait_pending != 0 ? 1u : 0u;
    state->fifo_barrier = s->fifo_barrier != 0 ? 1u : 0u;
    state->timestamp_pending = s->timestamp_pending != 0 ? 1u : 0u;
    state->commit_waits = s->commit_waits;
    state->commit_timed = s->commit_timed != 0 ? 1u : 0u;
}

static void surface_ext_state_store(WmwlSurface *s, const SurfaceExtState *state) {
    s->pending_deadline = state->pending_deadline;
    s->commit_time_ns = state->commit_time_ns;
    s->alpha_modifier = state->alpha_modifier;
    s->alpha_pending_value = state->alpha_pending_value;
    s->alpha_pending = state->alpha_pending != 0u ? 1 : 0;
    s->content_type = state->content_type;
    s->content_type_pending_value = state->content_type_pending_value;
    s->content_type_pending = state->content_type_pending != 0u ? 1 : 0;
    s->fifo_set_pending = state->fifo_set_pending != 0u ? 1 : 0;
    s->fifo_wait_pending = state->fifo_wait_pending != 0u ? 1 : 0;
    s->fifo_barrier = state->fifo_barrier != 0u ? 1 : 0;
    s->timestamp_pending = state->timestamp_pending != 0u ? 1 : 0;
    s->commit_waits = state->commit_waits;
    s->commit_timed = state->commit_timed != 0u ? 1 : 0;
}

void surface_ext_init(WmwlSurface *s) {
    wl_list_init(&s->present_feedbacks);
    s->alpha_modifier = 0x10000u;
    s->alpha_pending_value = 0x10000u;
    s->commit_time_ns = 0;
}

/* Apply a held buffer (constraint cleared). */
static void surface_release_pending(WmwlSurface *s) {
    WmwlBuffer *pending = s->pending_buffer;
    uint32_t plan = wmwl_surface_release_pending_plan(
        s->pending_detach ? 1u : 0u,
        pending != NULL ? 1u : 0u,
        pending != NULL && pending == s->buffer ? 1u : 0u,
        s->buffer != NULL ? 1u : 0u);
    if ((plan & SURFACE_RELEASE_ACT_DETACH) != 0u) {
        s->pending_detach = 0;
        WmwlBuffer *old = s->buffer;
        s->buffer = NULL;
        if (old != NULL) buffer_drop_surface_ref(old, s);
        s->drawable = 0;
        surface_apply_role(s, 1);
        mark_dirty(s->host);
        return;
    }
    if (pending == NULL) return;
    if ((plan & SURFACE_RELEASE_ACT_SAME) != 0u) {
        /* The held commit was a re-attach of the buffer already on screen
         * (attach_same): there is nothing to swap and the buffer keeps its
         * release token for the next present. */
        s->pending_buffer = NULL;
        mark_dirty(s->host);
        return;
    }
    if ((plan & SURFACE_RELEASE_ACT_APPLY) == 0u) return;
    WmwlBuffer *b = s->pending_buffer;
    s->pending_buffer = NULL;
    if ((plan & SURFACE_RELEASE_ACT_DROP_OLD) != 0u && s->buffer != NULL) {
        WmwlBuffer *old = s->buffer;
        s->buffer = NULL;
        buffer_drop_surface_ref(old, s);
    }
    s->buffer = b;
    if (b->kind == WM_BUF_SOLID) {
        s->bw = 1;
        s->bh = 1;
    } else {
        s->bw = b->w;
        s->bh = b->h;
    }
    surface_apply_role(s, 1);
    mark_dirty(s->host);
}

void surface_ext_free(WmwlSurface *s) {
    if (s->commit_timer != NULL) {
        wl_event_source_remove(s->commit_timer);
        s->commit_timer = NULL;
    }
    if (s->pending_buffer != NULL) {
        WmwlBuffer *b = s->pending_buffer;
        s->pending_buffer = NULL;
        buffer_drop_surface_ref(b, s);
    }
    if (s->held_prev != NULL) {
        WmwlBuffer *b = s->held_prev;
        s->held_prev = NULL;
        buffer_drop_surface_ref(b, s);
    }
    /* xdg-dialog objects hold a raw surface pointer and may outlive the
     * surface: make them inert before it is freed. */
    if (s->dialog_res != NULL) {
        struct wl_resource *r = s->dialog_res;
        s->dialog_res = NULL;
        wl_resource_set_user_data(r, NULL);
    }
    WmwlPresentFeedback *fb, *tmp;
    wl_list_for_each_safe(fb, tmp, &s->present_feedbacks, link) {
        wp_presentation_feedback_send_discarded(fb->resource);
        wl_resource_destroy(fb->resource);
    }
}

/* FIFO and commit-timing state transitions live in
 * backend/desktop_ext_lifecycle.blood; the host samples the clock and
 * executes the returned actions against live buffer/timer references. */
static int commit_timer_cb(void *data);

/* Arm the one-shot commit-timing timer for the surface's deadline. The wait
 * is clamped to INT_MAX milliseconds so a huge timestamp (or an overflowing
 * multiplication) can never turn into a negative/immediate timer reload. */
static void commit_timer_arm(WmwlSurface *s) {
    WmwlHost *h = s->host;
    if (h == NULL || h->loop == NULL) return;
    if (s->commit_timer == NULL) {
        s->commit_timer = wl_event_loop_add_timer(h->loop, commit_timer_cb, s);
    }
    if (s->commit_timer == NULL) return;
    uint64_t now = now_ns();
    uint64_t wait = s->commit_time_ns > now ? s->commit_time_ns - now : 0;
    uint64_t wait_ms = wait / 1000000ull + 1ull;
    if (wait_ms > 2147483647ull) wait_ms = 2147483647ull;
    wl_event_source_timer_update(s->commit_timer, (int)wait_ms);
}

/* Commit-time wp_viewport validation. Uses the state that this commit would
 * apply (pending latches, or a pending destroy reset) and the buffer attached
 * for this commit (surface_attach_req stores it in s->buffer before commit;
 * a held fifo/timing commit still validates the attached buffer). Returns 1
 * when valid, 0 after posting the protocol error. */
static int viewport_validate_commit(WmwlSurface *s) {
    if (s == NULL || s->viewport_res == NULL) return 1;
    int src_set = s->vp_src_set;
    double sx = s->vp_src_x, sy = s->vp_src_y;
    double sw = s->vp_src_w, sh = s->vp_src_h;
    int dst_set = s->vp_dst_set;
    if (s->vp_pending_reset) {
        src_set = 0;
        dst_set = 0;
    } else {
        if (s->vp_pending_src) {
            src_set = s->vp_psrc_valid;
            if (src_set) {
                sx = s->vp_psrc_x; sy = s->vp_psrc_y;
                sw = s->vp_psrc_w; sh = s->vp_psrc_h;
            }
        }
        if (s->vp_pending_dst) dst_set = s->vp_pdst_valid;
    }
    if (!src_set) return 1;
    WmwlViewportRes *v = wl_resource_get_user_data(s->viewport_res);
    if (v == NULL || v->resource == NULL) return 1;
    /* Fractional source width/height require an explicit destination size;
     * NULL wl_buffer has no content and never raises out_of_buffer. */
    if (s->buffer == NULL) {
        /* Still reject fractional source without a destination before
         * returning for a null buffer, matching the previous validation. */
        uint32_t err = wmwl_viewport_commit_check(
            1u, dst_set ? 1u : 0u, sx, sy, sw, sh, 0u, 0, 0, 0u, 1);
        if (err == VIEWPORT_BAD_SIZE) {
            wl_resource_post_error(v->resource, WP_VIEWPORT_ERROR_BAD_SIZE,
                                   "fractional source size requires destination size");
            return 0;
        }
        return 1;
    }
    int32_t bw = s->bw > 0 ? s->bw : 0;
    int32_t bh = s->bh > 0 ? s->bh : 0;
    uint32_t swaps = (s->buffer_transform == 1 || s->buffer_transform == 3
                   || s->buffer_transform == 5 || s->buffer_transform == 7) ? 1u : 0u;
    uint32_t err = wmwl_viewport_commit_check(
        1u, dst_set ? 1u : 0u, sx, sy, sw, sh, 1u, bw, bh, swaps, surface_scale(s));
    if (err == VIEWPORT_BAD_SIZE) {
        wl_resource_post_error(v->resource, WP_VIEWPORT_ERROR_BAD_SIZE,
                               "fractional source size requires destination size");
        return 0;
    }
    if (err == VIEWPORT_OUT_OF_BUFFER) {
        wl_resource_post_error(v->resource, WP_VIEWPORT_ERROR_OUT_OF_BUFFER,
                               "source rectangle outside buffer");
        return 0;
    }
    return 1;
}

/* Called at the top of wl_surface.commit (before the buffer switch is
 * decided): latches viewport/alpha/content-type and decides whether this
 * commit's buffer must be held. Returns 1 when held, -1 on protocol error. */
int surface_ext_commit(WmwlSurface *s) {
    WmwlHost *h = s->host;

    /* presentation: a new commit discards feedback for older commits (the
     * one attached to this commit stays queued for the next present) */
    int32_t new_gen = wmwl_presentation_gen_next(s->commit_gen);
    s->commit_gen = new_gen;
    WmwlPresentFeedback *fb, *ftmp;
    wl_list_for_each_safe(fb, ftmp, &s->present_feedbacks, link) {
        if (wmwl_presentation_feedback_discard(fb->commit_gen, new_gen) == 0u) continue;
        wp_presentation_feedback_send_discarded(fb->resource);
        wl_resource_destroy(fb->resource);
    }

    if (!viewport_validate_commit(s)) return -1;
    if (s->vp_pending_reset) {
        s->vp_pending_reset = 0;
        s->vp_src_set = 0;
        s->vp_dst_set = 0;
        s->vp_pending_src = 0;
        s->vp_pending_dst = 0;
        mark_dirty(h);
    }
    if (s->vp_pending_src) {
        s->vp_src_set = s->vp_psrc_valid;
        s->vp_src_x = s->vp_psrc_x;
        s->vp_src_y = s->vp_psrc_y;
        s->vp_src_w = s->vp_psrc_w;
        s->vp_src_h = s->vp_psrc_h;
        s->vp_pending_src = 0;
    }
    if (s->vp_pending_dst) {
        s->vp_dst_set = s->vp_pdst_valid;
        s->vp_dst_w = s->vp_pdst_w;
        s->vp_dst_h = s->vp_pdst_h;
        s->vp_pending_dst = 0;
        mark_dirty(h);
    }

    SurfaceExtState ext;
    surface_ext_state_load(s, &ext);
    uint32_t actions = wmwl_surface_ext_commit_step(&ext,
        s->attach_pending ? 1u : 0u, s->attach_same ? 1u : 0u, now_ns());
    surface_ext_state_store(s, &ext);
    if ((actions & EXT_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
    if ((actions & EXT_ACT_ARM_TIMER) != 0u) commit_timer_arm(s);
    if ((actions & EXT_ACT_RELEASE_PENDING) != 0u) surface_release_pending(s);
    if ((actions & EXT_ACT_KEEP_HELD) != 0u) s->held_prev = s->buffer;
    return s->commit_waits != 0;
}

/* After a present: a latching deadline passed, so the fifo condition clears. */
void surface_ext_presented(WmwlSurface *s) {
    SurfaceExtState ext;
    surface_ext_state_load(s, &ext);
    uint32_t actions = wmwl_surface_ext_presented_step(&ext);
    surface_ext_state_store(s, &ext);
    if ((actions & EXT_ACT_RELEASE_PENDING) != 0u) surface_release_pending(s);
}

/* ------------------------------------------------------------------------- */
/* presentation-time                                                          */
/* ------------------------------------------------------------------------- */

static void present_feedback_resource_destroy(struct wl_resource *res) {
    WmwlPresentFeedback *fb = wl_resource_get_user_data(res);
    if (fb == NULL) return;
    wl_list_remove(&fb->link);
    free(fb);
}

static void presentation_feedback(struct wl_client *client, struct wl_resource *res,
                                  struct wl_resource *surface, uint32_t callback) {
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s == NULL) return;
    struct wl_resource *r = wl_resource_create(client, &wp_presentation_feedback_interface, 1, callback);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlPresentFeedback *fb = calloc(1, sizeof *fb);
    if (fb == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    fb->resource = r;
    fb->commit_gen = wmwl_presentation_feedback_gen(s->commit_gen);
    wl_list_insert(&s->present_feedbacks, &fb->link);
    wl_resource_set_implementation(r, NULL, fb, present_feedback_resource_destroy);
    (void)res;
}

static const struct wp_presentation_interface presentation_impl = {
    .destroy = wmwl_resource_release,
    .feedback = presentation_feedback,
};

static void presentation_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_presentation_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &presentation_impl, NULL, NULL);
    wp_presentation_send_clock_id(res, (uint32_t)CLOCK_MONOTONIC);
}

/* Answer feedback belonging to the submitted commit. Called after a
 * frame was presented (never from the capture path). */
void presentation_present(WmwlHost *h) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t refresh = 16666667u;
    uint32_t seq = ++h->present_seq;
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        uint32_t ready = sync_surface_ready(s) ? 1u : 0u;
        uint32_t waits = s->commit_waits != 0 ? 1u : 0u;
        WmwlPresentFeedback *fb, *tmp;
        wl_list_for_each_safe(fb, tmp, &s->present_feedbacks, link) {
            if (wmwl_presentation_feedback_present(
                    fb->commit_gen, s->commit_gen, ready, waits) == 0u) continue;
            wp_presentation_feedback_send_presented(fb->resource,
                (uint32_t)((uint64_t)ts.tv_sec >> 32), (uint32_t)ts.tv_sec,
                (uint32_t)ts.tv_nsec, refresh,
                (uint32_t)((uint64_t)seq >> 32), seq, 0);
            wl_resource_destroy(fb->resource);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* viewporter                                                                 */
/* ------------------------------------------------------------------------- */

static void viewport_set_source(struct wl_client *client, struct wl_resource *res,
                                wl_fixed_t x, wl_fixed_t y, wl_fixed_t w, wl_fixed_t h) {
    (void)client;
    WmwlViewportRes *v = wl_resource_get_user_data(res);
    if (v == NULL) return;
    if (v->surface == NULL) {
        wl_resource_post_error(res, WP_VIEWPORT_ERROR_NO_SURFACE, "surface was destroyed");
        return;
    }
    WmwlSurface *s = v->surface;
    if (x == wl_fixed_from_int(-1) && y == wl_fixed_from_int(-1)
        && w == wl_fixed_from_int(-1) && h == wl_fixed_from_int(-1)) {
        s->vp_pending_src = 1;
        s->vp_psrc_valid = 0;
        return;
    }
    if (x < 0 || y < 0) {
        wl_resource_post_error(res, WP_VIEWPORT_ERROR_BAD_VALUE, "negative source origin");
        return;
    }
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(res, WP_VIEWPORT_ERROR_BAD_SIZE, "negative source size");
        return;
    }
    s->vp_pending_src = 1;
    s->vp_psrc_valid = 1;
    s->vp_psrc_x = wl_fixed_to_double(x);
    s->vp_psrc_y = wl_fixed_to_double(y);
    s->vp_psrc_w = wl_fixed_to_double(w);
    s->vp_psrc_h = wl_fixed_to_double(h);
}

static void viewport_set_destination(struct wl_client *client, struct wl_resource *res,
                                     int32_t width, int32_t height) {
    (void)client;
    WmwlViewportRes *v = wl_resource_get_user_data(res);
    if (v == NULL) return;
    if (v->surface == NULL) {
        wl_resource_post_error(res, WP_VIEWPORT_ERROR_NO_SURFACE, "surface was destroyed");
        return;
    }
    WmwlSurface *s = v->surface;
    s->vp_pending_dst = 1;
    if (width == -1 && height == -1) {
        s->vp_pdst_valid = 0;
        return;
    }
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(res, WP_VIEWPORT_ERROR_BAD_SIZE, "invalid destination size");
        return;
    }
    s->vp_pdst_valid = 1;
    s->vp_pdst_w = width;
    s->vp_pdst_h = height;
}

static const struct wp_viewport_interface viewport_impl = {
    .destroy = wmwl_resource_release,
    .set_source = viewport_set_source,
    .set_destination = viewport_set_destination,
};

static void viewport_resource_destroy(struct wl_resource *res) {
    WmwlViewportRes *v = wl_resource_get_user_data(res);
    if (v == NULL) return;
    if (v->surface != NULL && v->surface->viewport_res == res) {
        v->surface->viewport_res = NULL;
        /* Crop/scale state is removed from the surface on the next commit. */
        v->surface->vp_pending_reset = 1;
        mark_dirty(v->surface->host);
    }
    free(v);
}

static void viewporter_get_viewport(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, struct wl_resource *surface) {
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s != NULL && s->viewport_res != NULL) {
        wl_resource_post_error(res, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                               "surface already has a viewport");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &wp_viewport_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlViewportRes *v = calloc(1, sizeof *v);
    if (v == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    v->resource = r;
    v->surface = s;
    if (s != NULL) s->viewport_res = r;
    wl_resource_set_implementation(r, &viewport_impl, v, viewport_resource_destroy);
}

static const struct wp_viewporter_interface viewporter_impl = {
    .destroy = wmwl_resource_release,
    .get_viewport = viewporter_get_viewport,
};

static void viewporter_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_viewporter_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &viewporter_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* single-pixel-buffer                                                        */
/* ------------------------------------------------------------------------- */

static void single_pixel_create(struct wl_client *client, struct wl_resource *res, uint32_t id,
                                uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    (void)res;
    struct wl_resource *rres = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (rres == NULL) { wl_client_post_no_memory(client); return; }
    WmwlBuffer *buf = calloc(1, sizeof *buf);
    if (buf == NULL) { wl_resource_destroy(rres); wl_client_post_no_memory(client); return; }
    buf->resource = rres;
    buf->kind = WM_BUF_SOLID;
    buf->w = 1;
    buf->h = 1;
    buf->solid_argb = ((a & 0xFFu) << 24) | ((r & 0xFFu) << 16) | ((g & 0xFFu) << 8) | (b & 0xFFu);
    wl_list_insert(&g_host.buffers, &buf->link);
    wl_resource_set_implementation(rres, &buffer_impl, buf, buffer_resource_destroy);
}

static const struct wp_single_pixel_buffer_manager_v1_interface single_pixel_impl = {
    .destroy = wmwl_resource_release,
    .create_u32_rgba_buffer = single_pixel_create,
};

static void single_pixel_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_single_pixel_buffer_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &single_pixel_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* alpha-modifier                                                             */
/* ------------------------------------------------------------------------- */

static void alpha_surface_set_multiplier(struct wl_client *client, struct wl_resource *res,
                                         uint32_t factor) {
    (void)client;
    WmwlAlphaSurfaceRes *a = wl_resource_get_user_data(res);
    if (a == NULL) return;
    if (a->surface == NULL) {
        wl_resource_post_error(res, WP_ALPHA_MODIFIER_SURFACE_V1_ERROR_NO_SURFACE,
                               "surface was destroyed");
        return;
    }
    SurfaceExtState ext;
    surface_ext_state_load(a->surface, &ext);
    wmwl_surface_ext_request_step(&ext, EXT_REQ_ALPHA, factor);
    surface_ext_state_store(a->surface, &ext);
}

static const struct wp_alpha_modifier_surface_v1_interface alpha_surface_impl = {
    .destroy = wmwl_resource_release,
    .set_multiplier = alpha_surface_set_multiplier,
};

static void alpha_resource_destroy(struct wl_resource *res) {
    WmwlAlphaSurfaceRes *a = wl_resource_get_user_data(res);
    if (a == NULL) return;
    if (a->surface != NULL && a->surface->alpha_res == res) a->surface->alpha_res = NULL;
    free(a);
}

static void alpha_get_surface(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, struct wl_resource *surface) {
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s != NULL && s->alpha_res != NULL) {
        wl_resource_post_error(res, WP_ALPHA_MODIFIER_V1_ERROR_ALREADY_CONSTRUCTED,
                               "surface already has an alpha modifier");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &wp_alpha_modifier_surface_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlAlphaSurfaceRes *a = calloc(1, sizeof *a);
    if (a == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    a->resource = r;
    a->surface = s;
    if (s != NULL) s->alpha_res = r;
    wl_resource_set_implementation(r, &alpha_surface_impl, a, alpha_resource_destroy);
}

static const struct wp_alpha_modifier_v1_interface alpha_impl = {
    .destroy = wmwl_resource_release,
    .get_surface = alpha_get_surface,
};

static void alpha_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_alpha_modifier_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &alpha_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* content-type                                                               */
/* ------------------------------------------------------------------------- */

static void content_type_set(struct wl_client *client, struct wl_resource *res, uint32_t type) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    SurfaceExtState ext;
    surface_ext_state_load(s, &ext);
    wmwl_surface_ext_request_step(&ext, EXT_REQ_CONTENT, type);
    surface_ext_state_store(s, &ext);
}

static const struct wp_content_type_v1_interface content_type_impl = {
    .destroy = wmwl_resource_release,
    .set_content_type = content_type_set,
};

static void content_type_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL && s->content_type_res == res) s->content_type_res = NULL;
}

static void content_type_manager_get(struct wl_client *client, struct wl_resource *res,
                                     uint32_t id, struct wl_resource *surface) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    struct wl_resource *r = wl_resource_create(client, &wp_content_type_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    if (s != NULL) s->content_type_res = r;
    wl_resource_set_implementation(r, &content_type_impl, s, content_type_resource_destroy);
}

static const struct wp_content_type_manager_v1_interface content_type_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_surface_content_type = content_type_manager_get,
};

static void content_type_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_content_type_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &content_type_manager_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* fifo                                                                       */
/* ------------------------------------------------------------------------- */

static void fifo_set_barrier(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlFifoRes *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->surface == NULL) {
        wl_resource_post_error(res, WP_FIFO_V1_ERROR_SURFACE_DESTROYED,
                               "surface was destroyed");
        return;
    }
    SurfaceExtState ext;
    surface_ext_state_load(f->surface, &ext);
    wmwl_surface_ext_request_step(&ext, EXT_REQ_FIFO_SET, 0u);
    surface_ext_state_store(f->surface, &ext);
}

static void fifo_wait_barrier(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlFifoRes *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->surface == NULL) {
        wl_resource_post_error(res, WP_FIFO_V1_ERROR_SURFACE_DESTROYED,
                               "surface was destroyed");
        return;
    }
    SurfaceExtState ext;
    surface_ext_state_load(f->surface, &ext);
    wmwl_surface_ext_request_step(&ext, EXT_REQ_FIFO_WAIT, 0u);
    surface_ext_state_store(f->surface, &ext);
}

static const struct wp_fifo_v1_interface fifo_impl = {
    .set_barrier = fifo_set_barrier,
    .wait_barrier = fifo_wait_barrier,
    .destroy = wmwl_resource_release,
};

static void fifo_resource_destroy(struct wl_resource *res) {
    WmwlFifoRes *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->surface != NULL && f->surface->fifo_res == res) f->surface->fifo_res = NULL;
    free(f);
}

static void fifo_manager_get(struct wl_client *client, struct wl_resource *res,
                             uint32_t id, struct wl_resource *surface) {
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s != NULL && s->fifo_res != NULL) {
        wl_resource_post_error(res, WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS,
                               "surface already has a fifo object");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &wp_fifo_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlFifoRes *f = calloc(1, sizeof *f);
    if (f == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    f->resource = r;
    f->surface = s;
    if (s != NULL) s->fifo_res = r;
    wl_resource_set_implementation(r, &fifo_impl, f, fifo_resource_destroy);
}

static const struct wp_fifo_manager_v1_interface fifo_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_fifo = fifo_manager_get,
};

static void fifo_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_fifo_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &fifo_manager_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* commit-timing                                                              */
/* ------------------------------------------------------------------------- */

static int commit_timer_cb(void *data) {
    WmwlSurface *s = data;
    if (s == NULL || s->host == NULL) return 0;
    SurfaceExtState ext;
    surface_ext_state_load(s, &ext);
    uint32_t actions = wmwl_surface_ext_timer_step(&ext, now_ns());
    surface_ext_state_store(s, &ext);
    if ((actions & EXT_ACT_ARM_TIMER) != 0u) {
        /* Clamped long timer: re-arm for the remaining wait. */
        commit_timer_arm(s);
        return 0;
    }
    if ((actions & EXT_ACT_RELEASE_PENDING) != 0u) surface_release_pending(s);
    if ((actions & EXT_ACT_MARK_DIRTY) != 0u) mark_dirty(s->host);
    return 0;
}

static void commit_timer_set_timestamp(struct wl_client *client, struct wl_resource *res,
                                       uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec) {
    (void)client;
    WmwlCommitTimerRes *t = wl_resource_get_user_data(res);
    if (t == NULL) return;
    if (t->surface == NULL) {
        wl_resource_post_error(res, WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED,
                               "surface was destroyed");
        return;
    }
    WmwlSurface *s = t->surface;
    SurfaceExtState ext;
    surface_ext_state_load(s, &ext);
    uint32_t ts_action = wmwl_surface_ext_timestamp_step(
        &ext, tv_sec_hi, tv_sec_lo, tv_nsec);
    surface_ext_state_store(s, &ext);
    if ((ts_action & EXT_TS_INVALID) != 0u) {
        wl_resource_post_error(res, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP,
                               "tv_nsec out of range");
        return;
    }
    if ((ts_action & EXT_TS_EXISTS) != 0u) {
        wl_resource_post_error(res, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS,
                               "timestamp already exists on the surface");
        return;
    }
}

static const struct wp_commit_timer_v1_interface commit_timer_impl = {
    .set_timestamp = commit_timer_set_timestamp,
    .destroy = wmwl_resource_release,
};

static void commit_timer_resource_destroy(struct wl_resource *res) {
    WmwlCommitTimerRes *t = wl_resource_get_user_data(res);
    if (t == NULL) return;
    if (t->surface != NULL && t->surface->commit_timer_res == res)
        t->surface->commit_timer_res = NULL;
    free(t);
}

static void commit_timing_manager_get(struct wl_client *client, struct wl_resource *res,
                                      uint32_t id, struct wl_resource *surface) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s != NULL && s->commit_timer_res != NULL) {
        wl_resource_post_error(res, WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS,
                               "surface already has a commit timer");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &wp_commit_timer_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlCommitTimerRes *t = calloc(1, sizeof *t);
    if (t == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    t->resource = r;
    t->surface = s;
    if (s != NULL) s->commit_timer_res = r;
    wl_resource_set_implementation(r, &commit_timer_impl, t, commit_timer_resource_destroy);
}

static const struct wp_commit_timing_manager_v1_interface commit_timing_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_timer = commit_timing_manager_get,
};

static void commit_timing_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_commit_timing_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &commit_timing_manager_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* tearing-control                                                            */
/* ------------------------------------------------------------------------- */

static void tearing_set_hint(struct wl_client *client, struct wl_resource *res, uint32_t hint) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->tearing_hint = hint;
    /* The hint is honored coarsely: an async request disables presentation
     * pacing for the scene until the next hint arrives. */
    g_host.tearing_async = wmwl_tearing_hint_async(hint) != 0u ? 1 : 0;
}

static const struct wp_tearing_control_v1_interface tearing_impl = {
    .set_presentation_hint = tearing_set_hint,
    .destroy = wmwl_resource_release,
};

static void tearing_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL && s->tearing_res == res) s->tearing_res = NULL;
}

static void tearing_manager_get(struct wl_client *client, struct wl_resource *res,
                                uint32_t id, struct wl_resource *surface) {
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s != NULL && s->tearing_res != NULL) {
        wl_resource_post_error(res, WP_TEARING_CONTROL_MANAGER_V1_ERROR_TEARING_CONTROL_EXISTS,
                               "surface already has a tearing object");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &wp_tearing_control_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    if (s != NULL) s->tearing_res = r;
    wl_resource_set_implementation(r, &tearing_impl, s, tearing_resource_destroy);
}

static const struct wp_tearing_control_manager_v1_interface tearing_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_tearing_control = tearing_manager_get,
};

static void tearing_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_tearing_control_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &tearing_manager_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* xdg-output                                                                 */
/* ------------------------------------------------------------------------- */

typedef struct WmwlXdgOutput {
    struct wl_list link;
    struct wl_resource *resource;
} WmwlXdgOutput;

static const struct zxdg_output_v1_interface xdg_output_impl = {
    .destroy = wmwl_resource_release,
};

static void xdg_output_resource_destroy(struct wl_resource *res) {
    WmwlXdgOutput *o = wl_resource_get_user_data(res);
    if (o == NULL) return;
    wl_list_remove(&o->link);
    free(o);
}

void xdg_output_send(WmwlHost *h, struct wl_resource *res) {
    int32_t version = wl_resource_get_version(res);
    int32_t logical_w = h->width, logical_h = h->height;
    wmwl_output_logical_size(h, &logical_w, &logical_h);
    zxdg_output_v1_send_logical_position(res, 0, 0);
    zxdg_output_v1_send_logical_size(res, logical_w, logical_h);
    if (version >= 2) {
        zxdg_output_v1_send_name(res, "WL-1");
        zxdg_output_v1_send_description(res, "instantWM nested output");
    }
    if (version < 3) {
        zxdg_output_v1_send_done(res);
    } else {
        /* v3 replaced xdg_output.done with wl_output.done: send it now so
         * clients (Xwayland) apply the logical size instead of a half-set
         * output. */
        WmwlOutputRes *o;
        wl_list_for_each(o, &h->output_resources, link) {
            if (wl_resource_get_client(o->resource) != wl_resource_get_client(res)) continue;
            if (wl_resource_get_version(o->resource) >= 2) wl_output_send_done(o->resource);
        }
    }
}

static void xdg_output_manager_get(struct wl_client *client, struct wl_resource *res,
                                   uint32_t id, struct wl_resource *output) {
    (void)output;
    struct wl_resource *r = wl_resource_create(client, &zxdg_output_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlXdgOutput *o = calloc(1, sizeof *o);
    if (o == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    o->resource = r;
    wl_list_insert(&g_host.xdg_outputs, &o->link);
    wl_resource_set_implementation(r, &xdg_output_impl, o, xdg_output_resource_destroy);
    xdg_output_send(&g_host, r);
}

static const struct zxdg_output_manager_v1_interface xdg_output_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_xdg_output = xdg_output_manager_get,
};

static void xdg_output_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zxdg_output_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &xdg_output_manager_impl, NULL, NULL);
}

/* Refresh every xdg-output object after the output size changed. */
void xdg_outputs_update(WmwlHost *h) {
    WmwlXdgOutput *o;
    wl_list_for_each(o, &h->xdg_outputs, link) xdg_output_send(h, o->resource);
}

/* ------------------------------------------------------------------------- */
/* xdg-dialog                                                                 */
/* ------------------------------------------------------------------------- */

static void dialog_set_modal(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->dialog_hint = 1;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_PARENT;
    push_event(s->host, ev);
}

static void dialog_unset_modal(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->dialog_hint = 0;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_PARENT;
    push_event(s->host, ev);
}

static const struct xdg_dialog_v1_interface dialog_impl = {
    .destroy = wmwl_resource_release,
    .set_modal = dialog_set_modal,
    .unset_modal = dialog_unset_modal,
};

static void dialog_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL && s->dialog_res == res) s->dialog_res = NULL;
}

static void dialog_manager_get(struct wl_client *client, struct wl_resource *res,
                               uint32_t id, struct wl_resource *toplevel) {
    WmwlSurface *s = wl_resource_get_user_data(toplevel);
    if (s != NULL && s->dialog_res != NULL) {
        wl_resource_post_error(res, XDG_WM_DIALOG_V1_ERROR_ALREADY_USED,
                               "toplevel already has a dialog object");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &xdg_dialog_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    if (s != NULL) s->dialog_res = r;
    wl_resource_set_implementation(r, &dialog_impl, s, dialog_resource_destroy);
}

static const struct xdg_wm_dialog_v1_interface dialog_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_xdg_dialog = dialog_manager_get,
};

static void dialog_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &xdg_wm_dialog_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &dialog_manager_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* xdg-foreign v1/v2                                                          */
/* ------------------------------------------------------------------------- */

typedef struct WmwlForeignExport WmwlForeignExport;
typedef struct WmwlForeignImport WmwlForeignImport;

struct WmwlForeignExport {
    struct wl_list link;
    char handle[64];
    ForeignExportState state;
    WmwlSurface *surface;
    struct wl_resource *resource;
};

struct WmwlForeignImport {
    struct wl_list link;
    struct wl_resource *resource;
    WmwlForeignExport *export;
    ForeignImportState state;
};

static uint32_t foreign_handle_counter;

static void foreign_import_send_destroyed(struct wl_resource *res, uint32_t version) {
    if (version >= 2u) zxdg_imported_v2_send_destroyed(res);
    else zxdg_imported_v1_send_destroyed(res);
}

static void foreign_revoke_export(WmwlHost *h, WmwlForeignExport *e, uint32_t event) {
    if (e == NULL) return;
    uint32_t actions = wmwl_foreign_export_step(&e->state, event);
    if ((actions & FOREIGN_EXPORT_ACT_NOTIFY_IMPORTS) != 0u) {
        WmwlForeignImport *imp, *tmp;
        wl_list_for_each_safe(imp, tmp, &h->foreign_imports, link) {
            if (imp->export != e) continue;
            imp->export = NULL;
            uint32_t iact = wmwl_foreign_import_step(
                &imp->state, FOREIGN_IMPORT_EV_SOURCE_INVALIDATED, 0u);
            if ((iact & FOREIGN_IMPORT_ACT_SEND_DESTROYED) != 0u) {
                foreign_import_send_destroyed(imp->resource, imp->state.version);
            }
        }
    }
    if ((actions & FOREIGN_EXPORT_ACT_REVOKE) != 0u) {
        if (e->resource != NULL) wl_resource_set_user_data(e->resource, NULL);
        wl_list_remove(&e->link);
        free(e);
    }
}

static void foreign_surface_gone(WmwlSurface *s) {
    if (s == NULL || s->host == NULL) return;
    WmwlForeignExport *e, *tmp;
    wl_list_for_each_safe(e, tmp, &s->host->foreign_exports, link) {
        if (e->surface == s) {
            foreign_revoke_export(s->host, e, FOREIGN_EXPORT_EV_SURFACE_GONE);
        }
    }
}

static WmwlForeignExport *foreign_lookup(WmwlHost *h, const char *handle) {
    if (handle == NULL) return NULL;
    WmwlForeignExport *e;
    wl_list_for_each(e, &h->foreign_exports, link) {
        if (e->state.phase != FOREIGN_EXPORT_LIVE) continue;
        if (strcmp(e->handle, handle) == 0) return e;
    }
    return NULL;
}

static WmwlForeignExport *foreign_export_add(WmwlHost *h, struct wl_resource *r,
                                             WmwlSurface *s) {
    WmwlForeignExport *e = calloc(1, sizeof *e);
    if (e == NULL) return NULL;
    snprintf(e->handle, sizeof e->handle, "instantwm-%u", ++foreign_handle_counter);
    e->resource = r;
    e->surface = s;
    wmwl_foreign_export_init(&e->state, s != NULL ? s->id : 0u);
    wl_list_insert(&h->foreign_exports, &e->link);
    return e;
}

/* --- v1 --- */

static const struct zxdg_exported_v1_interface exported_v1_impl = {
    .destroy = wmwl_resource_release,
};

static void exported_v1_resource_destroy(struct wl_resource *res) {
    WmwlForeignExport *e = wl_resource_get_user_data(res);
    if (e == NULL) return;
    foreign_revoke_export(&g_host, e, FOREIGN_EXPORT_EV_DESTROY);
}

static void foreign_exporter_v1_export(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, struct wl_resource *surface) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    struct wl_resource *r = wl_resource_create(client, &zxdg_exported_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlForeignExport *e = foreign_export_add(&g_host, r, s);
    if (e == NULL) {
        wl_resource_set_implementation(r, &exported_v1_impl, NULL, NULL);
        return;
    }
    wl_resource_set_implementation(r, &exported_v1_impl, e, exported_v1_resource_destroy);
    zxdg_exported_v1_send_handle(r, e->handle);
}

static const struct zxdg_exporter_v1_interface exporter_v1_impl = {
    .destroy = wmwl_resource_release,
    .export = foreign_exporter_v1_export,
};

static void foreign_import_set_parent_common(struct wl_resource *res,
                                             struct wl_resource *surface) {
    WmwlForeignImport *imp = wl_resource_get_user_data(res);
    if (imp == NULL) return;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    uint32_t actions = wmwl_foreign_import_step(
        &imp->state, FOREIGN_IMPORT_EV_SET_PARENT, s != NULL ? 1u : 0u);
    if ((actions & FOREIGN_IMPORT_ACT_SET_PARENT) == 0u || s == NULL) return;
    s->parent_id = imp->state.parent_id;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_PARENT;
    push_event(s->host, ev);
    mark_dirty(s->host);
}

static void foreign_imported_v1_set_parent(struct wl_client *client, struct wl_resource *res,
                                           struct wl_resource *surface) {
    (void)client;
    foreign_import_set_parent_common(res, surface);
}

static const struct zxdg_imported_v1_interface imported_v1_impl = {
    .destroy = wmwl_resource_release,
    .set_parent_of = foreign_imported_v1_set_parent,
};

static void imported_resource_destroy(struct wl_resource *res) {
    WmwlForeignImport *imp = wl_resource_get_user_data(res);
    if (imp == NULL) return;
    uint32_t actions = wmwl_foreign_import_step(
        &imp->state, FOREIGN_IMPORT_EV_CLIENT_DESTROY, 0u);
    if ((actions & FOREIGN_IMPORT_ACT_SEND_DESTROYED) != 0u) {
        foreign_import_send_destroyed(res, imp->state.version);
    }
    wl_list_remove(&imp->link);
    free(imp);
}

static WmwlForeignImport *foreign_import_add(WmwlHost *h, struct wl_resource *r,
                                             uint32_t version, const char *handle,
                                             uint32_t *actions) {
    WmwlForeignExport *e = foreign_lookup(h, handle);
    WmwlForeignImport *imp = calloc(1, sizeof *imp);
    if (imp == NULL) return NULL;
    imp->resource = r;
    imp->export = e;
    uint32_t parent = e != NULL ? e->state.surface_id : 0u;
    *actions = wmwl_foreign_import_create(&imp->state, version, parent);
    wl_list_insert(&h->foreign_imports, &imp->link);
    return imp;
}

static void foreign_importer_v1_import(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, const char *handle) {
    (void)res;
    struct wl_resource *r = wl_resource_create(client, &zxdg_imported_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    uint32_t actions = FOREIGN_IMPORT_ACT_NONE;
    WmwlForeignImport *imp = foreign_import_add(&g_host, r, 1u, handle, &actions);
    if (imp == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    /* Unknown handle: v1 has no error code, so the imported object stays
     * inert (set_parent_of ignores it). */
    wl_resource_set_implementation(r, &imported_v1_impl, imp, imported_resource_destroy);
}

static const struct zxdg_importer_v1_interface importer_v1_impl = {
    .destroy = wmwl_resource_release,
    .import = foreign_importer_v1_import,
};

/* --- v2 (tokens are scoped per exporter; the handle string is the token) --- */

static const struct zxdg_exported_v2_interface exported_v2_impl = {
    .destroy = wmwl_resource_release,
};

static void exported_v2_resource_destroy(struct wl_resource *res) {
    WmwlForeignExport *e = wl_resource_get_user_data(res);
    if (e == NULL) return;
    foreign_revoke_export(&g_host, e, FOREIGN_EXPORT_EV_DESTROY);
}

static void foreign_exporter_v2_export(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, struct wl_resource *surface) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    struct wl_resource *r = wl_resource_create(client, &zxdg_exported_v2_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlForeignExport *e = foreign_export_add(&g_host, r, s);
    if (e == NULL) {
        wl_resource_set_implementation(r, &exported_v2_impl, NULL, NULL);
        return;
    }
    wl_resource_set_implementation(r, &exported_v2_impl, e, exported_v2_resource_destroy);
    zxdg_exported_v2_send_handle(r, e->handle);
}

static const struct zxdg_exporter_v2_interface exporter_v2_impl = {
    .destroy = wmwl_resource_release,
    .export_toplevel = foreign_exporter_v2_export,
};

static void foreign_imported_v2_set_parent(struct wl_client *client, struct wl_resource *res,
                                           struct wl_resource *surface) {
    (void)client;
    foreign_import_set_parent_common(res, surface);
}

static const struct zxdg_imported_v2_interface imported_v2_impl = {
    .destroy = wmwl_resource_release,
    .set_parent_of = foreign_imported_v2_set_parent,
};

static void foreign_importer_v2_import(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, const char *handle) {
    struct wl_resource *r = wl_resource_create(client, &zxdg_imported_v2_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    uint32_t actions = FOREIGN_IMPORT_ACT_NONE;
    WmwlForeignImport *imp = foreign_import_add(&g_host, r, 2u, handle, &actions);
    if (imp == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    if ((actions & FOREIGN_IMPORT_ACT_ERROR_INVALID_SURFACE) != 0u) {
        wl_resource_post_error(res, ZXDG_IMPORTED_V2_ERROR_INVALID_SURFACE, "unknown handle");
    }
    wl_resource_set_implementation(r, &imported_v2_impl, imp, imported_resource_destroy);
}

static const struct zxdg_importer_v2_interface importer_v2_impl = {
    .destroy = wmwl_resource_release,
    .import_toplevel = foreign_importer_v2_import,
};

/* ------------------------------------------------------------------------- */
/* xdg-toplevel-drag                                                          */
/* ------------------------------------------------------------------------- */
/*
 * Protocol state per xdg_toplevel_drag_v1 object: the reserving wl_data_source,
 * the (optional) attached toplevel and the drag offset relative to the
 * toplevel's window geometry. While the source's wl_data_device drag is active
 * the attached mapped toplevel follows the pointer (position = pointer -
 * offset, so the client's CSD geometry origin stays aligned); the attached
 * window is excluded from drag target hit testing. The toplevel is detached on
 * unmap/destroy, when the drag ends, or when the source goes away. The drag
 * object may outlive its manager (protocol requirement); manager_res is
 * cleared when the manager resource is destroyed and protocol errors fall back
 * to the drag resource.
 */
typedef struct WmwlToplevelDrag {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_resource *manager_res;
    WmwlDataSource *source;
    WmwlSurface *toplevel;
    /* Protocol state and WM handshake fields live in Blood; wm_acked separates
     * the requested host-direct mode 0 from an unacknowledged notification. */
    ToplevelDragState state;
} WmwlToplevelDrag;

#define WM_XDG_DRAG_START_DIRECTION 0x100u

static void toplevel_drag_push_move_event(WmwlHost *h, uint32_t win,
                                          int32_t x, int32_t y) {
    if (h == NULL) return;
    WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, win);
    ev.x = x;
    ev.y = y;
    ev.data[0] = WM_CLIENT_MSG_NET_WM_MOVERESIZE;
    ev.data[1] = (int64_t)WM_XDG_DRAG_START_DIRECTION;
    ev.data[2] = 1;
    push_event(h, ev);
}

static void toplevel_drag_push_release(WmwlHost *h, uint32_t win, uint32_t code) {
    if (h == NULL) return;
    WmwlEvent ev = event_new(WM_EVENT_BUTTON_RELEASE, win);
    ev.x = (int32_t)h->pointer_x;
    ev.y = (int32_t)h->pointer_y;
    ev.code = code;
    ev.mods = x11_mods_of(h->xkb_state);
    ev.serial = wl_display_next_serial(h->display);
    push_event(h, ev);
}

static struct wl_list g_toplevel_drags;
static int g_toplevel_drags_ready;

static void toplevel_drags_ensure(void) {
    if (g_toplevel_drags_ready) return;
    wl_list_init(&g_toplevel_drags);
    g_toplevel_drags_ready = 1;
}

static WmwlToplevelDrag *toplevel_drag_for_source(WmwlDataSource *src) {
    if (src == NULL || !g_toplevel_drags_ready) return NULL;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        if (drag->source == src) return drag;
    }
    return NULL;
}

static void toplevel_drag_apply_actions(WmwlToplevelDrag *drag, WmwlHost *h,
                                        uint32_t actions) {
    WmwlHost *host = h != NULL ? h
        : (drag->toplevel != NULL ? drag->toplevel->host : NULL);
    /* Losing the attached toplevel (unmap/destroy/source loss) while a WM
     * drag is active cancels the runtime capture instead of committing it. */
    if ((actions & DRAG_ACT_CANCEL) != 0u && drag->toplevel != NULL && host != NULL) {
        toplevel_drag_push_release(host, drag->toplevel->id, WM_XDG_DRAG_CANCEL_CODE);
    }
    if ((actions & DRAG_ACT_DROP) != 0u && drag->toplevel != NULL && host != NULL) {
        toplevel_drag_push_release(host, drag->toplevel->id, WM_XDG_DRAG_DROP_CODE);
    }
    if ((actions & DRAG_ACT_CLEARED) != 0u) {
        drag->toplevel = NULL;
    }
}

static void toplevel_drag_resource_destroy(struct wl_resource *res) {
    WmwlToplevelDrag *drag = wl_resource_get_user_data(res);
    if (drag == NULL) return;
    uint32_t actions = wmwl_toplevel_drag_step(
        &drag->state, DRAG_EV_RESOURCE_DESTROY, 0, 0, 0);
    if ((actions & DRAG_ACT_UNRESERVE) != 0u && drag->source != NULL) {
        drag->source->drag_reserved = 0;
    }
    wl_list_remove(&drag->link);
    free(drag);
}

static void toplevel_drag_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlToplevelDrag *drag = wl_resource_get_user_data(res);
    if (drag == NULL) { wl_resource_destroy(res); return; }
    WmwlHost *h = &g_host;
    int active_match = h->drag_active && h->drag_source == drag->source ? 1 : 0;
    uint32_t actions = wmwl_toplevel_drag_step(
        &drag->state, DRAG_EV_DESTROY, active_match, 0, 0);
    if ((actions & DRAG_ACT_ERR_ONGOING) != 0u) {
        wl_resource_post_error(res, XDG_TOPLEVEL_DRAG_V1_ERROR_ONGOING_DRAG,
                               "drag has not ended");
        return;
    }
    toplevel_drag_apply_actions(drag, h, actions);
    wl_resource_destroy(res);
}

static void toplevel_drag_attach(struct wl_client *client, struct wl_resource *res,
                                 struct wl_resource *toplevel, int32_t x_offset, int32_t y_offset) {
    (void)client;
    WmwlToplevelDrag *drag = wl_resource_get_user_data(res);
    if (drag == NULL) return;
    WmwlSurface *s = wl_resource_get_user_data(toplevel);
    int target_valid = s != NULL && s->xdg_toplevel == toplevel &&
        s->role == WM_ROLE_TOPLEVEL ? 1 : 0;
    uint32_t actions = wmwl_toplevel_drag_step(
        &drag->state, DRAG_EV_ATTACH, target_valid, x_offset, y_offset);
    if ((actions & DRAG_ACT_ERR_ATTACHED) != 0u) {
        wl_resource_post_error(res, XDG_TOPLEVEL_DRAG_V1_ERROR_TOPLEVEL_ATTACHED,
                               "valid toplevel already attached");
        return;
    }
    if ((actions & DRAG_ACT_ATTACHED) != 0u) {
        drag->toplevel = s;
        toplevel_drag_sync(&g_host);
    }
}

static const struct xdg_toplevel_drag_v1_interface toplevel_drag_impl = {
    .destroy = toplevel_drag_destroy_req,
    .attach = toplevel_drag_attach,
};

static void toplevel_drag_manager_resource_destroy(struct wl_resource *res) {
    if (!g_toplevel_drags_ready) return;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        if (drag->manager_res == res) drag->manager_res = NULL;
    }
}

static void toplevel_drag_manager_get(struct wl_client *client, struct wl_resource *res,
                                      uint32_t id, struct wl_resource *data_source) {
    WmwlHost *h = &g_host;
    toplevel_drags_ensure();
    WmwlDataSource *src = data_source != NULL ? wl_resource_get_user_data(data_source) : NULL;
    uint32_t valid = wmwl_toplevel_drag_source_valid(
        src != NULL ? 1u : 0u,
        src != NULL && src->resource != NULL ? 1u : 0u,
        src != NULL && src->primary ? 1u : 0u,
        src != NULL && src->kind == WM_DATA_WL ? 1u : 0u,
        src != NULL && src->drag_reserved ? 1u : 0u,
        src != NULL && h->selection_source == src ? 1u : 0u,
        src != NULL && h->primary_source == src ? 1u : 0u,
        src != NULL && h->drag_active && h->drag_source == src ? 1u : 0u);
    if (valid == 0u) {
        wl_resource_post_error(res, XDG_TOPLEVEL_DRAG_MANAGER_V1_ERROR_INVALID_SOURCE,
                               "data_source cannot be used for a toplevel drag");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &xdg_toplevel_drag_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlToplevelDrag *drag = calloc(1, sizeof *drag);
    if (drag == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    drag->resource = r;
    drag->manager_res = res;
    drag->source = src;
    wmwl_toplevel_drag_init(&drag->state);
    src->drag_reserved = 1;
    wl_list_insert(g_toplevel_drags.prev, &drag->link);
    wl_resource_set_implementation(r, &toplevel_drag_impl, drag, toplevel_drag_resource_destroy);
}

static const struct xdg_toplevel_drag_manager_v1_interface toplevel_drag_manager_impl = {
    .destroy = wmwl_resource_release,
    .get_xdg_toplevel_drag = toplevel_drag_manager_get,
};

static void toplevel_drag_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &xdg_toplevel_drag_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &toplevel_drag_manager_impl, NULL,
                                   toplevel_drag_manager_resource_destroy);
}

/* --- host integration (called from wayland_data.c / surface / xdg) --- */

int toplevel_drag_source_reserved(WmwlDataSource *src) {
    return src != NULL && src->drag_reserved;
}

void toplevel_drag_reject_selection(WmwlDataSource *src) {
    WmwlToplevelDrag *drag = toplevel_drag_for_source(src);
    if (drag == NULL) return;
    struct wl_resource *target = drag->manager_res != NULL ? drag->manager_res : drag->resource;
    if (target != NULL) {
        wl_resource_post_error(target, XDG_TOPLEVEL_DRAG_MANAGER_V1_ERROR_INVALID_SOURCE,
                               "data_source is reserved for a toplevel drag");
    }
}

void toplevel_drag_surface_unmapped(WmwlSurface *s) {
    if (s == NULL || !g_toplevel_drags_ready) return;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        if (drag->toplevel != s) continue;
        uint32_t actions = wmwl_toplevel_drag_step(
            &drag->state, DRAG_EV_SURFACE_UNMAPPED, 0, 0, 0);
        toplevel_drag_apply_actions(drag, s->host, actions);
    }
}

void toplevel_drag_source_gone(WmwlDataSource *src) {
    if (src == NULL || !g_toplevel_drags_ready) return;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        if (drag->source != src) continue;
        uint32_t actions = wmwl_toplevel_drag_step(
            &drag->state, DRAG_EV_SOURCE_GONE, 0, 0, 0);
        toplevel_drag_apply_actions(drag, NULL, actions);
        drag->source = NULL;
    }
}

void toplevel_drag_drag_started(WmwlHost *h, WmwlDataSource *src) {
    WmwlToplevelDrag *drag = toplevel_drag_for_source(src);
    if (drag == NULL) return;
    (void)wmwl_toplevel_drag_step(&drag->state, DRAG_EV_STARTED, 0, 0, 0);
    toplevel_drag_sync(h);
}

void toplevel_drag_drag_ended(WmwlHost *h, WmwlDataSource *src) {
    WmwlToplevelDrag *drag = toplevel_drag_for_source(src);
    if (drag == NULL) return;
    uint32_t actions = wmwl_toplevel_drag_step(
        &drag->state, DRAG_EV_ENDED, 0, 0, 0);
    toplevel_drag_apply_actions(drag, h, actions);
}

void toplevel_drag_sync(WmwlHost *h) {
    if (h == NULL || !g_toplevel_drags_ready) return;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        if (drag->source == NULL) continue;
        int active = h->drag_active && h->drag_source == drag->source;
        WmwlSurface *s = drag->toplevel;
        int ready = s != NULL && s->wm_mapped && s->xdg_toplevel != NULL &&
            s->role == WM_ROLE_TOPLEVEL ? 1 : 0;
        uint32_t actions = wmwl_toplevel_drag_step(
            &drag->state, DRAG_EV_SYNC, active ? 1 : 0,
            h->toplevel_drag_wm_enabled ? 1 : 0, ready);
        toplevel_drag_apply_actions(drag, h, actions);
        if ((actions & DRAG_ACT_NOTIFY) != 0u && s != NULL) {
            /* Ask Blood to own the drag before touching geometry. During the
             * round-trip the surface stays where the WM model placed it. */
            toplevel_drag_push_move_event(h, s->id,
                drag->state.offset_x, drag->state.offset_y);
            continue;
        }
        if ((actions & DRAG_ACT_MOVE) != 0u && s != NULL) {
            ToplevelDragPosition pos;
            wmwl_toplevel_drag_target_position(drag->state.offset_x,
                drag->state.offset_y, (int32_t)h->pointer_x,
                (int32_t)h->pointer_y, &pos);
            if (s->sx != pos.x || s->sy != pos.y) {
                s->sx = pos.x;
                s->sy = pos.y;
                mark_dirty(h);
            }
        }
    }
}

int32_t wmwl_toplevel_drag_enable(uint64_t handle, int32_t on) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    h->toplevel_drag_wm_enabled = on != 0;
    return 1;
}

int32_t wmwl_toplevel_drag_ack(uint64_t handle, int32_t mode) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_toplevel_drags_ready) return 0;
    int found = 0;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        uint32_t actions = wmwl_toplevel_drag_step(
            &drag->state, DRAG_EV_ACK, mode, 0, 0);
        if ((actions & DRAG_ACT_ACK_FOUND) != 0u) found = 1;
    }
    if (found && mode == 0) toplevel_drag_sync(h);
    return found;
}

int toplevel_drag_surface_excluded(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL || !g_toplevel_drags_ready) return 0;
    while (s->role == WM_ROLE_SUBSURFACE && s->parent != NULL) s = s->parent;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        if (drag->toplevel != s) continue;
        uint32_t active = h->drag_active && h->drag_source == drag->source ? 1u : 0u;
        if (wmwl_toplevel_drag_excluded(&drag->state, active) != 0u) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Globals                                                                    */
/* ------------------------------------------------------------------------- */

static void exporter_v1_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zxdg_exporter_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &exporter_v1_impl, data, NULL);
}

static void importer_v1_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zxdg_importer_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &importer_v1_impl, data, NULL);
}

static void exporter_v2_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zxdg_exporter_v2_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &exporter_v2_impl, data, NULL);
}

static void importer_v2_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zxdg_importer_v2_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &importer_v2_impl, data, NULL);
}

void desktop_ext_register(WmwlHost *h) {
    toplevel_drags_ensure();
    wl_global_create(h->display, &wp_presentation_interface, 1, h, presentation_bind);
    wl_global_create(h->display, &wp_viewporter_interface, 1, h, viewporter_bind);
    wl_global_create(h->display, &wp_single_pixel_buffer_manager_v1_interface, 1, h, single_pixel_bind);
    wl_global_create(h->display, &wp_alpha_modifier_v1_interface, 1, h, alpha_bind);
    wl_global_create(h->display, &wp_content_type_manager_v1_interface, 1, h, content_type_bind);
    wl_global_create(h->display, &wp_fifo_manager_v1_interface, 1, h, fifo_bind);
    wl_global_create(h->display, &wp_commit_timing_manager_v1_interface, 1, h, commit_timing_bind);
    wl_global_create(h->display, &wp_tearing_control_manager_v1_interface, 1, h, tearing_bind);
    wl_global_create(h->display, &zxdg_output_manager_v1_interface, 3, h, xdg_output_bind);
    wl_global_create(h->display, &xdg_wm_dialog_v1_interface, 1, h, dialog_bind);
    wl_global_create(h->display, &zxdg_exporter_v1_interface, 1, h, exporter_v1_bind);
    wl_global_create(h->display, &zxdg_importer_v1_interface, 1, h, importer_v1_bind);
    wl_global_create(h->display, &zxdg_exporter_v2_interface, 1, h, exporter_v2_bind);
    wl_global_create(h->display, &zxdg_importer_v2_interface, 1, h, importer_v2_bind);
    wl_global_create(h->display, &xdg_toplevel_drag_manager_v1_interface, 1, h, toplevel_drag_bind);
}
