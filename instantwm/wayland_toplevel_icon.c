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
 * The applied icon (name, dimensions, RGBA pixels) is exposed to the WM/bar
 * through wmwl_toplevel_icon_name/size/pixels in wayland_protocols_extra.h;
 * an applied change queues WM_EVENT_PROPERTY_NOTIFY with mode WM_PROP_ID_ICON.
 */

#define _GNU_SOURCE
#include "wayland_protocols_extra.h"

#include "xdg-toplevel-icon-v1-server-protocol.h"

#define ICON_MAX_BUFS 8
#define ICON_NAME_MAX 128
#define ICON_MAX_DIM 512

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
    b->buf_res = NULL;
    if (b->owner != NULL && b->owner->resource != NULL) {
        wl_resource_post_error(b->owner->resource, XDG_TOPLEVEL_ICON_V1_ERROR_NO_BUFFER,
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

static void icon_obj_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void icon_obj_resource_destroy(struct wl_resource *res) {
    IconObj *obj = wl_resource_get_user_data(res);
    if (obj != NULL) obj->resource = NULL;
    icon_obj_free(obj);
}

static void icon_obj_set_name(struct wl_client *client, struct wl_resource *res, const char *name) {
    (void)client;
    IconObj *obj = wl_resource_get_user_data(res);
    if (obj == NULL) return;
    if (obj->assigned) {
        wl_resource_post_error(res, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                               "icon already assigned to a toplevel");
        return;
    }
    obj->has_name = name != NULL && name[0] != 0;
    snprintf(obj->name, sizeof obj->name, "%s", obj->has_name ? name : "");
}

static void icon_obj_add_buffer(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *buffer, int32_t scale) {
    IconObj *obj = wl_resource_get_user_data(res);
    if (obj == NULL) return;
    if (obj->assigned) {
        wl_resource_post_error(res, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                               "icon already assigned to a toplevel");
        return;
    }
    WmwlBuffer *b = buffer != NULL ? wl_resource_get_user_data(buffer) : NULL;
    if (b == NULL || b->kind != WM_BUF_SHM || b->pool == NULL || b->pool->data == NULL
        || b->w <= 0 || b->w != b->h || b->w > ICON_MAX_DIM || scale < 1
        || (b->format != WL_SHM_FORMAT_ARGB8888 && b->format != WL_SHM_FORMAT_XRGB8888)
        || !shm_buffer_fits(b->pool->size, b->offset, b->stride, b->h)) {
        wl_resource_post_error(res, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                               "icon buffer must be a square wl_shm buffer");
        return;
    }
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
    int slot = -1;
    for (int i = 0; i < obj->buf_count; i++) {
        if (obj->bufs[i].w == b->w && obj->bufs[i].h == b->h && obj->bufs[i].scale == scale) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        if (obj->buf_count >= ICON_MAX_BUFS) {
            free(rgba);
            wl_client_post_no_memory(client);
            return;
        }
        slot = obj->buf_count++;
    } else {
        icon_obj_remove_listener(&obj->bufs[slot]);
        free(obj->bufs[slot].rgba);
    }
    IconObjBuf *dst = &obj->bufs[slot];
    memset(dst, 0, sizeof *dst);
    dst->w = b->w;
    dst->h = b->h;
    dst->scale = scale;
    dst->rgba = rgba;
    dst->owner = obj;
    dst->buf_res = buffer;
    dst->listener.notify = icon_buffer_destroyed;
    wl_resource_add_destroy_listener(buffer, &dst->listener);
}

static const struct xdg_toplevel_icon_v1_interface icon_obj_impl = {
    .destroy = icon_obj_destroy_req,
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

static void icon_surface_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    SurfaceIcon *e = wl_container_of(listener, e, surface_destroy);
    e->surface_res = NULL;
    wl_list_remove(&e->link);
    snap_free(&e->pending);
    snap_free(&e->applied);
    free(e);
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

static void icon_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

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
    if (obj == NULL || (!obj->has_name && obj->buf_count == 0)) {
        snap_free(&e->pending);
        e->pending_clear = 1;
    } else {
        if (!snap_copy_obj(&e->pending, obj)) {
            snap_free(&e->pending);
            e->pending_clear = 1;
            wl_client_post_no_memory(client);
            return;
        }
        e->pending_clear = 0;
    }
    e->has_pending = 1;
    e->baseline_gen = s->commit_gen;
}

static const struct xdg_toplevel_icon_manager_v1_interface icon_manager_impl = {
    .destroy = icon_manager_destroy_req,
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
        if (!e->has_pending || s->commit_gen == e->baseline_gen) continue;
        if (e->pending_clear) {
            snap_free(&e->applied);
        } else {
            snap_move(&e->applied, &e->pending);
        }
        e->has_pending = 0;
        e->pending_clear = 0;
        WmwlEvent ev = event_new(WM_EVENT_PROPERTY_NOTIFY, s->id);
        ev.mode = WM_PROP_ID_ICON;
        push_event(h, ev);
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
        snap_free(&e->pending);
        snap_free(&e->applied);
        free(e);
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
