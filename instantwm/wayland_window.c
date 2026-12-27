/*
 * wayland_window.c - flat per-window ABI shared by Wayland surfaces and X11 windows.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

/* Props flag assembly and presentation/map decisions are shared with
 * backend/window_policy.blood. */
#define WINDOW_STATE_MAPPED 1u
#define WINDOW_STATE_HIDDEN 2u
#define WINDOW_STATE_MINIMIZED 4u
#define WINDOW_STATE_DRAWABLE 8u
#define WINDOW_STATE_IN_STACK 16u
#define WINDOW_STATE_BUFFER 32u
#define WINDOW_ACT_STACK_ADD 1u
#define WINDOW_ACT_STACK_REMOVE 2u
#define WINDOW_ACT_EXPOSE 4u
#define WINDOW_ACT_CONFIGURE 8u
#define WINDOW_ACT_EXT_MAP 16u
#define WINDOW_ACT_EXT_STATE 32u
#define WINDOW_ACT_DRAG_UNMAP 64u
#define WINDOW_ACT_CAPTURE_GONE 128u
#define WINDOW_ACT_FOCUS_CLEAR 256u
#define WINDOW_ACT_REJECT 512u

extern uint32_t wmwl_window_props_flags(uint32_t drawable, uint32_t configured,
                                        uint32_t fullscreen, uint32_t max_vert,
                                        uint32_t max_horz, uint32_t transient,
                                        uint32_t activated, uint32_t dialog);
extern uint64_t wmwl_window_map_step(uint32_t state);
extern uint64_t wmwl_window_unmap_step(uint32_t state);
extern uint64_t wmwl_window_present_step(uint32_t state, uint32_t show);

/* Bar window geometry/mapping/removal transitions are shared with
 * backend/bar_policy.blood. Live pixels/texture frees stay in C actions. */
#define BAR_WIN_OP_CONFIGURE 1u
#define BAR_WIN_OP_MAP 2u
#define BAR_WIN_OP_UNMAP 3u
#define BAR_WIN_OP_REMOVE 4u
#define BAR_WIN_ACT_MARK_DIRTY 1u
#define BAR_WIN_ACT_FREE_PIXELS 2u
#define BAR_WIN_ACT_CLEAR_TEX 4u

typedef struct BarOverlayWindowState {
    int32_t x, y, w, h;
    int32_t want_w, want_h;
    uint32_t mapped, dead;
} BarOverlayWindowState;
_Static_assert(sizeof(BarOverlayWindowState) == 32, "BarOverlayWindowState layout");

extern uint32_t wmwl_bar_window_step(BarOverlayWindowState *state, uint32_t op,
                                     int32_t x, int32_t y, int32_t w, int32_t h);

static BarOverlayWindowState bar_window_state_load(const WmwlBar *b) {
    BarOverlayWindowState st;
    st.x = b->x;
    st.y = b->y;
    st.w = b->w;
    st.h = b->h;
    st.want_w = b->want_w;
    st.want_h = b->want_h;
    st.mapped = b->mapped ? 1u : 0u;
    st.dead = b->dead ? 1u : 0u;
    return st;
}

static void bar_window_state_store(WmwlBar *b, const BarOverlayWindowState *st) {
    b->x = st->x;
    b->y = st->y;
    b->w = st->w;
    b->h = st->h;
    b->want_w = st->want_w;
    b->want_h = st->want_h;
    b->mapped = st->mapped != 0u ? 1 : 0;
    b->dead = st->dead != 0u ? 1 : 0;
}

/* --- window management --- */

/* Bars live in their own id space but share the window API surface. */
static WmwlBar *window_bar(WmwlHost *h, uint32_t id) {
    for (int i = 0; i < h->bar_count; i++) {
        if (h->bars[i].id == id && h->bars[i].id != 0 && !h->bars[i].dead)
            return &h->bars[i];
    }
    return NULL;
}


static uint32_t window_state_bits(const WmwlSurface *s) {
    uint32_t bits = 0u;
    if (s->wm_mapped) bits |= WINDOW_STATE_MAPPED;
    if (s->wm_presentation_hidden) bits |= WINDOW_STATE_HIDDEN;
    if (s->wm_minimized) bits |= WINDOW_STATE_MINIMIZED;
    if (s->drawable) bits |= WINDOW_STATE_DRAWABLE;
    if (s->in_stack) bits |= WINDOW_STATE_IN_STACK;
    if (s->buffer != NULL) bits |= WINDOW_STATE_BUFFER;
    return bits;
}

static void window_store_state(WmwlSurface *s, uint32_t state) {
    s->wm_mapped = (state & WINDOW_STATE_MAPPED) != 0u;
    s->wm_presentation_hidden = (state & WINDOW_STATE_HIDDEN) != 0u;
    s->wm_minimized = (state & WINDOW_STATE_MINIMIZED) != 0u;
    s->drawable = (state & WINDOW_STATE_DRAWABLE) != 0u;
}

static void window_apply_actions(WmwlHost *h, WmwlSurface *s, uint32_t actions) {
    if ((actions & WINDOW_ACT_STACK_REMOVE) != 0u) stack_remove(s);
    if ((actions & WINDOW_ACT_STACK_ADD) != 0u && !s->in_stack) {
        wl_list_insert(&h->stack, &s->link_stack);
        s->in_stack = 1;
    }
    if ((actions & WINDOW_ACT_CONFIGURE) != 0u && s->xdg_toplevel != NULL)
        toplevel_configure_send(s);
    if ((actions & WINDOW_ACT_EXT_MAP) != 0u) toplevel_ext_map(s);
    if ((actions & WINDOW_ACT_EXT_STATE) != 0u) toplevel_ext_state(s);
    if ((actions & WINDOW_ACT_DRAG_UNMAP) != 0u) toplevel_drag_surface_unmapped(s);
    if ((actions & WINDOW_ACT_CAPTURE_GONE) != 0u) image_capture_toplevel_gone(h, s->id);
    if ((actions & WINDOW_ACT_FOCUS_CLEAR) != 0u) focus_clear_if(h, s);
    if ((actions & WINDOW_ACT_EXPOSE) != 0u) {
        struct wl_resource *out_res = output_res_for_client(h, surface_client(s));
        if (out_res != NULL) wl_surface_send_enter(s->resource, out_res);
        push_event(h, event_new(WM_EVENT_EXPOSE, s->id));
    }
}

int32_t wmwl_configure(uint64_t handle, uint32_t win, int32_t x, int32_t y, int32_t w, int32_t ht) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    WmwlBar *b = window_bar(h, win);
    if (b != NULL) {
        BarOverlayWindowState st = bar_window_state_load(b);
        uint32_t actions = wmwl_bar_window_step(&st, BAR_WIN_OP_CONFIGURE, x, y, w, ht);
        bar_window_state_store(b, &st);
        if ((actions & BAR_WIN_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
        return 1;
    }
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_configure_win(h, xw, x, y, w, ht);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    int32_t border = s->border_w > 0 ? s->border_w : 0;
    /* Configure rects use the model convention: outer origin, content size.
     * The surface itself is content, inset by the border so the compositor
     * can paint the ring inside the slot (matching X11). */
    s->sx = x + border;
    s->sy = y + border;
    /* The compositor positions the window itself; the client only needs a
     * configure when its *size* changed (or for state changes elsewhere). */
    int changed = 0;
    if (w > 0 && ht > 0 && !s->layout_assigned) {
        s->layout_assigned = 1;
        changed = 1;
    }
    if (w > 0 && w != s->sw) { s->sw = w; changed = 1; }
    if (ht > 0 && ht != s->sh) { s->sh = ht; changed = 1; }
    /* Presentation-hidden windows still receive layout configures so their
     * client buffer matches the tag's geometry when the tag is shown again. */
    if (changed && s->xdg_toplevel != NULL && (s->wm_mapped || s->wm_presentation_hidden))
        toplevel_configure_send(s);
    if (s->layer_surface != NULL && s->layer_configured) layer_surface_configure_send(s);
    text_input_popups_reposition(h);
    mark_dirty(h);
    return 1;
}

int32_t wmwl_map(uint64_t handle, uint32_t win) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    WmwlBar *b = window_bar(h, win);
    if (b != NULL) {
        BarOverlayWindowState st = bar_window_state_load(b);
        uint32_t actions = wmwl_bar_window_step(&st, BAR_WIN_OP_MAP, 0, 0, 0, 0);
        bar_window_state_store(b, &st);
        if ((actions & BAR_WIN_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
        return 1;
    }
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_map_win(h, xw);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL || s->xdg_toplevel == NULL) return 0;
    uint64_t step = wmwl_window_map_step(window_state_bits(s));
    uint32_t next = (uint32_t)step;
    uint32_t actions = (uint32_t)(step >> 32u);
    window_store_state(s, next);
    window_apply_actions(h, s, actions);
    mark_dirty(h);
    return 1;
}

int32_t wmwl_unmap(uint64_t handle, uint32_t win) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    WmwlBar *b = window_bar(h, win);
    if (b != NULL) {
        BarOverlayWindowState st = bar_window_state_load(b);
        uint32_t actions = wmwl_bar_window_step(&st, BAR_WIN_OP_UNMAP, 0, 0, 0, 0);
        bar_window_state_store(b, &st);
        if ((actions & BAR_WIN_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
        return 1;
    }
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_unmap_win(h, xw);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    uint64_t step = wmwl_window_unmap_step(window_state_bits(s));
    uint32_t next = (uint32_t)step;
    uint32_t actions = (uint32_t)(step >> 32u);
    window_store_state(s, next);
    window_apply_actions(h, s, actions);
    mark_dirty(h);
    return 1;
}

/* Presentation-only visibility for tag switches (Rust unmap_window_from_space):
 * hide the surface from the scene and hit tests without a protocol unmap,
 * WM_STATE Iconic change, minimized foreign-toplevel state, or XUnmapWindow.
 * Stack order is preserved so z-order sync and tag return stay deterministic. */
int32_t wmwl_set_presented(uint64_t handle, uint32_t win, int32_t visible) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    int show = visible != 0;
    XwlWindow *xw = xwl_win_by_id(h, win);
    WmwlSurface *s;
    if (xw != NULL) {
        xw->policy.presentation_hidden = show ? 0u : 1u;
        s = xw->surface;
        if (s == NULL) return 1; /* X11 map can precede surface association. */
        if (show && xw->policy.managed && !xw->policy.mapped) return 0;
        /* XWayland keeps its original presentation path. */
        if (show && !s->in_stack) {
            wl_list_insert(&h->stack, &s->link_stack);
            s->in_stack = 1;
        }
        if (!show && h->focused == s) focus_clear_if(h, s);
        s->wm_presentation_hidden = !show;
        s->wm_mapped = show;
        if (show && s->buffer != NULL && !s->drawable) {
            s->drawable = 1;
            struct wl_resource *out_res = output_res_for_client(h, surface_client(s));
            if (out_res != NULL) wl_surface_send_enter(s->resource, out_res);
            push_event(h, event_new(WM_EVENT_EXPOSE, s->id));
        }
        mark_dirty(h);
        return 1;
    }
    s = surface_by_id(h, win);
    if (s == NULL || s->role != WM_ROLE_TOPLEVEL) return 0;
    uint64_t step = wmwl_window_present_step(window_state_bits(s), show ? 1u : 0u);
    uint32_t next = (uint32_t)step;
    uint32_t actions = (uint32_t)(step >> 32u);
    if ((actions & WINDOW_ACT_REJECT) != 0u) return 0;
    window_store_state(s, next);
    window_apply_actions(h, s, actions);
    mark_dirty(h);
    return 1;
}

int32_t wmwl_raise(uint64_t handle, uint32_t win) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_raise_win(h, xw);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    if (s->in_stack) {
        wl_list_remove(&s->link_stack);
        wl_list_insert(&h->stack, &s->link_stack);
    }
    if (!wl_list_empty(&s->link_popup)) {
        wl_list_remove(&s->link_popup);
        wl_list_insert(h->popups.prev, &s->link_popup);
    }
    mark_dirty(h);
    return 1;
}

int32_t wmwl_focus(uint64_t handle, uint32_t win) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    /* While locked the lock client owns keyboard focus; WM requests are
     * rejected (the Rust original's sticky-grab-proof focus path). */
    if (h->session_lock != NULL && h->session_lock->active) return 0;
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_focus_win(h, xw);
    WmwlSurface *s = win == 0 ? NULL : surface_by_id(h, win);
    if (win != 0 && s == NULL) return 0;
    /* Focusing a non-X11 target drops the X input focus so X clients stop
     * receiving keys. */
    if (h->xwl.ready) xwl_set_input_focus(h, XCB_NONE);
    if (h->focused == s) return 1;
    WmwlSurface *old = h->focused;
    if (old != NULL) {
        old->state_activated = 0;
        if (old->xdg_toplevel != NULL) toplevel_configure_send(old);
        toplevel_ext_state(old);
    }
    h->focused = s;
    if (s != NULL) {
        s->state_activated = 1;
        if (s->xdg_toplevel != NULL) toplevel_configure_send(s);
        toplevel_ext_state(s);
    }
    keyboard_focus_update(h);
    return 1;
}

int32_t wmwl_kill(uint64_t handle, uint32_t win) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    WmwlBar *b = window_bar(h, win);
    if (b != NULL) {
        /* Destroying a WM-owned overlay/menu bar must hide it (and let the
         * slot be reused), not leak a ghost surface or kill a client. */
        BarOverlayWindowState st = bar_window_state_load(b);
        uint32_t actions = wmwl_bar_window_step(&st, BAR_WIN_OP_REMOVE, 0, 0, 0, 0);
        bar_window_state_store(b, &st);
        if ((actions & BAR_WIN_ACT_FREE_PIXELS) != 0u) {
            free(b->pixels);
            b->pixels = NULL;
        }
        if ((actions & BAR_WIN_ACT_CLEAR_TEX) != 0u) b->tex_valid = 0;
        if ((actions & BAR_WIN_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
        return 1;
    }
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_kill_win(h, xw);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL || s->resource == NULL) return 0;
    struct wl_client *client = surface_client(s);
    if (client == NULL) return 0;
    wl_client_destroy(client);
    return 1;
}

int32_t wmwl_close_win(uint64_t handle, uint32_t win) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_close_win(h, xw);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL || s->xdg_toplevel == NULL) return 0;
    xdg_toplevel_send_close(s->xdg_toplevel);
    return 1;
}

int32_t wmwl_set_fullscreen(uint64_t handle, uint32_t win, int32_t on) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_set_fullscreen_win(h, xw, on);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    s->state_fullscreen = on != 0;
    if (s->xdg_toplevel != NULL && s->wm_mapped) toplevel_configure_send(s);
    toplevel_ext_state(s);
    return 1;
}

int32_t wmwl_set_maximized(uint64_t handle, uint32_t win, int32_t vert, int32_t horz) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_set_maximized_win(h, xw, vert, horz);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    int v = vert != 0, hz = horz != 0;
    if (s->state_maximized_v == v && s->state_maximized_h == hz) return 1;
    s->state_maximized_v = v;
    s->state_maximized_h = hz;
    if (s->xdg_toplevel != NULL && s->wm_mapped) toplevel_configure_send(s);
    toplevel_ext_state(s);
    return 1;
}

int32_t wmwl_set_tiled(uint64_t handle, uint32_t win, int32_t on) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    /* Tiled edges are xdg-shell state; XWayland has no counterpart. */
    if (xwl_win_by_id(h, win) != NULL) return 0;
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    int v = on != 0;
    if (s->state_tiled == v) return 1;
    s->state_tiled = v;
    if (s->xdg_toplevel != NULL && s->wm_mapped) toplevel_configure_send(s);
    return 1;
}

int32_t wmwl_set_border(uint64_t handle, uint32_t win, int32_t width, uint32_t argb) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_set_border_win(h, xw, width, argb);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    int32_t old_border = s->border_w > 0 ? s->border_w : 0;
    int32_t new_border = width > 0 ? width : 0;
    s->border_w = width;
    s->border_argb = argb;
    /* wmwl_configure placed the content inside the ring of the border width
     * current at that time; keep the outer rect stable when the width changes
     * later. */
    if (new_border != old_border) {
        int32_t shift = new_border - old_border;
        s->sx += shift;
        s->sy += shift;
    }
    mark_dirty(h);
    return 1;
}

int32_t wmwl_read_props(uint64_t handle, uint32_t win, WmwlProps *out) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL) return 0;
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) return xwl_read_props_win(h, xw, out);
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    memset(out, 0, sizeof *out);
    out->win = s->id;
    out->parent = s->parent_id;
    out->x = s->sx;
    out->y = s->sy;
    out->w = surface_logical_w(s);
    out->h = surface_logical_h(s);
    out->min_w = s->min_w;
    out->min_h = s->min_h;
    out->max_w = s->max_w;
    out->max_h = s->max_h;
    out->flags = wmwl_window_props_flags(
        s->drawable ? 1u : 0u, s->configured ? 1u : 0u,
        s->state_fullscreen ? 1u : 0u, s->state_maximized_v ? 1u : 0u,
        s->state_maximized_h ? 1u : 0u, s->parent_id != 0 ? 1u : 0u,
        s->state_activated ? 1u : 0u, s->dialog_hint ? 1u : 0u);
    out->pid = 0; /* no _NET_WM_PID equivalent on Wayland */
    if (s->title != NULL) snprintf((char *)out->title, sizeof out->title, "%s", s->title);
    if (s->app_id != NULL) snprintf((char *)out->app_id, sizeof out->app_id, "%s", s->app_id);
    return 1;
}
