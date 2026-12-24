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
 * Their handlers all check the user data for NULL first. */
static void surface_orphan_ext_resources(WmwlSurface *s) {
    struct wl_resource *owned[6] = {
        s->viewport_res, s->alpha_res, s->content_type_res,
        s->fifo_res, s->commit_timer_res, s->tearing_res,
    };
    for (size_t i = 0; i < sizeof owned / sizeof owned[0]; i++) {
        if (owned[i] != NULL) wl_resource_set_user_data(owned[i], NULL);
    }
    s->viewport_res = NULL;
    s->alpha_res = NULL;
    s->content_type_res = NULL;
    s->fifo_res = NULL;
    s->commit_timer_res = NULL;
    s->tearing_res = NULL;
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
    if (h->open && h->display != NULL) popup_dismiss_tree(h, s);
    focus_clear_if(h, s);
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
    surface_detach_buffer(s);
    surface_send_frame_done(s, now_ms());
    WmwlSurface *child, *ctmp;
    wl_list_for_each_safe(child, ctmp, &s->subsurfaces, link_sub) {
        wl_list_remove(&child->link_sub);
        wl_list_init(&child->link_sub);
        child->parent = NULL;
    }
    if (s->parent != NULL) {
        wl_list_remove(&s->link_sub);
        wl_list_init(&s->link_sub);
    }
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
    /* Constraint objects reference the surface: tear them down while it is
     * still alive (the destructors read the cleared fields). */
    if (s->lock_res != NULL) {
        struct wl_resource *r = s->lock_res;
        s->lock_res = NULL;
        wl_resource_destroy(r);
    }
    if (s->confine_res != NULL) {
        struct wl_resource *r = s->confine_res;
        s->confine_res = NULL;
        s->confine_count = 0;
        wl_resource_destroy(r);
    }
    /* Surface extension objects (viewport, fifo, commit timer, ...) keep the
     * surface in their user data and may legally outlive it: make them inert
     * so a later request or destroy cannot reach freed memory. A held fifo
     * barrier therefore never outlives its surface. */
    surface_orphan_ext_resources(s);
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

static void surface_attach_req(struct wl_client *client, struct wl_resource *res,
                               struct wl_resource *buffer, int32_t x, int32_t y) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if (s->role == WM_ROLE_NONE) NESTED_DEBUG("attach roleless surface id=%u buffer=%p\n", (unsigned)s->id, (void *)buffer);
    WmwlBuffer *nb = buffer != NULL ? wl_resource_get_user_data(buffer) : NULL;
    NESTED_DEBUG("attach surface=%u buffer=%p\n", (unsigned)s->id, (void *)nb);
    /* The buffer switch is finalized at commit: a fifo or commit-timing
     * constraint may hold this commit, in which case the previous buffer is
     * restored (see the surface_ext_commit block in surface_commit_req). */
    if (s->held_prev != NULL) {
        WmwlBuffer *old = s->held_prev;
        s->held_prev = NULL;
        buffer_drop_surface_ref(old, s);
    }
    if (s->pending_buffer != NULL) {
        WmwlBuffer *old = s->pending_buffer;
        s->pending_buffer = NULL;
        buffer_drop_surface_ref(old, s);
    }
    if (nb != NULL && s->buffer == nb) {
        /* Single-buffered clients (GTK4, ghostty) re-attach the buffer that
         * is already current every frame. Moving it to held_prev would
         * release it at commit while it is still on screen; the client then
         * destroys it and the surface keeps a dangling pointer. */
        s->attach_pending = 1;
        NESTED_DEBUG("attach reuse surface=%u\n", (unsigned)s->id);
        mark_dirty(s->host);
        return;
    }
    s->held_prev = s->buffer;
    s->buffer = NULL;
    s->drawable = 0;
    if (buffer != NULL) {
        WmwlBuffer *b = nb;
        if (b != NULL) {
            s->buffer = b;
            b->busy = 1;
            b->attached_to = s;
            b->tex_valid = 0;
            if (b->kind == WM_BUF_SOLID) {
                /* The buffer has no intrinsic size; the surface rectangle is
                 * authoritative and refreshed at draw time. */
                s->bw = 1;
                s->bh = 1;
            } else {
                s->bw = b->w;
                s->bh = b->h;
            }
        }
    }
    s->attach_pending = 1;
    (void)x;
    (void)y;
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
    (void)client; (void)res; (void)region;
}

static void surface_set_buffer_transform(struct wl_client *client, struct wl_resource *res, int32_t transform) {
    (void)client; (void)res; (void)transform; /* TODO: apply transforms */
}

static void surface_set_buffer_scale(struct wl_client *client, struct wl_resource *res, int32_t scale) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->buffer_scale = scale > 0 ? scale : 1;
}

static void surface_damage_buffer(struct wl_client *client, struct wl_resource *res,
                                  int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)x; (void)y; (void)w; (void)h;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s != NULL) mark_dirty(s->host);
}

static void surface_offset(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y) {
    (void)client; (void)res; (void)x; (void)y;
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
    if (buffer_len > 0) return buffer_len / sc;
    return fallback > 0 ? fallback : 1;
}
int32_t surface_logical_w(WmwlSurface *s) {
    return wm_logical_size(s->has_geometry, s->geo_w,
                           s->buffer != NULL ? s->bw : 0, surface_scale(s), s->sw);
}
int32_t surface_logical_h(WmwlSurface *s) {
    return wm_logical_size(s->has_geometry, s->geo_h,
                           s->buffer != NULL ? s->bh : 0, surface_scale(s), s->sh);
}

static void layer_surface_place(WmwlSurface *s) {    WmwlHost *h = s->host;
    int32_t w = s->sw > 0 ? s->sw : h->width;
    int32_t ht = s->sh > 0 ? s->sh : h->height;
    int32_t x;
    /* anchor bits: top=1, bottom=2, left=4, right=8 (wlr protocol) */
    if ((s->anchor & 4u) && (s->anchor & 8u)) x = s->margin_left;
    else if (s->anchor & 8u) x = h->width - w - s->margin_right;
    else if (s->anchor & 4u) x = s->margin_left;
    else x = (h->width - w) / 2;
    int32_t y;
    if ((s->anchor & 1u) && (s->anchor & 2u)) y = s->margin_top;
    else if (s->anchor & 2u) y = h->height - ht - s->margin_bottom;
    else if (s->anchor & 1u) y = s->margin_top;
    else y = (h->height - ht) / 2;
    s->sx = x;
    s->sy = y;
}

static void surface_commit_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    WmwlHost *h = s->host;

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

    /* Desktop-extension surface state (viewporter, alpha modifier,
     * content-type, fifo, commit-timing, presentation discard). When the
     * commit is held by a fifo/commit-timing constraint the newly attached
     * buffer waits in pending_buffer and the previous content stays. */
    int ext_hold = surface_ext_commit(s);
    if (ext_hold && s->commit_timed && s->commit_timer != NULL) {
        /* wl_event_source timers are one-shot and surface_ext_commit only
         * arms the source when it is first created: a second timed commit
         * would hold its buffer forever. Re-arm for this commit's deadline
         * (the callback in wayland_desktop_ext.c releases it). */
        uint64_t now = now_ns();
        uint64_t wait = s->commit_time_ns > now ? s->commit_time_ns - now : 0;
        wl_event_source_timer_update(s->commit_timer, (int)(wait / 1000000ull) + 1);
    }
    if (ext_hold) {
        NESTED_DEBUG("commit held surface=%u fifo=%d timed=%d\n",
                     (unsigned)s->id, s->fifo_barrier != 0, s->commit_timed);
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

    if (s->role == WM_ROLE_TOPLEVEL) {
        if (!s->ever_committed) {
            s->ever_committed = 1;
            if (s->buffer != NULL) {
                s->sw = surface_logical_w(s);
                s->sh = surface_logical_h(s);
            } else if (s->sw <= 0 || s->sh <= 0) {
                s->sw = s->min_w > 0 ? s->min_w : 1;
                s->sh = s->min_h > 0 ? s->min_h : 1;
            }
            if (!s->map_requested) {
                s->map_requested = 1;
                WmwlEvent ev = event_new(WM_EVENT_MAP_REQUEST, s->id);
                ev.x = s->sx; ev.y = s->sy; ev.w = s->sw; ev.h = s->sh;
                push_event(h, ev);
            }
        }
        if (s->wm_mapped && s->buffer != NULL && !s->drawable) {
            s->drawable = 1;
            struct wl_resource *out_res = output_res_for_client(h, surface_client(s));
            if (out_res != NULL) wl_surface_send_enter(s->resource, out_res);
            push_event(h, event_new(WM_EVENT_EXPOSE, s->id));
        }
        if (!s->buffer && s->map_requested) {
            /* An attached xdg_toplevel_drag toplevel detaches on unmap
             * (withdrawing the buffer). */
            toplevel_drag_surface_unmapped(s);
        }
        if (!s->buffer && s->drawable) {
            /* The client withdrew its content: same meaning as an X11
             * unmap. Reset the request state so a later re-attach maps it
             * again through the WM (a fresh MapRequest). */
            s->drawable = 0;
            s->wm_mapped = 0;
            s->map_requested = 0;
            s->ever_committed = 0;
            stack_remove(s);
            focus_clear_if(h, s);
            WmwlEvent ev = event_new(WM_EVENT_UNMAP_NOTIFY, s->id);
            ev.mode = 0;
            push_event(h, ev);
        }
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
            /* compute the size to propose */
            int32_t w = s->sw;
            int32_t ht = s->sh;
            if (w <= 0) {
                if ((s->anchor & 4u) && (s->anchor & 8u)) w = h->width - s->margin_left - s->margin_right;
                else w = h->width;
            }
            if (ht <= 0) {
                if ((s->anchor & 1u) && (s->anchor & 2u)) ht = h->height - s->margin_top - s->margin_bottom;
                else ht = h->height;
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

    /* frame callbacks fire on the next rendered frame */
    mark_dirty(h);
    wl_display_flush_clients(h->display);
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
    s->buffer_scale = 1;
    s->border_argb = 0xFF89B4FAu;
    s->acquire_handle = -1;
    s->release_handle = -1;
    s->pending_acquire_handle = -1;
    s->pending_release_handle = -1;
    surface_ext_init(s);
    wl_list_init(&s->frame_callbacks);
    wl_list_init(&s->subsurfaces);
    wl_list_init(&s->link_sub);
    wl_list_init(&s->link_stack);
    wl_list_init(&s->link_popup);
    wl_list_init(&s->link_layer);
    wl_list_insert(&h->surfaces, &s->link);
    wl_resource_set_implementation(r, &surface_impl, s, surface_resource_destroy);
}

static void region_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void region_append(WmwlRegion *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (w <= 0 || h <= 0) return;
    if (r->count == r->cap) {
        int nc = r->cap > 0 ? r->cap * 2 : 4;
        WmwlRegionRect *nr = realloc(r->rects, (size_t)nc * sizeof *nr);
        if (nr == NULL) return;
        r->rects = nr;
        r->cap = nc;
    }
    r->rects[r->count].x = x;
    r->rects[r->count].y = y;
    r->rects[r->count].w = w;
    r->rects[r->count].h = h;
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
        int ix = a.x < x + w && x < a.x + a.w;
        int iy = a.y < y + h && y < a.y + a.h;
        if (!ix || !iy) {
            region_append(&out, a.x, a.y, a.w, a.h);
            continue;
        }
        if (y > a.y) region_append(&out, a.x, a.y, a.w, y - a.y);
        if (y + h < a.y + a.h) region_append(&out, a.x, y + h, a.w, a.y + a.h - (y + h));
        int32_t y0 = a.y > y ? a.y : y;
        int32_t y1 = a.y + a.h < y + h ? a.y + a.h : y + h;
        if (x > a.x) region_append(&out, a.x, y0, x - a.x, y1 - y0);
        if (x + w < a.x + a.w) region_append(&out, x + w, y0, a.x + a.w - (x + w), y1 - y0);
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

static void subsurface_set_position(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y) {
    (void)client;
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->sub_x = x;
    s->sub_y = y;
    mark_dirty(s->host);
}

static void subsurface_place(struct wl_client *client, struct wl_resource *res, struct wl_resource *sibling) {
    (void)client; (void)res; (void)sibling; /* TODO: explicit sibling ordering */
}

static void subsurface_set_sync(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res; /* TODO: synchronized commit semantics */
}

static void subsurface_set_desync(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = subsurface_destroy_req,
    .set_position = subsurface_set_position,
    .place_above = subsurface_place,
    .place_below = subsurface_place,
    .set_sync = subsurface_set_sync,
    .set_desync = subsurface_set_desync,
};

static void subsurface_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->parent = NULL;
    if (!wl_list_empty(&s->link_sub)) {
        wl_list_remove(&s->link_sub);
        wl_list_init(&s->link_sub);
    }
}

static void subcompositor_get_subsurface(struct wl_client *client, struct wl_resource *res,
                                        uint32_t id, struct wl_resource *surface_res,
                                        struct wl_resource *parent_res) {
    WmwlSurface *s = wl_resource_get_user_data(surface_res);
    WmwlSurface *p = wl_resource_get_user_data(parent_res);
    if (s == NULL || p == NULL) return;
    if (s->role != WM_ROLE_NONE) {
        wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "surface already has a role");
        return;
    }
    if (s == p) {
        wl_resource_post_error(res, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT, "surface cannot be its own parent");
        return;
    }
    s->role = WM_ROLE_SUBSURFACE;
    s->parent = p;
    wl_list_insert(&p->subsurfaces, &s->link_sub);
    struct wl_resource *r = wl_resource_create(client, &wl_subsurface_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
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

