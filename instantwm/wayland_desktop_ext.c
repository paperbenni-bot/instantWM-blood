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

void surface_ext_init(WmwlSurface *s) {
    wl_list_init(&s->present_feedbacks);
    s->alpha_modifier = 0x10000u;
    s->alpha_pending_value = 0x10000u;
    s->commit_time_ns = 0;
}

/* Apply a held buffer (constraint cleared). */
static void surface_release_pending(WmwlSurface *s) {
    if (s->pending_detach) {
        s->pending_detach = 0;
        WmwlBuffer *old = s->buffer;
        s->buffer = NULL;
        if (old != NULL) buffer_drop_surface_ref(old, s);
        s->drawable = 0;
        surface_apply_role(s, 1);
        mark_dirty(s->host);
        return;
    }
    if (s->pending_buffer == NULL) return;
    WmwlBuffer *b = s->pending_buffer;
    s->pending_buffer = NULL;
    if (b == s->buffer) {
        /* The held commit was a re-attach of the buffer already on screen
         * (attach_same): there is nothing to swap and the buffer keeps its
         * release token for the next present. */
        mark_dirty(s->host);
        return;
    }
    if (s->buffer != NULL) {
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

/* Event values from backend/wayland_commit.blood. The host samples the
 * clock and executes the transition against live buffer references. */
enum { WAIT_ATTACH, WAIT_STATE_ONLY, WAIT_PRESENTED, WAIT_TIMER };
extern uint32_t wmwl_commit_wait_plan(uint32_t previous, uint32_t event,
    uint32_t barrier, uint32_t requested, uint32_t future);

static void advance_wait(WmwlSurface *s, uint32_t event) {
    if (!s->commit_waits) return;
    s->commit_waits = wmwl_commit_wait_plan(s->commit_waits, event, 0, 0, 0);
    if (!s->commit_waits) surface_release_pending(s);
}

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
    /* Fractional source width/height require an explicit destination size. */
    if (!dst_set) {
        int64_t iw = (int64_t)sw;
        int64_t ih = (int64_t)sh;
        if ((double)iw != sw || (double)ih != sh) {
            wl_resource_post_error(v->resource, WP_VIEWPORT_ERROR_BAD_SIZE,
                                   "fractional source size requires destination size");
            return 0;
        }
    }
    /* NULL wl_buffer has no content and never raises out_of_buffer. Source
     * coordinates are in surface-local space after buffer transform + scale. */
    if (s->buffer == NULL) return 1;
    int32_t bw = s->bw > 0 ? s->bw : 0;
    int32_t bh = s->bh > 0 ? s->bh : 0;
    int32_t swaps = s->buffer_transform == 1 || s->buffer_transform == 3
                 || s->buffer_transform == 5 || s->buffer_transform == 7;
    int32_t tw = swaps ? bh : bw;
    int32_t th = swaps ? bw : bh;
    int32_t sc = surface_scale(s);
    int32_t extent_w = tw / sc;
    int32_t extent_h = th / sc;
    if (extent_w < 1) extent_w = 1;
    if (extent_h < 1) extent_h = 1;
    if (sx + sw > (double)extent_w + 1e-9 || sy + sh > (double)extent_h + 1e-9) {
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
    s->commit_gen++;
    WmwlPresentFeedback *fb, *ftmp;
    wl_list_for_each_safe(fb, ftmp, &s->present_feedbacks, link) {
        if (fb->commit_gen >= s->commit_gen) continue;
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
    if (s->alpha_pending) {
        s->alpha_modifier = s->alpha_pending_value;
        s->alpha_pending = 0;
        mark_dirty(h);
    }
    if (s->content_type_pending) {
        s->content_type = s->content_type_pending_value;
        s->content_type_pending = 0;
    }
    if (s->fifo_set_pending) {
        s->fifo_barrier = 1;
        s->fifo_set_pending = 0;
    }

    /* Consume the timestamp at commit, even when its deadline is still
     * distant. A subsequent request belongs to a different commit. */
    if (s->timestamp_pending) {
        if (s->pending_deadline > s->commit_time_ns)
            s->commit_time_ns = s->pending_deadline;
        s->timestamp_pending = 0;
    }
    s->commit_timed = s->commit_time_ns && s->commit_time_ns > now_ns();
    if (s->commit_timed) commit_timer_arm(s);
    else s->commit_time_ns = 0;

    uint32_t previous = s->commit_waits;
    s->commit_waits = wmwl_commit_wait_plan(previous,
        s->attach_pending ? WAIT_ATTACH : WAIT_STATE_ONLY,
        s->fifo_barrier, s->fifo_wait_pending, s->commit_timed);
    s->fifo_wait_pending = 0;
    if (previous && !s->commit_waits && !s->attach_pending)
        surface_release_pending(s);
    if (s->commit_waits && s->attach_pending && s->attach_same)
        s->held_prev = s->buffer;
    return s->commit_waits != 0;
}

/* After a present: a latching deadline passed, so the fifo condition clears. */
void surface_ext_presented(WmwlSurface *s) {
    s->fifo_barrier = 0;
    advance_wait(s, WAIT_PRESENTED);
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

static void presentation_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    fb->commit_gen = s->commit_gen + 1;
    wl_list_insert(&s->present_feedbacks, &fb->link);
    wl_resource_set_implementation(r, NULL, fb, present_feedback_resource_destroy);
    (void)res;
}

static const struct wp_presentation_interface presentation_impl = {
    .destroy = presentation_destroy_req,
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
        if (!sync_surface_ready(s) || s->commit_waits) continue;
        WmwlPresentFeedback *fb, *tmp;
        wl_list_for_each_safe(fb, tmp, &s->present_feedbacks, link) {
            if (fb->commit_gen != s->commit_gen) continue;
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

static void viewport_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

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
    .destroy = viewport_destroy_req,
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

static void viewporter_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    .destroy = viewporter_destroy_req,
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

static void single_pixel_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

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
    .destroy = single_pixel_destroy_req,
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

static void alpha_surface_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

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
    if (factor > 0x10000u) factor = 0x10000u;
    a->surface->alpha_pending = 1;
    a->surface->alpha_pending_value = factor;
}

static const struct wp_alpha_modifier_surface_v1_interface alpha_surface_impl = {
    .destroy = alpha_surface_destroy_req,
    .set_multiplier = alpha_surface_set_multiplier,
};

static void alpha_resource_destroy(struct wl_resource *res) {
    WmwlAlphaSurfaceRes *a = wl_resource_get_user_data(res);
    if (a == NULL) return;
    if (a->surface != NULL && a->surface->alpha_res == res) a->surface->alpha_res = NULL;
    free(a);
}

static void alpha_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    .destroy = alpha_destroy_req,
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

static void content_type_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void content_type_set(struct wl_client *client, struct wl_resource *res, uint32_t type) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->content_type_pending = 1;
    s->content_type_pending_value = type;
}

static const struct wp_content_type_v1_interface content_type_impl = {
    .destroy = content_type_destroy_req,
    .set_content_type = content_type_set,
};

static void content_type_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL && s->content_type_res == res) s->content_type_res = NULL;
}

static void content_type_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    .destroy = content_type_manager_destroy_req,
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

static void fifo_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void fifo_set_barrier(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlFifoRes *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->surface == NULL) {
        wl_resource_post_error(res, WP_FIFO_V1_ERROR_SURFACE_DESTROYED,
                               "surface was destroyed");
        return;
    }
    f->surface->fifo_set_pending = 1;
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
    f->surface->fifo_wait_pending = 1;
}

static const struct wp_fifo_v1_interface fifo_impl = {
    .set_barrier = fifo_set_barrier,
    .wait_barrier = fifo_wait_barrier,
    .destroy = fifo_destroy_req,
};

static void fifo_resource_destroy(struct wl_resource *res) {
    WmwlFifoRes *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->surface != NULL && f->surface->fifo_res == res) f->surface->fifo_res = NULL;
    free(f);
}

static void fifo_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    .destroy = fifo_manager_destroy_req,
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
    uint64_t now = now_ns();
    if (s->commit_timed && s->commit_time_ns > now) {
        /* Clamped long timer: re-arm for the remaining wait. */
        commit_timer_arm(s);
        return 0;
    }
    s->commit_timed = 0;
    s->commit_time_ns = 0;
    advance_wait(s, WAIT_TIMER);
    mark_dirty(s->host);
    return 0;
}

static void commit_timer_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    if (tv_nsec > 999999999u) {
        wl_resource_post_error(res, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP,
                               "tv_nsec out of range");
        return;
    }
    if (s->timestamp_pending) {
        wl_resource_post_error(res, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS,
                               "timestamp already exists on the surface");
        return;
    }
    uint64_t sec = ((uint64_t)tv_sec_hi << 32) | (uint64_t)tv_sec_lo;
    uint64_t ns;
    if (sec > (UINT64_MAX - (uint64_t)tv_nsec) / 1000000000ull) {
        ns = UINT64_MAX;
    } else {
        ns = sec * 1000000000ull + (uint64_t)tv_nsec;
    }
    s->pending_deadline = ns;
    s->timestamp_pending = 1;
}

static const struct wp_commit_timer_v1_interface commit_timer_impl = {
    .set_timestamp = commit_timer_set_timestamp,
    .destroy = commit_timer_destroy_req,
};

static void commit_timer_resource_destroy(struct wl_resource *res) {
    WmwlCommitTimerRes *t = wl_resource_get_user_data(res);
    if (t == NULL) return;
    if (t->surface != NULL && t->surface->commit_timer_res == res)
        t->surface->commit_timer_res = NULL;
    free(t);
}

static void commit_timing_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    .destroy = commit_timing_manager_destroy_req,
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

static void tearing_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void tearing_set_hint(struct wl_client *client, struct wl_resource *res, uint32_t hint) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->tearing_hint = hint;
    /* The hint is honored coarsely: an async request disables presentation
     * pacing for the scene until the next hint arrives. */
    g_host.tearing_async = hint == WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC;
}

static const struct wp_tearing_control_v1_interface tearing_impl = {
    .set_presentation_hint = tearing_set_hint,
    .destroy = tearing_destroy_req,
};

static void tearing_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL && s->tearing_res == res) s->tearing_res = NULL;
}

static void tearing_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    .destroy = tearing_manager_destroy_req,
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

static void xdg_output_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zxdg_output_v1_interface xdg_output_impl = {
    .destroy = xdg_output_destroy_req,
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

static void xdg_output_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    .destroy = xdg_output_manager_destroy_req,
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

static void dialog_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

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
    .destroy = dialog_destroy_req,
    .set_modal = dialog_set_modal,
    .unset_modal = dialog_unset_modal,
};

static void dialog_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL && s->dialog_res == res) s->dialog_res = NULL;
}

static void dialog_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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
    .destroy = dialog_manager_destroy_req,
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

typedef struct WmwlForeignExport {
    struct wl_list link;
    char handle[64];
    uint32_t surface_id;
} WmwlForeignExport;

static uint32_t foreign_handle_counter;

static const char *foreign_export(WmwlHost *h, uint32_t surface_id) {
    WmwlForeignExport *e = calloc(1, sizeof *e);
    if (e == NULL) return NULL;
    snprintf(e->handle, sizeof e->handle, "instantwm-%u", ++foreign_handle_counter);
    e->surface_id = surface_id;
    wl_list_insert(&h->foreign_exports, &e->link);
    return e->handle;
}

static uint32_t foreign_lookup(WmwlHost *h, const char *handle) {
    if (handle == NULL) return 0;
    WmwlForeignExport *e;
    wl_list_for_each(e, &h->foreign_exports, link) {
        if (strcmp(e->handle, handle) == 0) return e->surface_id;
    }
    return 0;
}

/* --- v1 --- */

static void foreign_exported_v1_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zxdg_exported_v1_interface exported_v1_impl = {
    .destroy = foreign_exported_v1_destroy_req,
};

static void foreign_exporter_v1_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void foreign_exporter_v1_export(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, struct wl_resource *surface) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    struct wl_resource *r = wl_resource_create(client, &zxdg_exported_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &exported_v1_impl, NULL, NULL);
    const char *handle = foreign_export(&g_host, s != NULL ? s->id : 0u);
    if (handle != NULL) zxdg_exported_v1_send_handle(r, handle);
}

static const struct zxdg_exporter_v1_interface exporter_v1_impl = {
    .destroy = foreign_exporter_v1_destroy_req,
    .export = foreign_exporter_v1_export,
};

static void foreign_imported_v1_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void foreign_imported_v1_set_parent(struct wl_client *client, struct wl_resource *res,
                                           struct wl_resource *surface) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    uint32_t *parent = wl_resource_get_user_data(res);
    if (s == NULL || parent == NULL || *parent == 0u) return;
    s->parent_id = *parent;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_PARENT;
    push_event(s->host, ev);
    mark_dirty(s->host);
}

static const struct zxdg_imported_v1_interface imported_v1_impl = {
    .destroy = foreign_imported_v1_destroy_req,
    .set_parent_of = foreign_imported_v1_set_parent,
};

static void imported_v1_resource_destroy(struct wl_resource *res) {
    uint32_t *p = wl_resource_get_user_data(res);
    if (p != NULL) zxdg_imported_v1_send_destroyed(res);
    free(p);
}

static void foreign_importer_v1_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void foreign_importer_v1_import(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, const char *handle) {
    (void)res;
    struct wl_resource *r = wl_resource_create(client, &zxdg_imported_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    uint32_t parent = foreign_lookup(&g_host, handle);
    if (parent == 0u) {
        /* Unknown handle: v1 has no error code, so the imported object stays
         * inert (set_parent_of ignores it). */
        wl_resource_set_implementation(r, &imported_v1_impl, NULL, NULL);
        return;
    }
    uint32_t *slot = malloc(sizeof *slot);
    if (slot == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    *slot = parent;
    wl_resource_set_implementation(r, &imported_v1_impl, slot, imported_v1_resource_destroy);
}

static const struct zxdg_importer_v1_interface importer_v1_impl = {
    .destroy = foreign_importer_v1_destroy_req,
    .import = foreign_importer_v1_import,
};

/* --- v2 (tokens are scoped per exporter; the handle string is the token) --- */

static void foreign_exported_v2_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zxdg_exported_v2_interface exported_v2_impl = {
    .destroy = foreign_exported_v2_destroy_req,
};

static void foreign_exporter_v2_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void foreign_exporter_v2_export(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, struct wl_resource *surface) {
    (void)res;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    struct wl_resource *r = wl_resource_create(client, &zxdg_exported_v2_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &exported_v2_impl, NULL, NULL);
    const char *handle = foreign_export(&g_host, s != NULL ? s->id : 0u);
    if (handle != NULL) zxdg_exported_v2_send_handle(r, handle);
}

static const struct zxdg_exporter_v2_interface exporter_v2_impl = {
    .destroy = foreign_exporter_v2_destroy_req,
    .export_toplevel = foreign_exporter_v2_export,
};

static void foreign_imported_v2_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void foreign_imported_v2_set_parent(struct wl_client *client, struct wl_resource *res,
                                           struct wl_resource *surface) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(surface);
    uint32_t *parent = wl_resource_get_user_data(res);
    if (s == NULL || parent == NULL || *parent == 0u) return;
    s->parent_id = *parent;
    WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
    ev.mode = WM_PROP_ID_PARENT;
    push_event(s->host, ev);
    mark_dirty(s->host);
}

static const struct zxdg_imported_v2_interface imported_v2_impl = {
    .destroy = foreign_imported_v2_destroy_req,
    .set_parent_of = foreign_imported_v2_set_parent,
};

static void imported_v2_resource_destroy(struct wl_resource *res) {
    uint32_t *p = wl_resource_get_user_data(res);
    if (p != NULL) zxdg_imported_v2_send_destroyed(res);
    free(p);
}

static void foreign_importer_v2_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void foreign_importer_v2_import(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, const char *handle) {
    struct wl_resource *r = wl_resource_create(client, &zxdg_imported_v2_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    uint32_t parent = foreign_lookup(&g_host, handle);
    if (parent == 0u) {
        wl_resource_post_error(res, ZXDG_IMPORTED_V2_ERROR_INVALID_SURFACE, "unknown handle");
        wl_resource_set_implementation(r, &imported_v2_impl, NULL, NULL);
        return;
    }
    uint32_t *slot = malloc(sizeof *slot);
    if (slot == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    *slot = parent;
    wl_resource_set_implementation(r, &imported_v2_impl, slot, imported_v2_resource_destroy);
}

static const struct zxdg_importer_v2_interface importer_v2_impl = {
    .destroy = foreign_importer_v2_destroy_req,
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
    int32_t offset_x, offset_y;
    int started;
    int ended;
    /* WM handshake: notified start, acknowledged mode (0 host direct,
     * 1 floating WM drag, 2 tiled WM drag) and terminal event sent. */
    int wm_notified;
    int wm_ack;
    int wm_finished;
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

static void toplevel_drag_clear_toplevel(WmwlToplevelDrag *drag) {
    /* Losing the attached toplevel (unmap/destroy/source loss) while a WM
     * drag is active cancels the runtime capture instead of committing it. */
    if (drag->toplevel != NULL && drag->wm_notified && !drag->wm_finished) {
        WmwlHost *h = drag->toplevel->host;
        if (h != NULL)
            toplevel_drag_push_release(h, drag->toplevel->id, WM_XDG_DRAG_CANCEL_CODE);
        drag->wm_finished = 1;
    }
    drag->toplevel = NULL;
    drag->offset_x = 0;
    drag->offset_y = 0;
}

static void toplevel_drag_resource_destroy(struct wl_resource *res) {
    WmwlToplevelDrag *drag = wl_resource_get_user_data(res);
    if (drag == NULL) return;
    if (drag->source != NULL) drag->source->drag_reserved = 0;
    wl_list_remove(&drag->link);
    free(drag);
}

static void toplevel_drag_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlToplevelDrag *drag = wl_resource_get_user_data(res);
    if (drag == NULL) { wl_resource_destroy(res); return; }
    if (drag->source != NULL && !drag->ended) {
        WmwlHost *h = &g_host;
        int active = drag->started && h->drag_active && h->drag_source == drag->source;
        if (!drag->started || active) {
            wl_resource_post_error(res, XDG_TOPLEVEL_DRAG_V1_ERROR_ONGOING_DRAG,
                                   "drag has not ended");
            return;
        }
        drag->ended = 1;
        toplevel_drag_clear_toplevel(drag);
    }
    wl_resource_destroy(res);
}

static void toplevel_drag_attach(struct wl_client *client, struct wl_resource *res,
                                 struct wl_resource *toplevel, int32_t x_offset, int32_t y_offset) {
    (void)client;
    WmwlToplevelDrag *drag = wl_resource_get_user_data(res);
    if (drag == NULL) return;
    if (drag->toplevel != NULL) {
        wl_resource_post_error(res, XDG_TOPLEVEL_DRAG_V1_ERROR_TOPLEVEL_ATTACHED,
                               "valid toplevel already attached");
        return;
    }
    WmwlSurface *s = wl_resource_get_user_data(toplevel);
    if (s == NULL || s->xdg_toplevel != toplevel || s->role != WM_ROLE_TOPLEVEL) return;
    drag->toplevel = s;
    drag->offset_x = x_offset;
    drag->offset_y = y_offset;
    toplevel_drag_sync(&g_host);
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

static void toplevel_drag_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void toplevel_drag_manager_get(struct wl_client *client, struct wl_resource *res,
                                      uint32_t id, struct wl_resource *data_source) {
    WmwlHost *h = &g_host;
    toplevel_drags_ensure();
    WmwlDataSource *src = data_source != NULL ? wl_resource_get_user_data(data_source) : NULL;
    if (src == NULL || src->resource == NULL || src->primary || src->kind != WM_DATA_WL
        || src->drag_reserved || h->selection_source == src || h->primary_source == src
        || (h->drag_active && h->drag_source == src)) {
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
    src->drag_reserved = 1;
    wl_list_insert(g_toplevel_drags.prev, &drag->link);
    wl_resource_set_implementation(r, &toplevel_drag_impl, drag, toplevel_drag_resource_destroy);
}

static const struct xdg_toplevel_drag_manager_v1_interface toplevel_drag_manager_impl = {
    .destroy = toplevel_drag_manager_destroy_req,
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
        if (drag->toplevel == s) toplevel_drag_clear_toplevel(drag);
    }
}

void toplevel_drag_source_gone(WmwlDataSource *src) {
    if (src == NULL || !g_toplevel_drags_ready) return;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        if (drag->source != src) continue;
        drag->source = NULL;
        drag->ended = 1;
        toplevel_drag_clear_toplevel(drag);
    }
}

void toplevel_drag_drag_started(WmwlHost *h, WmwlDataSource *src) {
    WmwlToplevelDrag *drag = toplevel_drag_for_source(src);
    if (drag == NULL) return;
    drag->started = 1;
    drag->ended = 0;
    drag->wm_notified = 0;
    drag->wm_ack = 0;
    drag->wm_finished = 0;
    toplevel_drag_sync(h);
}

void toplevel_drag_drag_ended(WmwlHost *h, WmwlDataSource *src) {
    WmwlToplevelDrag *drag = toplevel_drag_for_source(src);
    if (drag == NULL) return;
    if (h != NULL && drag->toplevel != NULL && drag->wm_notified && !drag->wm_finished) {
        toplevel_drag_push_release(h, drag->toplevel->id, WM_XDG_DRAG_DROP_CODE);
        drag->wm_finished = 1;
    }
    drag->ended = 1;
    toplevel_drag_clear_toplevel(drag);
}

void toplevel_drag_sync(WmwlHost *h) {
    if (h == NULL || !g_toplevel_drags_ready) return;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        if (drag->source == NULL) continue;
        int active = h->drag_active && h->drag_source == drag->source;
        if (active && !drag->started) drag->started = 1;
        if (drag->started && !active && !drag->ended) {
            drag->ended = 1;
            toplevel_drag_clear_toplevel(drag);
            continue;
        }
        if (!active || drag->ended || drag->toplevel == NULL) continue;
        WmwlSurface *s = drag->toplevel;
        if (!s->wm_mapped || s->xdg_toplevel == NULL || s->role != WM_ROLE_TOPLEVEL) continue;
        if (h->toplevel_drag_wm_enabled && !drag->wm_notified) {
            /* Ask Blood to own the drag before touching geometry. During the
             * round-trip the surface stays where the WM model placed it. */
            drag->wm_notified = 1;
            drag->wm_ack = 0;
            toplevel_drag_push_move_event(h, s->id, drag->offset_x, drag->offset_y);
            continue;
        }
        if (h->toplevel_drag_wm_enabled && drag->wm_notified && drag->wm_ack == 0)
            continue;
        if (drag->wm_ack == 1)
            continue; /* WM float drag drives geometry through Configure */
        int32_t nx = (int32_t)h->pointer_x - drag->offset_x;
        int32_t ny = (int32_t)h->pointer_y - drag->offset_y;
        if (s->sx != nx || s->sy != ny) {
            s->sx = nx;
            s->sy = ny;
            mark_dirty(h);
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
        if (!drag->wm_notified || drag->wm_finished || drag->toplevel == NULL) continue;
        drag->wm_ack = mode;
        found = 1;
    }
    if (found && mode == 0) toplevel_drag_sync(h);
    return found;
}

int toplevel_drag_surface_excluded(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL || !g_toplevel_drags_ready) return 0;
    while (s->role == WM_ROLE_SUBSURFACE && s->parent != NULL) s = s->parent;
    WmwlToplevelDrag *drag;
    wl_list_for_each(drag, &g_toplevel_drags, link) {
        if (drag->toplevel != s || drag->source == NULL || drag->ended) continue;
        if (h->drag_active && h->drag_source == drag->source) return 1;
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
