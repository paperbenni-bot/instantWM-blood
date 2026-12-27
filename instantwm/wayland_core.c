/*
 * wayland_core.c - host state, display/socket setup, event loop, lifecycle, output bind.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#define WM_WAYLAND_HOST_IMPL
#include "wayland_host.h"
#include "wayland_protocols_extra.h"
#include "host_text_util.h"
#include <math.h>
/* wayland_render.c: clear per-host mirror projection when a host opens. */
void wmwl_output_mirror_reset(void);
/* Blood render policy (backend/render_policy.blood). */
extern int32_t wmwl_render_transform_swaps(int32_t transform);
extern int32_t wmwl_render_transform_invert(int32_t transform);
extern void wmwl_render_transform_point(int32_t transform, double area_w, double area_h,
                                        double x, double y, WmwlRenderPoint *out);
extern double wmwl_render_output_scale(uint32_t scale_milli, int32_t scale);
extern int32_t wmwl_render_output_scale_int(uint32_t scale_milli, int32_t scale);
extern uint32_t wmwl_render_output_scale_milli(uint32_t scale_milli, int32_t scale);
extern void wmwl_render_output_transformed_size(int32_t mode_w, int32_t mode_h,
                                                int32_t transform, WmwlRenderSize *out);
extern void wmwl_render_output_logical_size(int32_t mode_w, int32_t mode_h,
                                            int32_t transform, uint32_t scale_milli,
                                            int32_t scale, WmwlRenderSize *out);
extern void wmwl_render_output_logical_to_raw(int32_t mode_w, int32_t mode_h,
                                              int32_t origin_x, int32_t origin_y,
                                              int32_t transform, uint32_t scale_milli,
                                              int32_t scale, double lx, double ly,
                                              WmwlRenderPoint *out);
extern void wmwl_render_output_raw_to_logical(int32_t mode_w, int32_t mode_h,
                                              int32_t origin_x, int32_t origin_y,
                                              int32_t transform, uint32_t scale_milli,
                                              int32_t scale, double rx, double ry,
                                              WmwlRenderPoint *out);
WmwlHost g_host;

/* Shared policy lives in backend/wayland_core_policy.blood and
 * backend/wayland_scene.blood; the C host keeps the live objects. */
typedef struct CoreEventQueueCState {
    uint32_t capacity;
    uint32_t ev_head;
    uint32_t ev_tail;
    uint32_t pk_head;
    uint32_t pk_tail;
} CoreEventQueueCState;

typedef struct CoreActivationHeadC {
    uint32_t next;
    uint32_t pad;
    uint64_t counter;
    uint64_t valid_mask;
} CoreActivationHeadC;

_Static_assert(sizeof(CoreEventQueueCState) == 20, "CoreEventQueueCState layout");
_Static_assert(sizeof(CoreActivationHeadC) == 24, "CoreActivationHeadC layout");
_Static_assert(sizeof(WmwlActivationToken) == 200, "WmwlActivationToken layout");
_Static_assert(offsetof(WmwlActivationToken, surface_id) == 48, "activation slot surface_id");
_Static_assert(offsetof(WmwlActivationToken, valid) == 52, "activation slot valid");
_Static_assert(offsetof(WmwlActivationToken, expires_ms) == 56, "activation slot expires_ms");
_Static_assert(offsetof(WmwlActivationToken, startup_id) == 64, "activation slot startup_id");
_Static_assert(offsetof(WmwlActivationToken, has_launch) == 192, "activation slot has_launch");

#define CORE_EVENT_RESERVE_READY 0u
#define CORE_EVENT_RESERVE_GROW 1u
#define CORE_EVENT_RESERVE_DROP 2u

extern uint32_t wmwl_core_event_reserve(CoreEventQueueCState *state, uint32_t key);
extern uint32_t wmwl_core_event_advance(uint32_t pos, uint32_t cap);
extern uint32_t wmwl_core_event_last_index(uint32_t head, uint32_t cap);
extern uint32_t wmwl_core_event_coalesces(uint32_t last_kind, uint32_t new_kind);

extern void wmwl_core_activation_prune(WmwlActivationToken *slots, size_t slots_len,
                                       CoreActivationHeadC *head,
                                       uint64_t now_ms, uint64_t ttl_ms);
extern int32_t wmwl_core_activation_mint(WmwlActivationToken *slots, size_t slots_len,
                                         CoreActivationHeadC *head,
                                         uint64_t now_ms, int64_t ttl_ms,
                                         const uint8_t *startup_id, size_t startup_id_len,
                                         uint8_t *out, size_t out_len);
extern uint64_t wmwl_core_activation_live_mask(const WmwlActivationToken *slots, size_t slots_len);
extern uint64_t wmwl_core_activation_consumed_bits(uint64_t live_mask, uint64_t seen_mask);
extern int32_t wmwl_core_activation_launch_slot(const WmwlActivationToken *slots,
                                                size_t slots_len, uint64_t consumed);
extern uint32_t wmwl_core_activation_event_applies(uint64_t consumed,
                                                   uint32_t is_client_message,
                                                   int64_t data0);

extern double wmwl_core_output_scale_value(int32_t scale_milli, int32_t scale);
extern int32_t wmwl_core_output_scale_int(int32_t scale_milli, int32_t scale);
extern uint32_t wmwl_core_output_scale_milli(int32_t scale_milli, int32_t scale);
extern uint32_t wmwl_core_output_refresh_wire(uint32_t refresh);
extern uint32_t wmwl_core_output_bind_flags(uint32_t version);
extern uint32_t wmwl_core_output_preferred_transform(int32_t transform);
extern uint32_t wmwl_core_output_preferred_version_ok(uint32_t version);
extern uint32_t wmwl_core_transform_swaps(int32_t transform);
extern int32_t wmwl_core_transform_invert(int32_t transform);
extern void wmwl_core_transform_point(int32_t transform, double area_w, double area_h,
                                      double x, double y, double *out, size_t out_len);
extern uint64_t wmwl_core_output_transformed_size(int32_t width, int32_t height,
                                                  int32_t transform);
extern uint64_t wmwl_core_output_logical_size(int32_t width, int32_t height,
                                              int32_t transform, int32_t scale_milli,
                                              int32_t scale);
extern void wmwl_core_output_logical_to_raw(int32_t width, int32_t height,
                                            int32_t output_x, int32_t output_y,
                                            int32_t transform, int32_t scale_milli,
                                            int32_t scale, double lx, double ly,
                                            double *out, size_t out_len);
extern void wmwl_core_output_raw_to_logical(int32_t width, int32_t height,
                                            int32_t output_x, int32_t output_y,
                                            int32_t transform, int32_t scale_milli,
                                            int32_t scale, double rx, double ry,
                                            double *out, size_t out_len);

extern int32_t wmwl_scene_bar_pick(const WmwlSceneItem *items, size_t items_len,
                                   int32_t x, int32_t y);
extern uint32_t wmwl_scene_surface_visible(uint32_t role, uint32_t mapped,
                                           int32_t sx, int32_t sy, int32_t sw, int32_t sh,
                                           int32_t bw, int32_t bh, int32_t x, int32_t y);
extern uint32_t wmwl_scene_root_ready(uint32_t role, uint32_t mapped);
extern uint32_t wmwl_scene_band_step(uint32_t step);

extern uint32_t wmwl_core_flush_plan(uint32_t dirty, uint32_t has_host_display);
extern uint32_t wmwl_core_flush_after_submit(uint32_t dirty, uint32_t submitted_ok);
extern uint32_t wmwl_core_pump_plan(uint32_t has_display, uint32_t has_host_display);

#define CORE_FLUSH_ACT_PRUNE 1u
#define CORE_FLUSH_ACT_SYNC 2u
#define CORE_FLUSH_ACT_SUBMIT 4u
#define CORE_FLUSH_ACT_FLUSH_CLIENTS 8u
#define CORE_FLUSH_ACT_FLUSH_HOST 16u
#define CORE_FLUSH_ACT_PRESENT 32u

#define CORE_PUMP_ACT_DISPLAY 1u
#define CORE_PUMP_ACT_FLUSH_HOST 2u
#define CORE_PUMP_ACT_FLUSH_CLIENTS 4u

#define SCENE_BAND_NONE 0u
#define SCENE_BAND_LAYER 1u
#define SCENE_BAND_POPUP 2u
#define SCENE_BAND_STACK 3u
#define SCENE_BAND_REVERSE 0x100u
#define SCENE_BAND_KIND_MASK 0xFFu
#define SCENE_BAND_LAYER_SHIFT 8u
#define SCENE_BAND_LAYER_MASK 0xFFu

#define CORE_OUTPUT_BIND_SCALE 1u
#define CORE_OUTPUT_BIND_DONE 2u
#define CORE_OUTPUT_BIND_NAME 4u

/* ------------------------------------------------------------------------- */
/* Small helpers                                                              */
/* ------------------------------------------------------------------------- */

uint64_t host_handle(void) { return host_handle_of(&g_host); }

WmwlHost *host_of(uint64_t handle) {
    if (!g_host.open) return NULL;
    if (handle != host_handle()) return NULL;
    return &g_host;
}

uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
void mark_dirty(WmwlHost *h) { h->dirty = 1; }

/* Opt-in trace of the parent input path (INSTANTWM_NESTED_DEBUG=1). */
int nested_debug_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("INSTANTWM_NESTED_DEBUG");
        cached = (v != NULL && v[0] != 0 && strcmp(v, "0") != 0) ? 1 : 0;
    }
    return cached;
}
/* Burst traffic must not strand a drag or lose a destroy notification.
 * Reserve both FIFOs before accepting a deferred key. Their read positions
 * can differ because only some events require a policy verdict. */
int reserve_event(WmwlHost *h, int key) {
    CoreEventQueueCState state;
    state.capacity = h->event_capacity;
    state.ev_head = h->ev_head;
    state.ev_tail = h->ev_tail;
    state.pk_head = h->pk_head;
    state.pk_tail = h->pk_tail;
    uint32_t action = wmwl_core_event_reserve(&state, key ? 1u : 0u);
    if (action == CORE_EVENT_RESERVE_READY) return 1;
    if (action == CORE_EVENT_RESERVE_DROP) return 0;
    uint32_t cap = h->event_capacity;
    uint32_t next = state.capacity;
    WmwlEvent *events = calloc(next, sizeof *events);
    WmwlPendingKey *keys = calloc(next, sizeof *keys);
    if (!events || !keys) {
        free(events);
        free(keys);
        return 0;
    }
    uint32_t n = 0, k = 0;
    for (uint32_t i = h->ev_tail; i != h->ev_head; i = (i + 1u) % cap)
        events[n++] = h->events[i];
    for (uint32_t i = h->pk_tail; i != h->pk_head; i = (i + 1u) % cap)
        keys[k++] = h->pending_keys[i];
    free(h->events);
    free(h->pending_keys);
    h->events = events;
    h->pending_keys = keys;
    h->ev_head = state.ev_head;
    h->pk_head = state.pk_head;
    h->ev_tail = state.ev_tail;
    h->pk_tail = state.pk_tail;
    h->event_capacity = next;
    return 1;
}

void push_event(WmwlHost *h, WmwlEvent ev) {
    if (!reserve_event(h, 0)) {
        h->dropped_events++;
        return;
    }
    h->events[h->ev_head] = ev;
    h->ev_head = wmwl_core_event_advance(h->ev_head, h->event_capacity);
}

/* --- launch metadata + xdg-activation token minting ---------------------- */

static uint64_t activation_valid_bits(WmwlHost *h) {
    return wmwl_core_activation_live_mask(h->activation_tokens, WM_ACTIVATION_TOKENS);
}

static uint64_t mono_ms(void) { return now_ns() / 1000000ull; }

static CoreActivationHeadC activation_head_load(const WmwlHost *h) {
    CoreActivationHeadC head;
    head.next = h->activation_next;
    head.pad = 0u;
    head.counter = h->activation_counter;
    head.valid_mask = h->activation_valid_mask;
    return head;
}

static void activation_head_store(WmwlHost *h, const CoreActivationHeadC *head) {
    h->activation_next = head->next;
    h->activation_counter = head->counter;
    h->activation_valid_mask = head->valid_mask;
}

void wmwl_activation_tokens_prune(WmwlHost *h) {
    if (h == NULL) return;
    CoreActivationHeadC head = activation_head_load(h);
    wmwl_core_activation_prune(h->activation_tokens, WM_ACTIVATION_TOKENS,
                               &head, mono_ms(), (uint64_t)WM_ACTIVATION_TOKEN_TTL_MS);
    activation_head_store(h, &head);
}

/* Every push_event outside wayland_core.c funnels through here. When an
 * activation just consumed a minted token (valid 1 -> 0), the token's launch
 * startup id is copied onto the target surface so adoption props can match
 * the pending launch. */
void wmwl_push_event_activation(WmwlHost *h, WmwlEvent ev) {
    if (h == NULL) { push_event(h, ev); return; }
    uint64_t cur = activation_valid_bits(h);
    uint64_t consumed = wmwl_core_activation_consumed_bits(cur, h->activation_valid_mask);
    if (wmwl_core_activation_event_applies(
            consumed, ev.kind == WM_EVENT_CLIENT_MESSAGE ? 1u : 0u, ev.data[0]) != 0u) {
        WmwlSurface *s = surface_by_id(h, ev.win);
        if (s != NULL) {
            int32_t idx = wmwl_core_activation_launch_slot(
                h->activation_tokens, WM_ACTIVATION_TOKENS, consumed);
            if (idx >= 0) {
                WmwlActivationToken *t = &h->activation_tokens[idx];
                snprintf((char *)s->startup_id, sizeof s->startup_id, "%s",
                         (const char *)t->startup_id);
            }
        }
    }
    /* Newly committed client tokens appear as 0 -> 1 and are simply latched;
     * consumed/expired ones are dropped from the mask. */
    h->activation_valid_mask = cur;
    push_event(h, ev);
}

int32_t wmwl_window_launch_meta(uint64_t handle, uint32_t win, WmwlLaunchMeta *out) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL) return 0;
    memset(out, 0, sizeof *out);
    XwlWindow *xw = xwl_win_by_id(h, win);
    if (xw != NULL) {
        out->pid = xw->pid;
        snprintf((char *)out->startup_id, sizeof out->startup_id, "%s", xw->startup_id);
        return 1;
    }
    WmwlSurface *s = surface_by_id(h, win);
    if (s == NULL) return 0;
    struct wl_client *client = surface_client(s);
    if (client != NULL) {
        pid_t pid = 0;
        uid_t uid = 0;
        gid_t gid = 0;
        wl_client_get_credentials(client, &pid, &uid, &gid);
        if (pid > 0) out->pid = (uint32_t)pid;
    }
    snprintf((char *)out->startup_id, sizeof out->startup_id, "%s", (const char *)s->startup_id);
    return 1;
}

int32_t wmwl_activation_token_mint_ttl(uint64_t handle, const uint8_t *startup_id,
                                       size_t startup_id_len, int32_t ttl_ms,
                                       uint8_t *out, size_t out_cap) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || out_cap == 0u) return 0;
    CoreActivationHeadC head = activation_head_load(h);
    static const uint8_t empty_startup = 0u;
    const uint8_t *sid = startup_id != NULL ? startup_id : &empty_startup;
    size_t sid_len = startup_id != NULL ? startup_id_len : 0u;
    int32_t n = wmwl_core_activation_mint(
        h->activation_tokens, WM_ACTIVATION_TOKENS, &head, mono_ms(),
        (int64_t)ttl_ms, sid, sid_len, out, out_cap);
    activation_head_store(h, &head);
    return n;
}

int32_t wmwl_activation_token_mint(uint64_t handle, const uint8_t *startup_id,
                                   size_t startup_id_len, uint8_t *out, size_t out_cap) {
    return wmwl_activation_token_mint_ttl(handle, startup_id, startup_id_len,
                                          (int32_t)WM_ACTIVATION_TOKEN_TTL_MS,
                                          out, out_cap);
}

int pop_event(WmwlHost *h, WmwlEvent *out) {
    if (h->ev_tail == h->ev_head) return 0;
    *out = h->events[h->ev_tail];
    h->ev_tail = wmwl_core_event_advance(h->ev_tail, h->event_capacity);
    return 1;
}

WmwlEvent event_new(uint32_t kind, uint32_t win) {
    WmwlEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = kind;
    ev.win = win;
    return ev;
}

/* NUL-terminated copy of an FFI string argument lives in host_text_util.c
 * (shared with the X11 host); wayland_host.h keeps its declaration. */

/* ------------------------------------------------------------------------- */
/* Lookups and hit testing                                                    */
/* ------------------------------------------------------------------------- */

WmwlSurface *surface_by_id(WmwlHost *h, uint32_t id) {
    if (id == 0) return NULL;
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->id == id) return s;
    }
    return NULL;
}

WmwlBar *bar_by_id(WmwlHost *h, uint32_t id) {
    for (int i = 0; i < h->bar_count; i++) {
        if (h->bars[i].id == id && id != 0) return &h->bars[i];
    }
    return NULL;
}

struct wl_client *surface_client(WmwlSurface *s) {
    return s->resource ? wl_resource_get_client(s->resource) : NULL;
}

static uint32_t scene_mapped_bits(const WmwlSurface *s) {
    return (s->wm_mapped ? WM_SCENE_MAPPED_WM : 0u)
         | (s->layer_mapped ? WM_SCENE_MAPPED_LAYER : 0u)
         | (s->buffer != NULL ? WM_SCENE_HAS_BUFFER : 0u);
}

static WmwlBar *bar_at_point(WmwlHost *h, int32_t x, int32_t y) {
    int count = h->bar_count;
    if (count <= 0) return NULL;
    if (count > WM_MAX_BARS) count = WM_MAX_BARS;
    WmwlSceneItem items[WM_MAX_BARS];
    for (int i = 0; i < count; i++) {
        WmwlBar *b = &h->bars[i];
        WmwlSceneItem *it = &items[i];
        memset(it, 0, sizeof *it);
        it->id = b->id;
        it->kind = WM_SCENE_BAR;
        it->order = (uint32_t)i;
        it->sx = b->x;
        it->sy = b->y;
        it->sw = b->w;
        it->sh = b->h;
    }
    int32_t idx = wmwl_scene_bar_pick(items, (size_t)count, x, y);
    return idx >= 0 ? &h->bars[idx] : NULL;
}

static int surface_visible_at(WmwlSurface *s, int32_t x, int32_t y) {
    return wmwl_scene_surface_visible(
        (uint32_t)s->role, scene_mapped_bits(s),
        s->sx, s->sy, s->sw, s->sh, s->bw, s->bh, x, y) != 0u;
}

static int surface_tree_root_ready(WmwlSurface *s) {
    if (s == NULL) return 0;
    return wmwl_scene_root_ready((uint32_t)s->role, scene_mapped_bits(s)) != 0u;
}

/* Recursive subsurface tree hit test. `(ox, oy)` is this surface's buffer
 * origin in output coordinates; child positions are parent-relative surface
 * coordinates. Above-parent children are hit topmost first, then the parent
 * itself, then below-parent children topmost first (matching draw order).
 * The root clip rect is the WM content rect, and each subsurface applies its
 * own committed input region in its own surface-local coordinates. */
static WmwlSurface *surface_tree_hit_at(WmwlHost *h, WmwlSurface *s,
                                        int32_t ox, int32_t oy,
                                        int32_t clip_x, int32_t clip_y,
                                        int32_t clip_w, int32_t clip_h,
                                        int32_t x, int32_t y, int skip_drag_target) {
    if (s == NULL || s->buffer == NULL || clip_w <= 0 || clip_h <= 0) return NULL;
    if (x < clip_x || y < clip_y || x >= (int64_t)clip_x + clip_w || y >= (int64_t)clip_y + clip_h)
        return NULL;
    int count = 0;
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) count++;
    int below = s->sub_parent_below;
    if (below < 0) below = 0;
    if (below > count) below = count;
    /* Walk links once in reverse paint order, inserting the parent at
     * the split. Re-indexing a linked list per child was quadratic. */
    struct wl_list *link = s->subsurfaces.prev;
    for (int idx = count; idx >= 0; idx--) {
        if (idx == below) {
            if (s->role == WM_ROLE_SUBSURFACE && s->parent != NULL) {
                int64_t lx = (int64_t)x - (int64_t)ox;
                int64_t ly = (int64_t)y - (int64_t)oy;
                int32_t w = 1, ht = 1;
                surface_render_size(s, &w, &ht);
                if (lx >= 0 && lx < (int64_t)w && ly >= 0 && ly < (int64_t)ht
                    && surface_accepts_input_local(s, (int32_t)lx, (int32_t)ly))
                    return s;
            } else {
                if (surface_visible_at(s, x, y) && surface_accepts_input(s, x, y)) return s;
            }
        }
        if (idx == 0) break;
        child = wl_container_of(link, child, link_sub);
        link = link->prev;
        if (child->buffer == NULL) continue;
        int32_t cox = layer_clamp_coord((int64_t)ox + (int64_t)child->sub_x);
        int32_t coy = layer_clamp_coord((int64_t)oy + (int64_t)child->sub_y);
        child->sx = cox;
        child->sy = coy;
        WmwlSurface *hit = surface_tree_hit_at(h, child, cox, coy,
                                               clip_x, clip_y, clip_w, clip_h,
                                               x, y, skip_drag_target);
        if (hit != NULL) return hit;
    }
    return NULL;
}

static WmwlSurface *surface_tree_hit_root(WmwlHost *h, WmwlSurface *s,
                                          int32_t x, int32_t y, int skip_drag_target) {
    if (!surface_tree_root_ready(s)) return NULL;
    if (skip_drag_target && toplevel_drag_surface_excluded(h, s)) return NULL;
    int32_t ox = 0, oy = 0;
    surface_origin(s, &ox, &oy);
    int32_t cw = s->sw > 0 ? s->sw : s->bw;
    int32_t ch = s->sh > 0 ? s->sh : s->bh;
    if (s->sw <= 0 || s->sh <= 0) {
        int32_t rw = 1, rh = 1;
        surface_render_size(s, &rw, &rh);
        if (s->sw <= 0) cw = rw;
        if (s->sh <= 0) ch = rh;
    }
    return surface_tree_hit_at(h, s, ox, oy, s->sx, s->sy, cw, ch,
                               x, y, skip_drag_target);
}

/* Pointer, drag and WM border queries share the reverse of render_scene.
 * A border query stops at the first painted content even if its input
 * region has a hole. Only toplevels can contribute a WM border. */
enum SceneQuery { POINTER_HIT, DRAG_HIT, BORDER_HIT };

static WmwlSurface *scene_content_at(WmwlHost *h, WmwlSurface *s,
                                     int32_t x, int32_t y, enum SceneQuery query) {
    if (query == BORDER_HIT) return surface_visible_at(s, x, y) ? s : NULL;
    return surface_tree_hit_root(h, s, x, y, query == DRAG_HIT);
}

static WmwlSurface *surface_at_filtered(WmwlHost *h, int32_t x, int32_t y,
                                         enum SceneQuery query) {
    if (bar_at_point(h, x, y) != NULL) return NULL;
    WmwlSurface *s, *hit;
    uint32_t step = 0u;
    for (;;) {
        uint32_t band = wmwl_scene_band_step(step++);
        if (band == SCENE_BAND_NONE) break;
        uint32_t kind = band & SCENE_BAND_KIND_MASK;
        uint32_t layer = (band >> SCENE_BAND_LAYER_SHIFT) & SCENE_BAND_LAYER_MASK;
        int reverse = (band & SCENE_BAND_REVERSE) != 0u;
        if (kind == SCENE_BAND_LAYER) {
            if (layer >= 4u) continue;
            if (reverse) {
                wl_list_for_each_reverse(s, &h->layers[layer], link_layer) {
                    hit = scene_content_at(h, s, x, y, query);
                    if (hit != NULL) return query == BORDER_HIT ? NULL : hit;
                }
            } else {
                wl_list_for_each(s, &h->layers[layer], link_layer) {
                    hit = scene_content_at(h, s, x, y, query);
                    if (hit != NULL) return query == BORDER_HIT ? NULL : hit;
                }
            }
        } else if (kind == SCENE_BAND_POPUP) {
            if (reverse) {
                wl_list_for_each_reverse(s, &h->popups, link_popup) {
                    hit = scene_content_at(h, s, x, y, query);
                    if (hit != NULL) return query == BORDER_HIT ? NULL : hit;
                }
            } else {
                wl_list_for_each(s, &h->popups, link_popup) {
                    hit = scene_content_at(h, s, x, y, query);
                    if (hit != NULL) return query == BORDER_HIT ? NULL : hit;
                }
            }
        } else if (kind == SCENE_BAND_STACK) {
            if (reverse) {
                wl_list_for_each_reverse(s, &h->stack, link_stack) {
                    hit = scene_content_at(h, s, x, y, query);
                    if (hit != NULL) return query == BORDER_HIT ? NULL : hit;
                }
            } else {
                wl_list_for_each(s, &h->stack, link_stack) {
                    hit = scene_content_at(h, s, x, y, query);
                    if (hit != NULL) return query == BORDER_HIT ? NULL : hit;
                    if (query == BORDER_HIT && s->wm_mapped && s->buffer && s->border_w > 0) {
                        int64_t border = s->border_w;
                        int64_t dx = (int64_t)x - s->sx, dy = (int64_t)y - s->sy;
                        int32_t width = s->sw > 0 ? s->sw : s->bw;
                        int32_t height = s->sh > 0 ? s->sh : s->bh;
                        if (dx >= -border && dx < width + border &&
                            dy >= -border && dy < height + border) return s;
                    }
                }
            }
        }
    }
    return NULL;
}

WmwlSurface *wmwl_border_ring_surface_at(WmwlHost *h, int32_t x, int32_t y) {
    return h ? surface_at_filtered(h, x, y, BORDER_HIT) : NULL;
}

WmwlSurface *surface_at(WmwlHost *h, int32_t x, int32_t y) {
    return surface_at_filtered(h, x, y, POINTER_HIT);
}

WmwlSurface *drag_target_surface_at(WmwlHost *h, int32_t x, int32_t y) {
    return surface_at_filtered(h, x, y, DRAG_HIT);
}

uint32_t window_at(WmwlHost *h, int32_t x, int32_t y) {
    WmwlBar *b = bar_at_point(h, x, y);
    if (b != NULL) return b->id;
    WmwlSurface *s = surface_root(surface_at(h, x, y));
    return s != NULL ? s->id : 0u;
}

/* Raw scene snapshot for the Blood hit-test model (wayland_scene.blood).
 * MIRROR: the live hit test above stays C; the native test compares it
 * against the Blood model over this raw z-order/layout snapshot. */
static void scene_item_surface(WmwlSceneItem *it, WmwlSurface *s, uint32_t kind,
                               uint32_t layer, uint32_t order) {
    memset(it, 0, sizeof *it);
    it->id = s->id;
    it->kind = kind;
    it->layer = layer;
    it->order = order;
    it->role = (uint32_t)s->role;
    it->mapped = (s->wm_mapped ? WM_SCENE_MAPPED_WM : 0u)
               | (s->layer_mapped ? WM_SCENE_MAPPED_LAYER : 0u)
               | (s->buffer != NULL ? WM_SCENE_HAS_BUFFER : 0u);
    it->sx = s->sx;
    it->sy = s->sy;
    it->sw = s->sw;
    it->sh = s->sh;
    it->bw = s->bw;
    it->bh = s->bh;
}

uint32_t wmwl_scene_snapshot(uint64_t handle, WmwlSceneItem *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || out_len == 0) return 0;
    uint32_t n = 0;
    for (int i = 0; i < h->bar_count && n < out_len; i++) {
        WmwlBar *b = &h->bars[i];
        WmwlSceneItem *it = &out[n++];
        memset(it, 0, sizeof *it);
        it->id = b->id;
        it->kind = WM_SCENE_BAR;
        it->order = (uint32_t)i;
        it->sx = b->x;
        it->sy = b->y;
        it->sw = b->w;
        it->sh = b->h;
    }
    for (int l = 0; l < 4; l++) {
        uint32_t order = 0;
        WmwlSurface *s;
        wl_list_for_each(s, &h->layers[l], link_layer) {
            if (n >= out_len) break;
            scene_item_surface(&out[n++], s, WM_SCENE_LAYER, (uint32_t)l, order++);
        }
    }
    {
        uint32_t order = 0;
        WmwlSurface *s;
        wl_list_for_each(s, &h->stack, link_stack) {
            if (n >= out_len) break;
            scene_item_surface(&out[n++], s, WM_SCENE_TOPLEVEL, 0u, order++);
        }
    }
    {
        uint32_t order = 0;
        WmwlSurface *s;
        wl_list_for_each(s, &h->popups, link_popup) {
            if (n >= out_len) break;
            scene_item_surface(&out[n++], s, WM_SCENE_POPUP, 0u, order++);
        }
    }
    return n;
}

uint32_t wmwl_test_scene_window_at(uint64_t handle, int32_t x, int32_t y) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0u;
    return window_at(h, x, y);
}

uint32_t wmwl_test_scene_surface_at(uint64_t handle, int32_t x, int32_t y) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0u;
    WmwlSurface *s = surface_at(h, x, y);
    return s != NULL ? s->id : 0u;
}

struct wl_resource *output_res_for_client(WmwlHost *h, struct wl_client *client) {
    WmwlOutputRes *o;
    wl_list_for_each(o, &h->output_resources, link) {
        if (wl_resource_get_client(o->resource) == client) return o->resource;
    }
    return NULL;
}
void output_send_mode(WmwlHost *h) {
    WmwlOutputRes *o;
    wl_list_for_each(o, &h->output_resources, link) {
        wl_output_send_mode(o->resource,
                            WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                            h->width, h->height, (int32_t)h->output_refresh);
        uint32_t flags = wmwl_core_output_bind_flags((uint32_t)wl_resource_get_version(o->resource));
        if ((flags & CORE_OUTPUT_BIND_DONE) != 0u) wl_output_send_done(o->resource);
    }
    image_capture_output_changed(h);
}

static int32_t output_scale_wl_int(const WmwlHost *h);
static uint32_t output_scale_milli_u32(const WmwlHost *h);

void surface_preferred_update_all(WmwlHost *h) {
    if (h == NULL) return;
    int32_t scale = output_scale_wl_int(h);
    uint32_t transform = wmwl_core_output_preferred_transform(h->output_transform);
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->resource == NULL) continue;
        if (wmwl_core_output_preferred_version_ok(
                (uint32_t)wl_resource_get_version(s->resource)) == 0u) continue;
        wl_surface_send_preferred_buffer_scale(s->resource, scale);
        wl_surface_send_preferred_buffer_transform(s->resource, transform);
    }
}
void output_send_state(WmwlHost *h) {
    WmwlOutputRes *o;
    int32_t scale = output_scale_wl_int(h);
    wl_list_for_each(o, &h->output_resources, link) {
        uint32_t flags = wmwl_core_output_bind_flags((uint32_t)wl_resource_get_version(o->resource));
        wl_output_send_geometry(o->resource, h->output_x, h->output_y, 300, 200,
                                WL_OUTPUT_SUBPIXEL_UNKNOWN, "instantWM", "nested",
                                h->output_transform);
        wl_output_send_mode(o->resource,
                            WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                            h->width, h->height, (int32_t)h->output_refresh);
        if ((flags & CORE_OUTPUT_BIND_SCALE) != 0u) wl_output_send_scale(o->resource, scale);
        if ((flags & CORE_OUTPUT_BIND_NAME) != 0u) {
            wl_output_send_name(o->resource, "WL-1");
            wl_output_send_description(o->resource, "instantWM nested output");
        }
        if ((flags & CORE_OUTPUT_BIND_DONE) != 0u) wl_output_send_done(o->resource);
    }
    fractional_scale_update_all(h);
    surface_preferred_update_all(h);
    image_capture_output_changed(h);
}


/* ------------------------------------------------------------------------- */
/* Output                                                                     */
/* ------------------------------------------------------------------------- */

static const struct wl_output_interface output_impl = {
    .release = wmwl_resource_release,
};

static void output_resource_destroy(struct wl_resource *res) {
    WmwlOutputRes *o = wl_resource_get_user_data(res);
    if (o == NULL) return;
    wmwl_output_registry_unregister((uint64_t)(uintptr_t)res);
    wl_list_remove(&o->link);
    free(o);
}

static void output_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    struct wl_resource *res = wl_resource_create(client, &wl_output_interface, version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlOutputRes *o = calloc(1, sizeof *o);
    if (o == NULL) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(client);
        return;
    }
    o->resource = res;
    wl_list_insert(&h->output_resources, &o->link);
    wl_resource_set_implementation(res, &output_impl, o, output_resource_destroy);
    wmwl_output_registry_register((uint64_t)(uintptr_t)res);
    uint32_t flags = wmwl_core_output_bind_flags(version);
    wl_output_send_geometry(res, h->output_x, h->output_y, 300, 200,
                           WL_OUTPUT_SUBPIXEL_UNKNOWN,
                           "instantWM", "nested", h->output_transform);
    wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        h->width, h->height, (int32_t)h->output_refresh);
    if ((flags & CORE_OUTPUT_BIND_SCALE) != 0u) wl_output_send_scale(res, output_scale_wl_int(h));
    if ((flags & CORE_OUTPUT_BIND_NAME) != 0u) {
        wl_output_send_name(res, "WL-1");
        wl_output_send_description(res, "instantWM nested output");
    }
    if ((flags & CORE_OUTPUT_BIND_DONE) != 0u) wl_output_send_done(res);
    workspace_output_bound(h, client, res);
}
static void host_disconnect(WmwlHost *h) {
    if (h->host_source != NULL) { wl_event_source_remove(h->host_source); h->host_source = NULL; }
    if (h->gl_ready) {
        render_gamma_release(h);
        if (h->cursor_texture) glDeleteTextures(1, &h->cursor_texture);
        for (int i = 0; i < h->bar_count; i++) {
            if (h->bars[i].tex != 0) glDeleteTextures(1, &h->bars[i].tex);
            h->bars[i].tex = 0;
        }
        if (h->vbo != 0) glDeleteBuffers(1, &h->vbo);
        if (h->program != 0) glDeleteProgram(h->program);
        h->vbo = 0;
        h->program = 0;
        h->gl_ready = 0;
    }
    if (h->egl_display != EGL_NO_DISPLAY && h->egl_display != NULL) {
        eglMakeCurrent(h->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (h->egl_context != EGL_NO_CONTEXT) eglDestroyContext(h->egl_display, h->egl_context);
        if (h->egl_surface != EGL_NO_SURFACE) eglDestroySurface(h->egl_display, h->egl_surface);
        eglTerminate(h->egl_display);
    }
    h->egl_context = EGL_NO_CONTEXT;
    h->egl_surface = EGL_NO_SURFACE;
    h->egl_display = EGL_NO_DISPLAY;
    if (h->host_egl_window != NULL) { wl_egl_window_destroy(h->host_egl_window); h->host_egl_window = NULL; }
    if (h->host_cursor_surface != NULL) { wl_surface_destroy(h->host_cursor_surface); h->host_cursor_surface = NULL; }
    /* Theme buffers belong to the theme and must not be destroyed by hand. */
    if (h->host_cursor_buffer != NULL && h->cursor_buffer_owned) wl_buffer_destroy(h->host_cursor_buffer);
    h->host_cursor_buffer = NULL;
    h->cursor_buffer_owned = 0;
    free(h->cursor_img_rgba);
    h->cursor_img_rgba = NULL;
    h->cursor_img_valid = 0;
    if (h->cursor_theme != NULL) { wl_cursor_theme_destroy(h->cursor_theme); h->cursor_theme = NULL; }
    if (h->host_toplevel != NULL) { xdg_toplevel_destroy(h->host_toplevel); h->host_toplevel = NULL; }
    if (h->host_xdg_surface != NULL) { xdg_surface_destroy(h->host_xdg_surface); h->host_xdg_surface = NULL; }
    if (h->host_surface != NULL) { wl_surface_destroy(h->host_surface); h->host_surface = NULL; }
    gestures_host_disconnect(h);
    tablet_host_disconnect(h);
    if (h->host_pointer != NULL) { wl_pointer_destroy(h->host_pointer); h->host_pointer = NULL; }
    if (h->host_touch != NULL) { wl_touch_destroy(h->host_touch); h->host_touch = NULL; }
    if (h->host_keyboard != NULL) { wl_keyboard_destroy(h->host_keyboard); h->host_keyboard = NULL; }
    if (h->host_seat != NULL) { wl_seat_destroy(h->host_seat); h->host_seat = NULL; }
    host_outputs_disconnect(h);
    if (h->host_registry != NULL) { wl_registry_destroy(h->host_registry); h->host_registry = NULL; }
    if (h->host_shm != NULL) { wl_shm_destroy(h->host_shm); h->host_shm = NULL; }
    if (h->host_xdg_wm_base != NULL) { xdg_wm_base_destroy(h->host_xdg_wm_base); h->host_xdg_wm_base = NULL; }
    if (h->host_compositor != NULL) { wl_compositor_destroy(h->host_compositor); h->host_compositor = NULL; }
    if (h->host_display != NULL) { wl_display_disconnect(h->host_display); h->host_display = NULL; }
}
static int display_setup(WmwlHost *h, const char *sock_name) {
    h->display = wl_display_create();
    if (h->display == NULL) return 0;
    h->loop = wl_display_get_event_loop(h->display);
    h->compositor_global = wl_global_create(h->display, &wl_compositor_interface, 6, h, compositor_bind);
    h->subcompositor_global = wl_global_create(h->display, &wl_subcompositor_interface, 1, h, subcompositor_bind);
    h->shm_global = wl_global_create(h->display, &wl_shm_interface, 1, h, shm_bind);
    h->seat_global = wl_global_create(h->display, &wl_seat_interface, 9, h, seat_bind);
    h->output_global = wl_global_create(h->display, &wl_output_interface, 4, h, output_bind);
    h->xdg_wm_base_global = wl_global_create(h->display, &xdg_wm_base_interface, 5, h, xdg_wm_base_bind);
    h->layer_shell_global = wl_global_create(h->display, &zwlr_layer_shell_v1_interface, 4, h, layer_shell_bind);
    h->data_device_manager_global = wl_global_create(h->display, &wl_data_device_manager_interface, 3, h, data_device_manager_bind);
    h->primary_selection_global = wl_global_create(h->display, &zwp_primary_selection_device_manager_v1_interface, 1, h, primary_manager_bind);
    h->idle_inhibit_global = wl_global_create(h->display, &zwp_idle_inhibit_manager_v1_interface, 1, h, idle_inhibit_bind);
    h->idle_notify_global = wl_global_create(h->display, &ext_idle_notifier_v1_interface, 1, h, idle_notifier_bind);
    h->session_lock_global = wl_global_create(h->display, &ext_session_lock_manager_v1_interface, 1, h, session_lock_bind);
    h->screencopy_global = wl_global_create(h->display, &zwlr_screencopy_manager_v1_interface, 3, h, screencopy_manager_bind);
    h->xwayland_shell_global = wl_global_create(h->display, &xwayland_shell_v1_interface, 1, h, xwayland_shell_bind);
    h->decoration_global = wl_global_create(h->display, &zxdg_decoration_manager_v1_interface, 1, h, decoration_manager_bind);
    h->activation_global = wl_global_create(h->display, &xdg_activation_v1_interface, 1, h, activation_bind);
    h->cursor_shape_global = wl_global_create(h->display, &wp_cursor_shape_manager_v1_interface, 1, h, cursor_shape_bind);
    h->fractional_scale_global = wl_global_create(h->display, &wp_fractional_scale_manager_v1_interface, 1, h, fractional_scale_bind);
    workspace_register(h, h->display);
    toplevel_icon_register(h);
    wmwl_transient_seat_register(h->display);
    input_ext_register(h);
    gestures_register(h, h->display);
    tablet_register(h);
    text_input_register(h);
    desktop_ext_register(h);
    data_control_register(h);
    toplevel_ext_register(h);
    output_ext_register(h);
    wmwl_gamma_register((uint64_t)(uintptr_t)h, (uint64_t)(uintptr_t)h->display);
    image_capture_register(h);
    if (!h->nested) drm_lease_register(h, h->display);
    security_context_register(host_handle_of(h), h->display, h->loop);
    if (h->compositor_global == NULL || h->shm_global == NULL || h->seat_global == NULL
        || h->output_global == NULL || h->xdg_wm_base_global == NULL) return 0;

    const char *sock = NULL;
    int added = -1;
    if (sock_name != NULL && sock_name[0] != 0) added = wl_display_add_socket(h->display, sock_name);
    if (added == 0) sock = sock_name;
    else sock = wl_display_add_socket_auto(h->display);
    if (sock != NULL) {
        snprintf(h->socket, sizeof h->socket, "%s", sock);
    } else {
        /* No XDG_RUNTIME_DIR: nested mode still works without clients. */
        h->socket[0] = 0;
    }
    return 1;
}

static void display_teardown(WmwlHost *h) {
    if (h->display == NULL) return;
    wl_display_destroy_clients(h->display);
    security_context_teardown(host_handle_of(h), h->display, h->loop);
    image_capture_teardown(h);
    drm_lease_teardown(h);
    wmwl_gamma_teardown((uint64_t)(uintptr_t)h);
    wl_display_destroy(h->display);
    h->display = NULL;
    h->loop = NULL;
    output_ext_teardown(h);
    gestures_teardown(h);
    tablet_teardown(h);
    text_input_teardown(h);
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                 */
/* ------------------------------------------------------------------------- */

static void host_clear(WmwlHost *h) {
    free(h->events);
    free(h->pending_keys);
    memset(h, 0, sizeof *h);
}

static void host_reset(WmwlHost *h) {
    host_clear(h);
    h->egl_display = EGL_NO_DISPLAY;
    h->egl_context = EGL_NO_CONTEXT;
    h->egl_surface = EGL_NO_SURFACE;
    h->drm_fd = -1;
    h->cursor_shape = 0;
    h->repeat_rate = 25;
    h->repeat_delay = 600;
    h->next_win = 1;
    h->next_bar = 0x40000000u;
    h->xwl.display_number = -1;
    h->xwl.lock_fd = -1;
    h->xwl.pid = -1;
    h->xwl.wm_fd = -1;
    h->xwl.displayfd[0] = -1;
    h->xwl.displayfd[1] = -1;
    wl_list_init(&h->surfaces);
    wl_list_init(&h->stack);
    wl_list_init(&h->popups);
    for (int i = 0; i < 4; i++) wl_list_init(&h->layers[i]);
    wl_list_init(&h->buffers);
    wl_list_init(&h->keyboard_resources);
    wl_list_init(&h->pointer_resources);
    wl_list_init(&h->output_resources);
    wl_list_init(&h->host_outputs);
    wl_list_init(&h->touch_resources);
    wl_list_init(&h->seat_resources);
    wl_list_init(&h->relative_pointers);
    wl_list_init(&h->data_sources);
    wl_list_init(&h->data_devices);
    wl_list_init(&h->primary_sources);
    wl_list_init(&h->primary_devices);
    wl_list_init(&h->offers);
    wl_list_init(&h->idle_inhibitors);
    wl_list_init(&h->idle_notifications);
    wl_list_init(&h->copy_frames);
    wl_list_init(&h->xdg_outputs);
    wl_list_init(&h->foreign_exports);
    wl_list_init(&h->foreign_imports);
    wl_list_init(&h->foreign_managers);
    wl_list_init(&h->foreign_handles);
    wl_list_init(&h->output_heads);
    h->output_enabled = 1;
    h->output_x = 0;
    h->output_y = 0;
    h->output_transform = 0;
    h->output_refresh = 60000;
    h->scale = 1;
    h->scale_milli = 1000;
    h->scroll_factor = 1.0;
    h->idle_last_activity = now_ms();
}


/* defined below (used by the open paths) */
void wmwl_close(uint64_t handle);

/* A DRM session can inherit XDG_SESSION_TYPE=tty. Restore the parent
 * environment when the compositor closes, including absent variables. */
static struct {
    const char *name;
    const char *value;
    char *saved;
} child_environment[] = {
    {"WAYLAND_DISPLAY", NULL, NULL},
    {"DISPLAY", NULL, NULL},
    {"XDG_SESSION_TYPE", "wayland", NULL},
    {"XDG_CURRENT_DESKTOP", "instantwm", NULL},
    {"XDG_SESSION_DESKTOP", "instantwm", NULL},
    {"DESKTOP_SESSION", "instantwm", NULL},
};
static int child_env_active;

void child_env_apply(WmwlHost *h) {
    if (h->socket[0] == 0 || child_env_active) return;
    for (size_t i = 0; i < sizeof child_environment / sizeof child_environment[0]; i++) {
        const char *name = child_environment[i].name;
        const char *old = getenv(name);
        child_environment[i].saved = old ? strdup(old) : NULL;
        if (child_environment[i].value) setenv(name, child_environment[i].value, 1);
    }
    setenv("WAYLAND_DISPLAY", h->socket, 1);
    if (h->xwl.available && h->xwl.display_number >= 0) {
        char disp[32];
        snprintf(disp, sizeof disp, ":%d", h->xwl.display_number);
        setenv("DISPLAY", disp, 1);
    } else {
        unsetenv("DISPLAY");
    }
    child_env_active = 1;
}

static void child_env_restore(void) {
    if (!child_env_active) return;
    child_env_active = 0;
    for (size_t i = 0; i < sizeof child_environment / sizeof child_environment[0]; i++) {
        const char *name = child_environment[i].name;
        char *saved = child_environment[i].saved;
        if (saved) setenv(name, saved, 1);
        else unsetenv(name);
        free(saved);
        child_environment[i].saved = NULL;
    }
}

uint64_t wmwl_open(const uint8_t *name, size_t name_len) {
    if (g_host.open) wmwl_close(host_handle());
    host_reset(&g_host);
    wmwl_output_mirror_reset();
    WmwlHost *h = &g_host;
    h->nested = 1;
    char namebuf[256];
    const char *sock_name = cstr_arg(name, name_len, namebuf, sizeof namebuf);

    /* Connect to the parent compositor FIRST: binding our own socket before
     * this would make wl_display_connect() above connect to ourselves and
     * deadlock. */
    h->host_display = wl_display_connect(NULL);
    if (h->host_display == NULL) {
        host_clear(h);
        return 0;
    }

    if (!display_setup(h, sock_name)) goto fail;
    xkb_init_default(h);
    xwl_init(h);
    h->width = 1280;
    h->height = 720;
    if (!host_connect(h)) goto fail;
    /* The parent EGL display chooses the GPU, including on hybrid systems. */
    dmabuf_register_for_card(h, -1, NULL);
    /* Point spawned children at us only after EGL/GL init: Mesa's EGL
     * driver loading opens WAYLAND_DISPLAY on its own, so switching it to
     * our socket earlier would make it connect back to this process and
     * deadlock inside eglInitialize. */
    child_env_apply(h);

    h->open = 1;
    return host_handle();
fail:
    child_env_restore();
    xwl_shutdown(h);
    host_disconnect(h);
    display_teardown(h);
    protocols_extra_teardown(h);
    xkb_teardown(h);
    host_clear(h);
    return 0;
}

static uint64_t open_headless_internal(const uint8_t *name, size_t name_len,
                                       int32_t width, int32_t height, int register_dmabuf) {
    if (g_host.open) wmwl_close(host_handle());
    host_reset(&g_host);
    wmwl_output_mirror_reset();
    WmwlHost *h = &g_host;
    h->nested = 0;
    h->width = width > 0 ? width : 1280;
    h->height = height > 0 ? height : 720;
    char namebuf[256];
    const char *sock_name = cstr_arg(name, name_len, namebuf, sizeof namebuf);
    if (!display_setup(h, sock_name)) goto fail;
    if (register_dmabuf) dmabuf_register(h);
    xkb_init_default(h);
    xwl_init(h);
    h->open = 1;
    return host_handle();
fail:
    xwl_shutdown(h);
    display_teardown(h);
    protocols_extra_teardown(h);
    xkb_teardown(h);
    host_clear(h);
    return 0;
}

uint64_t wmwl_open_headless(const uint8_t *name, size_t name_len, int32_t width, int32_t height) {
    return open_headless_internal(name, name_len, width, height, 1);
}

/* Bare-metal DRM opens its KMS card after creating the Wayland display; defer
 * dmabuf/syncobj/wl_drm registration so it binds to that card's render node
 * instead of probing /dev/dri/renderD128 or /dev/dri/card0 prematurely. */
uint64_t wmwl_open_headless_deferred(const uint8_t *name, size_t name_len, int32_t width, int32_t height) {
    return open_headless_internal(name, name_len, width, height, 0);
}

void wmwl_close(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return;
    h->open = 0;

    /* Clients' surfaces die with wl_display_destroy_clients below; bars are
     * ours to free. */
    for (int i = 0; i < h->bar_count; i++) {
        free(h->bars[i].pixels);
        h->bars[i].pixels = NULL;
        h->bars[i].tex = 0;
    }
    h->bar_count = 0;

    fallbacks_clear(h);
    if (h->ft_text_pattern != NULL) { FcPatternDestroy(h->ft_text_pattern); h->ft_text_pattern = NULL; }
    if (h->ft_icon_pattern != NULL) { FcPatternDestroy(h->ft_icon_pattern); h->ft_icon_pattern = NULL; }
    if (h->ft_text != NULL) FT_Done_Face(h->ft_text);
    if (h->ft_icon != NULL) FT_Done_Face(h->ft_icon);
    if (h->ft != NULL) FT_Done_FreeType(h->ft);
    h->ft_text = NULL;
    h->ft_icon = NULL;
    h->ft = NULL;

    xwl_shutdown(h);
    host_disconnect(h);
    display_teardown(h);
    protocols_extra_teardown(h);
    xkb_teardown(h);
    syncobj_teardown(h);
    wm_selection_clear(h);
    child_env_restore();

    host_clear(h);
}

int32_t wmwl_fd(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->loop == NULL) return -1;
    return wl_event_loop_get_fd(h->loop);
}

int32_t wmwl_flush(uint64_t handle) {
    return host_flush(host_of(handle), render);
}

/* Both display transports perform the same protocol work. Only submitting
 * pixels differs. Pacing, an inactive VT or a failed swap leave damage live. */
int32_t host_flush(WmwlHost *h, int (*submit)(WmwlHost *)) {
    if (h == NULL) return 0;
    int was_dirty = h->dirty != 0;
    uint32_t plan = wmwl_core_flush_plan(
        was_dirty ? 1u : 0u, h->host_display != NULL ? 1u : 0u);
    if ((plan & CORE_FLUSH_ACT_PRUNE) != 0u) wmwl_activation_tokens_prune(h);
    /* Wake the frame for explicit-sync points the client's GPU has finished. */
    if ((plan & CORE_FLUSH_ACT_SYNC) != 0u) {
        sync_pump(h);
        toplevel_icon_sync(h);
        toplevel_drag_sync(h);
        cursor_surface_sync(h, 1);
    }
    int submitted = 0;
    if ((plan & CORE_FLUSH_ACT_SUBMIT) != 0u) submitted = submit(h);
    if ((wmwl_core_flush_after_submit(
            was_dirty ? 1u : 0u, submitted != 0 ? 1u : 0u)
            & CORE_FLUSH_ACT_PRESENT) != 0u) {
        frame_presented(h);
    }
    if ((plan & CORE_FLUSH_ACT_FLUSH_CLIENTS) != 0u) wl_display_flush_clients(h->display);
    if ((plan & CORE_FLUSH_ACT_FLUSH_HOST) != 0u && h->host_display != NULL)
        wl_display_flush(h->host_display);
    return 1;
}

int32_t wmwl_socket_name(uint64_t handle, uint8_t *out, size_t cap) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || cap == 0) return 0;
    size_t n = strlen(h->socket);
    if (n >= cap) n = cap - 1;
    memcpy(out, h->socket, n);
    out[n] = 0;
    return (int32_t)n;
}

/* ------------------------------------------------------------------------- */
/* Output geometry and transform projection helpers (shared by renderer,      */
/* host pointer/touch mapping and nested output reporting).                    */
/* ------------------------------------------------------------------------- */

/* wl_output_transform 0..7 swaps axes for 90/270 and their flipped variants.
 * The policy table lives in Blood (backend/render_policy.blood). */
int32_t wmwl_transform_swaps(int32_t transform) {
    return wmwl_render_transform_swaps(transform);
}

int32_t wmwl_transform_invert(int32_t transform) {
    return wmwl_render_transform_invert(transform);
}

/* Transform over continuous coordinates: point (x, y) inside an area
 * (area_w, area_h) maps to the transformed area. */
void wmwl_transform_point(int32_t transform, double area_w, double area_h,
                          double x, double y, double *ox, double *oy) {
    WmwlRenderPoint p = { 0.0, 0.0 };
    wmwl_render_transform_point(transform, area_w, area_h, x, y, &p);
    if (ox != NULL) *ox = p.x;
    if (oy != NULL) *oy = p.y;
}

double output_scale_of(const WmwlHost *h) {
    if (h == NULL) return 1.0;
    return wmwl_render_output_scale(h->scale_milli, h->scale);
}

static int32_t output_scale_wl_int(const WmwlHost *h) {
    if (h == NULL) return 1;
    return wmwl_render_output_scale_int(h->scale_milli, h->scale);
}

static uint32_t output_scale_milli_u32(const WmwlHost *h) {
    if (h == NULL) return 1000u;
    return wmwl_render_output_scale_milli(h->scale_milli, h->scale);
}

/* Physical transformed mode size (upright display orientation). */
void wmwl_output_transformed_size(const WmwlHost *h, int32_t *w, int32_t *ht) {
    if (h == NULL) { if (w) *w = 1; if (ht) *ht = 1; return; }
    WmwlRenderSize sz = { 1, 1 };
    wmwl_render_output_transformed_size(h->width, h->height, h->output_transform, &sz);
    if (w) *w = sz.w;
    if (ht) *ht = sz.h;
}

/* Logical output size = transformed mode size / scale rounded up (Rust
 * OutputHeadConfiguration::logical_size / Space::output_geometry). */
void wmwl_output_logical_size(const WmwlHost *h, int32_t *w, int32_t *ht) {
    if (h == NULL) { if (w) *w = 1; if (ht) *ht = 1; return; }
    WmwlRenderSize sz = { 1, 1 };
    wmwl_render_output_logical_size(h->width, h->height, h->output_transform,
                                    h->scale_milli, h->scale, &sz);
    if (w) *w = sz.w;
    if (ht) *ht = sz.h;
}

/* Root logical scene point (global WM layout coordinates) -> raw output
 * framebuffer pixel coordinates. Scale + output transform are applied once;
 * the raw framebuffer is the configured mode size (h->width x h->height). */
void wmwl_output_logical_to_raw(const WmwlHost *h, double lx, double ly,
                                double *rx, double *ry) {
    if (h == NULL) { if (rx) *rx = lx; if (ry) *ry = ly; return; }
    WmwlRenderPoint p = { lx, ly };
    wmwl_render_output_logical_to_raw(h->width, h->height, h->output_x, h->output_y,
                                      h->output_transform, h->scale_milli, h->scale,
                                      lx, ly, &p);
    if (rx) *rx = p.x;
    if (ry) *ry = p.y;
}

/* Raw output framebuffer pixel coordinates -> root logical scene point. */
void wmwl_output_raw_to_logical(const WmwlHost *h, double rx, double ry,
                                double *lx, double *ly) {
    if (h == NULL) { if (lx) *lx = rx; if (ly) *ly = ry; return; }
    WmwlRenderPoint p = { rx, ry };
    wmwl_render_output_raw_to_logical(h->width, h->height, h->output_x, h->output_y,
                                      h->output_transform, h->scale_milli, h->scale,
                                      rx, ry, &p);
    if (lx) *lx = p.x;
    if (ly) *ly = p.y;
}

int32_t wmwl_screen(uint64_t handle, WmwlScreen *out) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL) return 0;
    int32_t lw = 1, lh = 1;
    wmwl_output_logical_size(h, &lw, &lh);
    out->width = lw;
    out->height = lh;
    return 1;
}

void host_pump_events(WmwlHost *h) {
    uint32_t plan = wmwl_core_pump_plan(
        h->display != NULL ? 1u : 0u, h->host_display != NULL ? 1u : 0u);
    if ((plan & CORE_PUMP_ACT_DISPLAY) != 0u) {
        /* Expire activation tokens before dispatching activate requests. */
        wmwl_activation_tokens_prune(h);
        /* One dispatch of the server display per event-loop tick (counted
         * for benchmarks; the timeout is 0, so this does not block). */
        wmwl_rt_tick();
        wl_event_loop_dispatch(h->loop, 0);
        toplevel_icon_sync(h);
        toplevel_drag_sync(h);
        /* Resolve mapped layers and keyboard ownership before flushing. */
        layer_focus_reconcile(h);
        xwl_process_pending(h);
    }
    if ((plan & CORE_PUMP_ACT_FLUSH_HOST) != 0u && h->host_display != NULL)
        wl_display_flush(h->host_display);
    /* No rendering here: event fetching must never wait on a vsync swap.
     * Marking dirty is enough; wmwl_flush() presents once per loop tick. */
    if ((plan & CORE_PUMP_ACT_FLUSH_CLIENTS) != 0u && h->display != NULL)
        wl_display_flush_clients(h->display);
}

/* Round-trip accounting for benchmarks: one tick per server-display dispatch
 * in host_pump_events() and per explicit wl_display_roundtrip (macro in wayland_host.h).
 * Process-global like g_host. */
static uint64_t g_round_trips;

void wmwl_rt_tick(void) { g_round_trips++; }

uint64_t wmwl_round_trips(void) { return g_round_trips; }

void wmwl_reset_round_trips(void) { g_round_trips = 0; }

int32_t wmwl_poll_event(uint64_t handle, WmwlEvent *ev) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || ev == NULL) return 0;
    host_pump_events(h);
    return pop_event(h, ev);
}
int32_t wmwl_output_scale(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 1;
    return output_scale_wl_int(h);
}

uint32_t wmwl_outputs(uint64_t handle, WmwlOutput *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || out_len == 0) return 0;
    memset(&out[0], 0, sizeof out[0]);
    snprintf((char *)out[0].name, sizeof out[0].name, "%s", "WL-1");
    out[0].x = h->output_x;
    out[0].y = h->output_y;
    out[0].w = h->width;
    out[0].h = h->height;
    out[0].connected = 1;
    out[0].active = h->output_enabled ? 1 : 0;
    out[0].primary = 1;
    out[0].refresh_milli = wmwl_core_output_refresh_wire(h->output_refresh);
    out[0].transform = h->output_transform;
    out[0].scale_milli = output_scale_milli_u32(h);
    return 1;
}


/* --- test hooks --- */

/* Parent-compositor environment for spawned clients: set while a nested host
 * is open (WAYLAND_DISPLAY ours, DISPLAY cleared), restored at close. */
int32_t wmwl_test_child_env(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    const char *wl = getenv("WAYLAND_DISPLAY");
    if (wl == NULL || strcmp(wl, h->socket) != 0) return 0;
    const char *xd = getenv("DISPLAY");
    if (h->xwl.available && h->xwl.display_number >= 0) {
        char want[32];
        snprintf(want, sizeof want, ":%d", h->xwl.display_number);
        if (xd == NULL || strcmp(xd, want) != 0) return 0;
    } else if (xd != NULL) {
        return 0;
    }
    return 1;
}
