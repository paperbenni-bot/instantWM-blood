/*
 * wayland_surface.c - wl_surface/compositor/region state plus subcompositor/subsurfaces.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"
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
    if (s->map_requested && !s->destroy_emitted) {
        s->destroy_emitted = 1;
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
    while (s != NULL && s->role == WM_ROLE_SUBSURFACE) {
        if (s->sub_sync_mode) return 1;
        s = s->parent;
    }
    return 0;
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

static void subsurface_unparent_children(WmwlHost *h, WmwlSurface *parent) {
    if (h == NULL || parent == NULL) return;
    WmwlSurface *it;
    wl_list_for_each(it, &h->surfaces, link) {
        if (it == parent || it->parent != parent) continue;
        subsurface_unlink_from_parent(it);
        subsurface_clear_cached(it);
        subsurface_clear_staged_attach(it);
    }
}

static void surface_free(WmwlSurface *s) {
    WmwlHost *h = s->host;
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
    if (h->drag_focus == s) h->drag_focus = NULL;
    if (h->drag_origin == s) h->drag_origin = NULL;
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
    subsurface_clear_cached(s);
    subsurface_clear_staged_attach(s);
    surface_detach_buffer(s);
    surface_send_frame_done(s, now_ms());
    subsurface_unparent_children(h, s);
    subsurface_unlink_from_parent(s);
    /* Lock surfaces outlive their wl_surface; forget the back pointer so
     * their destructor cannot touch freed memory. */
    if (h->session_lock != NULL) {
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

static void surface_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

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
        s->attach_offset_pending = 1;
        s->attach_offset_x = x;
        s->attach_offset_y = y;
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
    s->input_pending = 1;
    if (region == NULL) {
        /* NULL restores the default (infinite) input region. */
        s->input_pending_set = 0;
        return;
    }
    s->input_pending_set = 1;
    WmwlRegion *r = region_of(region);
    s->input_pending_rects = input_region_copy(r, &s->input_pending_count);
}

static void surface_set_buffer_transform(struct wl_client *client, struct wl_resource *res, int32_t transform) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    /* Rendering does not rotate the buffer yet (documented), but keep the
     * committed value so preferred_buffer_transform and future rotation
     * work agree; out-of-range enum values are ignored. Subsurfaces stage it
     * as double-buffered commit state (cached while synchronized). */
    if (transform >= 0 && transform <= 7) {
        if (s->role == WM_ROLE_SUBSURFACE) {
            s->buffer_transform_pending_valid = 1;
            s->buffer_transform_pending = transform;
        } else {
            s->buffer_transform = transform;
        }
    }
}

static void surface_set_buffer_scale(struct wl_client *client, struct wl_resource *res, int32_t scale) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if (scale < 1) scale = 1;
    if (scale > 65536) scale = 65536;
    if (s->role == WM_ROLE_SUBSURFACE) {
        s->buffer_scale_pending_valid = 1;
        s->buffer_scale_pending = scale;
    } else {
        s->buffer_scale = scale;
    }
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
    s->attach_offset_pending = 1;
    s->attach_offset_x = x;
    s->attach_offset_y = y;
}

void layer_surface_configure_send(WmwlSurface *s) {
    WmwlHost *h = s->host;
    if (s->layer_surface == NULL) return;
    int32_t w = s->sw;
    int32_t ht = s->sh;
    zwlr_layer_surface_v1_send_configure(s->layer_surface,
                                        wl_display_next_serial(h->display),
                                        (uint32_t)w, (uint32_t)ht);
    s->configure_w = w;
    s->configure_h = ht;
    s->layer_configured = 1;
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
    if (value > (int64_t)INT32_MAX) return INT32_MAX;
    if (value < (int64_t)INT32_MIN) return INT32_MIN;
    return (int32_t)value;
}

int32_t layer_resolved_size(int32_t total, int32_t margin_a, int32_t margin_b) {
    int64_t v = (int64_t)total - (int64_t)margin_a - (int64_t)margin_b;
    if (v > (int64_t)INT32_MAX) return INT32_MAX;
    if (v < 1) return 1;
    return (int32_t)v;
}

/* Buffer pixels -> logical surface coordinates (wl_surface.buffer_scale). */
int32_t surface_scale(WmwlSurface *s) { return s->buffer_scale > 0 ? s->buffer_scale : 1; }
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
    if (has_geometry && geo > 0) return geo;
    int32_t sc = scale > 0 ? scale : 1;
    if (buffer_len > 0) {
        int32_t logical = buffer_len / sc;
        /* A buffer scale larger than the buffer must not collapse the
         * surface to zero size (the WM would track a 0x0 client). */
        return logical > 0 ? logical : 1;
    }
    return fallback > 0 ? fallback : 1;
}
/* 90/270 and flipped 90/270 buffer transforms swap the buffer's axes. The
 * transformed buffer size is the surface content size in logical coordinates
 * (wl_surface.set_buffer_transform order: transform, then scale); the client's
 * explicit window geometry already lives in that transformed space. Mirrors
 * surface_content_size in wayland_render.c. */
static int surface_buffer_transform_swaps(int32_t transform) {
    return transform == 1 || transform == 3 || transform == 5 || transform == 7;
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

static void layer_surface_place(WmwlSurface *s) {    WmwlHost *h = s->host;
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
    s->sx = layer_clamp_coord(x);
    s->sy = layer_clamp_coord(y);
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
            if (s->buffer != NULL) {
                s->sw = surface_logical_w(s);
                s->sh = surface_logical_h(s);
            }
            text_input_popup_sync_surface(h, s);
        } else {
            if (!s->ever_committed) {
                s->ever_committed = 1;
                if (s->xdg_popup != NULL && s->xdg_surface != NULL) {
                    popup_place(s);
                    popup_configure_send(s);
                }
            }
            if (s->buffer != NULL && !wl_list_empty(&s->link_popup)) {
                /* already mapped */
            } else if (s->buffer != NULL && s->configured) {
                /* Append: a child popup is created after its parent, so it draws
                 * on top (hit testing walks the list backwards). */
                wl_list_insert(h->popups.prev, &s->link_popup);
            }
        }
    } else if (s->role == WM_ROLE_LOCK) {
        /* Lock surfaces are positioned by the compositor and drawn instead of
         * the normal scene while the session is locked. */
        if (s->buffer != NULL) {
            s->sw = surface_logical_w(s);
            s->sh = surface_logical_h(s);
        }
        mark_dirty(h);
    } else if (s->role == WM_ROLE_LAYER) {
        if (!s->layer_configured) {
            /* compute the size to propose (overflow-safe for huge margins) */
            int32_t w = s->sw;
            int32_t ht = s->sh;
            if (w <= 0) {
                if ((s->anchor & 4u) && (s->anchor & 8u))
                    w = layer_resolved_size(h->width, s->margin_left, s->margin_right);
                else w = h->width > 0 ? h->width : 1;
            }
            if (ht <= 0) {
                if ((s->anchor & 1u) && (s->anchor & 2u))
                    ht = layer_resolved_size(h->height, s->margin_top, s->margin_bottom);
                else ht = h->height > 0 ? h->height : 1;
            }
            if (w < 1) w = 1;
            if (ht < 1) ht = 1;
            s->sw = w;
            s->sh = ht;
            layer_surface_configure_send(s);
        }
        if (s->buffer != NULL && !s->layer_mapped) {
            s->layer_mapped = 1;
            layer_surface_place(s);
            wl_list_insert(&h->layers[s->layer < 4u ? s->layer : 2u], &s->link_layer);
        } else if (s->buffer == NULL && s->layer_mapped) {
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
    s->attach_offset_pending = 0;

    /* Subsurface buffer transform/scale are double-buffered like the other
     * surface state; non-subsurfaces keep the legacy immediate request path. */
    if (s->role == WM_ROLE_SUBSURFACE) {
        if (s->buffer_transform_pending_valid) {
            s->buffer_transform = s->buffer_transform_pending;
            s->buffer_transform_pending_valid = 0;
        }
        if (s->buffer_scale_pending_valid) {
            s->buffer_scale = s->buffer_scale_pending;
            s->buffer_scale_pending_valid = 0;
        }
    }

    /* The window geometry is double-buffered: set_window_geometry staged it,
     * commit makes it current. */
    if (s->geo_pending_valid) {
        s->geo_pending_valid = 0;
        s->has_geometry = 1;
        s->geo_x = s->geo_pending_x;
        s->geo_y = s->geo_pending_y;
        s->geo_w = s->geo_pending_w;
        s->geo_h = s->geo_pending_h;
        mark_dirty(h);
    }

    /* Double-buffered input region (set_input_region). */
    if (s->input_pending) {
        s->input_pending = 0;
        input_region_free(&s->input_rects, &s->input_count);
        s->input_rects = s->input_pending_rects;
        s->input_count = s->input_pending_count;
        s->input_region_set = s->input_pending_set;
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
    if (s->attach_pending) {
        if (ext_hold) {
            WmwlBuffer *nb = s->buffer;
            s->buffer = s->held_prev;
            s->held_prev = NULL;
            s->pending_buffer = nb;
            if (nb != NULL) { nb->busy = 1; nb->attached_to = s; }
            s->bw = s->buffer != NULL ? s->buffer->w : 1;
            s->bh = s->buffer != NULL ? s->buffer->h : 1;
        } else {
            if (s->held_prev != NULL) {
                WmwlBuffer *old = s->held_prev;
                s->held_prev = NULL;
                buffer_drop_surface_ref(old, s);
            }
            /* Arm the release token for this committed use. The last present
             * already cleared it (the buffer stays attached as cached
             * content), and a present can also happen between attach and
             * commit: without this the client would never get another
             * wl_buffer.release and single-buffered clients (ghostty/GTK4)
             * stop drawing after one frame. If a release is still owed, busy
             * stays set: exactly one outstanding release per buffer. */
            if (s->buffer != NULL) s->buffer->busy = 1;
        }
    }

    /* Layer-shell set_layer is double-buffered like the other surface state. */
    layer_surface_commit(s);

    if (ext_hold && s->attach_pending && s->pending_buffer == NULL)
        s->pending_detach = 1;
    surface_apply_role(s, s->attach_pending && !ext_hold);

    /* xwayland_shell serials are double-buffered: applying one may complete
     * the association with an X11 window. */
    if (s->xwl_serial_pending_valid) {
        s->xwl_serial = s->xwl_serial_pending;
        s->xwl_serial_valid = 1;
        s->xwl_serial_pending_valid = 0;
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
    s->sub_cached_valid = 1;

    if (s->sub_pending_attach_valid) {
        WmwlBuffer *nb = s->sub_pending_attach_buffer;
        WmwlBuffer *old = s->sub_cached_buffer;
        s->sub_pending_attach_buffer = NULL;
        s->sub_pending_attach_valid = 0;
        s->sub_cached_buffer = NULL;
        s->sub_cached_buffer_set = 0;
        if (old != NULL && old != nb) surface_release_uncommitted_buffer(s, old);
        if (nb != NULL) {
            nb->busy = 1;
            nb->attached_to = s;
        }
        s->sub_cached_buffer = nb;
        s->sub_cached_buffer_set = 1;
    }
    if (s->attach_offset_pending) {
        if (!s->sub_cached_offset_valid) {
            s->sub_cached_offset_valid = 1;
            s->sub_cached_offset_x = 0;
            s->sub_cached_offset_y = 0;
        }
        s->sub_cached_offset_x = layer_clamp_coord((int64_t)s->sub_cached_offset_x
                                                   + (int64_t)s->attach_offset_x);
        s->sub_cached_offset_y = layer_clamp_coord((int64_t)s->sub_cached_offset_y
                                                   + (int64_t)s->attach_offset_y);
        s->attach_offset_pending = 0;
    }
    if (s->geo_pending_valid) {
        s->geo_pending_valid = 0;
        s->sub_cached_geometry_valid = 1;
        s->sub_cached_geo_x = s->geo_pending_x;
        s->sub_cached_geo_y = s->geo_pending_y;
        s->sub_cached_geo_w = s->geo_pending_w;
        s->sub_cached_geo_h = s->geo_pending_h;
    }
    if (s->input_pending) {
        s->input_pending = 0;
        if (s->sub_cached_input_rects != NULL) free(s->sub_cached_input_rects);
        s->sub_cached_input_valid = 1;
        s->sub_cached_input_set = s->input_pending_set;
        s->sub_cached_input_count = s->input_pending_count;
        s->sub_cached_input_rects = s->input_pending_rects;
        s->input_pending_rects = NULL;
        s->input_pending_count = 0;
        s->input_pending_set = 0;
    }
    if (s->buffer_transform_pending_valid) {
        s->sub_cached_transform_valid = 1;
        s->sub_cached_transform = s->buffer_transform_pending;
        s->buffer_transform_pending_valid = 0;
    }
    if (s->buffer_scale_pending_valid) {
        s->sub_cached_scale_valid = 1;
        s->sub_cached_scale = s->buffer_scale_pending;
        s->buffer_scale_pending_valid = 0;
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
    int cb_set = s->sub_cached_buffer_set;
    s->sub_cached_buffer = NULL;
    s->sub_cached_buffer_set = 0;
    s->sub_cached_valid = 0;
    if (cb_set) surface_assign_buffer(s, cb);

    if (s->sub_cached_geometry_valid) {
        s->sub_cached_geometry_valid = 0;
        s->geo_pending_valid = 1;
        s->geo_pending_x = s->sub_cached_geo_x;
        s->geo_pending_y = s->sub_cached_geo_y;
        s->geo_pending_w = s->sub_cached_geo_w;
        s->geo_pending_h = s->sub_cached_geo_h;
    }
    if (s->sub_cached_input_valid) {
        s->sub_cached_input_valid = 0;
        s->input_pending = 1;
        s->input_pending_set = s->sub_cached_input_set;
        s->input_pending_count = s->sub_cached_input_count;
        s->input_pending_rects = s->sub_cached_input_rects;
        s->sub_cached_input_rects = NULL;
        s->sub_cached_input_count = 0;
        s->sub_cached_input_set = 0;
    }
    if (s->sub_cached_transform_valid) {
        s->sub_cached_transform_valid = 0;
        s->buffer_transform_pending_valid = 1;
        s->buffer_transform_pending = s->sub_cached_transform;
    }
    if (s->sub_cached_scale_valid) {
        s->sub_cached_scale_valid = 0;
        s->buffer_scale_pending_valid = 1;
        s->buffer_scale_pending = s->sub_cached_scale;
    }
    if (s->sub_cached_offset_valid) {
        s->sub_cached_offset_valid = 0;
        s->attach_offset_pending = 1;
        s->attach_offset_x = s->sub_cached_offset_x;
        s->attach_offset_y = s->sub_cached_offset_y;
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
    if (s->sub_position_pending) {
        s->sub_x = s->sub_pending_x;
        s->sub_y = s->sub_pending_y;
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
        if (child->sub_position_pending) {
            child->sub_x = child->sub_pending_x;
            child->sub_y = child->sub_pending_y;
            child->sub_position_pending = 0;
        }
        count++;
    }
    int below = parent->sub_pending_below;
    if (below < 0) below = 0;
    if (below > count) below = count;
    parent->sub_parent_below = below;

    int parent_sync = surface_effectively_sync(parent);
    wl_list_for_each(child, &parent->sub_pending_children, link_sub_pending) {
        int flush = parent_sync || child->sub_sync_mode;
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

    /* Synchronized subsurface: cache the committed state until the parent
     * applies its state (or set_desync releases it). */
    if (surface_effectively_sync(s)) {
        surface_record_sync_commit(s);
        return;
    }

    /* Desynchronized subsurface: a staged attach becomes the pending buffer
     * for this commit; any cached state from synchronized mode is applied as a
     * whole first (Wayland set_desync/cached-state rule). */
    if (s->role == WM_ROLE_SUBSURFACE && s->sub_pending_attach_valid) {
        WmwlBuffer *nb = s->sub_pending_attach_buffer;
        s->sub_pending_attach_buffer = NULL;
        s->sub_pending_attach_valid = 0;
        surface_assign_buffer(s, nb);
    }
    if (s->sub_cached_valid) surface_apply_sync_cache(s);

    surface_commit_apply_now(s);

    if (s->role == WM_ROLE_SUBSURFACE && s->sub_position_pending) {
        s->sub_x = s->sub_pending_x;
        s->sub_y = s->sub_pending_y;
        s->sub_position_pending = 0;
    }
    surface_after_state_applied(s);
    surface_sync_origins(h);
}

static const struct wl_surface_interface surface_impl = {
    .destroy = surface_destroy_req,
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
    s->acquire_handle = -1;
    s->release_handle = -1;
    s->pending_acquire_handle = -1;
    s->pending_release_handle = -1;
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

static void region_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void region_append(WmwlRegion *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (w <= 0 || h <= 0) return;
    /* Clamp to a bounded coordinate domain so x+w / y+h arithmetic cannot
     * overflow anywhere (adversarial regions may pass INT32_MIN/MAX). */
    const int64_t limit = 1073741824LL;
    int64_t x0 = x, y0 = y;
    int64_t x1 = x0 + (int64_t)w, y1 = y0 + (int64_t)h;
    if (x1 <= -limit || y1 <= -limit || x0 >= limit || y0 >= limit) return;
    if (x0 < -limit) x0 = -limit;
    if (y0 < -limit) y0 = -limit;
    if (x1 > limit) x1 = limit;
    if (y1 > limit) y1 = limit;
    if (x1 <= x0 || y1 <= y0) return;
    if (r->count == r->cap) {
        int nc = r->cap > 0 ? r->cap * 2 : 4;
        WmwlRegionRect *nr = realloc(r->rects, (size_t)nc * sizeof *nr);
        if (nr == NULL) return;
        r->rects = nr;
        r->cap = nc;
    }
    r->rects[r->count].x = (int32_t)x0;
    r->rects[r->count].y = (int32_t)y0;
    r->rects[r->count].w = (int32_t)(x1 - x0);
    r->rects[r->count].h = (int32_t)(y1 - y0);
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
    /* Reject pathological subtract regions whose corners overflow int32;
     * they cannot be represented in the stored rect list anyway. */
    int64_t sx = x, sy = y;
    int64_t sx1 = sx + (int64_t)w, sy1 = sy + (int64_t)h;
    if (sx1 > 1073741824LL) sx1 = 1073741824LL;
    if (sy1 > 1073741824LL) sy1 = 1073741824LL;
    if (sx < -1073741824LL) sx = -1073741824LL;
    if (sy < -1073741824LL) sy = -1073741824LL;
    if (sx1 <= sx || sy1 <= sy) return;
    WmwlRegion out;
    memset(&out, 0, sizeof out);
    for (int i = 0; i < r->count; i++) {
        WmwlRegionRect a = r->rects[i];
        int64_t ax0 = a.x, ay0 = a.y;
        int64_t ax1 = ax0 + (int64_t)a.w, ay1 = ay0 + (int64_t)a.h;
        int ix = ax0 < sx1 && sx < ax1;
        int iy = ay0 < sy1 && sy < ay1;
        if (!ix || !iy) {
            region_append(&out, a.x, a.y, a.w, a.h);
            continue;
        }
        if (sy > ay0) region_append(&out, a.x, a.y, a.w, (int32_t)(sy - ay0));
        if (sy1 < ay1) region_append(&out, a.x, (int32_t)sy1, a.w, (int32_t)(ay1 - sy1));
        int64_t y0 = ay0 > sy ? ay0 : sy;
        int64_t y1 = ay1 < sy1 ? ay1 : sy1;
        if (sx > ax0) region_append(&out, a.x, (int32_t)y0, (int32_t)(sx - ax0), (int32_t)(y1 - y0));
        if (sx1 < ax1) region_append(&out, (int32_t)sx1, (int32_t)y0, (int32_t)(ax1 - sx1), (int32_t)(y1 - y0));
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
    .destroy = region_destroy_req,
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

static void subsurface_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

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
    sub_pending_remove(s);
    int pos = 0;
    int below_parent = 0;
    if (ref == p) {
        pos = p->sub_pending_below;
        below_parent = above ? 0 : 1;
    } else {
        int ref_idx = sub_pending_index_of(p, ref);
        if (ref_idx < 0) return;
        int ref_below = ref_idx < p->sub_pending_below;
        pos = above ? ref_idx + 1 : ref_idx;
        below_parent = ref_below;
    }
    sub_pending_insert_at(p, s, pos, below_parent);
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
    .destroy = subsurface_destroy_req,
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
    if (s->role != WM_ROLE_NONE || s->subsurface_res != NULL) {
        wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "surface already has a role");
        return;
    }
    /* The parent must not be the child or one of its descendants; otherwise
     * the subsurface parent links form a cycle and tree walks (render,
     * destroy) recurse forever. */
    for (WmwlSurface *cur = p; cur != NULL; cur = cur->parent) {
        if (cur == s) {
            wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                                   "parent is the surface or one of its descendants");
            return;
        }
    }
    struct wl_resource *r = wl_resource_create(client, &wl_subsurface_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    s->role = WM_ROLE_SUBSURFACE;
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

static void subcompositor_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = subcompositor_destroy_req,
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

/* Pure mirror of the window geometry selection (wm_logical_size above). */
int32_t wmwl_test_geometry_select(int32_t has_geometry, int32_t geo, int32_t buffer_len,
                                  int32_t scale, int32_t fallback) {
    return wm_logical_size(has_geometry != 0, geo, buffer_len, scale, fallback);
}

