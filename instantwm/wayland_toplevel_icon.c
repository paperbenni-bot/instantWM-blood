/*
 * wayland_toplevel_icon.c - xdg-toplevel-icon-v1 server.
 *
 * Implements the real icon manager and icon objects:
 *   - manager announces preferred icon sizes (16, 32) and done
 *   - icon objects accept set_name and add_buffer (square wl_shm buffers)
 *   - set_icon snapshots the icon onto the target toplevel as pending state
 *     applied on the next wl_surface.commit (the commit generation is observed
 *     lazily by toplevel_icon_sync from the host event pump / flush, so the
 *     shared surface code stays untouched)
 *   - an assigned icon is immutable; changing it posts the protocol's
 *     immutable error. Destroying an icon buffer while its icon is alive
 *     posts no_buffer.
 *   - destroying the icon object keeps the icon applied on toplevels
 *   - setting a null or empty icon resets it on the next commit
 *
 * Icon policy (mutability, buffer validation and slots, pending/applied
 * state, commit generation synchronization and destruction decisions) lives
 * in backend/toplevel_icon.blood and is shared with its verification model.
 * This host owns live wl_resource/wl_buffer pointers, pixel allocation and
 * copies, destroy listeners, snapshots and wire event sends.
 *
 * The applied icon (name, dimensions, RGBA pixels) is exposed to the WM/bar
 * through wmwl_toplevel_icon_name/size/pixels in wayland_protocols_extra.h;
 * an applied change queues WM_EVENT_PROPERTY_NOTIFY with mode WM_PROP_ID_ICON.
 */

#define _GNU_SOURCE
#include "wayland_protocols_extra.h"

#include "xdg-toplevel-icon-v1-server-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"

#define ICON_MAX_BUFS 8
#define ICON_NAME_MAX 128
#define ICON_MAX_DIM 512

/* Action bits shared with backend/toplevel_icon.blood. */
#define ICON_ACT_NONE 0u
#define ICON_ACT_IMMUTABLE 1u
#define ICON_ACT_SET_NAME 2u
#define ICON_ACT_INVALID_BUFFER 4u
#define ICON_ACT_NO_MEMORY 8u
#define ICON_ACT_BUFFER_STORE 16u
#define ICON_ACT_BUFFER_REPLACE 32u
#define ICON_ACT_NO_BUFFER 64u
#define ICON_ACT_ICON_DESTROYED 128u
#define ICON_ACT_SET_PENDING 256u
#define ICON_ACT_CLEAR_PENDING 512u
#define ICON_ACT_APPLY_PENDING 1024u
#define ICON_ACT_CLEAR_APPLIED 2048u
#define ICON_ACT_NOTIFY 4096u

/* Mirrors ToplevelIconSlot / ToplevelIconObjectState /
 * ToplevelIconSurfaceState / ToplevelIconState in backend/toplevel_icon.blood. */
typedef struct ToplevelIconSlot {
    int32_t width;
    int32_t height;
    int32_t scale;
    uint32_t live;
} ToplevelIconSlot;

typedef struct ToplevelIconObjectState {
    uint32_t alive;
    uint32_t assigned;
    uint32_t has_name;
    uint32_t buffer_count;
    ToplevelIconSlot slots[ICON_MAX_BUFS];
} ToplevelIconObjectState;

typedef struct ToplevelIconSurfaceState {
    uint32_t live;
    uint32_t has_pending;
    uint32_t pending_clear;
    uint32_t baseline_gen;
    uint32_t pending_has_name;
    uint32_t pending_buffer_count;
    uint32_t applied_has_name;
    uint32_t applied_buffer_count;
} ToplevelIconSurfaceState;

typedef struct ToplevelIconState {
    ToplevelIconObjectState icon;
    ToplevelIconSurfaceState surface;
} ToplevelIconState;

_Static_assert(sizeof(ToplevelIconSlot) == 16, "ToplevelIconSlot layout");
_Static_assert(sizeof(ToplevelIconObjectState) == 144, "ToplevelIconObjectState layout");
_Static_assert(sizeof(ToplevelIconSurfaceState) == 32, "ToplevelIconSurfaceState layout");
_Static_assert(sizeof(ToplevelIconState) == 176, "ToplevelIconState layout");
_Static_assert(offsetof(ToplevelIconState, surface) == 144, "ToplevelIconState offsets");

extern uint32_t wmwl_toplevel_icon_set_name(ToplevelIconState *state, uint32_t has_text);
extern uint64_t wmwl_toplevel_icon_add_buffer(
    ToplevelIconState *state, uint32_t present, uint32_t kind, uint32_t has_pool_data,
    int32_t width, int32_t height, int32_t scale, uint32_t format,
    int64_t pool_size, int32_t offset, int32_t stride);
extern uint32_t wmwl_toplevel_icon_set_icon(
    ToplevelIconState *state, uint32_t supplied, uint32_t commit_gen);
extern uint32_t wmwl_toplevel_icon_buffer_destroyed(
    ToplevelIconState *state, uint32_t slot);
extern uint32_t wmwl_toplevel_icon_destroyed(ToplevelIconState *state);
extern uint32_t wmwl_toplevel_icon_sync(ToplevelIconState *state, uint32_t commit_gen);
extern uint32_t wmwl_toplevel_icon_surface_destroyed(ToplevelIconState *state);

typedef struct IconSnapBuf {
    int32_t w, h, scale;
    uint8_t *rgba;
} IconSnapBuf;

typedef struct IconSnap {
    int has_name;
    char name[ICON_NAME_MAX];
    int buf_count;
    IconSnapBuf bufs[ICON_MAX_BUFS];
} IconSnap;

typedef struct IconObj IconObj;

typedef struct IconObjBuf {
    int32_t w, h, scale;
    uint8_t *rgba;
    struct wl_resource *buf_res;
    struct wl_listener listener;
    IconObj *owner;
    int slot;
} IconObjBuf;

struct IconObj {
    struct wl_resource *resource;
    int has_name;
    char name[ICON_NAME_MAX];
    int buf_count;
    IconObjBuf bufs[ICON_MAX_BUFS];
    int assigned;
};

typedef struct SurfaceIcon {
    struct wl_list link;
    uint32_t surface_id;
    struct wl_resource *surface_res;
    struct wl_listener surface_destroy;
    int has_pending;
    int pending_clear;
    int baseline_gen;
    IconSnap pending;
    IconSnap applied;
} SurfaceIcon;

typedef struct IconState {
    WmwlHost *host;
    int ready;
    struct wl_list entries; /* SurfaceIcon.link */
} IconState;

static IconState g_icon;

/* --- host <-> Blood state mirrors --- */

static void icon_state_fill(ToplevelIconState *st, const IconObj *obj,
                            const SurfaceIcon *e) {
    memset(st, 0, sizeof *st);
    if (obj != NULL) {
        st->icon.alive = obj->resource != NULL ? 1u : 0u;
        st->icon.assigned = obj->assigned ? 1u : 0u;
        st->icon.has_name = obj->has_name ? 1u : 0u;
        int n = obj->buf_count;
        if (n < 0) n = 0;
        if (n > ICON_MAX_BUFS) n = ICON_MAX_BUFS;
        st->icon.buffer_count = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            st->icon.slots[i].width = obj->bufs[i].w;
            st->icon.slots[i].height = obj->bufs[i].h;
            st->icon.slots[i].scale = obj->bufs[i].scale;
            st->icon.slots[i].live = obj->bufs[i].buf_res != NULL ? 1u : 0u;
        }
    }
    if (e != NULL) {
        st->surface.live = 1u;
        st->surface.has_pending = e->has_pending ? 1u : 0u;
        st->surface.pending_clear = e->pending_clear ? 1u : 0u;
        st->surface.baseline_gen = (uint32_t)e->baseline_gen;
        st->surface.pending_has_name = e->pending.has_name ? 1u : 0u;
        st->surface.pending_buffer_count = (uint32_t)e->pending.buf_count;
        st->surface.applied_has_name = e->applied.has_name ? 1u : 0u;
        st->surface.applied_buffer_count = (uint32_t)e->applied.buf_count;
    }
}

static void icon_object_store(IconObj *obj, const ToplevelIconState *st) {
    if (obj == NULL) return;
    obj->assigned = st->icon.assigned != 0u;
    obj->has_name = st->icon.has_name != 0u;
    int n = (int)st->icon.buffer_count;
    if (n < 0) n = 0;
    if (n > ICON_MAX_BUFS) n = ICON_MAX_BUFS;
    obj->buf_count = n;
    for (int i = 0; i < n; i++) {
        obj->bufs[i].w = st->icon.slots[i].width;
        obj->bufs[i].h = st->icon.slots[i].height;
        obj->bufs[i].scale = st->icon.slots[i].scale;
    }
}

static void icon_surface_store(SurfaceIcon *e, const ToplevelIconState *st) {
    if (e == NULL) return;
    e->has_pending = st->surface.has_pending != 0u;
    e->pending_clear = st->surface.pending_clear != 0u;
    e->baseline_gen = (int)st->surface.baseline_gen;
}

/* --- snapshots --- */

static void snap_free(IconSnap *s) {
    for (int i = 0; i < s->buf_count; i++) {
        free(s->bufs[i].rgba);
        s->bufs[i].rgba = NULL;
    }
    memset(s, 0, sizeof *s);
}

static void snap_move(IconSnap *dst, IconSnap *src) {
    snap_free(dst);
    *dst = *src;
    memset(src, 0, sizeof *src);
}

static int snap_copy_obj(IconSnap *dst, const IconObj *obj) {
    snap_free(dst);
    dst->has_name = obj->has_name;
    if (obj->has_name) snprintf(dst->name, sizeof dst->name, "%s", obj->name);
    dst->buf_count = 0;
    for (int i = 0; i < obj->buf_count && i < ICON_MAX_BUFS; i++) {
        const IconObjBuf *b = &obj->bufs[i];
        if (b->w <= 0 || b->h <= 0 || b->rgba == NULL) continue;
        size_t len = (size_t)b->w * (size_t)b->h * 4u;
        uint8_t *copy = malloc(len);
        if (copy == NULL) { snap_free(dst); return 0; }
        memcpy(copy, b->rgba, len);
        IconSnapBuf *d = &dst->bufs[dst->buf_count++];
        d->w = b->w;
        d->h = b->h;
        d->scale = b->scale;
        d->rgba = copy;
    }
    return 1;
}

/* --- icon buffer lifetime tracking --- */

static void icon_obj_remove_listener(IconObjBuf *b) {
    if (b->buf_res != NULL) {
        wl_list_remove(&b->listener.link);
        b->buf_res = NULL;
    }
}

static void icon_buffer_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    IconObjBuf *b = wl_container_of(listener, b, listener);
    IconObj *obj = b->owner;
    ToplevelIconState state;
    icon_state_fill(&state, obj, NULL);
    uint32_t action = wmwl_toplevel_icon_buffer_destroyed(&state, (uint32_t)b->slot);
    b->buf_res = NULL;
    if ((action & ICON_ACT_NO_BUFFER) != 0u && obj != NULL && obj->resource != NULL) {
        wl_resource_post_error(obj->resource, XDG_TOPLEVEL_ICON_V1_ERROR_NO_BUFFER,
                               "wl_buffer destroyed before its toplevel icon");
    }
}

static void icon_obj_free(IconObj *obj) {
    if (obj == NULL) return;
    for (int i = 0; i < obj->buf_count; i++) {
        icon_obj_remove_listener(&obj->bufs[i]);
        free(obj->bufs[i].rgba);
        obj->bufs[i].rgba = NULL;
    }
    free(obj);
}

/* --- xdg_toplevel_icon_v1 --- */

static void icon_obj_resource_destroy(struct wl_resource *res) {
    IconObj *obj = wl_resource_get_user_data(res);
    if (obj == NULL) return;
    ToplevelIconState state;
    icon_state_fill(&state, obj, NULL);
    (void)wmwl_toplevel_icon_destroyed(&state);
    obj->resource = NULL;
    icon_obj_free(obj);
}

static void icon_obj_set_name(struct wl_client *client, struct wl_resource *res, const char *name) {
    (void)client;
    IconObj *obj = wl_resource_get_user_data(res);
    if (obj == NULL) return;
    int has_text = name != NULL && name[0] != 0;
    ToplevelIconState state;
    icon_state_fill(&state, obj, NULL);
    uint32_t action = wmwl_toplevel_icon_set_name(&state, has_text ? 1u : 0u);
    if ((action & ICON_ACT_IMMUTABLE) != 0u) {
        wl_resource_post_error(res, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                               "icon already assigned to a toplevel");
        return;
    }
    if ((action & ICON_ACT_SET_NAME) != 0u) {
        icon_object_store(obj, &state);
        snprintf(obj->name, sizeof obj->name, "%s", obj->has_name ? name : "");
    }
}

static void icon_obj_add_buffer(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *buffer, int32_t scale) {
    IconObj *obj = wl_resource_get_user_data(res);
    if (obj == NULL) return;
    WmwlBuffer *b = buffer != NULL ? wl_resource_get_user_data(buffer) : NULL;
    ToplevelIconState state;
    icon_state_fill(&state, obj, NULL);
    uint32_t has_pool_data = b != NULL && b->pool != NULL && b->pool->data != NULL ? 1u : 0u;
    uint64_t result = wmwl_toplevel_icon_add_buffer(
        &state,
        b != NULL ? 1u : 0u,
        b != NULL ? (uint32_t)b->kind : 0u,
        has_pool_data,
        b != NULL ? b->w : 0,
        b != NULL ? b->h : 0,
        scale,
        b != NULL ? b->format : 0u,
        b != NULL && b->pool != NULL ? (int64_t)b->pool->size : (int64_t)0,
        b != NULL ? b->offset : 0,
        b != NULL ? b->stride : 0);
    uint32_t action = (uint32_t)result;
    uint32_t slot = (uint32_t)(result >> 32u);
    if ((action & ICON_ACT_IMMUTABLE) != 0u) {
        wl_resource_post_error(res, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                               "icon already assigned to a toplevel");
        return;
    }
    if ((action & ICON_ACT_INVALID_BUFFER) != 0u) {
        wl_resource_post_error(res, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                               "icon buffer must be a square wl_shm buffer");
        return;
    }
    if ((action & ICON_ACT_NO_MEMORY) != 0u) {
        wl_client_post_no_memory(client);
        return;
    }
    if ((action & ICON_ACT_BUFFER_STORE) == 0u) return;

    size_t len = (size_t)b->w * (size_t)b->h * 4u;
    uint8_t *rgba = malloc(len);
    if (rgba == NULL) { wl_client_post_no_memory(client); return; }
    const uint8_t *base = (const uint8_t *)b->pool->data + (size_t)b->offset;
    for (int32_t y = 0; y < b->h; y++) {
        const uint8_t *row = base + (size_t)y * (size_t)b->stride;
        for (int32_t x = 0; x < b->w; x++) {
            const uint8_t *px = row + (size_t)x * 4u;
            uint8_t *dst = rgba + ((size_t)y * (size_t)b->w + (size_t)x) * 4u;
            dst[0] = px[2]; /* R */
            dst[1] = px[1]; /* G */
            dst[2] = px[0]; /* B */
            dst[3] = b->format == WL_SHM_FORMAT_ARGB8888 ? px[3] : 0xFFu;
        }
    }
    if (slot >= ICON_MAX_BUFS) {
        free(rgba);
        wl_client_post_no_memory(client);
        return;
    }
    int replace = (action & ICON_ACT_BUFFER_REPLACE) != 0u;
    if (replace) {
        icon_obj_remove_listener(&obj->bufs[slot]);
        free(obj->bufs[slot].rgba);
        obj->bufs[slot].rgba = NULL;
    } else if ((int)slot != obj->buf_count) {
        free(rgba);
        wl_client_post_no_memory(client);
        return;
    }
    IconObjBuf *dst = &obj->bufs[slot];
    memset(dst, 0, sizeof *dst);
    dst->w = b->w;
    dst->h = b->h;
    dst->scale = scale;
    dst->rgba = rgba;
    dst->owner = obj;
    dst->slot = (int)slot;
    dst->buf_res = buffer;
    dst->listener.notify = icon_buffer_destroyed;
    wl_resource_add_destroy_listener(buffer, &dst->listener);
    icon_object_store(obj, &state);
}

static const struct xdg_toplevel_icon_v1_interface icon_obj_impl = {
    .destroy = wmwl_resource_release,
    .set_name = icon_obj_set_name,
    .add_buffer = icon_obj_add_buffer,
};

/* --- surface pending/applied icon state --- */

static SurfaceIcon *icon_entry_find(uint32_t surface_id) {
    SurfaceIcon *e;
    wl_list_for_each(e, &g_icon.entries, link) {
        if (e->surface_id == surface_id) return e;
    }
    return NULL;
}

static void icon_entry_dispose(SurfaceIcon *e) {
    ToplevelIconState state;
    icon_state_fill(&state, NULL, e);
    (void)wmwl_toplevel_icon_surface_destroyed(&state);
    snap_free(&e->pending);
    snap_free(&e->applied);
    free(e);
}

static void icon_surface_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    SurfaceIcon *e = wl_container_of(listener, e, surface_destroy);
    e->surface_res = NULL;
    wl_list_remove(&e->link);
    icon_entry_dispose(e);
}

static SurfaceIcon *icon_entry_for(WmwlSurface *s) {
    SurfaceIcon *e = icon_entry_find(s->id);
    if (e != NULL) return e;
    e = calloc(1, sizeof *e);
    if (e == NULL) return NULL;
    e->surface_id = s->id;
    e->surface_res = s->resource;
    wl_list_insert(g_icon.entries.prev, &e->link);
    if (s->resource != NULL) {
        e->surface_destroy.notify = icon_surface_destroyed;
        wl_resource_add_destroy_listener(s->resource, &e->surface_destroy);
    }
    return e;
}

/* --- manager --- */

static void icon_manager_create_icon(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &xdg_toplevel_icon_v1_interface,
                                               wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    IconObj *obj = calloc(1, sizeof *obj);
    if (obj == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    obj->resource = r;
    wl_resource_set_implementation(r, &icon_obj_impl, obj, icon_obj_resource_destroy);
}

static void icon_manager_set_icon(struct wl_client *client, struct wl_resource *res,
                                  struct wl_resource *toplevel, struct wl_resource *icon) {
    (void)res;
    WmwlSurface *s = toplevel != NULL ? wl_resource_get_user_data(toplevel) : NULL;
    if (s == NULL) return;
    IconObj *obj = icon != NULL ? wl_resource_get_user_data(icon) : NULL;
    if (icon != NULL && obj == NULL) return;
    if (obj != NULL) obj->assigned = 1;
    SurfaceIcon *e = icon_entry_for(s);
    if (e == NULL) { wl_client_post_no_memory(client); return; }
    ToplevelIconState state;
    icon_state_fill(&state, obj, e);
    uint32_t action = wmwl_toplevel_icon_set_icon(
        &state, obj != NULL ? 1u : 0u, (uint32_t)s->commit_gen);
    if ((action & ICON_ACT_SET_PENDING) != 0u) {
        if (obj == NULL || !snap_copy_obj(&e->pending, obj)) {
            snap_free(&e->pending);
            e->pending_clear = 1;
            if (obj != NULL) icon_object_store(obj, &state);
            wl_client_post_no_memory(client);
            return;
        }
        if (obj != NULL) icon_object_store(obj, &state);
        icon_surface_store(e, &state);
    } else if ((action & ICON_ACT_CLEAR_PENDING) != 0u) {
        snap_free(&e->pending);
        if (obj != NULL) icon_object_store(obj, &state);
        icon_surface_store(e, &state);
    }
}

static const struct xdg_toplevel_icon_manager_v1_interface icon_manager_impl = {
    .destroy = wmwl_resource_release,
    .create_icon = icon_manager_create_icon,
    .set_icon = icon_manager_set_icon,
};

static void icon_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &xdg_toplevel_icon_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &icon_manager_impl, NULL, NULL);
    xdg_toplevel_icon_manager_v1_send_icon_size(res, 16);
    xdg_toplevel_icon_manager_v1_send_icon_size(res, 32);
    xdg_toplevel_icon_manager_v1_send_done(res);
}

/* --- host integration --- */

void toplevel_icon_register(WmwlHost *h) {
    memset(&g_icon, 0, sizeof g_icon);
    wl_list_init(&g_icon.entries);
    g_icon.host = h;
    g_icon.ready = 1;
    h->toplevel_icon_global = wl_global_create(h->display, &xdg_toplevel_icon_manager_v1_interface,
                                               1, h, icon_manager_bind);
}

void toplevel_icon_sync(WmwlHost *h) {
    if (h == NULL || !g_icon.ready || g_icon.host != h) return;
    SurfaceIcon *e, *tmp;
    wl_list_for_each_safe(e, tmp, &g_icon.entries, link) {
        WmwlSurface *s = surface_by_id(h, e->surface_id);
        if (s == NULL) continue;
        ToplevelIconState state;
        icon_state_fill(&state, NULL, e);
        uint32_t action = wmwl_toplevel_icon_sync(&state, (uint32_t)s->commit_gen);
        if (action == ICON_ACT_NONE) continue;
        if ((action & ICON_ACT_APPLY_PENDING) != 0u) {
            snap_move(&e->applied, &e->pending);
        } else if ((action & ICON_ACT_CLEAR_APPLIED) != 0u) {
            snap_free(&e->applied);
        }
        icon_surface_store(e, &state);
        if ((action & ICON_ACT_NOTIFY) != 0u) {
            WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
            ev.mode = WM_PROP_ID_ICON;
            push_event(h, ev);
        }
    }
}

void toplevel_icon_teardown(WmwlHost *h) {
    (void)h;
    SurfaceIcon *e, *tmp;
    wl_list_for_each_safe(e, tmp, &g_icon.entries, link) {
        if (e->surface_res != NULL) {
            wl_list_remove(&e->surface_destroy.link);
            e->surface_res = NULL;
        }
        wl_list_remove(&e->link);
        icon_entry_dispose(e);
    }
    wl_list_init(&g_icon.entries);
    g_icon.ready = 0;
    g_icon.host = NULL;
}

static const IconSnapBuf *icon_applied_buffer(const IconSnap *snap) {
    if (snap == NULL || snap->buf_count <= 0) return NULL;
    for (int i = 0; i < snap->buf_count; i++) {
        if (snap->bufs[i].scale == 1) return &snap->bufs[i];
    }
    return &snap->bufs[0];
}

int32_t wmwl_toplevel_icon_name(uint64_t handle, uint32_t win, uint8_t *out, size_t cap) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || cap == 0 || !g_icon.ready) return -1;
    SurfaceIcon *e = icon_entry_find(win);
    if (e == NULL || !e->applied.has_name) return -1;
    size_t n = strlen(e->applied.name);
    size_t c = n < cap - 1u ? n : cap - 1u;
    memcpy(out, e->applied.name, c);
    out[c] = 0;
    return (int32_t)c;
}

int32_t wmwl_toplevel_icon_size(uint64_t handle, uint32_t win, int32_t *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || out_len < 3u || !g_icon.ready) return 0;
    SurfaceIcon *e = icon_entry_find(win);
    if (e == NULL) return 0;
    const IconSnapBuf *b = icon_applied_buffer(&e->applied);
    if (b == NULL) return 0;
    out[0] = b->w;
    out[1] = b->h;
    out[2] = b->scale;
    return 1;
}

int32_t wmwl_toplevel_icon_pixels(uint64_t handle, uint32_t win, uint8_t *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || !g_icon.ready) return -1;
    SurfaceIcon *e = icon_entry_find(win);
    if (e == NULL) return -1;
    const IconSnapBuf *b = icon_applied_buffer(&e->applied);
    if (b == NULL || b->rgba == NULL) return -1;
    size_t len = (size_t)b->w * (size_t)b->h * 4u;
    if (out_len < len) return -1;
    memcpy(out, b->rgba, len);
    return (int32_t)len;
}

int32_t wmwl_test_icon_is_empty(int32_t has_name, uint32_t buffer_count) {
    return (has_name == 0 && buffer_count == 0u) ? 1 : 0;
}

/* --- native protocol regression hook ------------------------------------- */

#define ICON_TEST_MAX_GLOBALS 32
#define ICON_TEST_NAME 64

typedef struct IconTestBuf {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int32_t w, h, stride;
} IconTestBuf;

typedef struct IconTestClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct xdg_wm_base *xdg;
    struct xdg_toplevel_icon_manager_v1 *mgr;
    struct wl_surface *surf;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    uint32_t win;
    int configured;
    uint32_t serial;
    int globals;
    char iface[ICON_TEST_MAX_GLOBALS][ICON_TEST_NAME];
    uint32_t names[ICON_TEST_MAX_GLOBALS];
    uint32_t versions[ICON_TEST_MAX_GLOBALS];
    int sizes;
    int done;
} IconTestClient;

static void icon_test_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                      const char *iface, uint32_t version) {
    (void)reg;
    IconTestClient *c = data;
    if (iface == NULL || c->globals >= ICON_TEST_MAX_GLOBALS) return;
    snprintf(c->iface[c->globals], ICON_TEST_NAME, "%s", iface);
    c->names[c->globals] = name;
    c->versions[c->globals] = version;
    c->globals++;
}

static void icon_test_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener icon_test_registry_listener = {
    .global = icon_test_registry_global,
    .global_remove = icon_test_registry_remove,
};

static void icon_test_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    IconTestClient *c = data;
    c->configured = 1;
    c->serial = serial;
    xdg_surface_ack_configure(xs, serial);
}

static const struct xdg_surface_listener icon_test_xs_listener = {
    .configure = icon_test_xs_configure,
};

static void icon_test_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                                   struct wl_array *states) {
    (void)data;
    (void)tl;
    (void)w;
    (void)h;
    (void)states;
}

static void icon_test_tl_close(void *data, struct xdg_toplevel *tl) {
    (void)data;
    (void)tl;
}

static const struct xdg_toplevel_listener icon_test_tl_listener = {
    .configure = icon_test_tl_configure,
    .close = icon_test_tl_close,
};

static void icon_test_manager_size(void *data, struct xdg_toplevel_icon_manager_v1 *m,
                                   int32_t size) {
    (void)m;
    (void)size;
    ((IconTestClient *)data)->sizes++;
}

static void icon_test_manager_done(void *data, struct xdg_toplevel_icon_manager_v1 *m) {
    (void)m;
    ((IconTestClient *)data)->done = 1;
}

static const struct xdg_toplevel_icon_manager_v1_listener icon_test_manager_listener = {
    .icon_size = icon_test_manager_size,
    .done = icon_test_manager_done,
};

static void icon_test_pump(IconTestClient *c, int rounds) {
    if (c == NULL || c->display == NULL) return;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(c->host);
        if (wl_display_dispatch_pending(c->display) < 0) return;
        if (wl_display_get_error(c->display) != 0) return;
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) return;
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
}

static void *icon_test_bind(IconTestClient *c, const char *name,
                            const struct wl_interface *iface, uint32_t maxv) {
    for (int i = 0; i < c->globals; i++) {
        if (strcmp(c->iface[i], name) != 0) continue;
        uint32_t version = c->versions[i];
        if (maxv != 0u && version > maxv) version = maxv;
        if (version == 0u) version = 1u;
        return wl_registry_bind(c->registry, c->names[i], iface, version);
    }
    return NULL;
}

static IconTestClient *icon_test_open(WmwlHost *h) {
    if (h == NULL || h->socket[0] == 0) return NULL;
    IconTestClient *c = calloc(1, sizeof *c);
    if (c == NULL) return NULL;
    c->host = h;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { free(c); return NULL; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        free(c);
        return NULL;
    }
    wl_registry_add_listener(c->registry, &icon_test_registry_listener, c);
    icon_test_pump(c, 8);
    c->comp = icon_test_bind(c, "wl_compositor", &wl_compositor_interface, 4u);
    c->shm = icon_test_bind(c, "wl_shm", &wl_shm_interface, 1u);
    c->xdg = icon_test_bind(c, "xdg_wm_base", &xdg_wm_base_interface, 2u);
    c->mgr = icon_test_bind(c, "xdg_toplevel_icon_manager_v1",
                            &xdg_toplevel_icon_manager_v1_interface, 1u);
    if (c->comp == NULL || c->shm == NULL || c->xdg == NULL || c->mgr == NULL) {
        wl_display_disconnect(c->display);
        free(c);
        return NULL;
    }
    xdg_toplevel_icon_manager_v1_add_listener(c->mgr, &icon_test_manager_listener, c);
    icon_test_pump(c, 6);
    if (!c->done) {
        wl_display_disconnect(c->display);
        free(c);
        return NULL;
    }
    return c;
}

static void icon_test_close(IconTestClient *c) {
    if (c == NULL) return;
    WmwlHost *h = c->host;
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
    }
    free(c);
    for (int i = 0; i < 6; i++) {
        host_pump_events(h);
        usleep(1000);
    }
}

static int icon_test_toplevel_new(IconTestClient *c) {
    c->surf = wl_compositor_create_surface(c->comp);
    if (c->surf == NULL) return 0;
    c->xs = xdg_wm_base_get_xdg_surface(c->xdg, c->surf);
    if (c->xs == NULL) return 0;
    xdg_surface_add_listener(c->xs, &icon_test_xs_listener, c);
    c->tl = xdg_surface_get_toplevel(c->xs);
    if (c->tl == NULL) return 0;
    xdg_toplevel_add_listener(c->tl, &icon_test_tl_listener, c);
    xdg_toplevel_set_title(c->tl, "icon-regression");
    xdg_toplevel_set_app_id(c->tl, "test.icon.regression");
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { c->win = ev.win; break; }
    }
    return c->win != 0u;
}

static int icon_test_buf_new(IconTestClient *c, IconTestBuf *b, int32_t dim,
                             uint32_t argb) {
    memset(b, 0, sizeof *b);
    b->w = dim;
    b->h = dim;
    b->stride = dim * 4;
    b->size = (size_t)b->stride * (size_t)dim;
    int fd = memfd_create("instantwm-icon-regression", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)b->size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    uint8_t px[4] = {
        (uint8_t)(argb & 0xffu),
        (uint8_t)((argb >> 8u) & 0xffu),
        (uint8_t)((argb >> 16u) & 0xffu),
        (uint8_t)((argb >> 24u) & 0xffu),
    };
    for (size_t i = 0; i < (size_t)dim * (size_t)dim; i++) memcpy(data + i * 4u, px, 4u);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)b->size);
    if (pool == NULL) { munmap(data, b->size); close(fd); return 0; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, dim, dim, b->stride,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (b->buffer == NULL) { munmap(data, b->size); return 0; }
    b->data = data;
    return 1;
}

static void icon_test_buf_destroy(IconTestBuf *b) {
    if (b->buffer != NULL) {
        wl_buffer_destroy(b->buffer);
        b->buffer = NULL;
    }
    if (b->data != NULL) {
        munmap(b->data, b->size);
        b->data = NULL;
    }
}

static int icon_test_expect_error(IconTestClient *c, const struct wl_interface *iface,
                                  uint32_t code, const char *label) {
    for (int i = 0; i < 24; i++) {
        if (wl_display_get_error(c->display) == EPROTO) break;
        icon_test_pump(c, 1);
    }
    if (wl_display_get_error(c->display) != EPROTO) {
        fprintf(stderr, "instantwm[icon]: %s: expected protocol error %s(%u), none seen (err=%d)\n",
                label, iface != NULL ? iface->name : "?", (unsigned)code,
                wl_display_get_error(c->display));
        return 0;
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t got_code = wl_display_get_protocol_error(c->display, &got_iface, &got_id);
    if (got_iface != iface || got_code != code) {
        fprintf(stderr, "instantwm[icon]: %s: expected %s(%u), got %s(%u)\n",
                label, iface != NULL ? iface->name : "?", (unsigned)code,
                got_iface != NULL ? got_iface->name : "?", (unsigned)got_code);
        return 0;
    }
    return 1;
}

static int icon_test_name_is(uint64_t handle, uint32_t win, const char *want) {
    uint8_t buf[ICON_NAME_MAX];
    memset(buf, 0, sizeof buf);
    int32_t n = wmwl_toplevel_icon_name(handle, win, buf, sizeof buf);
    if (want == NULL) return n < 0;
    return n >= 0 && strcmp((const char *)buf, want) == 0;
}

static int icon_test_lifecycle_main(WmwlHost *h, uint64_t handle) {
    IconTestClient *c = icon_test_open(h);
    if (c == NULL) return 0;
    int ok = 0;
    IconTestBuf old_buf;
    IconTestBuf new_buf;
    IconTestBuf big_buf;
    IconTestBuf pending_buf;
    memset(&old_buf, 0, sizeof old_buf);
    memset(&new_buf, 0, sizeof new_buf);
    memset(&big_buf, 0, sizeof big_buf);
    memset(&pending_buf, 0, sizeof pending_buf);
    if (!icon_test_toplevel_new(c)) goto out;
    if (!icon_test_buf_new(c, &old_buf, 8, 0xFF302010u)) goto out;
    if (!icon_test_buf_new(c, &new_buf, 8, 0xFF506070u)) goto out;
    if (!icon_test_buf_new(c, &big_buf, 16, 0xFF010203u)) goto out;

    /* Duplicate size/scale replaces the slot and detaches the old buffer
     * listener; destroying that old buffer must not raise no_buffer. */
    struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon == NULL) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, old_buf.buffer, 1);
    xdg_toplevel_icon_v1_add_buffer(icon, new_buf.buffer, 1);
    icon_test_pump(c, 4);
    icon_test_buf_destroy(&old_buf);
    icon_test_pump(c, 4);
    if (wl_display_get_error(c->display) != 0) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, big_buf.buffer, 1);
    xdg_toplevel_icon_v1_set_name(icon, "replace.icon");
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon);
    if (!icon_test_name_is(handle, c->win, NULL)) goto out;
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    if (!icon_test_name_is(handle, c->win, "replace.icon")) goto out;
    int32_t sz[3] = { 0, 0, 0 };
    if (wmwl_toplevel_icon_size(handle, c->win, sz, 3) != 1) goto out;
    if (sz[0] != 8 || sz[1] != 8 || sz[2] != 1) goto out;
    uint8_t px[8 * 8 * 4];
    int32_t got = wmwl_toplevel_icon_pixels(handle, c->win, px, sizeof px);
    if (got != (int32_t)sizeof px) goto out;
    if (px[0] != 0x50u || px[1] != 0x60u || px[2] != 0x70u || px[3] != 0xFFu) goto out;

    /* Destroying the icon object keeps the applied icon; its buffers can be
     * destroyed afterwards without no_buffer. */
    xdg_toplevel_icon_v1_destroy(icon);
    icon_test_buf_destroy(&new_buf);
    icon_test_buf_destroy(&big_buf);
    icon_test_pump(c, 4);
    if (wl_display_get_error(c->display) != 0) goto out;
    if (!icon_test_name_is(handle, c->win, "replace.icon")) goto out;

    /* Pending clear applies only on a changed commit generation. */
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, NULL);
    if (!icon_test_name_is(handle, c->win, "replace.icon")) goto out;
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    if (!icon_test_name_is(handle, c->win, NULL)) goto out;
    if (wmwl_toplevel_icon_size(handle, c->win, sz, 3) != 0) goto out;
    if (wmwl_toplevel_icon_pixels(handle, c->win, px, sizeof px) >= 0) goto out;

    /* Multiple set_icon requests before the commit is observed: the second
     * set rebaselines at the new commit generation, so the first pending set
     * is discarded and the second waits for another commit. */
    struct xdg_toplevel_icon_v1 *icon_a = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    struct xdg_toplevel_icon_v1 *icon_b = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon_a == NULL || icon_b == NULL) goto out;
    xdg_toplevel_icon_v1_set_name(icon_a, "first");
    xdg_toplevel_icon_v1_set_name(icon_b, "second");
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon_a);
    wl_surface_commit(c->surf);
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon_b);
    icon_test_pump(c, 8);
    if (!icon_test_name_is(handle, c->win, NULL)) goto out;
    xdg_toplevel_icon_v1_destroy(icon_a);
    xdg_toplevel_icon_v1_destroy(icon_b);
    icon_test_pump(c, 2);
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    if (!icon_test_name_is(handle, c->win, "second")) goto out;

    /* A pending pixel snapshot survives destruction of both its icon object
     * and its wl_buffer before the applying commit. */
    if (!icon_test_buf_new(c, &pending_buf, 8, 0xFF112233u)) goto out;
    struct xdg_toplevel_icon_v1 *icon_p =
        xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon_p == NULL) goto out;
    xdg_toplevel_icon_v1_set_name(icon_p, "survive.pending");
    xdg_toplevel_icon_v1_add_buffer(icon_p, pending_buf.buffer, 1);
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon_p);
    xdg_toplevel_icon_v1_destroy(icon_p);
    icon_test_buf_destroy(&pending_buf);
    wl_surface_commit(c->surf);
    icon_test_pump(c, 8);
    if (wl_display_get_error(c->display) != 0) goto out;
    if (!icon_test_name_is(handle, c->win, "survive.pending")) goto out;
    if (wmwl_toplevel_icon_size(handle, c->win, sz, 3) != 1) goto out;
    if (sz[0] != 8 || sz[1] != 8 || sz[2] != 1) goto out;
    got = wmwl_toplevel_icon_pixels(handle, c->win, px, sizeof px);
    if (got != (int32_t)sizeof px) goto out;
    if (px[0] != 0x11u || px[1] != 0x22u || px[2] != 0x33u || px[3] != 0xFFu) goto out;
    ok = 1;

out:
    icon_test_buf_destroy(&old_buf);
    icon_test_buf_destroy(&new_buf);
    icon_test_buf_destroy(&big_buf);
    icon_test_buf_destroy(&pending_buf);
    icon_test_close(c);
    return ok;
}

static int icon_test_lifecycle_immutable(WmwlHost *h) {
    IconTestClient *c = icon_test_open(h);
    if (c == NULL) return 0;
    int ok = 0;
    IconTestBuf buf;
    memset(&buf, 0, sizeof buf);
    if (!icon_test_toplevel_new(c)) goto out;
    if (!icon_test_buf_new(c, &buf, 8, 0xFF010203u)) goto out;
    struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon == NULL) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, 1);
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon);
    icon_test_pump(c, 4);
    xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, 2);
    ok = icon_test_expect_error(c, &xdg_toplevel_icon_v1_interface,
                                XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                                "icon add_buffer after set_icon");
out:
    icon_test_buf_destroy(&buf);
    icon_test_close(c);
    return ok;
}

static int icon_test_lifecycle_no_buffer(WmwlHost *h) {
    IconTestClient *c = icon_test_open(h);
    if (c == NULL) return 0;
    int ok = 0;
    IconTestBuf buf;
    memset(&buf, 0, sizeof buf);
    if (!icon_test_toplevel_new(c)) goto out;
    if (!icon_test_buf_new(c, &buf, 8, 0xFF010203u)) goto out;
    struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon == NULL) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, 1);
    xdg_toplevel_icon_manager_v1_set_icon(c->mgr, c->tl, icon);
    icon_test_pump(c, 4);
    wl_buffer_destroy(buf.buffer);
    buf.buffer = NULL;
    ok = icon_test_expect_error(c, &xdg_toplevel_icon_v1_interface,
                                XDG_TOPLEVEL_ICON_V1_ERROR_NO_BUFFER,
                                "icon buffer destroyed after assignment before commit");
out:
    icon_test_buf_destroy(&buf);
    icon_test_close(c);
    return ok;
}

static int icon_test_lifecycle_overflow(WmwlHost *h) {
    IconTestClient *c = icon_test_open(h);
    if (c == NULL) return 0;
    int ok = 0;
    IconTestBuf buf;
    memset(&buf, 0, sizeof buf);
    if (!icon_test_buf_new(c, &buf, 8, 0xFF010203u)) goto out;
    struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(c->mgr);
    if (icon == NULL) goto out;
    for (int scale = 1; scale <= ICON_MAX_BUFS; scale++) {
        xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, scale);
    }
    icon_test_pump(c, 4);
    if (wl_display_get_error(c->display) != 0) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon, buf.buffer, ICON_MAX_BUFS + 1);
    /* wl_client_post_no_memory posts WL_DISPLAY_ERROR_NO_MEMORY; libwayland
     * surfaces that display error as ENOMEM on the client connection. */
    for (int i = 0; i < 24 && wl_display_get_error(c->display) == 0; i++) {
        icon_test_pump(c, 1);
    }
    int err = wl_display_get_error(c->display);
    if (err != ENOMEM) {
        fprintf(stderr, "instantwm[icon]: icon slot capacity overflow: expected ENOMEM, got %d\n",
                err);
        goto out;
    }
    ok = 1;
out:
    icon_test_buf_destroy(&buf);
    icon_test_close(c);
    return ok;
}

int32_t wmwl_test_toplevel_icon_lifecycle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    int ok = icon_test_lifecycle_main(h, handle);
    ok = ok && icon_test_lifecycle_immutable(h);
    ok = ok && icon_test_lifecycle_no_buffer(h);
    ok = ok && icon_test_lifecycle_overflow(h);
    return ok ? 1 : 0;
}
