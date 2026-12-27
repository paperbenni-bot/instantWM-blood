/*
 * wayland_surface.c - wl_surface/compositor/region state plus subcompositor/subsurfaces.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

/* Region clamp/subtract policy is shared with backend/region.blood. */
typedef struct RegionBloodRect {
    int32_t x, y, w, h;
} RegionBloodRect;

_Static_assert(sizeof(RegionBloodRect) == sizeof(WmwlRegionRect), "RegionRect layout");
extern int32_t wmwl_region_bounds(int32_t x, int32_t y, int32_t w, int32_t h,
                                  RegionBloodRect *out);
extern uint32_t wmwl_region_subtract(const RegionBloodRect *rect, int32_t x, int32_t y,
                                     int32_t w, int32_t h, RegionBloodRect *out,
                                     size_t out_len);

/* xdg_surface window-geometry latch policy is shared with
 * backend/xdg_shell.blood (same layout as XdgGeometryState there). */
typedef struct XdgGeometryState {
    uint32_t has_geometry;
    int32_t geo_x, geo_y, geo_w, geo_h;
    uint32_t pending_valid;
    int32_t pending_x, pending_y, pending_w, pending_h;
} XdgGeometryState;

_Static_assert(sizeof(XdgGeometryState) == 40, "XdgGeometryState layout");
extern uint32_t wmwl_xdg_geometry_commit(XdgGeometryState *state);
/* Surface lifecycle policy is shared with backend/surface_lifecycle.blood.
 * These layouts mirror the @repr(C) Blood structs field for field. */
#define SURFACE_ROLE_OK 0u
#define SURFACE_ROLE_ERR_ALREADY_CONSTRUCTED 1u
#define SURFACE_ROLE_ERR_INVALID_POSITIONER 2u
#define SURFACE_ROLE_ERR_INVALID_POPUP_PARENT 3u
#define SURFACE_ROLE_ERR_BAD_SURFACE 4u
#define SURFACE_ROLE_ERR_BAD_PARENT 5u
#define SURFACE_ROLE_ERR_ROLE 6u

#define SURFACE_PEND_ACT_GEOMETRY_INVALID 1u
#define SURFACE_PEND_ACT_GEOMETRY_LATCHED 2u
#define SURFACE_PEND_ACT_INPUT_LATCHED 4u
#define SURFACE_PEND_ACT_OFFSET_CONSUMED 8u

#define SURFACE_APPLY_ACT_POPUP_INIT 1u
#define SURFACE_APPLY_ACT_POPUP_INSERT 2u
#define SURFACE_APPLY_ACT_INPUT_SYNC 4u
#define SURFACE_APPLY_ACT_LAYER_CONFIGURE 8u
#define SURFACE_APPLY_ACT_LAYER_MAP 16u
#define SURFACE_APPLY_ACT_LAYER_UNMAP 32u
#define SURFACE_APPLY_ACT_LOCK_RESIZE 64u
#define SURFACE_APPLY_ACT_LOCK_DIRTY 128u

#define SURFACE_HOLD_ACT_SWAP 1u
#define SURFACE_HOLD_ACT_PENDING_DETACH 2u
#define SURFACE_HOLD_ACT_DROP_HELD 4u
#define SURFACE_HOLD_ACT_ARM_RELEASE 8u

#define SURFACE_REF_INVALID 0u
#define SURFACE_REF_PARENT 1u
#define SURFACE_REF_SIBLING 2u

#define SURFACE_CACHE_ACT_ATTACH 1u
#define SURFACE_CACHE_ACT_INPUT 2u

#define SURFACE_COMMIT_ACT_CACHE 1u
#define SURFACE_COMMIT_ACT_APPLY_STAGED 2u
#define SURFACE_COMMIT_ACT_APPLY_CACHE 4u
#define SURFACE_COMMIT_ACT_APPLY_NOW 8u
#define SURFACE_COMMIT_ACT_APPLY_POSITION 16u
#define SURFACE_COMMIT_ACT_AFTER_APPLIED 32u
#define SURFACE_COMMIT_ACT_SYNC_ORIGINS 64u

#define SURFACE_TEARDOWN_ACT_CLEAR_CACHE 1u
#define SURFACE_TEARDOWN_ACT_CLEAR_STAGED 2u
#define SURFACE_TEARDOWN_ACT_DETACH_BUFFERS 4u
#define SURFACE_TEARDOWN_ACT_SEND_FRAMES 8u
#define SURFACE_TEARDOWN_ACT_UNPARENT_CHILDREN 16u
#define SURFACE_TEARDOWN_ACT_UNLINK_PARENT 32u
#define SURFACE_TEARDOWN_ACT_CLEAR_LOCK_REF 64u

#define SURFACE_UNPARENT_ACT_UNLINK 1u
#define SURFACE_UNPARENT_ACT_CLEAR_CACHE 2u
#define SURFACE_UNPARENT_ACT_CLEAR_STAGED 4u

#define SURFACE_RELEASE_ACT_DETACH 1u
#define SURFACE_RELEASE_ACT_SAME 2u
#define SURFACE_RELEASE_ACT_APPLY 4u
#define SURFACE_RELEASE_ACT_DROP_OLD 8u

typedef struct SurfacePendingState {
    uint32_t role;
    uint32_t has_geometry;
    int32_t geo_x, geo_y, geo_w, geo_h;
    uint32_t geo_pending_valid;
    int32_t geo_pending_x, geo_pending_y, geo_pending_w, geo_pending_h;
    uint32_t input_region_set;
    uint32_t input_pending;
    uint32_t input_pending_set;
    uint32_t input_count;
    uint32_t input_pending_count;
    int32_t buffer_transform;
    uint32_t buffer_transform_pending_valid;
    int32_t buffer_transform_pending;
    int32_t buffer_scale;
    uint32_t buffer_scale_pending_valid;
    int32_t buffer_scale_pending;
    uint32_t attach_offset_pending;
    int32_t attach_offset_x, attach_offset_y;
} SurfacePendingState;

typedef struct SubsurfaceCacheState {
    SurfacePendingState pending;
    uint32_t sub_pending_attach_valid;
    uint32_t sub_cached_valid;
    uint32_t sub_cached_buffer_set;
    uint32_t sub_cached_geometry_valid;
    int32_t sub_cached_geo_x, sub_cached_geo_y, sub_cached_geo_w, sub_cached_geo_h;
    uint32_t sub_cached_input_valid;
    uint32_t sub_cached_input_set;
    uint32_t sub_cached_input_count;
    uint32_t sub_cached_transform_valid;
    int32_t sub_cached_transform;
    uint32_t sub_cached_scale_valid;
    int32_t sub_cached_scale;
    uint32_t sub_cached_offset_valid;
    int32_t sub_cached_offset_x, sub_cached_offset_y;
    uint32_t fifo_wait_pending;
    uint32_t sub_position_pending;
    int32_t sub_x, sub_y;
    int32_t sub_pending_x, sub_pending_y;
} SubsurfaceCacheState;

typedef struct SurfacePoint {
    int32_t x, y;
} SurfacePoint;

typedef struct SubsurfacePlacePlan {
    uint32_t valid;
    int32_t pos;
    uint32_t below_parent;
} SubsurfacePlacePlan;

_Static_assert(sizeof(SurfacePendingState) == 100, "SurfacePendingState layout");
_Static_assert(sizeof(SubsurfaceCacheState) == 196, "SubsurfaceCacheState layout");
_Static_assert(sizeof(SurfacePoint) == 8, "SurfacePoint layout");
_Static_assert(sizeof(SubsurfacePlacePlan) == 12, "SubsurfacePlacePlan layout");

extern uint64_t wmwl_surface_role_xdg(uint32_t role, uint32_t has_xdg_surface);
extern uint64_t wmwl_surface_role_toplevel(uint32_t role);
extern uint64_t wmwl_surface_role_popup(uint32_t role, uint32_t positioner_ok, uint32_t parent_role);
extern uint64_t wmwl_surface_role_subsurface(uint32_t role, uint32_t has_subsurface_res, uint32_t parent_cycle);
extern uint64_t wmwl_surface_role_input_popup(uint32_t role, uint32_t input_popup_role, uint32_t same_client);
extern uint64_t wmwl_surface_role_cursor(uint32_t role, uint32_t associated);

extern uint32_t wmwl_surface_pending_geometry(SurfacePendingState *state, int32_t x, int32_t y, int32_t w, int32_t h);
extern uint32_t wmwl_surface_pending_input(SurfacePendingState *state, uint32_t has_region, uint32_t count);
extern uint32_t wmwl_surface_pending_transform(SurfacePendingState *state, int32_t transform);
extern uint32_t wmwl_surface_pending_scale(SurfacePendingState *state, int32_t scale);
extern uint32_t wmwl_surface_pending_offset(SurfacePendingState *state, int32_t x, int32_t y);
extern uint32_t wmwl_surface_pending_commit(SurfacePendingState *state);

extern int32_t wmwl_surface_logical_size(uint32_t has_geometry, int32_t geo, int32_t buffer_len, int32_t scale, int32_t fallback);
extern uint32_t wmwl_surface_transform_swaps(int32_t transform);
extern int32_t wmwl_surface_scale_factor(int32_t scale);

extern int32_t wmwl_layer_clamp_coord(int64_t value);
extern int32_t wmwl_layer_resolved_size(int32_t total, int32_t margin_a, int32_t margin_b);
extern void wmwl_surface_layer_place(int32_t output_w, int32_t output_h, int32_t w, int32_t h,
                                     uint32_t anchor, int32_t margin_top, int32_t margin_right,
                                     int32_t margin_bottom, int32_t margin_left, SurfacePoint *out);
extern void wmwl_surface_layer_resolve(int32_t output_w, int32_t output_h, int32_t want_w,
                                       int32_t want_h, uint32_t anchor, int32_t margin_top,
                                       int32_t margin_right, int32_t margin_bottom,
                                       int32_t margin_left, SurfacePoint *out);

extern uint64_t wmwl_surface_popup_apply_plan(uint32_t ever_committed, uint32_t has_xdg_popup,
                                              uint32_t has_xdg_surface, uint32_t buffer_present,
                                              uint32_t configured, uint32_t listed,
                                              uint32_t input_popup);
extern uint32_t wmwl_surface_layer_apply_plan(uint32_t layer_configured, uint32_t buffer_present,
                                              uint32_t layer_mapped);
extern uint32_t wmwl_surface_lock_apply_plan(uint32_t buffer_present);

extern void wmwl_subsurface_place_plan(uint32_t ref_kind, int32_t ref_idx, uint32_t ref_below,
                                       int32_t pending_below, uint32_t above,
                                       SubsurfacePlacePlan *out);
extern uint32_t wmwl_subsurface_effective_sync(uint32_t role, uint32_t self_sync,
                                               uint32_t parent_effective_sync);
extern uint32_t wmwl_subsurface_child_flush(uint32_t parent_effective_sync, uint32_t child_sync);
extern int32_t wmwl_subsurface_below_clamp(int32_t pending_below, int32_t count);
extern uint32_t wmwl_subsurface_position_commit(uint32_t pending, int32_t pending_x,
                                                int32_t pending_y, int32_t cur_x, int32_t cur_y,
                                                SurfacePoint *out);
extern uint32_t wmwl_subsurface_commit_plan(uint32_t role, uint32_t effective_sync,
                                            uint32_t pending_attach_valid, uint32_t cached_valid);
extern uint32_t wmwl_subsurface_cache_record(SubsurfaceCacheState *state);
extern uint32_t wmwl_subsurface_cache_load(SubsurfaceCacheState *state);
extern uint32_t wmwl_surface_commit_hold_plan(uint32_t attach_pending, uint32_t attach_same,
                                              uint32_t ext_hold, uint32_t has_buffer,
                                              uint32_t has_held);
extern uint32_t wmwl_surface_release_pending_plan(uint32_t pending_detach, uint32_t has_pending,
                                                  uint32_t pending_same, uint32_t has_buffer);
extern uint32_t wmwl_surface_teardown_plan(uint32_t has_cached, uint32_t has_staged,
                                           uint32_t has_buffers, uint32_t has_frame_callbacks,
                                           uint32_t has_children, uint32_t has_parent,
                                           uint32_t has_lock_ref);
extern uint32_t wmwl_surface_destroy_emit(uint32_t map_requested, uint32_t destroy_emitted);
extern uint32_t wmwl_subsurface_unparent_plan(uint32_t parented, uint32_t has_cached,
                                              uint32_t has_staged);

int surface_stage_geometry(WmwlSurface *s, int32_t x, int32_t y, int32_t w, int32_t h);
void surface_layer_resolve_size(WmwlSurface *s);
void layer_surface_place(WmwlSurface *s);

static SurfacePendingState surface_pending_read(const WmwlSurface *s) {
    SurfacePendingState st;
    memset(&st, 0, sizeof st);
    st.role = (uint32_t)s->role;
    st.has_geometry = s->has_geometry ? 1u : 0u;
    st.geo_x = s->geo_x; st.geo_y = s->geo_y; st.geo_w = s->geo_w; st.geo_h = s->geo_h;
    st.geo_pending_valid = s->geo_pending_valid ? 1u : 0u;
    st.geo_pending_x = s->geo_pending_x; st.geo_pending_y = s->geo_pending_y;
    st.geo_pending_w = s->geo_pending_w; st.geo_pending_h = s->geo_pending_h;
    st.input_region_set = s->input_region_set ? 1u : 0u;
    st.input_pending = s->input_pending ? 1u : 0u;
    st.input_pending_set = s->input_pending_set ? 1u : 0u;
    st.input_count = s->input_count > 0 ? (uint32_t)s->input_count : 0u;
    st.input_pending_count = s->input_pending_count > 0 ? (uint32_t)s->input_pending_count : 0u;
    st.buffer_transform = s->buffer_transform;
    st.buffer_transform_pending_valid = s->buffer_transform_pending_valid ? 1u : 0u;
    st.buffer_transform_pending = s->buffer_transform_pending;
    st.buffer_scale = s->buffer_scale;
    st.buffer_scale_pending_valid = s->buffer_scale_pending_valid ? 1u : 0u;
    st.buffer_scale_pending = s->buffer_scale_pending;
    st.attach_offset_pending = s->attach_offset_pending ? 1u : 0u;
    st.attach_offset_x = s->attach_offset_x;
    st.attach_offset_y = s->attach_offset_y;
    return st;
}

static void surface_pending_write(WmwlSurface *s, const SurfacePendingState *st) {
    s->has_geometry = st->has_geometry != 0u ? 1 : 0;
    s->geo_x = st->geo_x; s->geo_y = st->geo_y; s->geo_w = st->geo_w; s->geo_h = st->geo_h;
    s->geo_pending_valid = st->geo_pending_valid != 0u ? 1 : 0;
    s->geo_pending_x = st->geo_pending_x; s->geo_pending_y = st->geo_pending_y;
    s->geo_pending_w = st->geo_pending_w; s->geo_pending_h = st->geo_pending_h;
    s->input_region_set = st->input_region_set != 0u ? 1 : 0;
    s->input_pending = st->input_pending != 0u ? 1 : 0;
    s->input_pending_set = st->input_pending_set != 0u ? 1 : 0;
    s->input_count = (int)st->input_count;
    s->input_pending_count = (int)st->input_pending_count;
    s->buffer_transform = st->buffer_transform;
    s->buffer_transform_pending_valid = st->buffer_transform_pending_valid != 0u ? 1 : 0;
    s->buffer_transform_pending = st->buffer_transform_pending;
    s->buffer_scale = st->buffer_scale;
    s->buffer_scale_pending_valid = st->buffer_scale_pending_valid != 0u ? 1 : 0;
    s->buffer_scale_pending = st->buffer_scale_pending;
    s->attach_offset_pending = st->attach_offset_pending != 0u ? 1 : 0;
    s->attach_offset_x = st->attach_offset_x;
    s->attach_offset_y = st->attach_offset_y;
}

static SubsurfaceCacheState subsurface_cache_read(const WmwlSurface *s) {
    SubsurfaceCacheState st;
    memset(&st, 0, sizeof st);
    st.pending = surface_pending_read(s);
    st.sub_pending_attach_valid = s->sub_pending_attach_valid ? 1u : 0u;
    st.sub_cached_valid = s->sub_cached_valid ? 1u : 0u;
    st.sub_cached_buffer_set = s->sub_cached_buffer_set ? 1u : 0u;
    st.sub_cached_geometry_valid = s->sub_cached_geometry_valid ? 1u : 0u;
    st.sub_cached_geo_x = s->sub_cached_geo_x; st.sub_cached_geo_y = s->sub_cached_geo_y;
    st.sub_cached_geo_w = s->sub_cached_geo_w; st.sub_cached_geo_h = s->sub_cached_geo_h;
    st.sub_cached_input_valid = s->sub_cached_input_valid ? 1u : 0u;
    st.sub_cached_input_set = s->sub_cached_input_set ? 1u : 0u;
    st.sub_cached_input_count = s->sub_cached_input_count > 0 ? (uint32_t)s->sub_cached_input_count : 0u;
    st.sub_cached_transform_valid = s->sub_cached_transform_valid ? 1u : 0u;
    st.sub_cached_transform = s->sub_cached_transform;
    st.sub_cached_scale_valid = s->sub_cached_scale_valid ? 1u : 0u;
    st.sub_cached_scale = s->sub_cached_scale;
    st.sub_cached_offset_valid = s->sub_cached_offset_valid ? 1u : 0u;
    st.sub_cached_offset_x = s->sub_cached_offset_x;
    st.sub_cached_offset_y = s->sub_cached_offset_y;
    st.fifo_wait_pending = s->fifo_wait_pending ? 1u : 0u;
    st.sub_position_pending = s->sub_position_pending ? 1u : 0u;
    st.sub_x = s->sub_x; st.sub_y = s->sub_y;
    st.sub_pending_x = s->sub_pending_x; st.sub_pending_y = s->sub_pending_y;
    return st;
}

static void subsurface_cache_write(WmwlSurface *s, const SubsurfaceCacheState *st) {
    surface_pending_write(s, &st->pending);
    s->sub_pending_attach_valid = st->sub_pending_attach_valid != 0u ? 1 : 0;
    s->sub_cached_valid = st->sub_cached_valid != 0u ? 1 : 0;
    s->sub_cached_buffer_set = st->sub_cached_buffer_set != 0u ? 1 : 0;
    s->sub_cached_geometry_valid = st->sub_cached_geometry_valid != 0u ? 1 : 0;
    s->sub_cached_geo_x = st->sub_cached_geo_x; s->sub_cached_geo_y = st->sub_cached_geo_y;
    s->sub_cached_geo_w = st->sub_cached_geo_w; s->sub_cached_geo_h = st->sub_cached_geo_h;
    s->sub_cached_input_valid = st->sub_cached_input_valid != 0u ? 1 : 0;
    s->sub_cached_input_set = st->sub_cached_input_set != 0u ? 1 : 0;
    s->sub_cached_input_count = (int)st->sub_cached_input_count;
    s->sub_cached_transform_valid = st->sub_cached_transform_valid != 0u ? 1 : 0;
    s->sub_cached_transform = st->sub_cached_transform;
    s->sub_cached_scale_valid = st->sub_cached_scale_valid != 0u ? 1 : 0;
    s->sub_cached_scale = st->sub_cached_scale;
    s->sub_cached_offset_valid = st->sub_cached_offset_valid != 0u ? 1 : 0;
    s->sub_cached_offset_x = st->sub_cached_offset_x;
    s->sub_cached_offset_y = st->sub_cached_offset_y;
    s->fifo_wait_pending = st->fifo_wait_pending != 0u ? 1 : 0;
    s->sub_position_pending = st->sub_position_pending != 0u ? 1 : 0;
    s->sub_x = st->sub_x; s->sub_y = st->sub_y;
    s->sub_pending_x = st->sub_pending_x; s->sub_pending_y = st->sub_pending_y;
}
extern uint32_t wmwl_xwl_surface_commit_serial(XwlSurfaceAssocState *state);
typedef struct WmwlFrameCallback {
    struct wl_list link;
    struct wl_resource *resource;
} WmwlFrameCallback;
/* Window geometry origin (defined with the surface state below): the buffer
 * of a surface can start left/above the window the WM placed. */
int32_t surface_geo_x(WmwlSurface *s);
int32_t surface_geo_y(WmwlSurface *s);
/* wayland_desktop.c: apply a pending layer_surface.set_layer at commit. */
void layer_surface_commit(WmwlSurface *s);
/* wayland_input_ext.c: latch pointer-constraint set_region at commit. */
void pointer_constraint_commit(WmwlSurface *s);
/* wayland_image_capture.c: cursor hot-spot/content changes. */
void image_capture_cursor_changed(WmwlHost *h);


/* ------------------------------------------------------------------------- */
/* Surface state                                                              */
/* ------------------------------------------------------------------------- */

static void frame_callback_resource_destroy(struct wl_resource *res) {
    WmwlFrameCallback *cb = wl_resource_get_user_data(res);
    if (cb == NULL) return;
    wl_list_remove(&cb->link);
    free(cb);
}

void surface_send_frame_done(WmwlSurface *s, uint32_t time) {
    WmwlFrameCallback *cb, *tmp;
    wl_list_for_each_safe(cb, tmp, &s->frame_callbacks, link) {
        /* Destroying the resource runs frame_callback_resource_destroy, which
         * unlinks and frees cb: every callback is answered exactly once. */
        NESTED_DEBUG("frame callback done surface=%u time=%u\n", (unsigned)s->id, (unsigned)time);
        wl_callback_send_done(cb->resource, time);
        wl_resource_destroy(cb->resource);
    }
}

void stack_remove(WmwlSurface *s) {
    if (s->in_stack) {
        wl_list_remove(&s->link_stack);
        wl_list_init(&s->link_stack);
        s->in_stack = 0;
    }
}

void layer_remove(WmwlSurface *s) {
    if (s->layer_mapped) {
        wl_list_remove(&s->link_layer);
        wl_list_init(&s->link_layer);
        s->layer_mapped = 0;
    }
}

void popup_remove(WmwlSurface *s) {
    if (!wl_list_empty(&s->link_popup)) {
        wl_list_remove(&s->link_popup);
        wl_list_init(&s->link_popup);
    }
    popup_grab_forget(s->host, s);
}

void focus_clear_if(WmwlHost *h, WmwlSurface *s) {
    if (h->focused == s) {
        h->focused = NULL;
        keyboard_focus_update(h);
    }
}

void surface_emit_destroy(WmwlSurface *s) {
    uint32_t plan = wmwl_surface_destroy_emit(
        s->map_requested ? 1u : 0u, s->destroy_emitted ? 1u : 0u);
    s->destroy_emitted = (plan & 1u) != 0u ? 1 : 0;
    if ((plan & 2u) != 0u) {
        push_event(s->host, event_new(WM_EVENT_DESTROY_NOTIFY, s->id));
    }
}

static void surface_detach_buffer(WmwlSurface *s) {
    if (s->buffer != NULL) {
        WmwlBuffer *b = s->buffer;
        /* Clear the surface field first: buffer_drop_surface_ref can free a
         * resource-less buffer. */
        s->buffer = NULL;
        NESTED_DEBUG("detach buffer surface=%u\n", (unsigned)s->id);
        buffer_drop_surface_ref(b, s);
    }
    if (s->held_prev != NULL) {
        WmwlBuffer *b = s->held_prev;
        s->held_prev = NULL;
        NESTED_DEBUG("detach held buffer surface=%u\n", (unsigned)s->id);
        buffer_drop_surface_ref(b, s);
    }
    if (s->pending_buffer != NULL) {
        WmwlBuffer *b = s->pending_buffer;
        s->pending_buffer = NULL;
        NESTED_DEBUG("detach pending buffer surface=%u\n", (unsigned)s->id);
        buffer_drop_surface_ref(b, s);
    }
    s->drawable = 0;
}

/* Sever the back pointers of protocol objects owned by surface extension
 * modules (they are client-destroyed, so they can outlive the wl_surface).
 * Request handlers check their context/surface pointer for NULL first.
 * viewport/alpha/fifo/commit-timer use small context objects so requests on
 * them after the surface died can still raise the protocol's no_surface /
 * surface_destroyed error; content-type and tearing become inert. */
static void surface_orphan_ext_resources(WmwlSurface *s) {
    surface_ext_surface_gone(s);
    struct wl_resource *owned[2] = { s->content_type_res, s->tearing_res };
    for (size_t i = 0; i < sizeof owned / sizeof owned[0]; i++) {
        if (owned[i] != NULL) wl_resource_set_user_data(owned[i], NULL);
    }
    s->content_type_res = NULL;
    s->tearing_res = NULL;
}

static void input_region_free(WmwlRegionRect **rects, int *count) {
    free(*rects);
    *rects = NULL;
    *count = 0;
}

static WmwlRegionRect *input_region_copy(WmwlRegion *r, int *out_count) {
    *out_count = 0;
    if (r == NULL || r->count <= 0) return NULL;
    /* Bound the copy: the protocol has no limit on region rectangles, but a
     * surface's input region is a hit-test helper, not unbounded storage. */
    int n = r->count > 256 ? 256 : r->count;
    WmwlRegionRect *copy = calloc((size_t)n, sizeof *copy);
    if (copy == NULL) return NULL;
    int kept = 0;
    for (int i = 0; i < n; i++) {
        WmwlRegionRect rect = r->rects[i];
        if (rect.w <= 0 || rect.h <= 0) continue;
        copy[kept++] = rect;
    }
    *out_count = kept;
    return copy;
}

/* ------------------------------------------------------------------------- */
/* Subsurface tree + synchronized commit cache                               */
/* ------------------------------------------------------------------------- */

/* Effective synchronization uses the recursive Wayland rule: a subsurface is
 * synchronized when its own mode is synchronized, or when its parent is a
 * synchronized subsurface (the main surface is always desynchronized). */
int surface_effectively_sync(WmwlSurface *s) {
    uint32_t effective = 0u;
    while (s != NULL && s->role == WM_ROLE_SUBSURFACE) {
        effective = wmwl_subsurface_effective_sync(
            (uint32_t)s->role, s->sub_sync_mode ? 1u : 0u, effective);
        s = s->parent;
    }
    return effective != 0u ? 1 : 0;
}

/* Global buffer origin of a surface (see wayland_host.h). Subsurfaces have no
 * xdg window geometry, so their relative offsets chain through the parent. */
void surface_origin(WmwlSurface *s, int32_t *x, int32_t *y) {
    int32_t out_x = 0, out_y = 0;
    if (s != NULL) {
        if (s->role == WM_ROLE_SUBSURFACE && s->parent != NULL) {
            int32_t px = 0, py = 0;
            surface_origin(s->parent, &px, &py);
            out_x = layer_clamp_coord((int64_t)px + (int64_t)s->sub_x);
            out_y = layer_clamp_coord((int64_t)py + (int64_t)s->sub_y);
        } else {
            out_x = layer_clamp_coord((int64_t)s->sx - (int64_t)surface_geo_x(s));
            out_y = layer_clamp_coord((int64_t)s->sy - (int64_t)surface_geo_y(s));
        }
    }
    if (x != NULL) *x = out_x;
    if (y != NULL) *y = out_y;
}

/* Keep child->sx/sy mirrored to global buffer origins so existing coordinate
 * consumers (touch, tablet, drag-and-drop, pointer constraints) agree with
 * the recursive hit test without duplicating tree walks everywhere. */
void surface_sync_origins(WmwlHost *h) {
    if (h == NULL) return;
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role != WM_ROLE_SUBSURFACE || s->parent == NULL) continue;
        int32_t ox = 0, oy = 0;
        surface_origin(s, &ox, &oy);
        s->sx = ox;
        s->sy = oy;
    }
}

WmwlSurface *surface_root(WmwlSurface *s) {
    int guard = 0;
    while (s != NULL && s->role == WM_ROLE_SUBSURFACE && s->parent != NULL
           && guard++ < 4096)
        s = s->parent;
    return s;
}

static void surface_release_uncommitted_buffer(WmwlSurface *s, WmwlBuffer *b) {
    if (b == NULL) return;
    if (b == s->buffer || b == s->held_prev || b == s->pending_buffer
        || b == s->sub_pending_attach_buffer || b == s->sub_cached_buffer)
        return;
    if (b->resource == NULL) {
        buffer_maybe_free_orphan(b);
        return;
    }
    /* Cached (committed but not yet applied) buffers carry a busy release
     * token; dropping them releases the client. Uncommitted staged buffers
     * have busy=0 here, so this is a no-op for them. */
    buffer_drop_surface_ref(b, s);
}

static void subsurface_clear_cached(WmwlSurface *s) {
    if (s == NULL) return;
    WmwlBuffer *cb = s->sub_cached_buffer;
    s->sub_cached_buffer = NULL;
    s->sub_cached_buffer_set = 0;
    if (s->sub_cached_input_rects != NULL) {
        free(s->sub_cached_input_rects);
        s->sub_cached_input_rects = NULL;
    }
    s->sub_cached_input_valid = 0;
    s->sub_cached_input_set = 0;
    s->sub_cached_input_count = 0;
    s->sub_cached_offset_valid = 0;
    s->sub_cached_offset_x = 0;
    s->sub_cached_offset_y = 0;
    s->sub_cached_geometry_valid = 0;
    s->sub_cached_transform_valid = 0;
    s->sub_cached_scale_valid = 0;
    s->sub_cached_vp_reset = 0;
    s->sub_cached_vp_src = 0;
    s->sub_cached_vp_dst = 0;
    s->sub_cached_alpha_pending = 0;
    s->sub_cached_content_pending = 0;
    s->sub_cached_fifo_set = 0;
    s->sub_cached_deadline = 0;
    s->sub_cached_valid = 0;
    surface_release_uncommitted_buffer(s, cb);
}

static void subsurface_clear_staged_attach(WmwlSurface *s) {
    if (s == NULL) return;
    WmwlBuffer *pb = s->sub_pending_attach_buffer;
    s->sub_pending_attach_buffer = NULL;
    s->sub_pending_attach_valid = 0;
    surface_release_uncommitted_buffer(s, pb);
}

static void subsurface_unlink_from_parent(WmwlSurface *s) {
    WmwlSurface *p = s->parent;
    if (p == NULL) return;
    if (s->sub_committed_listed) {
        int idx = 0, was_below = 0;
        WmwlSurface *it;
        wl_list_for_each(it, &p->subsurfaces, link_sub) {
            if (it == s) { was_below = idx < p->sub_parent_below; break; }
            idx++;
        }
        wl_list_remove(&s->link_sub);
        wl_list_init(&s->link_sub);
        s->sub_committed_listed = 0;
        if (was_below && p->sub_parent_below > 0) p->sub_parent_below--;
    }
    if (s->sub_pending_listed) {
        int idx = 0, was_below = 0;
        WmwlSurface *it;
        wl_list_for_each(it, &p->sub_pending_children, link_sub_pending) {
            if (it == s) { was_below = idx < p->sub_pending_below; break; }
            idx++;
        }
        wl_list_remove(&s->link_sub_pending);
        wl_list_init(&s->link_sub_pending);
        s->sub_pending_listed = 0;
        if (was_below && p->sub_pending_below > 0) p->sub_pending_below--;
    }
    s->parent = NULL;
}

static int surface_has_cached_state(const WmwlSurface *s) {
    return s->sub_cached_valid || s->sub_cached_buffer_set || s->sub_cached_buffer != NULL
        || s->sub_cached_input_rects != NULL || s->sub_cached_input_valid
        || s->sub_cached_input_set || s->sub_cached_input_count
        || s->sub_cached_geometry_valid || s->sub_cached_transform_valid
        || s->sub_cached_scale_valid || s->sub_cached_offset_valid
        || s->sub_cached_vp_reset || s->sub_cached_vp_src || s->sub_cached_vp_dst
        || s->sub_cached_vp_psrc_valid || s->sub_cached_vp_pdst_valid
        || s->sub_cached_alpha_pending || s->sub_cached_content_pending
        || s->sub_cached_fifo_set || s->sub_cached_deadline != 0u;
}

static int surface_has_staged_attach(const WmwlSurface *s) {
    return s->sub_pending_attach_valid || s->sub_pending_attach_buffer != NULL;
}

static int surface_has_buffers(const WmwlSurface *s) {
    return s->buffer != NULL || s->held_prev != NULL || s->pending_buffer != NULL
        || s->drawable;
}

static int surface_has_children(WmwlHost *h, WmwlSurface *parent) {
    if (h == NULL || parent == NULL) return 0;
    WmwlSurface *it;
    wl_list_for_each(it, &h->surfaces, link) {
        if (it != parent && it->parent == parent) return 1;
    }
    return 0;
}

static int surface_has_lock_ref(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL || h->session_lock == NULL) return 0;
    WmwlLockSurface *ls;
    wl_list_for_each(ls, &h->session_lock->surfaces, link) {
        if (ls->surface == s) return 1;
    }
    return 0;
}

static void subsurface_unparent_children(WmwlHost *h, WmwlSurface *parent) {
    if (h == NULL || parent == NULL) return;
    WmwlSurface *it;
    wl_list_for_each(it, &h->surfaces, link) {
        if (it == parent || it->parent != parent) continue;
        uint32_t plan = wmwl_subsurface_unparent_plan(
            1u, surface_has_cached_state(it) ? 1u : 0u,
            surface_has_staged_attach(it) ? 1u : 0u);
        if ((plan & SURFACE_UNPARENT_ACT_UNLINK) != 0u)
            subsurface_unlink_from_parent(it);
        if ((plan & SURFACE_UNPARENT_ACT_CLEAR_CACHE) != 0u)
            subsurface_clear_cached(it);
        if ((plan & SURFACE_UNPARENT_ACT_CLEAR_STAGED) != 0u)
            subsurface_clear_staged_attach(it);
    }
}

static void surface_free(WmwlSurface *s) {
    WmwlHost *h = s->host;
    uint32_t teardown_plan = wmwl_surface_teardown_plan(
        surface_has_cached_state(s) ? 1u : 0u,
        surface_has_staged_attach(s) ? 1u : 0u,
        surface_has_buffers(s) ? 1u : 0u,
        !wl_list_empty(&s->frame_callbacks) ? 1u : 0u,
        surface_has_children(h, s) ? 1u : 0u,
        s->parent != NULL ? 1u : 0u,
        surface_has_lock_ref(h, s) ? 1u : 0u);
    NESTED_DEBUG("surface destroy id=%u role=%d\n", (unsigned)s->id, s->role);
    xwl_surface_gone(h, s);
    sync_surface_reset(s);
    surface_ext_free(s);
    toplevel_ext_unmap(s);
    stack_remove(s);
    layer_remove(s);
    popup_remove(s);
    /* Make an outliving wl_subsurface object inert before the surface goes. */
    if (s->subsurface_res != NULL) {
        wl_resource_set_user_data(s->subsurface_res, NULL);
        s->subsurface_res = NULL;
    }
    if (h->open && h->display != NULL) popup_dismiss_tree(h, s);
    focus_clear_if(h, s);
    if (h->lock_focus == s) h->lock_focus = NULL;
    if (h->drag_focus == s) { drag_offer_end(h, 0); h->drag_focus = NULL; }
    input_region_free(&s->input_rects, &s->input_count);
    input_region_free(&s->input_pending_rects, &s->input_pending_count);
    s->input_pending = 0;
    if (h->hover_win == s->id) h->hover_win = 0;
    /* Drop any remaining references before the surface goes away. */
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (p->focused == s) p->focused = NULL;
    }
    WmwlKbd *k;
    wl_list_for_each(k, &h->keyboard_resources, link) {
        if (k->focused == s) k->focused = NULL;
    }
    WmwlSurface *root = surface_root(s);
    if (root != NULL && root->role == WM_ROLE_CURSOR) {
        mark_dirty(h);
        image_capture_cursor_changed(h);
    }
    if ((teardown_plan & SURFACE_TEARDOWN_ACT_CLEAR_CACHE) != 0u)
        subsurface_clear_cached(s);
    if ((teardown_plan & SURFACE_TEARDOWN_ACT_CLEAR_STAGED) != 0u)
        subsurface_clear_staged_attach(s);
    if ((teardown_plan & SURFACE_TEARDOWN_ACT_DETACH_BUFFERS) != 0u)
        surface_detach_buffer(s);
    if ((teardown_plan & SURFACE_TEARDOWN_ACT_SEND_FRAMES) != 0u)
        surface_send_frame_done(s, now_ms());
    if ((teardown_plan & SURFACE_TEARDOWN_ACT_UNPARENT_CHILDREN) != 0u)
        subsurface_unparent_children(h, s);
    if ((teardown_plan & SURFACE_TEARDOWN_ACT_UNLINK_PARENT) != 0u)
        subsurface_unlink_from_parent(s);
    /* Lock surfaces outlive their wl_surface; forget the back pointer so
     * their destructor cannot touch freed memory. */
    if ((teardown_plan & SURFACE_TEARDOWN_ACT_CLEAR_LOCK_REF) != 0u &&
        h->session_lock != NULL) {
        WmwlLockSurface *ls;
        wl_list_for_each(ls, &h->session_lock->surfaces, link) {
            if (ls->surface == s) ls->surface = NULL;
        }
    }
    if (s->xwl_surface_res != NULL) {
        struct wl_resource *r = s->xwl_surface_res;
        s->xwl_surface_res = NULL;
        wl_resource_set_user_data(r, NULL);
        wl_resource_destroy(r);
    }
    if (s->decoration_res != NULL) {
        struct wl_resource *r = s->decoration_res;
        s->decoration_res = NULL;
        wl_resource_destroy(r);
    }
    if (s->fractional_scale_res != NULL) {
        struct wl_resource *r = s->fractional_scale_res;
        s->fractional_scale_res = NULL;
        wl_resource_destroy(r);
    }
    /* Constraint objects reference the surface: make them inert but keep the
     * client resources alive so their later destroy requests stay valid. */
    pointer_constraint_surface_gone(s);
    /* Surface extension objects (viewport, fifo, commit timer, ...) keep the
     * surface in their user data and may legally outlive it: make them inert
     * so a later request or destroy cannot reach freed memory. A held fifo
     * barrier therefore never outlives its surface. */
    surface_orphan_ext_resources(s);
    free(s->configure_serials);
    free(s->title);
    free(s->app_id);
    wl_list_remove(&s->link);
    free(s);
}

static void surface_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    /* Still focused clients get their leave now, with the live surface; the
     * focus bookkeeping below then has nothing left to marshal. */
    surface_focus_leave(s->host, s);
    s->resource = NULL;
    idle_surface_gone(res);
    surface_emit_destroy(s);
    /* If a role object outlived its wl_surface (a client bug), tear it down
     * first so its handlers still see a live surface. */
    if (s->xdg_toplevel != NULL) {
        struct wl_resource *r = s->xdg_toplevel;
        s->xdg_toplevel = NULL;
        wl_resource_destroy(r);
    }
    if (s->xdg_popup != NULL) {
        struct wl_resource *r = s->xdg_popup;
        s->xdg_popup = NULL;
        wl_resource_destroy(r);
    }
    if (s->layer_surface != NULL) {
        struct wl_resource *r = s->layer_surface;
        s->layer_surface = NULL;
        wl_resource_destroy(r);
    }
    if (s->xdg_surface != NULL) {
        struct wl_resource *r = s->xdg_surface;
        s->xdg_surface = NULL;
        wl_resource_destroy(r);
    }
    surface_free(s);
}

/* --- wl_surface requests --- */
/* Pure transition model: wayland_commit.blood (attach/commit/hold/map/unmap).
 * The live path below stays C; the native test drives it through the protocol
 * and compares each state snapshot against the model. */

static void surface_assign_buffer(WmwlSurface *s, WmwlBuffer *nb);

static void surface_attach_req(struct wl_client *client, struct wl_resource *res,
                               struct wl_resource *buffer, int32_t x, int32_t y) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if (s->role == WM_ROLE_NONE) NESTED_DEBUG("attach roleless surface id=%u buffer=%p\n", (unsigned)s->id, (void *)buffer);
    WmwlBuffer *nb = buffer != NULL ? wl_resource_get_user_data(buffer) : NULL;
    NESTED_DEBUG("attach surface=%u buffer=%p\n", (unsigned)s->id, (void *)nb);
    /* wl_surface.attach x/y is the buffer-origin delta (replaced by
     * wl_surface.offset in v5; non-zero x/y on a v5 surface is a protocol
     * error and ignored for state). Cursor surfaces use the committed delta
     * to decrement their hotspot like Smithay/Anvil. */
    if (wl_resource_get_version(res) >= 5) {
        if (x != 0 || y != 0) {
            wl_resource_post_error(res, WL_SURFACE_ERROR_INVALID_OFFSET,
                                   "attach x/y must be zero on wl_surface v5+");
            return;
        }
    } else if (x != 0 || y != 0) {
        SurfacePendingState st = surface_pending_read(s);
        (void)wmwl_surface_pending_offset(&st, x, y);
        surface_pending_write(s, &st);
    }
    if (s->role == WM_ROLE_SUBSURFACE) {
        /* Subsurface attaches are cached per commit: synchronized surfaces
         * must keep the previous committed buffer until the parent applies,
         * and desynchronized ones apply their staged attach at child commit. */
        WmwlBuffer *old = s->sub_pending_attach_buffer;
        s->sub_pending_attach_buffer = nb;
        s->sub_pending_attach_valid = 1;
        if (old != NULL && old != nb) buffer_maybe_free_orphan(old);
        return;
    }
    surface_assign_buffer(s, nb);
    mark_dirty(s->host);
}

static void surface_damage_req(struct wl_client *client, struct wl_resource *res,
                               int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)res; (void)x; (void)y; (void)w; (void)h;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) mark_dirty(s->host);
}

static void surface_frame_req(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    struct wl_resource *cbr = wl_resource_create(client, &wl_callback_interface, 1, id);
    if (cbr == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlFrameCallback *cb = calloc(1, sizeof *cb);
    if (cb == NULL) {
        wl_resource_destroy(cbr);
        wl_client_post_no_memory(client);
        return;
    }
    cb->resource = cbr;
    wl_list_insert(&s->frame_callbacks, &cb->link);
    wl_resource_set_implementation(cbr, NULL, cb, frame_callback_resource_destroy);
    /* A frame request without a following commit still deserves an answer:
     * the next present completes it. Without this an idle session could
     * leave a client waiting for frame done forever. */
    mark_dirty(s->host);
}

static void surface_set_opaque_region(struct wl_client *client, struct wl_resource *res,
                                      struct wl_resource *region) {
    (void)client; (void)res; (void)region;
}

static void surface_set_input_region(struct wl_client *client, struct wl_resource *res,
                                     struct wl_resource *region) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    input_region_free(&s->input_pending_rects, &s->input_pending_count);
    int has_region = region != NULL;
    WmwlRegionRect *copy = NULL;
    int copy_count = 0;
    if (has_region) {
        WmwlRegion *r = region_of(region);
        copy = input_region_copy(r, &copy_count);
    }
    SurfacePendingState st = surface_pending_read(s);
    (void)wmwl_surface_pending_input(
        &st, has_region ? 1u : 0u,
        copy_count > 0 ? (uint32_t)copy_count : 0u);
    surface_pending_write(s, &st);
    s->input_pending_rects = copy;
    s->input_pending_count = copy_count;
}

static void surface_set_buffer_transform(struct wl_client *client, struct wl_resource *res, int32_t transform) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    /* Rendering does not rotate the buffer yet (documented), but keep the
     * committed value so preferred_buffer_transform and future rotation
     * work agree; out-of-range enum values are ignored. Subsurfaces stage it
     * as double-buffered commit state (cached while synchronized). */
    SurfacePendingState st = surface_pending_read(s);
    (void)wmwl_surface_pending_transform(&st, transform);
    surface_pending_write(s, &st);
}

static void surface_set_buffer_scale(struct wl_client *client, struct wl_resource *res, int32_t scale) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    SurfacePendingState st = surface_pending_read(s);
    (void)wmwl_surface_pending_scale(&st, scale);
    surface_pending_write(s, &st);
}

/* Committed input region test in surface-local coordinates. */
int surface_accepts_input_local(WmwlSurface *s, int32_t lx, int32_t ly) {
    if (s == NULL) return 0;
    if (!s->input_region_set) return 1;
    if (s->input_count <= 0 || s->input_rects == NULL) return 0;
    for (int i = 0; i < s->input_count; i++) {
        const WmwlRegionRect *r = &s->input_rects[i];
        if ((int64_t)lx >= (int64_t)r->x && (int64_t)lx < (int64_t)r->x + (int64_t)r->w
            && (int64_t)ly >= (int64_t)r->y && (int64_t)ly < (int64_t)r->y + (int64_t)r->h)
            return 1;
    }
    return 0;
}

/* Committed input region test in output coordinates. Surface-local origin is
 * the buffer origin (window geometry only offsets the WM rect). */
int surface_accepts_input(WmwlSurface *s, int32_t x, int32_t y) {
    if (s == NULL) return 0;
    if (!s->input_region_set) return 1;
    int32_t ox = 0, oy = 0;
    surface_origin(s, &ox, &oy);
    int64_t lx = (int64_t)x - (int64_t)ox;
    int64_t ly = (int64_t)y - (int64_t)oy;
    if (lx < INT32_MIN) lx = INT32_MIN;
    if (lx > INT32_MAX) lx = INT32_MAX;
    if (ly < INT32_MIN) ly = INT32_MIN;
    if (ly > INT32_MAX) ly = INT32_MAX;
    return surface_accepts_input_local(s, (int32_t)lx, (int32_t)ly);
}

static void surface_damage_buffer(struct wl_client *client, struct wl_resource *res,
                                  int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)x; (void)y; (void)w; (void)h;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) mark_dirty(s->host);
}

static void surface_offset(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    SurfacePendingState st = surface_pending_read(s);
    (void)wmwl_surface_pending_offset(&st, x, y);
    surface_pending_write(s, &st);
}

/* Geometry staging shared with wayland_xdg.c; returns 0 for invalid sizes. */
int surface_stage_geometry(WmwlSurface *s, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (s == NULL) return 0;
    SurfacePendingState st = surface_pending_read(s);
    uint32_t plan = wmwl_surface_pending_geometry(&st, x, y, w, h);
    surface_pending_write(s, &st);
    return (plan & SURFACE_PEND_ACT_GEOMETRY_INVALID) == 0u ? 1 : 0;
}

void layer_surface_configure_send(WmwlSurface *s) {
    WmwlHost *h = s->host;
    if (s->layer_surface == NULL) return;
    LayerHostState state;
    layer_host_state_read(s, &state);
    int32_t w = state.sw;
    int32_t ht = state.sh;
    zwlr_layer_surface_v1_send_configure(s->layer_surface,
                                        wl_display_next_serial(h->display),
                                        (uint32_t)w, (uint32_t)ht);
    wmwl_layer_host_configure_sent(&state);
    layer_host_state_write(s, &state);
}

WmwlConfigureTrackFn g_wmwl_configure_track = NULL;
WmwlConfigureConsumeFn g_wmwl_configure_consume = NULL;

void wmwl_set_configure_hooks(WmwlConfigureTrackFn track, WmwlConfigureConsumeFn consume) {
    g_wmwl_configure_track = track;
    g_wmwl_configure_consume = consume;
}

static int configure_serials_reserve(WmwlSurface *s) {
    if (s->configure_serial_count < s->configure_serial_capacity) return 1;
    int cap = s->configure_serial_capacity > 0 ? s->configure_serial_capacity * 2 : 16;
    uint32_t *next = realloc(s->configure_serials, (size_t)cap * sizeof *next);
    if (next == NULL) return 0;
    s->configure_serials = next;
    s->configure_serial_capacity = cap;
    return 1;
}

/* Remember the configure serials we actually sent until the client acks them.
 * C owns the growable storage; Blood owns the tracking rules through the
 * installed hook. The C fallback below keeps the same rules before hooks are
 * installed. All sent serials stay valid: discarding old unacked ones would
 * turn a slow client's valid ack into a protocol error and disconnect it. */
void surface_track_configure(WmwlSurface *s, uint32_t serial) {
    if (s == NULL || serial == 0u) return;
    if (!configure_serials_reserve(s)) return;
    if (g_wmwl_configure_track != NULL) {
        uint32_t n = g_wmwl_configure_track(s->configure_serials,
                                            (size_t)s->configure_serial_capacity,
                                            (uint32_t)s->configure_serial_count, serial);
        if (n <= (uint32_t)s->configure_serial_capacity) {
            s->configure_serial_count = (int)n;
            return;
        }
    }
    s->configure_serials[s->configure_serial_count++] = serial;
}

int surface_consume_configure_serial(WmwlSurface *s, uint32_t serial) {
    if (s == NULL || serial == 0u) return 0;
    if (g_wmwl_configure_consume != NULL) {
        int32_t n = g_wmwl_configure_consume(s->configure_serials,
                                             (size_t)s->configure_serial_capacity,
                                             (uint32_t)s->configure_serial_count, serial);
        if (n == -1) return 0;
        if (n >= 0 && n < s->configure_serial_count) {
            s->configure_serial_count = (int)n;
            return 1;
        }
    }
    for (int i = 0; i < s->configure_serial_count; i++) {
        if (s->configure_serials[i] != serial) continue;
        for (int j = i + 1; j < s->configure_serial_count; j++)
            s->configure_serials[j - 1] = s->configure_serials[j];
        s->configure_serial_count--;
        return 1;
    }
    return 0;
}

int32_t layer_clamp_coord(int64_t value) {
    return wmwl_layer_clamp_coord(value);
}

int32_t layer_resolved_size(int32_t total, int32_t margin_a, int32_t margin_b) {
    return wmwl_layer_resolved_size(total, margin_a, margin_b);
}

/* Buffer pixels -> logical surface coordinates (wl_surface.buffer_scale). */
int32_t surface_scale(WmwlSurface *s) { return wmwl_surface_scale_factor(s->buffer_scale); }
/* Window geometry origin in surface coordinates: where the buffer's (0,0)
 * sits relative to the window's top-left. Without geometry it is the buffer
 * origin itself. */
int32_t surface_geo_x(WmwlSurface *s) { return s->has_geometry ? s->geo_x : 0; }
int32_t surface_geo_y(WmwlSurface *s) { return s->has_geometry ? s->geo_y : 0; }
/* The window's logical size: the client's window geometry when it set one
 * (already logical), else the buffer size divided by the buffer scale, else
 * the WM fallback. Pure; the native test compares it with wm_logical_size in
 * wayland.blood over a grid. */
static int32_t wm_logical_size(int has_geometry, int32_t geo, int32_t buffer_len,
                               int32_t scale, int32_t fallback) {
    return wmwl_surface_logical_size(
        has_geometry != 0 ? 1u : 0u, geo, buffer_len, scale, fallback);
}
/* 90/270 and flipped 90/270 buffer transforms swap the buffer's axes. The
 * transformed buffer size is the surface content size in logical coordinates
 * (wl_surface.set_buffer_transform order: transform, then scale); the client's
 * explicit window geometry already lives in that transformed space. Mirrors
 * surface_content_size in wayland_render.c. */
static int surface_buffer_transform_swaps(int32_t transform) {
    return wmwl_surface_transform_swaps(transform) != 0u;
}
int32_t surface_logical_w(WmwlSurface *s) {
    int swaps = surface_buffer_transform_swaps(s->buffer_transform);
    int32_t len = s->buffer != NULL ? (swaps ? s->bh : s->bw) : 0;
    return wm_logical_size(s->has_geometry, s->geo_w, len, surface_scale(s), s->sw);
}
int32_t surface_logical_h(WmwlSurface *s) {
    int swaps = surface_buffer_transform_swaps(s->buffer_transform);
    int32_t len = s->buffer != NULL ? (swaps ? s->bw : s->bh) : 0;
    return wm_logical_size(s->has_geometry, s->geo_h, len, surface_scale(s), s->sh);
}

void layer_surface_place(WmwlSurface *s) {
    WmwlHost *h = s->host;
    SurfacePoint p;
    p.x = s->sx;
    p.y = s->sy;
    wmwl_surface_layer_place(
        h->width, h->height, s->sw, s->sh, s->anchor,
        s->margin_top, s->margin_right, s->margin_bottom, s->margin_left, &p);
    s->sx = p.x;
    s->sy = p.y;
}

/* Resolve a layer surface's configured logical size through Blood. */
void surface_layer_resolve_size(WmwlSurface *s) {
    WmwlHost *h = s->host;
    SurfacePoint sz;
    sz.x = s->sw;
    sz.y = s->sh;
    wmwl_surface_layer_resolve(
        h->width, h->height, s->sw, s->sh, s->anchor,
        s->margin_top, s->margin_right, s->margin_bottom, s->margin_left, &sz);
    s->sw = sz.x;
    s->sh = sz.y;
}

/* Root and synchronized child attaches share one staging path. A second
 * attach before commit replaces only the staged buffer. The original
 * content must still be available if the commit is delayed. */
static void surface_assign_buffer(WmwlSurface *s, WmwlBuffer *nb) {
    s->pending_detach = 0;
    if (s->pending_buffer != NULL) {
        WmwlBuffer *old = s->pending_buffer;
        s->pending_buffer = NULL;
        if (old != s->buffer && old != nb) buffer_drop_surface_ref(old, s);
    }
    if (s->attach_pending && !s->attach_same) {
        WmwlBuffer *staged = s->buffer;
        s->buffer = s->held_prev;
        s->held_prev = NULL;
        if (staged && staged != nb) buffer_drop_surface_ref(staged, s);
        if (s->buffer) {
            s->bw = s->buffer->kind == WM_BUF_SOLID ? 1 : s->buffer->w;
            s->bh = s->buffer->kind == WM_BUF_SOLID ? 1 : s->buffer->h;
        }
    }
    s->attach_pending = 1;
    s->attach_same = nb != NULL && s->buffer == nb;
    if (s->attach_same) return;
    s->held_prev = s->buffer;
    s->buffer = NULL;
    s->drawable = 0;
    if (nb != NULL) {
        s->buffer = nb;
        nb->busy = 1;
        nb->attached_to = s;
        nb->tex_valid = 0;
        if (nb->kind == WM_BUF_SOLID) {
            s->bw = 1;
            s->bh = 1;
        } else {
            s->bw = nb->w;
            s->bh = nb->h;
        }
    }
}

/* Action ABI from backend/wayland_commit.blood. */
enum { COMMIT_FIRST = 1, COMMIT_REQUEST_MAP = 2, COMMIT_EXPOSE = 4, COMMIT_WITHDRAW = 8 };
extern uint32_t wmwl_toplevel_commit_plan(uint32_t started, uint32_t requested,
    uint32_t mapped, uint32_t drawable, uint32_t content, uint32_t buffered, uint32_t attached);

void surface_apply_toplevel(WmwlSurface *s, int attached) {
    WmwlHost *h = s->host;
    uint32_t actions = wmwl_toplevel_commit_plan(s->ever_committed, s->map_requested,
        s->wm_mapped, s->drawable, s->committed_content, s->buffer != NULL, attached);
    if (attached || s->buffer != NULL) s->committed_content = s->buffer != NULL;
    if (actions & COMMIT_FIRST) {
        s->ever_committed = 1;
        if (s->buffer != NULL) {
            s->sw = surface_logical_w(s);
            s->sh = surface_logical_h(s);
        } else if (s->sw <= 0 || s->sh <= 0) {
            s->sw = s->min_w > 0 ? s->min_w : 1;
            s->sh = s->min_h > 0 ? s->min_h : 1;
        }
    }
    if (actions & COMMIT_REQUEST_MAP) {
        s->map_requested = 1;
        WmwlEvent ev = event_new(WM_EVENT_MAP_REQUEST, s->id);
        ev.x = s->sx; ev.y = s->sy; ev.w = s->sw; ev.h = s->sh;
        push_event(h, ev);
    }
    if (actions & COMMIT_EXPOSE) {
        s->drawable = 1;
        struct wl_resource *out_res = output_res_for_client(h, surface_client(s));
        if (out_res != NULL) wl_surface_send_enter(s->resource, out_res);
        push_event(h, event_new(WM_EVENT_EXPOSE, s->id));
    }
    if (actions & COMMIT_WITHDRAW) {
        toplevel_ext_unmap(s);
        /* The client withdrew its content: same meaning as an X11
         * unmap. Reset the request state so a later re-attach maps it
         * again through the WM (a fresh MapRequest). */
        s->drawable = 0;
        s->wm_mapped = 0;
        s->wm_presentation_hidden = 0;
        s->map_requested = 0;
        s->layout_assigned = 0;
        s->ever_committed = 0;
        stack_remove(s);
        focus_clear_if(h, s);
        WmwlEvent ev = event_new(WM_EVENT_UNMAP_NOTIFY, s->id);
        ev.mode = 0;
        push_event(h, ev);
    }
}

/* A held first buffer can make a popup or layer visible just as an
 * immediate one can. Reuse the role transition without consuming staged
 * state for the next commit. */
void surface_apply_role(WmwlSurface *s, int attached) {
    WmwlHost *h = s->host;
    if (s->role == WM_ROLE_TOPLEVEL) {
        surface_apply_toplevel(s, attached);
    } else if (s->role == WM_ROLE_POPUP) {
        if (s->input_popup_role) {
            /* Input-method popup: compositor-positioned at the focused text
             * input's cursor rectangle; shown iff the input method is active. */
            uint64_t plan = wmwl_surface_popup_apply_plan(
                s->ever_committed ? 1u : 0u,
                s->xdg_popup != NULL ? 1u : 0u,
                s->xdg_surface != NULL ? 1u : 0u,
                s->buffer != NULL ? 1u : 0u,
                s->configured ? 1u : 0u,
                !wl_list_empty(&s->link_popup) ? 1u : 0u, 1u);
            uint32_t actions = (uint32_t)(plan & 0xFFFFFFFFu);
            if ((actions & SURFACE_APPLY_ACT_INPUT_SYNC) != 0u) {
                if (s->buffer != NULL) {
                    s->sw = surface_logical_w(s);
                    s->sh = surface_logical_h(s);
                }
                text_input_popup_sync_surface(h, s);
            }
        } else {
            uint64_t plan = wmwl_surface_popup_apply_plan(
                s->ever_committed ? 1u : 0u,
                s->xdg_popup != NULL ? 1u : 0u,
                s->xdg_surface != NULL ? 1u : 0u,
                s->buffer != NULL ? 1u : 0u,
                s->configured ? 1u : 0u,
                !wl_list_empty(&s->link_popup) ? 1u : 0u, 0u);
            uint32_t actions = (uint32_t)(plan & 0xFFFFFFFFu);
            s->ever_committed = ((plan >> 32u) & 1ull) != 0ull ? 1 : 0;
            if ((actions & SURFACE_APPLY_ACT_POPUP_INIT) != 0u) {
                popup_place(s);
                popup_configure_send(s);
            }
            if ((actions & SURFACE_APPLY_ACT_POPUP_INSERT) != 0u) {
                /* Append: a child popup is created after its parent, so it draws
                 * on top (hit testing walks the list backwards). */
                wl_list_insert(h->popups.prev, &s->link_popup);
            }
        }
    } else if (s->role == WM_ROLE_LOCK) {
        /* Lock surfaces are positioned by the compositor and drawn instead of
         * the normal scene while the session is locked. */
        uint32_t actions = wmwl_surface_lock_apply_plan(
            s->buffer != NULL ? 1u : 0u);
        if ((actions & SURFACE_APPLY_ACT_LOCK_RESIZE) != 0u &&
            s->buffer != NULL) {
            s->sw = surface_logical_w(s);
            s->sh = surface_logical_h(s);
        }
        if ((actions & SURFACE_APPLY_ACT_LOCK_DIRTY) != 0u) mark_dirty(h);
    } else if (s->role == WM_ROLE_LAYER) {
        uint32_t actions = wmwl_surface_layer_apply_plan(
            s->layer_configured ? 1u : 0u,
            s->buffer != NULL ? 1u : 0u,
            s->layer_mapped ? 1u : 0u);
        if ((actions & SURFACE_APPLY_ACT_LAYER_CONFIGURE) != 0u) {
            /* compute the size to propose (overflow-safe for huge margins) */
            surface_layer_resolve_size(s);
            layer_surface_configure_send(s);
        }
        if ((actions & SURFACE_APPLY_ACT_LAYER_MAP) != 0u) {
            s->layer_mapped = 1;
            layer_surface_place(s);
            wl_list_insert(&h->layers[s->layer < 4u ? s->layer : 2u], &s->link_layer);
        } else if ((actions & SURFACE_APPLY_ACT_LAYER_UNMAP) != 0u) {
            layer_remove(s);
        }
    }
}

/* Apply the surface's current pending state. This is the original
 * wl_surface.commit body, now also called for cached synchronized-subsurface
 * state once its parent applies state. */
static void surface_commit_apply_now(WmwlSurface *s) {
    WmwlHost *h = s->host;
    int offset_valid = s->attach_offset_pending;
    int32_t offset_x = s->attach_offset_x;
    int32_t offset_y = s->attach_offset_y;

    /* Latch geometry, input region, bind-side transform/scale and the attach
     * offset through the shared pending transition. Pointer-bearing input
     * list storage stays here. */
    SurfacePendingState pending = surface_pending_read(s);
    uint32_t pending_actions = wmwl_surface_pending_commit(&pending);
    surface_pending_write(s, &pending);
    if ((pending_actions & SURFACE_PEND_ACT_GEOMETRY_LATCHED) != 0u)
        mark_dirty(h);
    if ((pending_actions & SURFACE_PEND_ACT_INPUT_LATCHED) != 0u) {
        WmwlRegionRect *new_rects = s->input_pending_rects;
        int new_count = (int)pending.input_count;
        input_region_free(&s->input_rects, &s->input_count);
        s->input_rects = new_rects;
        s->input_count = new_count;
        s->input_pending_rects = NULL;
        s->input_pending_count = 0;
    }

    /* Desktop-extension surface state (viewporter, alpha modifier,
     * content-type, fifo, commit-timing, presentation discard). When the
     * commit is held by a fifo/commit-timing constraint the newly attached
     * buffer waits in pending_buffer and the previous content stays. */
    int ext_hold = surface_ext_commit(s);
    if (ext_hold < 0) return;
    pointer_constraint_commit(s);
    if (ext_hold) {
        NESTED_DEBUG("commit held surface=%u fifo=%d timed=%d\n",
                     (unsigned)s->id, s->fifo_barrier != 0, s->commit_timed);
    }
    s->attach_delta_valid = offset_valid;
    s->attach_delta_x = offset_valid ? offset_x : 0;
    s->attach_delta_y = offset_valid ? offset_y : 0;
    if (offset_valid && h->client_cursor_mode == 1 && h->client_cursor_surface == s) {
        /* wl_surface.attach x/y (or wl_surface.offset) on the active cursor
         * surface decrements the hotspot by the committed buffer delta
         * (Smithay/Anvil cursor hotspot semantics). Hotspots are clamped at
         * draw/export time. */
        int64_t hx = (int64_t)h->client_cursor_hot_x - (int64_t)offset_x;
        int64_t hy = (int64_t)h->client_cursor_hot_y - (int64_t)offset_y;
        h->client_cursor_hot_x = layer_clamp_coord(hx);
        h->client_cursor_hot_y = layer_clamp_coord(hy);
        mark_dirty(h);
        image_capture_cursor_changed(h);
    }
    uint32_t hold_actions = wmwl_surface_commit_hold_plan(
        s->attach_pending ? 1u : 0u,
        s->attach_same ? 1u : 0u,
        ext_hold ? 1u : 0u,
        s->buffer != NULL ? 1u : 0u,
        s->held_prev != NULL ? 1u : 0u);
    if ((hold_actions & SURFACE_HOLD_ACT_DROP_HELD) != 0u &&
        s->held_prev != NULL) {
        WmwlBuffer *old = s->held_prev;
        s->held_prev = NULL;
        buffer_drop_surface_ref(old, s);
    }
    if ((hold_actions & SURFACE_HOLD_ACT_SWAP) != 0u) {
        WmwlBuffer *nb = s->buffer;
        s->buffer = s->held_prev;
        s->held_prev = NULL;
        s->pending_buffer = nb;
        if (nb != NULL) { nb->busy = 1; nb->attached_to = s; }
        s->bw = s->buffer != NULL ? s->buffer->w : 1;
        s->bh = s->buffer != NULL ? s->buffer->h : 1;
    }
    if ((hold_actions & SURFACE_HOLD_ACT_ARM_RELEASE) != 0u &&
        s->buffer != NULL) {
        /* Arm the release token for this committed use. The last present
         * already cleared it (the buffer stays attached as cached content),
         * and a present can also happen between attach and commit: without
         * this the client would never get another wl_buffer.release and
         * single-buffered clients (ghostty/GTK4) stop drawing after one
         * frame. If a release is still owed, busy stays set: exactly one
         * outstanding release per buffer. */
        s->buffer->busy = 1;
    }

    /* Layer-shell set_layer is double-buffered like the other surface state. */
    layer_surface_commit(s);

    if ((hold_actions & SURFACE_HOLD_ACT_PENDING_DETACH) != 0u)
        s->pending_detach = 1;
    surface_apply_role(s, s->attach_pending && !ext_hold);

    /* xwayland_shell serials are double-buffered: applying one may complete
     * the association with an X11 window. */
    if ((wmwl_xwl_surface_commit_serial(&s->xwl_assoc) & XWL_SURF_SERIAL_ACT_COMMIT) != 0u) {
        xwl_surface_serial_committed(h, s);
    }

    /* Explicit sync points are double-buffered too (applied when the buffer
     * attached in this commit cycle becomes current). */
    sync_surface_commit(s);
    mark_dirty(h);
}

/* Stage one wl_surface.commit of an effectively synchronized subsurface into
 * its cache; nothing visible changes until the parent state is applied. */
static void surface_record_sync_commit(WmwlSurface *s) {
    WmwlBuffer *pending_attach = s->sub_pending_attach_buffer;
    WmwlRegionRect *pending_rects = s->input_pending_rects;
    SubsurfaceCacheState cache = subsurface_cache_read(s);
    uint32_t cache_actions = wmwl_subsurface_cache_record(&cache);
    subsurface_cache_write(s, &cache);
    if ((cache_actions & SURFACE_CACHE_ACT_ATTACH) != 0u) {
        WmwlBuffer *nb = pending_attach;
        WmwlBuffer *old = s->sub_cached_buffer;
        s->sub_pending_attach_buffer = NULL;
        s->sub_cached_buffer = NULL;
        if (old != NULL && old != nb) surface_release_uncommitted_buffer(s, old);
        if (nb != NULL) {
            nb->busy = 1;
            nb->attached_to = s;
        }
        s->sub_cached_buffer = nb;
    }
    if ((cache_actions & SURFACE_CACHE_ACT_INPUT) != 0u) {
        if (s->sub_cached_input_rects != NULL) free(s->sub_cached_input_rects);
        s->sub_cached_input_rects = pending_rects;
        s->input_pending_rects = NULL;
    }
    if (s->vp_pending_reset) {
        s->sub_cached_vp_reset = 1;
        s->sub_cached_vp_src = 0;
        s->sub_cached_vp_dst = 0;
        s->vp_pending_reset = 0;
    }
    if (s->vp_pending_src) {
        s->sub_cached_vp_reset = 0;
        s->sub_cached_vp_src = 1;
        s->sub_cached_vp_psrc_valid = s->vp_psrc_valid;
        s->sub_cached_vp_psrc_x = s->vp_psrc_x;
        s->sub_cached_vp_psrc_y = s->vp_psrc_y;
        s->sub_cached_vp_psrc_w = s->vp_psrc_w;
        s->sub_cached_vp_psrc_h = s->vp_psrc_h;
        s->vp_pending_src = 0;
    }
    if (s->vp_pending_dst) {
        s->sub_cached_vp_reset = 0;
        s->sub_cached_vp_dst = 1;
        s->sub_cached_vp_pdst_valid = s->vp_pdst_valid;
        s->sub_cached_vp_pdst_w = s->vp_pdst_w;
        s->sub_cached_vp_pdst_h = s->vp_pdst_h;
        s->vp_pending_dst = 0;
    }
    if (s->alpha_pending) {
        s->sub_cached_alpha_pending = 1;
        s->sub_cached_alpha_value = s->alpha_pending_value;
        s->alpha_pending = 0;
    }
    if (s->content_type_pending) {
        s->sub_cached_content_pending = 1;
        s->sub_cached_content_value = s->content_type_pending_value;
        s->content_type_pending = 0;
    }
    if (s->timestamp_pending) {
        if (s->pending_deadline > s->sub_cached_deadline)
            s->sub_cached_deadline = s->pending_deadline;
        s->timestamp_pending = 0;
    }
    if (s->fifo_set_pending) {
        s->sub_cached_fifo_set = 1;
        s->fifo_set_pending = 0;
    }
    /* wp_fifo_v1.wait_barrier is ignored for effectively synchronized
     * subsurfaces. The parent commit controls their application. */
    s->fifo_wait_pending = 0;
}

typedef struct WmwlPendingSave {
    int geo_valid;
    int32_t geo_x, geo_y, geo_w, geo_h;
    int input_pending, input_set, input_count;
    WmwlRegionRect *input_rects;
    int transform_valid, scale_valid;
    int32_t transform, scale;
    int offset_pending;
    int32_t offset_x, offset_y;
    int vp_reset, vp_src, vp_dst, vp_psrc_valid, vp_pdst_valid;
    double vp_psrc_x, vp_psrc_y, vp_psrc_w, vp_psrc_h;
    int32_t vp_pdst_w, vp_pdst_h;
    int alpha_pending;
    uint32_t alpha_value;
    int content_pending;
    uint32_t content_value;
    int fifo_set, fifo_wait, timestamp_pending;
    uint64_t pending_deadline;
} WmwlPendingSave;

static void surface_save_pending(WmwlSurface *s, WmwlPendingSave *sv) {
    sv->geo_valid = s->geo_pending_valid;
    if (sv->geo_valid) {
        sv->geo_x = s->geo_pending_x; sv->geo_y = s->geo_pending_y;
        sv->geo_w = s->geo_pending_w; sv->geo_h = s->geo_pending_h;
    }
    sv->input_pending = s->input_pending;
    if (sv->input_pending) {
        sv->input_set = s->input_pending_set;
        sv->input_count = s->input_pending_count;
        sv->input_rects = s->input_pending_rects;
    } else {
        sv->input_set = 0; sv->input_count = 0; sv->input_rects = NULL;
    }
    sv->transform_valid = s->buffer_transform_pending_valid;
    sv->transform = s->buffer_transform_pending;
    sv->scale_valid = s->buffer_scale_pending_valid;
    sv->scale = s->buffer_scale_pending;
    sv->offset_pending = s->attach_offset_pending;
    sv->offset_x = s->attach_offset_x;
    sv->offset_y = s->attach_offset_y;
    sv->vp_reset = s->vp_pending_reset;
    sv->vp_src = s->vp_pending_src;
    sv->vp_dst = s->vp_pending_dst;
    sv->vp_psrc_valid = s->vp_psrc_valid;
    sv->vp_psrc_x = s->vp_psrc_x; sv->vp_psrc_y = s->vp_psrc_y;
    sv->vp_psrc_w = s->vp_psrc_w; sv->vp_psrc_h = s->vp_psrc_h;
    sv->vp_pdst_valid = s->vp_pdst_valid;
    sv->vp_pdst_w = s->vp_pdst_w; sv->vp_pdst_h = s->vp_pdst_h;
    sv->alpha_pending = s->alpha_pending;
    sv->alpha_value = s->alpha_pending_value;
    sv->content_pending = s->content_type_pending;
    sv->content_value = s->content_type_pending_value;
    sv->timestamp_pending = s->timestamp_pending;
    sv->pending_deadline = s->pending_deadline;
    s->timestamp_pending = 0;
    sv->fifo_set = s->fifo_set_pending;
    sv->fifo_wait = s->fifo_wait_pending;
    /* Clear pending staging before loading cached state. */
    s->geo_pending_valid = 0;
    s->input_pending = 0;
    s->input_pending_rects = NULL;
    s->input_pending_count = 0;
    s->input_pending_set = 0;
    s->buffer_transform_pending_valid = 0;
    s->buffer_scale_pending_valid = 0;
    s->attach_offset_pending = 0;
    s->vp_pending_reset = 0;
    s->vp_pending_src = 0;
    s->vp_pending_dst = 0;
    s->alpha_pending = 0;
    s->content_type_pending = 0;
    s->fifo_set_pending = 0;
    s->fifo_wait_pending = 0;
}

static void surface_restore_pending(WmwlSurface *s, WmwlPendingSave *sv) {
    s->geo_pending_valid = sv->geo_valid;
    if (sv->geo_valid) {
        s->geo_pending_x = sv->geo_x; s->geo_pending_y = sv->geo_y;
        s->geo_pending_w = sv->geo_w; s->geo_pending_h = sv->geo_h;
    }
    s->input_pending = sv->input_pending;
    s->input_pending_set = sv->input_set;
    s->input_pending_count = sv->input_count;
    s->input_pending_rects = sv->input_rects;
    s->buffer_transform_pending_valid = sv->transform_valid;
    s->buffer_transform_pending = sv->transform;
    s->buffer_scale_pending_valid = sv->scale_valid;
    s->buffer_scale_pending = sv->scale;
    s->attach_offset_pending = sv->offset_pending;
    s->attach_offset_x = sv->offset_x;
    s->attach_offset_y = sv->offset_y;
    s->vp_pending_reset = sv->vp_reset;
    s->vp_pending_src = sv->vp_src;
    s->vp_pending_dst = sv->vp_dst;
    s->vp_psrc_valid = sv->vp_psrc_valid;
    s->vp_psrc_x = sv->vp_psrc_x; s->vp_psrc_y = sv->vp_psrc_y;
    s->vp_psrc_w = sv->vp_psrc_w; s->vp_psrc_h = sv->vp_psrc_h;
    s->vp_pdst_valid = sv->vp_pdst_valid;
    s->vp_pdst_w = sv->vp_pdst_w; s->vp_pdst_h = sv->vp_pdst_h;
    s->alpha_pending = sv->alpha_pending;
    s->alpha_pending_value = sv->alpha_value;
    s->content_type_pending = sv->content_pending;
    s->content_type_pending_value = sv->content_value;
    s->timestamp_pending = sv->timestamp_pending;
    s->pending_deadline = sv->pending_deadline;
    s->fifo_set_pending = sv->fifo_set;
    s->fifo_wait_pending = sv->fifo_wait;
}

/* Apply accumulated committed state of a synchronized subsurface. Pending
 * requests for the next commit are saved across the application so newer
 * attach/geometry/region changes are not consumed early. */
static void surface_apply_sync_cache(WmwlSurface *s) {
    if (s == NULL || !s->sub_cached_valid) return;
    WmwlPendingSave sv;
    memset(&sv, 0, sizeof sv);
    surface_save_pending(s, &sv);

    WmwlBuffer *cb = s->sub_cached_buffer;
    WmwlRegionRect *cached_rects = s->sub_cached_input_rects;
    SubsurfaceCacheState cache = subsurface_cache_read(s);
    uint32_t cache_actions = wmwl_subsurface_cache_load(&cache);
    subsurface_cache_write(s, &cache);
    if ((cache_actions & SURFACE_CACHE_ACT_ATTACH) != 0u) {
        s->sub_cached_buffer = NULL;
        surface_assign_buffer(s, cb);
    }
    if ((cache_actions & SURFACE_CACHE_ACT_INPUT) != 0u) {
        s->input_pending_rects = cached_rects;
        s->sub_cached_input_rects = NULL;
    }
    if (s->sub_cached_vp_reset) {
        s->sub_cached_vp_reset = 0;
        s->vp_pending_reset = 1;
    }
    if (s->sub_cached_vp_src) {
        s->sub_cached_vp_src = 0;
        s->vp_pending_src = 1;
        s->vp_psrc_valid = s->sub_cached_vp_psrc_valid;
        s->vp_psrc_x = s->sub_cached_vp_psrc_x;
        s->vp_psrc_y = s->sub_cached_vp_psrc_y;
        s->vp_psrc_w = s->sub_cached_vp_psrc_w;
        s->vp_psrc_h = s->sub_cached_vp_psrc_h;
    }
    if (s->sub_cached_vp_dst) {
        s->sub_cached_vp_dst = 0;
        s->vp_pending_dst = 1;
        s->vp_pdst_valid = s->sub_cached_vp_pdst_valid;
        s->vp_pdst_w = s->sub_cached_vp_pdst_w;
        s->vp_pdst_h = s->sub_cached_vp_pdst_h;
    }
    if (s->sub_cached_alpha_pending) {
        s->sub_cached_alpha_pending = 0;
        s->alpha_pending = 1;
        s->alpha_pending_value = s->sub_cached_alpha_value;
    }
    if (s->sub_cached_content_pending) {
        s->sub_cached_content_pending = 0;
        s->content_type_pending = 1;
        s->content_type_pending_value = s->sub_cached_content_value;
    }
    if (s->sub_cached_deadline) {
        s->timestamp_pending = 1;
        s->pending_deadline = s->sub_cached_deadline;
        s->sub_cached_deadline = 0;
    }
    if (s->sub_cached_fifo_set) {
        s->sub_cached_fifo_set = 0;
        s->fifo_set_pending = 1;
    }

    surface_commit_apply_now(s);

    /* Apply this child's pending position when its state applies on its own
     * (e.g. set_desync); parent commits apply all child positions below. */
    SurfacePoint pos;
    pos.x = s->sub_x;
    pos.y = s->sub_y;
    if (wmwl_subsurface_position_commit(
            s->sub_position_pending ? 1u : 0u,
            s->sub_pending_x, s->sub_pending_y, s->sub_x, s->sub_y, &pos) != 0u) {
        s->sub_x = pos.x;
        s->sub_y = pos.y;
        s->sub_position_pending = 0;
    }
    surface_restore_pending(s, &sv);
}

/* Apply the parent-side subsurface state when a surface's own state is
 * applied: latch pending child stacking/positions, then flush cached state of
 * effectively synchronized child subtrees (recursive Wayland rule). */
static void surface_after_state_applied(WmwlSurface *parent) {
    if (parent == NULL) return;
    /* Rebuild committed child order from the pending stack order. */
    WmwlSurface *child, *tmp;
    wl_list_for_each_safe(child, tmp, &parent->subsurfaces, link_sub) {
        wl_list_remove(&child->link_sub);
        wl_list_init(&child->link_sub);
        child->sub_committed_listed = 0;
    }
    int count = 0;
    wl_list_for_each(child, &parent->sub_pending_children, link_sub_pending) {
        wl_list_insert(parent->subsurfaces.prev, &child->link_sub);
        child->sub_committed_listed = 1;
        SurfacePoint pos;
        pos.x = child->sub_x;
        pos.y = child->sub_y;
        if (wmwl_subsurface_position_commit(
                child->sub_position_pending ? 1u : 0u,
                child->sub_pending_x, child->sub_pending_y,
                child->sub_x, child->sub_y, &pos) != 0u) {
            child->sub_x = pos.x;
            child->sub_y = pos.y;
            child->sub_position_pending = 0;
        }
        count++;
    }
    int below = wmwl_subsurface_below_clamp(parent->sub_pending_below, count);
    parent->sub_parent_below = below;

    int parent_sync = surface_effectively_sync(parent);
    wl_list_for_each(child, &parent->sub_pending_children, link_sub_pending) {
        int flush = wmwl_subsurface_child_flush(
            parent_sync ? 1u : 0u, child->sub_sync_mode ? 1u : 0u) != 0u;
        if (!flush) continue;
        if (child->sub_cached_valid) surface_apply_sync_cache(child);
        surface_after_state_applied(child);
    }
}

/* Flush only after dispatch in host_pump_events. A failed write can destroy
 * the client while libwayland is still decoding its queued requests. */
static void surface_commit_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    WmwlHost *h = s->host;
    uint32_t actions = wmwl_subsurface_commit_plan(
        (uint32_t)s->role,
        surface_effectively_sync(s) ? 1u : 0u,
        s->sub_pending_attach_valid ? 1u : 0u,
        s->sub_cached_valid ? 1u : 0u);

    /* Synchronized subsurface: cache the committed state until the parent
     * applies its state (or set_desync releases it). */
    if ((actions & SURFACE_COMMIT_ACT_CACHE) != 0u) {
        surface_record_sync_commit(s);
        return;
    }

    /* Desynchronized subsurface: a staged attach becomes the pending buffer
     * for this commit; any cached state from synchronized mode is applied as a
     * whole first (Wayland set_desync/cached-state rule). */
    if ((actions & SURFACE_COMMIT_ACT_APPLY_STAGED) != 0u) {
        WmwlBuffer *nb = s->sub_pending_attach_buffer;
        s->sub_pending_attach_buffer = NULL;
        s->sub_pending_attach_valid = 0;
        surface_assign_buffer(s, nb);
    }
    if ((actions & SURFACE_COMMIT_ACT_APPLY_CACHE) != 0u)
        surface_apply_sync_cache(s);

    if ((actions & SURFACE_COMMIT_ACT_APPLY_NOW) != 0u)
        surface_commit_apply_now(s);

    if ((actions & SURFACE_COMMIT_ACT_APPLY_POSITION) != 0u &&
        s->role == WM_ROLE_SUBSURFACE && s->sub_position_pending) {
        SurfacePoint pos;
        pos.x = s->sub_x;
        pos.y = s->sub_y;
        if (wmwl_subsurface_position_commit(
                1u, s->sub_pending_x, s->sub_pending_y,
                s->sub_x, s->sub_y, &pos) != 0u) {
            s->sub_x = pos.x;
            s->sub_y = pos.y;
            s->sub_position_pending = 0;
        }
    }
    if ((actions & SURFACE_COMMIT_ACT_AFTER_APPLIED) != 0u)
        surface_after_state_applied(s);
    if ((actions & SURFACE_COMMIT_ACT_SYNC_ORIGINS) != 0u)
        surface_sync_origins(h);
}

static const struct wl_surface_interface surface_impl = {
    .destroy = wmwl_resource_release,
    .attach = surface_attach_req,
    .damage = surface_damage_req,
    .frame = surface_frame_req,
    .set_opaque_region = surface_set_opaque_region,
    .set_input_region = surface_set_input_region,
    .commit = surface_commit_req,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage_buffer,
    .offset = surface_offset,
};

static void compositor_create_surface(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    NESTED_DEBUG("create_surface client=%p id=%u\n", (void *)client, (unsigned)id);
    WmwlHost *h = wl_resource_get_user_data(res);
    struct wl_resource *r = wl_resource_create(client, &wl_surface_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlSurface *s = calloc(1, sizeof *s);
    if (s == NULL) {
        wl_resource_destroy(r);
        wl_client_post_no_memory(client);
        return;
    }
    s->resource = r;
    s->host = h;
    s->role = WM_ROLE_NONE;
    s->sw = 1;
    s->sh = 1;
    s->wm_presentation_hidden = 0;
    s->buffer_scale = 1;
    s->buffer_transform = 0;
    s->sub_sync_mode = 1;
    s->sub_parent_below = 0;
    s->sub_pending_below = 0;
    s->border_argb = 0xFF89B4FAu;
    /* Explicit-sync state transitions live in backend/dmabuf_policy.blood. */
    extern void wmwl_dmabuf_sync_init(WmwlSyncState *state);
    wmwl_dmabuf_sync_init(&s->sync);
    surface_ext_init(s);
    wl_list_init(&s->frame_callbacks);
    wl_list_init(&s->subsurfaces);
    wl_list_init(&s->link_sub);
    wl_list_init(&s->sub_pending_children);
    wl_list_init(&s->link_sub_pending);
    wl_list_init(&s->link_stack);
    wl_list_init(&s->link_popup);
    wl_list_init(&s->link_layer);
    wl_list_insert(&h->surfaces, &s->link);
    wl_resource_set_implementation(r, &surface_impl, s, surface_resource_destroy);
    if (wl_resource_get_version(r) >= 6) {
        wl_surface_send_preferred_buffer_scale(r, h->scale > 0 ? h->scale : 1);
        wl_surface_send_preferred_buffer_transform(r,
            (h->output_transform >= 0 && h->output_transform <= 7) ? h->output_transform : 0);
    }
}

static void region_append(WmwlRegion *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    RegionBloodRect out;
    memset(&out, 0, sizeof out);
    if (wmwl_region_bounds(x, y, w, h, &out) == 0) return;
    if (r->count == r->cap) {
        int nc = r->cap > 0 ? r->cap * 2 : 4;
        WmwlRegionRect *nr = realloc(r->rects, (size_t)nc * sizeof *nr);
        if (nr == NULL) return;
        r->rects = nr;
        r->cap = nc;
    }
    r->rects[r->count].x = out.x;
    r->rects[r->count].y = out.y;
    r->rects[r->count].w = out.w;
    r->rects[r->count].h = out.h;
    r->count++;
}

static void region_add(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    WmwlRegion *r = wl_resource_get_user_data(res);
    if (r == NULL) return;
    region_append(r, x, y, w, h);
}

/* Standard rectangle subtraction: every stored rectangle that intersects the
 * removed area is replaced by up to four disjoint remainder pieces. */
static void region_subtract(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    WmwlRegion *r = wl_resource_get_user_data(res);
    if (r == NULL || w <= 0 || h <= 0) return;
    WmwlRegion out;
    memset(&out, 0, sizeof out);
    for (int i = 0; i < r->count; i++) {
        WmwlRegionRect a = r->rects[i];
        RegionBloodRect pieces[4];
        memset(pieces, 0, sizeof pieces);
        RegionBloodRect source = { a.x, a.y, a.w, a.h };
        uint32_t n = wmwl_region_subtract(&source, x, y, w, h, pieces, 4u);
        for (uint32_t j = 0; j < n; j++) {
            region_append(&out, pieces[j].x, pieces[j].y, pieces[j].w, pieces[j].h);
        }
    }
    free(r->rects);
    *r = out;
}

static void region_resource_destroy(struct wl_resource *res) {
    WmwlRegion *r = wl_resource_get_user_data(res);
    if (r == NULL) return;
    free(r->rects);
    free(r);
}

static const struct wl_region_interface region_impl = {
    .destroy = wmwl_resource_release,
    .add = region_add,
    .subtract = region_subtract,
};

static void compositor_create_region(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &wl_region_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlRegion *reg = calloc(1, sizeof *reg);
    if (reg == NULL) {
        wl_resource_destroy(r);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &region_impl, reg, region_resource_destroy);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};

void compositor_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    struct wl_resource *res = wl_resource_create(client, &wl_compositor_interface, version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &compositor_impl, h, NULL);
}

/* ------------------------------------------------------------------------- */
/* Subcompositor                                                              */
/* ------------------------------------------------------------------------- */

static int sub_pending_index_of(WmwlSurface *parent, WmwlSurface *child) {
    int idx = 0;
    WmwlSurface *it;
    wl_list_for_each(it, &parent->sub_pending_children, link_sub_pending) {
        if (it == child) return idx;
        idx++;
    }
    return -1;
}

static void sub_pending_remove(WmwlSurface *child) {
    WmwlSurface *p = child->parent;
    if (p == NULL || !child->sub_pending_listed) return;
    int idx = sub_pending_index_of(p, child);
    if (idx >= 0 && idx < p->sub_pending_below && p->sub_pending_below > 0)
        p->sub_pending_below--;
    wl_list_remove(&child->link_sub_pending);
    wl_list_init(&child->link_sub_pending);
    child->sub_pending_listed = 0;
}

/* Insert child at position `pos` (0..count) in parent's pending children
 * list, and account for whether it lands below the parent surface. */
static void sub_pending_insert_at(WmwlSurface *parent, WmwlSurface *child,
                                  int pos, int below_parent) {
    WmwlSurface *it;
    int idx = 0;
    struct wl_list *before = NULL;
    wl_list_for_each(it, &parent->sub_pending_children, link_sub_pending) {
        if (idx == pos) { before = &it->link_sub_pending; break; }
        idx++;
    }
    if (before != NULL) wl_list_insert(before->prev, &child->link_sub_pending);
    else wl_list_insert(parent->sub_pending_children.prev, &child->link_sub_pending);
    child->sub_pending_listed = 1;
    if (below_parent) parent->sub_pending_below++;
}

static void subsurface_set_position(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->sub_pending_x = x;
    s->sub_pending_y = y;
    s->sub_position_pending = 1;
}

static void subsurface_place_common(struct wl_resource *res, struct wl_resource *sibling,
                                    int above) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL || s->parent == NULL) return;
    WmwlSurface *p = s->parent;
    WmwlSurface *ref = sibling != NULL ? wl_resource_get_user_data(sibling) : NULL;
    if (ref == NULL || ref == s || (ref != p && ref->parent != p)) {
        /* Invalid reference (not a sibling or the parent): ignore without
         * corrupting the stack. Existing adversarial clients probe this path
         * for crash safety; strict BAD_SURFACE reporting is left optional. */
        return;
    }
    /* Requests compose in order on the pending stack; the committed stack is
     * rebuilt from it when the parent state is applied. */
    uint32_t ref_kind = ref == p ? SURFACE_REF_PARENT : SURFACE_REF_SIBLING;
    sub_pending_remove(s);
    int32_t ref_idx = -1;
    uint32_t ref_below = 0u;
    if (ref_kind == SURFACE_REF_SIBLING) {
        ref_idx = sub_pending_index_of(p, ref);
        if (ref_idx < 0) return;
        ref_below = ref_idx < p->sub_pending_below ? 1u : 0u;
    }
    SubsurfacePlacePlan plan;
    plan.valid = 0u;
    plan.pos = -1;
    plan.below_parent = 0u;
    wmwl_subsurface_place_plan(
        ref_kind, ref_idx, ref_below, p->sub_pending_below,
        above ? 1u : 0u, &plan);
    if (plan.valid == 0u) return;
    sub_pending_insert_at(p, s, plan.pos, plan.below_parent != 0u ? 1 : 0);
}

static void subsurface_place_above(struct wl_client *client, struct wl_resource *res,
                                   struct wl_resource *sibling) {
    (void)client;
    subsurface_place_common(res, sibling, 1);
}

static void subsurface_place_below(struct wl_client *client, struct wl_resource *res,
                                   struct wl_resource *sibling) {
    (void)client;
    subsurface_place_common(res, sibling, 0);
}

static void subsurface_set_sync(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->sub_sync_mode = 1;
}

static void subsurface_set_desync(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->sub_sync_mode = 0;
    /* The mode change is immediate. If the parent chain is now
     * desynchronized, cached committed state applies as a whole; when a
     * synchronized ancestor remains, the cache waits for its state apply. */
    if (!surface_effectively_sync(s) && s->sub_cached_valid) {
        surface_apply_sync_cache(s);
        surface_after_state_applied(s);
        surface_sync_origins(s->host);
        mark_dirty(s->host);
    }
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = wmwl_resource_release,
    .set_position = subsurface_set_position,
    .place_above = subsurface_place_above,
    .place_below = subsurface_place_below,
    .set_sync = subsurface_set_sync,
    .set_desync = subsurface_set_desync,
};

static void subsurface_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if (s->subsurface_res == res) s->subsurface_res = NULL;
    subsurface_unlink_from_parent(s);
    subsurface_clear_cached(s);
    subsurface_clear_staged_attach(s);
}

static void subcompositor_get_subsurface(struct wl_client *client, struct wl_resource *res,
                                        uint32_t id, struct wl_resource *surface_res,
                                        struct wl_resource *parent_res) {
    WmwlSurface *s = wl_resource_get_user_data(surface_res);
    WmwlSurface *p = wl_resource_get_user_data(parent_res);
    if (s == NULL || p == NULL) return;
    /* The parent must not be the child or one of its descendants; otherwise
     * the subsurface parent links form a cycle and tree walks (render,
     * destroy) recurse forever. */
    int parent_cycle = 0;
    for (WmwlSurface *cur = p; cur != NULL; cur = cur->parent) {
        if (cur == s) { parent_cycle = 1; break; }
    }
    uint64_t role_result = wmwl_surface_role_subsurface(
        (uint32_t)s->role, s->subsurface_res != NULL ? 1u : 0u,
        parent_cycle ? 1u : 0u);
    uint32_t role_action = (uint32_t)(role_result >> 32u);
    if (role_action == SURFACE_ROLE_ERR_BAD_SURFACE) {
        wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "surface already has a role");
        return;
    }
    if (role_action == SURFACE_ROLE_ERR_BAD_PARENT) {
        wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                               "parent is the surface or one of its descendants");
        return;
    }
    if (role_action != SURFACE_ROLE_OK) return;
    struct wl_resource *r = wl_resource_create(client, &wl_subsurface_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    s->role = (int)(role_result & 0xFFFFFFFFu);
    if (s->id == 0u) s->id = p->host->next_win++;
    s->parent = p;
    s->subsurface_res = r;
    s->sub_sync_mode = 1; /* new subsurfaces start synchronized */
    s->sub_pending_x = 0;
    s->sub_pending_y = 0;
    s->sub_position_pending = 0;
    /* Adding a subsurface is double-buffered on the parent: it joins the
     * pending stack as the top-most child and becomes visible/committed when
     * the parent state is applied. */
    wl_list_insert(p->sub_pending_children.prev, &s->link_sub_pending);
    s->sub_pending_listed = 1;
    wl_resource_set_implementation(r, &subsurface_impl, s, subsurface_resource_destroy);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = wmwl_resource_release,
    .get_subsurface = subcompositor_get_subsurface,
};

void subcompositor_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wl_subcompositor_interface, version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &subcompositor_impl, NULL, NULL);
}
