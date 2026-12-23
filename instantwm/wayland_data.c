/*
 * wayland_data.c - data device manager: clipboard, primary selection and drag-and-drop.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "ext-data-control-v1-server-protocol.h"
#include "wlr-data-control-unstable-v1-server-protocol.h"

/* ------------------------------------------------------------------------- */
/* Data device manager: clipboard, primary selection and drag-and-drop       */
/* ------------------------------------------------------------------------- */
/*
 * Two selections are served: the clipboard (wl_data_device_manager) and the
 * primary selection (wp_primary_selection_device_manager_v1). A selection has
 * one owner at a time: a client source (wl_data_source / primary source) or
 * the WM itself (wmwl_selection_write, used by the IPC layer). Offers are
 * server-created per receiving client; a receive request forwards the fd to
 * the owner (fd passing through the source's send event) or writes the WM's
 * stored bytes directly.
 *
 * Drag-and-drop is basic: the source, origin surface and a per-motion target
 * are tracked, enter/motion/drop/leave are delivered, and the source receives
 * dnd_drop_performed/dnd_finished (or cancelled). The drag icon surface is
 * accepted but not composited yet.
 */


typedef struct WmwlDataDevice {
    struct wl_resource *resource;
    struct wl_list link;
    struct wl_resource *drag_offer;
    int kind;   /* WM_DATA_* */
} WmwlDataDevice;

typedef struct WmwlDataOffer {
    struct wl_resource *resource;
    struct wl_list link;      /* host->offers */
    WmwlDataSource *source;   /* NULL when the WM owns the selection */
    int wm_owned;
    int primary;
    int dnd;
    int kind;                 /* WM_DATA_*: which offer interface this is */
} WmwlDataOffer;

/* Defined with the offer vtables below; used by the selection senders. */
static const struct wl_data_offer_interface data_offer_impl;
static const struct zwp_primary_selection_offer_v1_interface primary_offer_impl;

static void mime_add(WmwlDataSource *src, const char *mime) {
    if (mime == NULL) return;
    if (src->mime_count == src->mime_cap) {
        int cap = src->mime_cap == 0 ? 8 : src->mime_cap * 2;
        char **grown = realloc(src->mimes, sizeof *grown * (size_t)cap);
        if (grown == NULL) return;
        src->mimes = grown;
        src->mime_cap = cap;
    }
    char *dup = strdup(mime);
    if (dup == NULL) return;
    src->mimes[src->mime_count++] = dup;
}

static int mime_offered(WmwlDataSource *src, const char *mime) {
    if (src == NULL || mime == NULL) return 0;
    for (int i = 0; i < src->mime_count; i++) {
        if (strcmp(src->mimes[i], mime) == 0) return 1;
        /* Accept a parameterless request for a parameterised offer. */
        const char *semi = strchr(src->mimes[i], ';');
        if (semi != NULL && (size_t)(semi - src->mimes[i]) == strlen(mime)
            && strncmp(src->mimes[i], mime, (size_t)(semi - src->mimes[i])) == 0) return 1;
    }
    return 0;
}

/* Deliver a source event on whatever protocol the source was created from. */
static void source_send(WmwlDataSource *src, const char *mime, int fd) {
    if (src == NULL || src->resource == NULL) { close(fd); return; }
    switch (src->kind) {
    case WM_DATA_PRIMARY:
        zwp_primary_selection_source_v1_send_send(src->resource, mime, fd);
        break;
    case WM_DATA_EXT_CONTROL:
        ext_data_control_source_v1_send_send(src->resource, mime, fd);
        break;
    case WM_DATA_WLR_CONTROL:
        zwlr_data_control_source_v1_send_send(src->resource, mime, fd);
        break;
    default:
        wl_data_source_send_send(src->resource, mime, fd);
        break;
    }
}

static void source_cancelled(WmwlDataSource *src) {
    if (src == NULL || src->resource == NULL) return;
    switch (src->kind) {
    case WM_DATA_PRIMARY:
        zwp_primary_selection_source_v1_send_cancelled(src->resource);
        break;
    case WM_DATA_EXT_CONTROL:
        ext_data_control_source_v1_send_cancelled(src->resource);
        break;
    case WM_DATA_WLR_CONTROL:
        zwlr_data_control_source_v1_send_cancelled(src->resource);
        break;
    default:
        wl_data_source_send_cancelled(src->resource);
        break;
    }
}

static void data_offer_resource_destroy(struct wl_resource *res) {
    WmwlDataOffer *off = wl_resource_get_user_data(res);
    if (off == NULL) return;
    wl_list_remove(&off->link);
    free(off);
}

void data_source_cancelled(WmwlDataSource *src) {
    if (src == NULL || !src->alive) return;
    source_cancelled(src);
}

/* --- WM-owned selection --- */

void wm_selection_clear(WmwlHost *h) {
    free(h->wm_clip_mime);
    h->wm_clip_mime = NULL;
    free(h->wm_clip_data);
    h->wm_clip_data = NULL;
    h->wm_clip_len = 0;
    h->wm_clip_owned = 0;
}

/* --- selection broadcast --- */

static void offer_send_mime(WmwlDataOffer *off, const char *mime) {
    switch (off->kind) {
    case WM_DATA_PRIMARY: zwp_primary_selection_offer_v1_send_offer(off->resource, mime); break;
    case WM_DATA_EXT_CONTROL: ext_data_control_offer_v1_send_offer(off->resource, mime); break;
    case WM_DATA_WLR_CONTROL: zwlr_data_control_offer_v1_send_offer(off->resource, mime); break;
    default: wl_data_offer_send_offer(off->resource, mime); break;
    }
}

static void device_send_data_offer(WmwlDataDevice *dev, struct wl_resource *offer) {
    switch (dev->kind) {
    case WM_DATA_PRIMARY: zwp_primary_selection_device_v1_send_data_offer(dev->resource, offer); break;
    case WM_DATA_EXT_CONTROL: ext_data_control_device_v1_send_data_offer(dev->resource, offer); break;
    case WM_DATA_WLR_CONTROL: zwlr_data_control_device_v1_send_data_offer(dev->resource, offer); break;
    default: wl_data_device_send_data_offer(dev->resource, offer); break;
    }
}

static void device_send_selection(WmwlDataDevice *dev, struct wl_resource *offer) {
    switch (dev->kind) {
    case WM_DATA_PRIMARY: zwp_primary_selection_device_v1_send_selection(dev->resource, offer); break;
    case WM_DATA_EXT_CONTROL: ext_data_control_device_v1_send_selection(dev->resource, offer); break;
    case WM_DATA_WLR_CONTROL: zwlr_data_control_device_v1_send_selection(dev->resource, offer); break;
    default: wl_data_device_send_selection(dev->resource, offer); break;
    }
}

static void device_send_primary(WmwlDataDevice *dev, struct wl_resource *offer) {
    switch (dev->kind) {
    case WM_DATA_EXT_CONTROL: ext_data_control_device_v1_send_primary_selection(dev->resource, offer); break;
    case WM_DATA_WLR_CONTROL: zwlr_data_control_device_v1_send_primary_selection(dev->resource, offer); break;
    default: break; /* plain wl_data_device has no primary selection */
    }
}

static const struct wl_interface *offer_interface_of(int kind) {
    switch (kind) {
    case WM_DATA_PRIMARY: return &zwp_primary_selection_offer_v1_interface;
    case WM_DATA_EXT_CONTROL: return &ext_data_control_offer_v1_interface;
    case WM_DATA_WLR_CONTROL: return &zwlr_data_control_offer_v1_interface;
    default: return &wl_data_offer_interface;
    }
}

static void data_offer_events(WmwlHost *h, WmwlDataOffer *off, WmwlDataSource *src, int wm_owned) {
    if (src != NULL) {
        for (int i = 0; i < src->mime_count; i++) offer_send_mime(off, src->mimes[i]);
        if (off->kind == WM_DATA_WL && wl_resource_get_version(off->resource) >= 3) {
            wl_data_offer_send_source_actions(off->resource, src->actions);
        }
    } else if (wm_owned && h->wm_clip_mime != NULL) {
        offer_send_mime(off, h->wm_clip_mime);
    }
}

static void data_offer_impl_install(WmwlDataOffer *off);

static void clipboard_send_to(WmwlHost *h, WmwlDataDevice *dev) {
    if (h->selection_source == NULL && !h->wm_clip_owned) {
        device_send_selection(dev, NULL);
        return;
    }
    struct wl_client *cl = wl_resource_get_client(dev->resource);
    struct wl_resource *offer_res = wl_resource_create(cl, offer_interface_of(dev->kind),
                                                      wl_resource_get_version(dev->resource), 0);
    if (offer_res == NULL) { wl_client_post_no_memory(cl); return; }
    WmwlDataOffer *off = calloc(1, sizeof *off);
    if (off == NULL) { wl_resource_destroy(offer_res); wl_client_post_no_memory(cl); return; }
    off->resource = offer_res;
    off->source = h->selection_source;
    off->wm_owned = h->selection_source == NULL && h->wm_clip_owned;
    off->kind = dev->kind;
    wl_list_insert(&h->offers, &off->link);
    data_offer_impl_install(off);
    device_send_data_offer(dev, offer_res);
    data_offer_events(h, off, off->source, off->wm_owned);
    device_send_selection(dev, offer_res);
}

static void primary_send_to(WmwlHost *h, WmwlDataDevice *dev) {
    if (dev->kind == WM_DATA_WL) return; /* plain data devices never get primary */
    if (h->primary_source == NULL) {
        device_send_selection(dev, NULL);
        return;
    }
    struct wl_client *cl = wl_resource_get_client(dev->resource);
    struct wl_resource *offer_res = wl_resource_create(cl, offer_interface_of(dev->kind),
                                                      wl_resource_get_version(dev->resource), 0);
    if (offer_res == NULL) { wl_client_post_no_memory(cl); return; }
    WmwlDataOffer *off = calloc(1, sizeof *off);
    if (off == NULL) { wl_resource_destroy(offer_res); wl_client_post_no_memory(cl); return; }
    off->resource = offer_res;
    off->source = h->primary_source;
    off->primary = 1;
    off->kind = dev->kind;
    wl_list_insert(&h->offers, &off->link);
    data_offer_impl_install(off);
    if (dev->kind == WM_DATA_PRIMARY) {
        zwp_primary_selection_device_v1_send_data_offer(dev->resource, offer_res);
    }
    for (int i = 0; i < h->primary_source->mime_count; i++) offer_send_mime(off, h->primary_source->mimes[i]);
    device_send_primary(dev, offer_res);
}

void selection_broadcast(WmwlHost *h, int primary, struct wl_client *except) {
    if (primary) {
        WmwlDataDevice *dev;
        wl_list_for_each(dev, &h->primary_devices, link) {
            if (except != NULL && wl_resource_get_client(dev->resource) == except) continue;
            primary_send_to(h, dev);
        }
        wl_list_for_each(dev, &h->data_devices, link) {
            if (dev->kind < WM_DATA_EXT_CONTROL) continue;
            if (except != NULL && wl_resource_get_client(dev->resource) == except) continue;
            primary_send_to(h, dev);
        }
    } else {
        WmwlDataDevice *dev;
        wl_list_for_each(dev, &h->data_devices, link) {
            if (except != NULL && wl_resource_get_client(dev->resource) == except) continue;
            clipboard_send_to(h, dev);
        }
    }
}

static void selection_set(WmwlHost *h, int primary, WmwlDataSource *src) {
    /* The XWayland clipboard bridge mirrors the Wayland clipboard into X11
     * at the next safe point (outside protocol dispatch). */
    if (!primary) h->xwl.sel_push_wayland = 1;
    if (primary) {
        if (h->primary_source == src) return;
        WmwlDataSource *old = h->primary_source;
        h->primary_source = src;
        if (old != NULL && old != src) data_source_cancelled(old);
    } else {
        if (h->selection_source == src) return;
        WmwlDataSource *old = h->selection_source;
        h->selection_source = src;
        if (old != NULL && old != src) data_source_cancelled(old);
    }
}

/* --- wl_data_source --- */

static void data_source_offer(struct wl_client *client, struct wl_resource *res, const char *mime) {
    (void)client;
    mime_add(wl_resource_get_user_data(res), mime);
}
static void data_source_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static void data_source_set_actions(struct wl_client *client, struct wl_resource *res, uint32_t actions) {
    (void)client;
    WmwlDataSource *src = wl_resource_get_user_data(res);
    if (src != NULL) src->actions = actions;
}
static const struct wl_data_source_interface data_source_impl = {
    .offer = data_source_offer,
    .destroy = data_source_destroy_req,
    .set_actions = data_source_set_actions,
};

static void data_source_resource_destroy(struct wl_resource *res) {
    WmwlDataSource *src = wl_resource_get_user_data(res);
    if (src == NULL) return;
    src->alive = 0;
    src->resource = NULL;
    wl_list_remove(&src->link);
    /* Offers referencing it become inert. */
    WmwlDataOffer *off;
    wl_list_for_each(off, &g_host.offers, link) {
        if (off->source == src) off->source = NULL;
    }
    if (g_host.open && g_host.display != NULL) {
        if (g_host.selection_source == src) {
            g_host.selection_source = NULL;
            if (!g_host.wm_clip_owned) selection_broadcast(&g_host, 0, NULL);
        }
        if (g_host.primary_source == src) {
            g_host.primary_source = NULL;
            selection_broadcast(&g_host, 1, NULL);
        }
        if (g_host.drag_source == src) g_host.drag_source = NULL;
    } else {
        if (g_host.selection_source == src) g_host.selection_source = NULL;
        if (g_host.primary_source == src) g_host.primary_source = NULL;
        if (g_host.drag_source == src) g_host.drag_source = NULL;
    }
    if (src->kind == WM_DATA_WL) g_host.xwl.sel_push_wayland = 1;
    for (int i = 0; i < src->mime_count; i++) free(src->mimes[i]);
    free(src->mimes);
    free(src);
}

/* --- wl_data_device --- */

static void data_device_start_drag(struct wl_client *client, struct wl_resource *res,
                                  struct wl_resource *source, struct wl_resource *origin,
                                  struct wl_resource *icon, uint32_t serial) {
    (void)client; (void)res; (void)icon;
    WmwlHost *h = &g_host;
    if (h->drag_active) return;
    WmwlSurface *origin_s = origin != NULL ? wl_resource_get_user_data(origin) : NULL;
    WmwlDataSource *src = source != NULL ? wl_resource_get_user_data(source) : NULL;
    h->drag_active = 1;
    h->drag_source = src;
    h->drag_origin = origin_s;
    h->drag_focus = NULL;
    h->drag_serial = serial;
    NESTED_DEBUG("drag start serial=%u source=%p\n", serial, (void *)src);
}

/* Shared by wl_data_device and the data-control devices. */
static void selection_client_set(WmwlHost *h, struct wl_resource *source, struct wl_client *except) {
    WmwlDataSource *src = source != NULL ? wl_resource_get_user_data(source) : NULL;
    if (src == NULL) {
        if (h->selection_source != NULL) {
            WmwlDataSource *old = h->selection_source;
            h->selection_source = NULL;
            data_source_cancelled(old);
        }
        wm_selection_clear(h);
        selection_broadcast(h, 0, NULL);
        return;
    }
    wm_selection_clear(h);
    selection_set(h, 0, src);
    selection_broadcast(h, 0, except);
}

static void selection_client_set_primary(WmwlHost *h, struct wl_resource *source) {
    WmwlDataSource *src = source != NULL ? wl_resource_get_user_data(source) : NULL;
    if (src == NULL) {
        if (h->primary_source != NULL) {
            WmwlDataSource *old = h->primary_source;
            h->primary_source = NULL;
            data_source_cancelled(old);
        }
        selection_broadcast(h, 1, NULL);
        return;
    }
    selection_set(h, 1, src);
    selection_broadcast(h, 1, NULL);
}

static void data_device_set_selection(struct wl_client *client, struct wl_resource *res,
                                     struct wl_resource *source, uint32_t serial) {
    (void)res; (void)serial;
    selection_client_set(&g_host, source, client);
}

static void data_device_release_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

/* --- drag-and-drop delivery --- */

static WmwlDataDevice *device_for_client(WmwlHost *h, struct wl_client *cl) {
    if (cl == NULL) return NULL;
    WmwlDataDevice *dev;
    wl_list_for_each(dev, &h->data_devices, link) {
        if (wl_resource_get_client(dev->resource) == cl) return dev;
    }
    return NULL;
}

static void drag_offer_create(WmwlHost *h, WmwlDataDevice *dev) {
    struct wl_client *cl = wl_resource_get_client(dev->resource);
    struct wl_resource *offer_res = wl_resource_create(cl, &wl_data_offer_interface,
                                                      wl_resource_get_version(dev->resource), 0);
    if (offer_res == NULL) { wl_client_post_no_memory(cl); return; }
    WmwlDataOffer *off = calloc(1, sizeof *off);
    if (off == NULL) { wl_resource_destroy(offer_res); wl_client_post_no_memory(cl); return; }
    off->resource = offer_res;
    off->source = h->drag_source;
    off->dnd = 1;
    wl_list_insert(&h->offers, &off->link);
    wl_resource_set_implementation(offer_res, &data_offer_impl, off, data_offer_resource_destroy);
    wl_data_device_send_data_offer(dev->resource, offer_res);
    if (h->drag_source != NULL) {
        for (int i = 0; i < h->drag_source->mime_count; i++) wl_data_offer_send_offer(offer_res, h->drag_source->mimes[i]);
        if (wl_resource_get_version(offer_res) >= 3) {
            wl_data_offer_send_source_actions(offer_res, h->drag_source->actions);
        }
    }
    dev->drag_offer = offer_res;
}

void drag_motion(WmwlHost *h) {
    WmwlSurface *under = surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
    if (under == h->drag_focus) {
        if (under != NULL) {
            WmwlDataDevice *dev = device_for_client(h, surface_client(under));
            if (dev != NULL && dev->drag_offer != NULL) {
                wl_data_device_send_motion(dev->resource, now_ms(),
                                           wl_fixed_from_double(h->pointer_x - under->sx),
                                           wl_fixed_from_double(h->pointer_y - under->sy));
            }
        }
        return;
    }
    if (h->drag_focus != NULL) {
        WmwlDataDevice *old = device_for_client(h, surface_client(h->drag_focus));
        if (old != NULL) {
            wl_data_device_send_leave(old->resource);
            if (old->drag_offer != NULL) { wl_resource_destroy(old->drag_offer); old->drag_offer = NULL; }
        }
    }
    h->drag_focus = under;
    if (under == NULL) return;
    WmwlDataDevice *dev = device_for_client(h, surface_client(under));
    if (dev == NULL) return;
    drag_offer_create(h, dev);
    uint32_t serial = wl_display_next_serial(h->display);
    wl_data_device_send_enter(dev->resource, serial, under->resource,
                              wl_fixed_from_double(h->pointer_x - under->sx),
                              wl_fixed_from_double(h->pointer_y - under->sy),
                              dev->drag_offer);
    if (h->drag_source != NULL && h->drag_source->mime_count > 0 && h->drag_source->resource != NULL) {
        wl_data_source_send_target(h->drag_source->resource, h->drag_source->mimes[0]);
    }
}

void drag_drop(WmwlHost *h) {
    WmwlDataDevice *dev = h->drag_focus != NULL
        ? device_for_client(h, surface_client(h->drag_focus)) : NULL;
    if (dev != NULL) wl_data_device_send_drop(dev->resource);
    if (h->drag_source != NULL && h->drag_source->resource != NULL) {
        if (dev != NULL) {
            wl_data_source_send_dnd_drop_performed(h->drag_source->resource);
            /* The target's finish is asynchronous; complete right away (the
             * WM does not observe drop completion yet). */
            wl_data_source_send_dnd_finished(h->drag_source->resource);
        } else {
            wl_data_source_send_cancelled(h->drag_source->resource);
        }
    }
    if (dev != NULL) {
        wl_data_device_send_leave(dev->resource);
        if (dev->drag_offer != NULL) { wl_resource_destroy(dev->drag_offer); dev->drag_offer = NULL; }
    }
    h->drag_active = 0;
    h->drag_source = NULL;
    h->drag_focus = NULL;
}
static const struct wl_data_device_interface data_device_impl = {
    .start_drag = data_device_start_drag,
    .set_selection = data_device_set_selection,
    .release = data_device_release_req,
};

static void data_device_resource_destroy(struct wl_resource *res) {
    WmwlDataDevice *dev = wl_resource_get_user_data(res);
    if (dev == NULL) return;
    wl_list_remove(&dev->link);
    free(dev);
}

/* --- wl_data_offer --- */

static void data_offer_accept(struct wl_client *client, struct wl_resource *res, uint32_t serial, const char *mime) {
    (void)client; (void)serial; (void)mime;
    (void)res;
}

static int write_all(int fd, const uint8_t *data, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, data + done, len - done);
        if (n <= 0) return 0;
        done += (size_t)n;
    }
    return 1;
}

static void data_offer_receive(struct wl_client *client, struct wl_resource *res, const char *mime, int32_t fd) {
    (void)client;
    WmwlDataOffer *off = wl_resource_get_user_data(res);
    WmwlHost *h = &g_host;
    if (off == NULL || fd < 0) { if (fd >= 0) close(fd); return; }
    if (off->wm_owned) {
        if (h->wm_clip_owned && h->wm_clip_mime != NULL && mime != NULL
            && strcmp(h->wm_clip_mime, mime) == 0 && h->wm_clip_data != NULL) {
            write_all(fd, h->wm_clip_data, h->wm_clip_len);
        }
        close(fd);
        return;
    }
    if (off->source != NULL && off->source->alive && off->source->resource != NULL) {
        if (!mime_offered(off->source, mime)) { close(fd); return; }
        source_send(off->source, mime, fd);
    }
    close(fd);
}

static void data_offer_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static void data_offer_finish(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
}
static void data_offer_set_actions(struct wl_client *client, struct wl_resource *res,
                                  uint32_t actions, uint32_t preferred) {
    (void)client;
    WmwlDataOffer *off = wl_resource_get_user_data(res);
    if (off == NULL) return;
    if (off->source != NULL) off->source->preferred = preferred;
    (void)actions;
}

static const struct wl_data_offer_interface data_offer_impl = {
    .accept = data_offer_accept,
    .receive = data_offer_receive,
    .destroy = data_offer_destroy_req,
    .finish = data_offer_finish,
    .set_actions = data_offer_set_actions,
};

/* --- wl_data_device_manager --- */

static void data_device_manager_create_data_source(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &wl_data_source_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlDataSource *src = calloc(1, sizeof *src);
    if (src == NULL) {
        wl_resource_destroy(r);
        wl_client_post_no_memory(client);
        return;
    }
    src->resource = r;
    src->alive = 1;
    wl_list_insert(&g_host.data_sources, &src->link);
    wl_resource_set_implementation(r, &data_source_impl, src, data_source_resource_destroy);
}

static void data_device_manager_get_data_device(struct wl_client *client, struct wl_resource *res, uint32_t id, struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &wl_data_device_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlDataDevice *dev = calloc(1, sizeof *dev);
    if (dev == NULL) {
        wl_resource_destroy(r);
        wl_client_post_no_memory(client);
        return;
    }
    dev->resource = r;
    wl_list_insert(&g_host.data_devices, &dev->link);
    wl_resource_set_implementation(r, &data_device_impl, dev, data_device_resource_destroy);
    clipboard_send_to(&g_host, dev);
}

static const struct wl_data_device_manager_interface data_device_manager_impl = {
    .create_data_source = data_device_manager_create_data_source,
    .get_data_device = data_device_manager_get_data_device,
};

void data_device_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wl_data_device_manager_interface, version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &data_device_manager_impl, NULL, NULL);
}

/* --- primary selection --- */

static void primary_source_offer(struct wl_client *client, struct wl_resource *res, const char *mime) {
    (void)client;
    mime_add(wl_resource_get_user_data(res), mime);
}
static void primary_source_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static const struct zwp_primary_selection_source_v1_interface primary_source_impl = {
    .offer = primary_source_offer,
    .destroy = primary_source_destroy_req,
};

static void primary_device_set_selection(struct wl_client *client, struct wl_resource *res,
                                         struct wl_resource *source, uint32_t serial) {
    (void)res; (void)serial;
    WmwlHost *h = &g_host;
    WmwlDataSource *src = source != NULL ? wl_resource_get_user_data(source) : NULL;
    if (src == NULL) {
        if (h->primary_source != NULL) {
            WmwlDataSource *old = h->primary_source;
            h->primary_source = NULL;
            data_source_cancelled(old);
        }
        selection_broadcast(h, 1, NULL);
        return;
    }
    selection_set(h, 1, src);
    selection_broadcast(h, 1, client);
}

static void primary_device_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static const struct zwp_primary_selection_device_v1_interface primary_device_impl = {
    .set_selection = primary_device_set_selection,
    .destroy = primary_device_destroy_req,
};

static void primary_offer_receive(struct wl_client *client, struct wl_resource *res, const char *mime, int32_t fd) {
    (void)client;
    WmwlDataOffer *off = wl_resource_get_user_data(res);
    if (off == NULL || fd < 0) { if (fd >= 0) close(fd); return; }
    if (off->source != NULL && off->source->resource != NULL) {
        source_send(off->source, mime, fd);
    }
    close(fd);
}
static void primary_offer_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}
static const struct zwp_primary_selection_offer_v1_interface primary_offer_impl = {
    .receive = primary_offer_receive,
    .destroy = primary_offer_destroy_req,
};

static void primary_manager_create_source(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &zwp_primary_selection_source_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlDataSource *src = calloc(1, sizeof *src);
    if (src == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    src->resource = r;
    src->alive = 1;
    src->primary = 1;
    src->kind = WM_DATA_PRIMARY;
    wl_list_insert(&g_host.primary_sources, &src->link);
    wl_resource_set_implementation(r, &primary_source_impl, src, data_source_resource_destroy);
}

static void primary_manager_get_device(struct wl_client *client, struct wl_resource *res, uint32_t id, struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &zwp_primary_selection_device_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlDataDevice *dev = calloc(1, sizeof *dev);
    if (dev == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    dev->resource = r;
    wl_list_insert(&g_host.primary_devices, &dev->link);
    wl_resource_set_implementation(r, &primary_device_impl, dev, data_device_resource_destroy);
    primary_send_to(&g_host, dev);
}

static void primary_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwp_primary_selection_device_manager_v1_interface primary_manager_impl = {
    .create_source = primary_manager_create_source,
    .get_device = primary_manager_get_device,
    .destroy = primary_manager_destroy_req,
};

void primary_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwp_primary_selection_device_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &primary_manager_impl, NULL, NULL);
}
/* Defined with the drag-and-drop machinery below. */
void drag_motion(WmwlHost *h);
void drag_drop(WmwlHost *h);

/* Defined with the WM-owned selection machinery above; used by the bridge. */
int32_t selection_transfer(WmwlHost *h, WmwlDataSource *src, const char *mime,
                                 uint8_t *out, size_t cap);


/* --- selection, compositor state and capture --- */

uint32_t wmwl_selection_owner(uint64_t handle, int32_t primary) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    if (primary) return h->primary_source != NULL ? 1u : 0u;
    if (h->selection_source != NULL) return 1u;
    if (h->wm_clip_owned) return 2u;
    return 0u;
}

int32_t wmwl_selection_mimes(uint64_t handle, int32_t primary, uint8_t *out, size_t cap) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || cap == 0) return 0;
    size_t n = 0;
    WmwlDataSource *src = primary ? h->primary_source : h->selection_source;
    if (src != NULL) {
        for (int i = 0; i < src->mime_count; i++) {
            size_t l = strlen(src->mimes[i]);
            if (n + l + 1 > cap) break;
            memcpy(out + n, src->mimes[i], l);
            n += l;
            out[n++] = 0;
        }
    } else if (!primary && h->wm_clip_owned && h->wm_clip_mime != NULL) {
        size_t l = strlen(h->wm_clip_mime);
        if (l + 1 <= cap) { memcpy(out, h->wm_clip_mime, l); out[l] = 0; n = l + 1; }
    }
    return (int32_t)n;
}

/* Ask a client source for `mime` over a pipe and collect the answer. The
 * server keeps dispatching while it waits: the source client has to run to
 * write the data. Bounded so a stuck client cannot hang the WM. */
int32_t selection_transfer(WmwlHost *h, WmwlDataSource *src, const char *mime,
                                  uint8_t *out, size_t cap) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return -1;
    source_send(src, mime, fds[1]);
    close(fds[1]);
    wl_display_flush_clients(h->display);
    size_t got = 0;
    uint64_t deadline = (uint64_t)now_ms() + 2000u;
    while (got < cap) {
        uint64_t now = (uint64_t)now_ms();
        if (now >= deadline) break;
        struct pollfd pfds[2];
        pfds[0].fd = fds[0];
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = wl_event_loop_get_fd(h->loop);
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int pr = poll(pfds, 2, (int)(deadline - now));
        if (pr <= 0) break;
        if (pfds[1].revents & POLLIN) wl_event_loop_dispatch(h->loop, 0);
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(fds[0], out + got, cap - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
    }
    close(fds[0]);
    return (int32_t)got;
}

int32_t wmwl_selection_read(uint64_t handle, int32_t primary, const uint8_t *mime, size_t mime_len,
                           uint8_t *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || mime == NULL || out == NULL || out_len == 0) return -1;
    char mbuf[256];
    const char *m = cstr_arg(mime, mime_len, mbuf, sizeof mbuf);
    if (m == NULL) return -1;
    WmwlDataSource *src = primary ? h->primary_source : h->selection_source;
    if (src != NULL && src->alive && src->resource != NULL) {
        return selection_transfer(h, src, m, out, out_len);
    }
    if (!primary && h->wm_clip_owned && h->wm_clip_data != NULL && h->wm_clip_mime != NULL
        && strcmp(h->wm_clip_mime, m) == 0) {
        size_t n = h->wm_clip_len < out_len ? h->wm_clip_len : out_len;
        memcpy(out, h->wm_clip_data, n);
        return (int32_t)n;
    }
    return -1;
}

int32_t wmwl_selection_write(uint64_t handle, int32_t primary, const uint8_t *mime, size_t mime_len,
                            const uint8_t *data, size_t data_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || mime == NULL || mime_len == 0) return 0;
    if (primary) return 0; /* the WM owns the clipboard; primary stays client-owned (TODO) */
    char mbuf[256];
    const char *m = cstr_arg(mime, mime_len, mbuf, sizeof mbuf);
    if (m == NULL) return 0;
    wm_selection_clear(h);
    h->wm_clip_mime = strdup(m);
    if (data != NULL && data_len > 0) {
        h->wm_clip_data = malloc(data_len);
        if (h->wm_clip_data == NULL) { wm_selection_clear(h); return 0; }
        memcpy(h->wm_clip_data, data, data_len);
        h->wm_clip_len = data_len;
    }
    h->wm_clip_owned = 1;
    if (h->selection_source != NULL) {
        WmwlDataSource *old = h->selection_source;
        h->selection_source = NULL;
        data_source_cancelled(old);
    }
    selection_broadcast(h, 0, NULL);
    return 1;
}



/* ------------------------------------------------------------------------- */
/* Privileged data control (ext-data-control-v1, wlr-data-control-v1)        */
/* ------------------------------------------------------------------------- */
/*
 * Both protocols mirror the wl_data_device flow without a focus restriction:
 * a clipboard manager or panel binds the manager, gets a device for a seat
 * and receives the current selection immediately. Sources are owned by the
 * same selection state as plain clients, so all protocols interoperate: a
 * wl_data_source can serve a wlr data-control offer and vice versa.
 */

static void dc_offer_receive(struct wl_client *client, struct wl_resource *res,
                             const char *mime, int32_t fd) {
    data_offer_receive(client, res, mime, fd);
}

static void dc_offer_destroy(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct ext_data_control_offer_v1_interface ext_dc_offer_impl = {
    .receive = dc_offer_receive,
    .destroy = dc_offer_destroy,
};

static const struct zwlr_data_control_offer_v1_interface wlr_dc_offer_impl = {
    .receive = dc_offer_receive,
    .destroy = dc_offer_destroy,
};

/* Install the request vtable matching the offer's protocol. */
static void data_offer_impl_install(WmwlDataOffer *off) {
    switch (off->kind) {
    case WM_DATA_PRIMARY:
        wl_resource_set_implementation(off->resource, &primary_offer_impl, off, data_offer_resource_destroy);
        break;
    case WM_DATA_EXT_CONTROL:
        wl_resource_set_implementation(off->resource, &ext_dc_offer_impl, off, data_offer_resource_destroy);
        break;
    case WM_DATA_WLR_CONTROL:
        wl_resource_set_implementation(off->resource, &wlr_dc_offer_impl, off, data_offer_resource_destroy);
        break;
    default:
        wl_resource_set_implementation(off->resource, &data_offer_impl, off, data_offer_resource_destroy);
        break;
    }
}

static void dc_source_offer(struct wl_client *client, struct wl_resource *res, const char *mime) {
    (void)client;
    mime_add(wl_resource_get_user_data(res), mime);
}

static void dc_source_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct ext_data_control_source_v1_interface ext_dc_source_impl = {
    .offer = dc_source_offer,
    .destroy = dc_source_destroy_req,
};

static const struct zwlr_data_control_source_v1_interface wlr_dc_source_impl = {
    .offer = dc_source_offer,
    .destroy = dc_source_destroy_req,
};

static void dc_device_set_selection(struct wl_client *client, struct wl_resource *res,
                                    struct wl_resource *source) {
    (void)client; (void)res;
    selection_client_set(&g_host, source, NULL);
}

static void dc_device_set_primary(struct wl_client *client, struct wl_resource *res,
                                  struct wl_resource *source) {
    (void)client; (void)res;
    selection_client_set_primary(&g_host, source);
}

static void dc_device_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct ext_data_control_device_v1_interface ext_dc_device_impl = {
    .set_selection = dc_device_set_selection,
    .set_primary_selection = dc_device_set_primary,
    .destroy = dc_device_destroy_req,
};

static const struct zwlr_data_control_device_v1_interface wlr_dc_device_impl = {
    .set_selection = dc_device_set_selection,
    .set_primary_selection = dc_device_set_primary,
    .destroy = dc_device_destroy_req,
};

static void dc_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void ext_dc_manager_create_source(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &ext_data_control_source_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlDataSource *src = calloc(1, sizeof *src);
    if (src == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    src->resource = r;
    src->alive = 1;
    src->kind = WM_DATA_EXT_CONTROL;
    wl_list_insert(&g_host.data_sources, &src->link);
    wl_resource_set_implementation(r, &ext_dc_source_impl, src, data_source_resource_destroy);
    (void)res;
}

static void wlr_dc_manager_create_source(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &zwlr_data_control_source_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlDataSource *src = calloc(1, sizeof *src);
    if (src == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    src->resource = r;
    src->alive = 1;
    src->kind = WM_DATA_WLR_CONTROL;
    wl_list_insert(&g_host.data_sources, &src->link);
    wl_resource_set_implementation(r, &wlr_dc_source_impl, src, data_source_resource_destroy);
    (void)res;
}

static void ext_dc_manager_get_device(struct wl_client *client, struct wl_resource *res, uint32_t id,
                                      struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &ext_data_control_device_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlDataDevice *dev = calloc(1, sizeof *dev);
    if (dev == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    dev->resource = r;
    dev->kind = WM_DATA_EXT_CONTROL;
    wl_list_insert(&g_host.data_devices, &dev->link);
    wl_resource_set_implementation(r, &ext_dc_device_impl, dev, data_device_resource_destroy);
    clipboard_send_to(&g_host, dev);
    primary_send_to(&g_host, dev);
    (void)res;
}

static void wlr_dc_manager_get_device(struct wl_client *client, struct wl_resource *res, uint32_t id,
                                      struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &zwlr_data_control_device_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlDataDevice *dev = calloc(1, sizeof *dev);
    if (dev == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    dev->resource = r;
    dev->kind = WM_DATA_WLR_CONTROL;
    wl_list_insert(&g_host.data_devices, &dev->link);
    wl_resource_set_implementation(r, &wlr_dc_device_impl, dev, data_device_resource_destroy);
    clipboard_send_to(&g_host, dev);
    primary_send_to(&g_host, dev);
}

static const struct ext_data_control_manager_v1_interface ext_dc_manager_impl = {
    .create_data_source = ext_dc_manager_create_source,
    .get_data_device = ext_dc_manager_get_device,
    .destroy = dc_manager_destroy_req,
};

static const struct zwlr_data_control_manager_v1_interface wlr_dc_manager_impl = {
    .create_data_source = wlr_dc_manager_create_source,
    .get_data_device = wlr_dc_manager_get_device,
    .destroy = dc_manager_destroy_req,
};

static void ext_dc_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &ext_data_control_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &ext_dc_manager_impl, data, NULL);
}

static void wlr_dc_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *res = wl_resource_create(client, &zwlr_data_control_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &wlr_dc_manager_impl, data, NULL);
}

void data_control_register(WmwlHost *h) {
    wl_global_create(h->display, &ext_data_control_manager_v1_interface, 1, h, ext_dc_bind);
    wl_global_create(h->display, &zwlr_data_control_manager_v1_interface, 2, h, wlr_dc_bind);
}
