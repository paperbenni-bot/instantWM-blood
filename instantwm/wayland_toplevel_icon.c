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
#define ICON_PROTO 2u /* EXT_PROTO_TOPLEVEL_ICON in backend/extension_host_policy.blood */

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

extern uint32_t wmwl_protocol_supported_version(uint32_t protocol);
extern uint32_t wmwl_protocol_bind_version(uint32_t protocol, uint32_t requested);
extern uint32_t wmwl_toplevel_icon_manager_sizes(int32_t *out, size_t cap);
extern uint32_t wmwl_toplevel_icon_name_sanitize_len(const uint8_t *name, size_t name_len,
                                                     uint32_t cap);
extern int32_t wmwl_toplevel_icon_pick_buffer(const int32_t *scales, size_t count);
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
    size_t name_len = name != NULL ? strlen(name) : 0u;
    uint32_t copy_len = wmwl_toplevel_icon_name_sanitize_len(
        (const uint8_t *)(name != NULL ? name : ""), name_len, ICON_NAME_MAX);
    int has_text = copy_len > 0u;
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
        if (obj->has_name && name != NULL) {
            if (copy_len >= ICON_NAME_MAX) copy_len = ICON_NAME_MAX - 1u;
            memcpy(obj->name, name, copy_len);
            obj->name[copy_len] = 0;
        } else {
            obj->name[0] = 0;
        }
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
    uint32_t bind_version = wmwl_protocol_bind_version(ICON_PROTO, version);
    if (bind_version == 0u) return;
    struct wl_resource *res = wl_resource_create(client, &xdg_toplevel_icon_manager_v1_interface,
                                                 bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &icon_manager_impl, NULL, NULL);
    int32_t sizes[2] = { 0, 0 };
    uint32_t count = wmwl_toplevel_icon_manager_sizes(sizes, 2u);
    for (uint32_t i = 0; i < count && i < 2u; i++) {
        xdg_toplevel_icon_manager_v1_send_icon_size(res, (int32_t)sizes[i]);
    }
    xdg_toplevel_icon_manager_v1_send_done(res);
}

/* --- host integration --- */

void toplevel_icon_register(WmwlHost *h) {
    memset(&g_icon, 0, sizeof g_icon);
    wl_list_init(&g_icon.entries);
    g_icon.host = h;
    g_icon.ready = 1;
    uint32_t version = wmwl_protocol_supported_version(ICON_PROTO);
    if (version == 0u) version = 1u;
    h->toplevel_icon_global = wl_global_create(h->display, &xdg_toplevel_icon_manager_v1_interface,
                                               (int)version, h, icon_manager_bind);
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
    int n = snap->buf_count;
    if (n > ICON_MAX_BUFS) n = ICON_MAX_BUFS;
    int32_t scales[ICON_MAX_BUFS];
    for (int i = 0; i < n; i++) scales[i] = snap->bufs[i].scale;
    int32_t pick = wmwl_toplevel_icon_pick_buffer(scales, (size_t)n);
    if (pick < 0 || pick >= n) return NULL;
    return &snap->bufs[pick];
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
