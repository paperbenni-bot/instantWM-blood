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
#include "ext-data-control-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"

/* Blood owns policy from the first request, including before hook setup. */
extern uint64_t wmwl_selection_owner_step(uint32_t, uint32_t, uint32_t);
extern uint32_t wmwl_selection_device_receives(uint32_t, uint32_t);
extern int32_t wmwl_selection_mime_match(const uint8_t *, size_t, const uint8_t *, size_t);
extern uint64_t wmwl_dnd_focus_step(uint32_t, uint32_t);
extern uint32_t wmwl_dnd_drop_step(uint32_t, uint32_t);
extern uint64_t wmwl_selection_step(uint32_t owner, uint32_t event);
/* Data-device policy transitions (backend/data_device.blood). */
extern uint32_t wmwl_data_selection_owner_code(uint32_t, uint32_t, uint32_t);
extern uint32_t wmwl_data_selection_set_step(uint32_t, uint32_t, uint32_t, uint32_t);
extern uint32_t wmwl_data_selection_set_excludes(uint32_t, uint32_t);
extern uint64_t wmwl_data_wm_write_step(uint32_t, uint32_t);
extern uint32_t wmwl_data_source_destroy_step(uint32_t, uint32_t, uint32_t,
                                              uint32_t, uint32_t, uint32_t);
extern uint32_t wmwl_data_selection_device_step(uint32_t, uint32_t, uint32_t,
                                                uint32_t, uint32_t, uint32_t,
                                                uint32_t, uint32_t, uint32_t);
extern uint32_t wmwl_data_selection_broadcast_lists(uint32_t);
extern uint32_t wmwl_data_focus_revoke(uint32_t, uint32_t, uint32_t);
extern uint32_t wmwl_data_selection_read_step(uint32_t, uint32_t, uint32_t,
                                              uint32_t, uint32_t, uint32_t);
extern uint32_t wmwl_data_device_bind_plan(uint32_t);
extern uint32_t wmwl_data_device_bind_drag_reenter(uint32_t, uint32_t,
                                                   uint32_t, uint32_t);
extern uint32_t wmwl_data_device_destroy_clears_drag(uint32_t, uint32_t);
extern uint64_t wmwl_data_offer_event(uint32_t, uint32_t);
extern uint32_t wmwl_data_offer_destroy_cancels(uint32_t, uint32_t,
                                                uint32_t, uint32_t);
extern uint32_t wmwl_data_offer_accept_step(uint32_t, uint32_t, uint32_t,
                                            uint32_t, uint32_t);
extern uint64_t wmwl_data_offer_finish_step(uint32_t, uint32_t, uint32_t,
                                            uint32_t, uint32_t, uint32_t);
extern uint64_t wmwl_data_offer_set_actions_step(uint32_t, uint32_t, uint32_t,
                                                  uint32_t, uint32_t, uint32_t,
                                                  uint32_t);
extern uint32_t wmwl_data_offer_receive_step(uint32_t, uint32_t, uint32_t,
                                             uint32_t, uint32_t, uint32_t,
                                             uint32_t);
extern uint32_t wmwl_data_primary_offer_receive_step(uint32_t, uint32_t);
extern uint32_t wmwl_data_drag_start_step(uint32_t);
extern uint32_t wmwl_data_offer_source_actions(uint32_t, uint32_t);
extern uint64_t wmwl_data_drag_offer_end_step(uint32_t, uint32_t, uint32_t);
extern uint64_t wmwl_data_drag_motion_step(uint32_t, uint32_t, uint32_t,
                                            uint32_t, uint32_t);
extern uint32_t wmwl_data_drop_step(uint32_t, uint32_t, uint32_t, uint32_t,
                                    uint32_t, uint32_t);
extern uint32_t wmwl_data_source_events_step(uint32_t, uint32_t, uint32_t,
                                             uint32_t);

/* Wire constants mirroring backend/data_device.blood. */
#define DATA_OFFER_PHASE_SELECTION 0u
#define DATA_OFFER_PHASE_HOVER 1u
#define DATA_OFFER_PHASE_DROPPED 2u
#define DATA_OFFER_PHASE_INERT 3u
#define DATA_SRC_ACT_INERT_OFFERS 1u
#define DATA_SRC_ACT_CLEAR_SELECTION 2u
#define DATA_SRC_ACT_BROADCAST_CLIPBOARD 4u
#define DATA_SRC_ACT_NOTIFY_XWL_CLEARED 8u
#define DATA_SRC_ACT_CLEAR_PRIMARY 16u
#define DATA_SRC_ACT_BROADCAST_PRIMARY 32u
#define DATA_SRC_ACT_DRAG_END 64u
#define DATA_SRC_ACT_TOPLEVEL_DRAG_GONE 128u
#define DATA_SRC_ACT_PUSH_XWL 256u
#define DATA_DELIVERY_UPDATE_FOCUS 1u
#define DATA_DELIVERY_NULL 2u
#define DATA_DELIVERY_OFFER_CLIENT 4u
#define DATA_DELIVERY_OFFER_WM 8u
#define DATA_LIST_DATA_DEVICES 1u
#define DATA_LIST_PRIMARY_DEVICES 2u
#define DATA_READ_SOURCE 1u
#define DATA_READ_WM 2u
#define DATA_BIND_CLIPBOARD 1u
#define DATA_BIND_PRIMARY 2u
#define DATA_ACCEPT_SEND_TARGET 1u
#define DATA_ACCEPT_ACCEPTED 2u
#define DATA_FINISH_STALE 1u
#define DATA_FINISH_INVALID 2u
#define DATA_FINISH_APPLY 4u
#define DATA_FINISH_SEND_FINISHED 8u
#define DATA_FINISH_CLEAR_SOURCE 16u
#define DATA_ACTIONS_ERR_MASK 1u
#define DATA_ACTIONS_ERR_ACTION 2u
#define DATA_ACTIONS_APPLY 4u
#define DATA_ACTIONS_SEND_SOURCE 8u
#define DATA_RECEIVE_WM 1u
#define DATA_RECEIVE_SOURCE 2u
#define DATA_DRAG_ACT_MOTION 1u
#define DATA_DRAG_ACT_SEND_MOTION 2u
#define DATA_DRAG_ACT_END_OFFERS 4u
#define DATA_DRAG_ACT_SEND_LEAVE 8u
#define DATA_DRAG_ACT_UPDATE_FOCUS 16u
#define DATA_DRAG_ACT_CREATE_OFFER 32u
#define DATA_DRAG_ACT_SEND_ENTER 64u
#define DATA_SRC_EV_PERFORMED 1u
#define DATA_SRC_EV_FINISHED 2u
#define DATA_SRC_EV_CANCELLED 4u
WmwlSelectionStepFn g_wmwl_selection_step = wmwl_selection_step;
WmwlSelectionOwnerFn g_wmwl_selection_owner_step = wmwl_selection_owner_step;
WmwlSelectionReceivesFn g_wmwl_selection_device_receives = wmwl_selection_device_receives;
WmwlSelectionMimeFn g_wmwl_selection_mime_match = wmwl_selection_mime_match;
WmwlDndFocusFn g_wmwl_dnd_focus_step = wmwl_dnd_focus_step;
WmwlDndDropFn g_wmwl_dnd_drop_step = wmwl_dnd_drop_step;

void wmwl_set_selection_hooks(WmwlSelectionStepFn step, WmwlSelectionOwnerFn owner,
                              WmwlSelectionReceivesFn receives, WmwlSelectionMimeFn mime,
                              WmwlDndFocusFn dnd_focus, WmwlDndDropFn dnd_drop) {
    g_wmwl_selection_step = step ? step : wmwl_selection_step;
    g_wmwl_selection_owner_step = owner ? owner : wmwl_selection_owner_step;
    g_wmwl_selection_device_receives = receives ? receives : wmwl_selection_device_receives;
    g_wmwl_selection_mime_match = mime ? mime : wmwl_selection_mime_match;
    g_wmwl_dnd_focus_step = dnd_focus ? dnd_focus : wmwl_dnd_focus_step;
    g_wmwl_dnd_drop_step = dnd_drop ? dnd_drop : wmwl_dnd_drop_step;
}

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
 * Drag-and-drop is basic: the source and a per-motion target
 * are tracked, enter/motion/drop/leave are delivered, and the source receives
 * dnd_drop_performed/dnd_finished (or cancelled). The drag icon surface is
 * accepted but not composited yet.
 */


typedef struct WmwlDataDevice {
    struct wl_resource *resource;
    struct wl_list link;
    int focused;
    int kind;   /* WM_DATA_* */
} WmwlDataDevice;

typedef struct WmwlDataOffer {
    struct wl_resource *resource;
    struct wl_list link;      /* host->offers */
    WmwlDataSource *source;   /* NULL when the WM owns the selection */
    int wm_owned;
    int primary;
    uint32_t action;
    int accepted;
    uint32_t drag_phase; /* zero for selection offers */
    int kind;                 /* WM_DATA_*: which offer interface this is */
} WmwlDataOffer;

enum OfferEvent { OFFER_LEAVE = 1, OFFER_DROP, OFFER_SOURCE_GONE, OFFER_FINISH };

static void offer_transition(WmwlDataOffer *off, enum OfferEvent event) {
    uint64_t step = wmwl_data_offer_event(off->drag_phase, (uint32_t)event);
    off->drag_phase = (uint32_t)(step & 0xFFFFFFFFu);
    if (((step >> 32u) & 1u) != 0u) off->source = NULL;
}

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
        const char *offered = src->mimes[i];
        if (g_wmwl_selection_mime_match((const uint8_t *)offered, strlen(offered),
                                        (const uint8_t *)mime, strlen(mime))) return 1;
    }
    return 0;
}

int32_t wmwl_test_selection_mime_match(const uint8_t *offered, size_t offered_len,
                                       const uint8_t *requested, size_t requested_len) {
    return g_wmwl_selection_mime_match(offered, offered_len, requested, requested_len);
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
    uint32_t source_version = (off->source != NULL && off->source->resource != NULL)
        ? wl_resource_get_version(off->source->resource) : 0u;
    if (wmwl_data_offer_destroy_cancels(
            off->drag_phase, off->source != NULL ? 1u : 0u,
            wl_resource_get_version(res), source_version) != 0u) {
        source_cancelled(off->source);
    }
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
    } else if (wm_owned && h->wm_clip_mime != NULL) {
        offer_send_mime(off, h->wm_clip_mime);
    }
}

static void data_offer_impl_install(WmwlDataOffer *off);

/* --- Selection ownership and broadcast model (backend/selection.blood) --- */

uint32_t wmwl_test_selection_device_receives(uint32_t primary, uint32_t kind) {
    return g_wmwl_selection_device_receives(primary, kind);
}

uint64_t wmwl_test_selection_owner_step(uint32_t owner, uint32_t ev, uint32_t primary) {
    return g_wmwl_selection_owner_step(owner, ev, primary);
}

static uint32_t selection_owner_code_of(WmwlHost *h, int primary) {
    uint32_t has_source = ((primary ? h->primary_source : h->selection_source) != NULL) ? 1u : 0u;
    return wmwl_data_selection_owner_code(
        has_source, h->wm_clip_owned ? 1u : 0u, primary ? 1u : 0u);
}

static void clipboard_send_to(WmwlHost *h, WmwlDataDevice *dev, int refresh, int excluded) {
    WmwlSurface *target = input_keyboard_target(h);
    int focused = target && surface_client(target) == wl_resource_get_client(dev->resource);
    uint32_t step = wmwl_data_selection_device_step(
        0u, (uint32_t)dev->kind, wl_resource_get_version(dev->resource),
        excluded ? 1u : 0u, focused ? 1u : 0u, dev->focused ? 1u : 0u,
        refresh ? 1u : 0u, h->selection_source != NULL ? 1u : 0u,
        h->wm_clip_owned ? 1u : 0u);
    if ((step & DATA_DELIVERY_UPDATE_FOCUS) != 0u) dev->focused = focused;
    if ((step & (DATA_DELIVERY_NULL | DATA_DELIVERY_OFFER_CLIENT |
                 DATA_DELIVERY_OFFER_WM)) == 0u) return;
    if ((step & DATA_DELIVERY_NULL) != 0u) {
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
    off->source = (step & DATA_DELIVERY_OFFER_CLIENT) != 0u ? h->selection_source : NULL;
    off->wm_owned = (step & DATA_DELIVERY_OFFER_WM) != 0u;
    off->kind = dev->kind;
    wl_list_insert(&h->offers, &off->link);
    data_offer_impl_install(off);
    device_send_data_offer(dev, offer_res);
    data_offer_events(h, off, off->source, off->wm_owned);
    device_send_selection(dev, offer_res);
}

static void primary_send_to(WmwlHost *h, WmwlDataDevice *dev, int refresh, int excluded) {
    WmwlSurface *target = input_keyboard_target(h);
    int focused = target && surface_client(target) == wl_resource_get_client(dev->resource);
    uint32_t step = wmwl_data_selection_device_step(
        1u, (uint32_t)dev->kind, wl_resource_get_version(dev->resource),
        excluded ? 1u : 0u, focused ? 1u : 0u, dev->focused ? 1u : 0u,
        refresh ? 1u : 0u, h->primary_source != NULL ? 1u : 0u, 0u);
    if ((step & DATA_DELIVERY_UPDATE_FOCUS) != 0u) dev->focused = focused;
    if ((step & (DATA_DELIVERY_NULL | DATA_DELIVERY_OFFER_CLIENT)) == 0u) return;
    if ((step & DATA_DELIVERY_NULL) != 0u) {
        if (dev->kind == WM_DATA_PRIMARY) device_send_selection(dev, NULL);
        else device_send_primary(dev, NULL);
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
    device_send_data_offer(dev, offer_res);
    for (int i = 0; i < h->primary_source->mime_count; i++) offer_send_mime(off, h->primary_source->mimes[i]);
    if (dev->kind == WM_DATA_PRIMARY) {
        zwp_primary_selection_device_v1_send_selection(dev->resource, offer_res);
    } else {
        device_send_primary(dev, offer_res);
    }
}

void selection_focus_update(WmwlHost *h) {
    /* An old ordinary offer must not become readable again on re-entry.
     * Drag offers and clipboard managers have independent lifetimes. */
    WmwlSurface *target = input_keyboard_target(h);
    WmwlDataOffer *offer;
    wl_list_for_each(offer, &h->offers, link) {
        int same_client = target != NULL &&
            surface_client(target) == wl_resource_get_client(offer->resource);
        if (wmwl_data_focus_revoke(
                offer->drag_phase, (uint32_t)offer->kind,
                same_client ? 1u : 0u) == 0u) continue;
        offer->source = NULL;
        offer->wm_owned = 0;
    }
    WmwlDataDevice *dev;
    wl_list_for_each(dev, &h->data_devices, link) clipboard_send_to(h, dev, 1, 0);
    wl_list_for_each(dev, &h->primary_devices, link) primary_send_to(h, dev, 1, 0);
}

void selection_broadcast(WmwlHost *h, int primary, struct wl_client *except) {
    uint32_t lists = wmwl_data_selection_broadcast_lists(primary ? 1u : 0u);
    if ((lists & DATA_LIST_PRIMARY_DEVICES) != 0u) {
        WmwlDataDevice *dev;
        wl_list_for_each(dev, &h->primary_devices, link) {
            int excluded = except != NULL &&
                wl_resource_get_client(dev->resource) == except;
            primary_send_to(h, dev, 0, excluded);
        }
    }
    if ((lists & DATA_LIST_DATA_DEVICES) != 0u) {
        WmwlDataDevice *dev;
        wl_list_for_each(dev, &h->data_devices, link) {
            int excluded = except != NULL &&
                wl_resource_get_client(dev->resource) == except;
            if (primary) primary_send_to(h, dev, 0, excluded);
            else clipboard_send_to(h, dev, 0, excluded);
        }
    }
}

/* --- wl_data_source --- */

static void data_source_offer(struct wl_client *client, struct wl_resource *res, const char *mime) {
    (void)client;
    mime_add(wl_resource_get_user_data(res), mime);
}
static void data_source_set_actions(struct wl_client *client, struct wl_resource *res, uint32_t actions) {
    (void)client;
    WmwlDataSource *src = wl_resource_get_user_data(res);
    if (src != NULL) src->actions = actions;
}
static const struct wl_data_source_interface data_source_impl = {
    .offer = data_source_offer,
    .destroy = wmwl_resource_release,
    .set_actions = data_source_set_actions,
};

static void data_source_resource_destroy(struct wl_resource *res) {
    WmwlDataSource *src = wl_resource_get_user_data(res);
    if (src == NULL) return;
    src->alive = 0;
    src->resource = NULL;
    wl_list_remove(&src->link);
    uint32_t flags = wmwl_data_source_destroy_step(
        (g_host.open && g_host.display != NULL) ? 1u : 0u,
        g_host.selection_source == src ? 1u : 0u,
        g_host.primary_source == src ? 1u : 0u,
        g_host.drag_source == src ? 1u : 0u,
        (uint32_t)src->kind, g_host.wm_clip_owned ? 1u : 0u);
    if ((flags & DATA_SRC_ACT_INERT_OFFERS) != 0u) {
        /* Offers referencing it become inert. */
        WmwlDataOffer *off;
        wl_list_for_each(off, &g_host.offers, link) {
            if (off->source == src) offer_transition(off, OFFER_SOURCE_GONE);
        }
    }
    if ((flags & DATA_SRC_ACT_CLEAR_SELECTION) != 0u)
        g_host.selection_source = NULL;
    if ((flags & DATA_SRC_ACT_BROADCAST_CLIPBOARD) != 0u)
        selection_broadcast(&g_host, 0, NULL);
    if ((flags & DATA_SRC_ACT_NOTIFY_XWL_CLEARED) != 0u)
        xwl_selection_notify_wayland(&g_host, 1);
    if ((flags & DATA_SRC_ACT_CLEAR_PRIMARY) != 0u)
        g_host.primary_source = NULL;
    if ((flags & DATA_SRC_ACT_BROADCAST_PRIMARY) != 0u)
        selection_broadcast(&g_host, 1, NULL);
    if ((flags & DATA_SRC_ACT_DRAG_END) != 0u) {
        drag_offer_end(&g_host, 0);
        g_host.drag_source = NULL;
        g_host.drag_active = 0;
        g_host.drag_focus = NULL;
    }
    if ((flags & DATA_SRC_ACT_TOPLEVEL_DRAG_GONE) != 0u)
        toplevel_drag_source_gone(src);
    if ((flags & DATA_SRC_ACT_PUSH_XWL) != 0u)
        g_host.xwl.sel_push_wayland = 1;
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
    if (wmwl_data_drag_start_step(h->drag_active ? 1u : 0u) == 0u) return;
    (void)origin;
    WmwlDataSource *src = source != NULL ? wl_resource_get_user_data(source) : NULL;
    h->drag_active = 1;
    h->drag_source = src;
    h->drag_focus = NULL;
    (void)serial;
    toplevel_drag_drag_started(h, src);
    NESTED_DEBUG("drag start serial=%u source=%p\n", serial, (void *)src);
}

/* Shared by wl_data_device and the data-control devices. */
static void selection_client_set(WmwlHost *h, struct wl_resource *source,
                                 struct wl_client *client, int data_control) {
    WmwlDataSource *src = source != NULL ? wl_resource_get_user_data(source) : NULL;
    WmwlDataSource *old = h->selection_source;
    uint32_t flags = wmwl_data_selection_set_step(
        0u, selection_owner_code_of(h, 0), src != NULL ? 1u : 0u,
        (src != NULL && src == old) ? 1u : 0u);
    if ((flags & WLSEL_ACT_CLEAR_WM) != 0u) wm_selection_clear(h);
    if ((flags & WLSEL_ACT_CANCEL_OLD) != 0u && old != NULL && old != src) {
        data_source_cancelled(old);
    }
    if ((flags & WLSEL_ACT_PUSH_XWL) != 0u) h->xwl.sel_push_wayland = 1;
    h->selection_source = src;
    if ((flags & WLSEL_ACT_BROADCAST) != 0u) {
        struct wl_client *except =
            wmwl_data_selection_set_excludes(src != NULL ? 1u : 0u,
                                             data_control ? 1u : 0u) != 0u
            ? client : NULL;
        selection_broadcast(h, 0, except);
    }
    xwl_selection_notify_wayland(h, src == NULL);
}

static void selection_client_set_primary(WmwlHost *h, struct wl_resource *source,
                                         struct wl_client *client, int data_control) {
    WmwlDataSource *src = source != NULL ? wl_resource_get_user_data(source) : NULL;
    WmwlDataSource *old = h->primary_source;
    uint32_t flags = wmwl_data_selection_set_step(
        1u, selection_owner_code_of(h, 1), src != NULL ? 1u : 0u,
        (src != NULL && src == old) ? 1u : 0u);
    if ((flags & WLSEL_ACT_CANCEL_OLD) != 0u && old != NULL && old != src) {
        data_source_cancelled(old);
    }
    h->primary_source = src;
    if ((flags & WLSEL_ACT_BROADCAST) != 0u) {
        struct wl_client *except =
            wmwl_data_selection_set_excludes(src != NULL ? 1u : 0u,
                                             data_control ? 1u : 0u) != 0u
            ? client : NULL;
        selection_broadcast(h, 1, except);
    }
}

static void data_device_set_selection(struct wl_client *client, struct wl_resource *res,
                                     struct wl_resource *source, uint32_t serial) {
    (void)res; (void)serial;
    if (source != NULL) {
        WmwlDataSource *src = wl_resource_get_user_data(source);
        if (toplevel_drag_source_reserved(src)) {
            toplevel_drag_reject_selection(src);
            return;
        }
    }
    selection_client_set(&g_host, source, client, 0);
}

/* --- drag-and-drop delivery --- */

static WmwlDataDevice *device_for_client(WmwlHost *h, struct wl_client *cl) {
    if (cl == NULL) return NULL;
    WmwlDataDevice *dev;
    wl_list_for_each(dev, &h->data_devices, link) {
        if (dev->kind == WM_DATA_WL && wl_resource_get_client(dev->resource) == cl) return dev;
    }
    return NULL;
}

/* The recipient owns the offer resource. A leave revokes access, while
 * a successful drop allows the recipient to receive data asynchronously. */
int drag_offer_end(WmwlHost *h, int dropped) {
    int await_finish = 0;
    WmwlDataOffer *off;
    wl_list_for_each(off, &h->offers, link) {
        uint64_t step = wmwl_data_drag_offer_end_step(
            off->drag_phase, wl_resource_get_version(off->resource),
            dropped ? 1u : 0u);
        off->drag_phase = (uint32_t)(step & 0xFFFFFFFFu);
        if (((step >> 32u) & 1u) != 0u) off->source = NULL;
        if (((step >> 33u) & 1u) != 0u) await_finish = 1;
    }
    return await_finish;
}

static struct wl_resource *drag_offer_create(WmwlHost *h, WmwlDataDevice *dev) {
    struct wl_client *cl = wl_resource_get_client(dev->resource);
    struct wl_resource *offer_res = wl_resource_create(cl, &wl_data_offer_interface,
                                                      wl_resource_get_version(dev->resource), 0);
    if (offer_res == NULL) { wl_client_post_no_memory(cl); return NULL; }
    WmwlDataOffer *off = calloc(1, sizeof *off);
    if (off == NULL) { wl_resource_destroy(offer_res); wl_client_post_no_memory(cl); return NULL; }
    off->resource = offer_res;
    off->source = h->drag_source;
    off->drag_phase = 1;
    wl_list_insert(&h->offers, &off->link);
    wl_resource_set_implementation(offer_res, &data_offer_impl, off, data_offer_resource_destroy);
    wl_data_device_send_data_offer(dev->resource, offer_res);
    if (h->drag_source != NULL) {
        for (int i = 0; i < h->drag_source->mime_count; i++) wl_data_offer_send_offer(offer_res, h->drag_source->mimes[i]);
        if (wl_resource_get_version(offer_res) >= 3) {
            uint32_t source_actions = h->drag_source->resource != NULL
                ? wmwl_data_offer_source_actions(
                    wl_resource_get_version(h->drag_source->resource),
                    h->drag_source->actions)
                : 1u;
            wl_data_offer_send_source_actions(offer_res, source_actions);
        }
    }
    return offer_res;
}

/* --- DnD focus/drop model hooks (backend/selection.blood) --- */

uint64_t wmwl_test_dnd_focus_step(uint32_t current, uint32_t target) {
    return g_wmwl_dnd_focus_step(current, target);
}

uint32_t wmwl_test_dnd_drop_step(uint32_t has_target, uint32_t has_source) {
    return g_wmwl_dnd_drop_step(has_target, has_source);
}

void drag_motion(WmwlHost *h) {
    toplevel_drag_sync(h);
    WmwlSurface *under = drag_target_surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
    uint32_t cur_id = h->drag_focus != NULL ? h->drag_focus->id : 0u;
    uint32_t target_id = under != NULL ? under->id : 0u;
    WmwlDataDevice *old_dev = h->drag_focus != NULL
        ? device_for_client(h, surface_client(h->drag_focus)) : NULL;
    WmwlDataDevice *target_dev = under != NULL
        ? device_for_client(h, surface_client(under)) : NULL;
    uint64_t step = wmwl_data_drag_motion_step(
        cur_id, target_id, under != NULL ? 1u : 0u,
        old_dev != NULL ? 1u : 0u, target_dev != NULL ? 1u : 0u);
    uint32_t next_id = (uint32_t)(step & 0xFFFFFFFFu);
    uint32_t flags = (uint32_t)(step >> 32u);
    if ((flags & DATA_DRAG_ACT_MOTION) != 0u) {
        if ((flags & DATA_DRAG_ACT_SEND_MOTION) != 0u && target_dev != NULL && under != NULL) {
            wl_data_device_send_motion(target_dev->resource, now_ms(),
                                       wl_fixed_from_double(h->pointer_x - under->sx),
                                       wl_fixed_from_double(h->pointer_y - under->sy));
        }
        return;
    }
    if ((flags & DATA_DRAG_ACT_END_OFFERS) != 0u) drag_offer_end(h, 0);
    if ((flags & DATA_DRAG_ACT_SEND_LEAVE) != 0u && old_dev != NULL) {
        wl_data_device_send_leave(old_dev->resource);
    }
    if ((flags & DATA_DRAG_ACT_UPDATE_FOCUS) != 0u) {
        h->drag_focus = next_id != 0u ? surface_by_id(h, next_id) : NULL;
    }
    if ((flags & DATA_DRAG_ACT_SEND_ENTER) == 0u || h->drag_focus == NULL) return;
    if ((flags & DATA_DRAG_ACT_CREATE_OFFER) == 0u || target_dev == NULL) return;
    WmwlSurface *target = h->drag_focus;
    struct wl_resource *offer = drag_offer_create(h, target_dev);
    if (!offer) return;
    uint32_t serial = wl_display_next_serial(h->display);
    wl_data_device_send_enter(target_dev->resource, serial, target->resource,
                              wl_fixed_from_double(h->pointer_x - target->sx),
                              wl_fixed_from_double(h->pointer_y - target->sy),
                              offer);
}

void drag_drop(WmwlHost *h) {
    WmwlDataDevice *dev = h->drag_focus != NULL
        ? device_for_client(h, surface_client(h->drag_focus)) : NULL;
    WmwlDataSource *src = h->drag_source != NULL && h->drag_source->resource != NULL
        ? h->drag_source : NULL;
    WmwlDataOffer *offer;
    uint32_t phase = 0, action = 0;
    int accepted = 0;
    wl_list_for_each(offer, &h->offers, link) {
        if (offer->drag_phase != 1) continue;
        phase = offer->drag_phase;
        action = offer->action;
        accepted = offer->accepted;
        break;
    }
    uint32_t acts = wmwl_data_drop_step(
        dev != NULL ? 1u : 0u,
        dev != NULL ? wl_resource_get_version(dev->resource) : 0u,
        src != NULL ? 1u : 0u, phase, accepted ? 1u : 0u, action);
    int await_finish = drag_offer_end(h, (acts & DND_DROP_SEND_DROP) != 0u);
    if ((acts & DND_DROP_SEND_DROP) != 0u && dev != NULL) {
        wl_data_device_send_drop(dev->resource);
    }
    if (src != NULL) {
        uint32_t events = wmwl_data_source_events_step(
            1u, wl_resource_get_version(src->resource), acts,
            await_finish ? 1u : 0u);
        if ((events & DATA_SRC_EV_PERFORMED) != 0u) {
            wl_data_source_send_dnd_drop_performed(src->resource);
        }
        if ((events & DATA_SRC_EV_FINISHED) != 0u) {
            /* Only legacy destinations lack the asynchronous finish request. */
            wl_data_source_send_dnd_finished(src->resource);
        }
        if ((events & DATA_SRC_EV_CANCELLED) != 0u) {
            wl_data_source_send_cancelled(src->resource);
        }
    }
    if ((acts & DND_DROP_LEAVE) != 0u && dev != NULL) {
        wl_data_device_send_leave(dev->resource);
    }
    toplevel_drag_drag_ended(h, src);
    h->drag_active = 0;
    h->drag_source = NULL;
    h->drag_focus = NULL;
}
static const struct wl_data_device_interface data_device_impl = {
    .start_drag = data_device_start_drag,
    .set_selection = data_device_set_selection,
    .release = wmwl_resource_release,
};

static void data_device_resource_destroy(struct wl_resource *res) {
    WmwlDataDevice *dev = wl_resource_get_user_data(res);
    if (dev == NULL) return;
    int is_focus_device = g_host.drag_focus != NULL &&
        device_for_client(&g_host, surface_client(g_host.drag_focus)) == dev;
    if (wmwl_data_device_destroy_clears_drag(
            (uint32_t)dev->kind, is_focus_device ? 1u : 0u) != 0u) {
        drag_offer_end(&g_host, 0);
        g_host.drag_focus = NULL;
    }
    wl_list_remove(&dev->link);
    free(dev);
}

/* --- wl_data_offer --- */

static void data_offer_accept(struct wl_client *client, struct wl_resource *res, uint32_t serial, const char *mime) {
    (void)client; (void)serial;
    WmwlDataOffer *off = wl_resource_get_user_data(res);
    int has_offer = off != NULL;
    int has_mime = mime != NULL;
    uint32_t offered = 0u;
    if (has_offer && off->drag_phase == DATA_OFFER_PHASE_HOVER &&
        off->source != NULL && has_mime && mime_offered(off->source, mime)) {
        offered = 1u;
    }
    uint32_t flags = wmwl_data_offer_accept_step(
        has_offer ? 1u : 0u, off != NULL ? off->drag_phase : 0u,
        (off != NULL && off->source != NULL) ? 1u : 0u,
        has_mime ? 1u : 0u, offered);
    if ((flags & DATA_ACCEPT_SEND_TARGET) == 0u) return;
    off->accepted = (flags & DATA_ACCEPT_ACCEPTED) != 0u ? 1 : 0;
    wl_data_source_send_target(off->source->resource, off->accepted ? mime : NULL);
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
    uint32_t source_alive = 0u;
    uint32_t source_has_resource = 0u;
    uint32_t source_mime_offered = 0u;
    if (off->source != NULL) {
        if (off->source->alive) source_alive = 1u;
        if (off->source->resource != NULL) source_has_resource = 1u;
        if (off->source->alive && off->source->resource != NULL &&
            mime != NULL && mime_offered(off->source, mime)) {
            source_mime_offered = 1u;
        }
    }
    uint32_t action = wmwl_data_offer_receive_step(
        off->wm_owned ? 1u : 0u, h->wm_clip_owned ? 1u : 0u,
        (h->wm_clip_mime != NULL && mime != NULL &&
            strcmp(h->wm_clip_mime, mime) == 0) ? 1u : 0u,
        h->wm_clip_data != NULL ? 1u : 0u,
        source_alive, source_has_resource, source_mime_offered);
    if (action == DATA_RECEIVE_WM) {
        write_all(fd, h->wm_clip_data, h->wm_clip_len);
    } else if (action == DATA_RECEIVE_SOURCE) {
        source_send(off->source, mime, fd);
    }
    close(fd);
}

static void data_offer_finish(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlDataOffer *off = wl_resource_get_user_data(res);
    uint32_t source_version = (off != NULL && off->source != NULL &&
        off->source->resource != NULL)
        ? wl_resource_get_version(off->source->resource) : 0u;
    uint64_t step = wmwl_data_offer_finish_step(
        off != NULL ? 1u : 0u, off != NULL ? off->drag_phase : 0u,
        (off != NULL && off->source != NULL) ? 1u : 0u, source_version,
        (off != NULL && off->accepted) ? 1u : 0u,
        off != NULL ? off->action : 0u);
    uint32_t next_phase = (uint32_t)(step & 0xFFFFFFFFu);
    uint32_t flags = (uint32_t)(step >> 32u);
    if ((flags & DATA_FINISH_STALE) != 0u) return;
    if ((flags & DATA_FINISH_INVALID) != 0u) {
        wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_FINISH, "offer has no pending drop");
        return;
    }
    if ((flags & DATA_FINISH_SEND_FINISHED) != 0u && off != NULL &&
        off->source != NULL && off->source->resource != NULL) {
        wl_data_source_send_dnd_finished(off->source->resource);
    }
    if ((flags & DATA_FINISH_APPLY) != 0u && off != NULL) {
        off->drag_phase = next_phase;
        if ((flags & DATA_FINISH_CLEAR_SOURCE) != 0u) off->source = NULL;
    }
}
static void data_offer_set_actions(struct wl_client *client, struct wl_resource *res,
                                  uint32_t actions, uint32_t preferred) {
    (void)client;
    WmwlDataOffer *off = wl_resource_get_user_data(res);
    uint32_t source_version = (off != NULL && off->source != NULL &&
        off->source->resource != NULL)
        ? wl_resource_get_version(off->source->resource) : 0u;
    uint32_t source_actions = (off != NULL && off->source != NULL)
        ? off->source->actions : 0u;
    uint64_t step = wmwl_data_offer_set_actions_step(
        off != NULL ? 1u : 0u,
        (off != NULL && off->source != NULL) ? 1u : 0u,
        off != NULL ? off->drag_phase : 0u, source_version,
        source_actions, actions, preferred);
    uint32_t chosen = (uint32_t)(step & 0xFFFFFFFFu);
    uint32_t flags = (uint32_t)(step >> 32u);
    if ((flags & DATA_ACTIONS_ERR_MASK) != 0u) {
        wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK, "invalid target mask");
        return;
    }
    if ((flags & DATA_ACTIONS_ERR_ACTION) != 0u) {
        wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_ACTION, "invalid preferred action");
        return;
    }
    if ((flags & DATA_ACTIONS_APPLY) == 0u) return;
    off->action = chosen;
    wl_data_offer_send_action(res, chosen);
    if ((flags & DATA_ACTIONS_SEND_SOURCE) != 0u &&
        off->source != NULL && off->source->resource != NULL) {
        wl_data_source_send_action(off->source->resource, chosen);
    }
}

static const struct wl_data_offer_interface data_offer_impl = {
    .accept = data_offer_accept,
    .receive = data_offer_receive,
    .destroy = wmwl_resource_release,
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
    if ((wmwl_data_device_bind_plan(WM_DATA_WL) & DATA_BIND_CLIPBOARD) != 0u) {
        clipboard_send_to(&g_host, dev, 0, 0);
    }
    /* A device may bind after the pointer entered its surface. Give the
     * new resource an enter before any motion or drop can reach it. */
    int has_focus = g_host.drag_focus != NULL;
    int same_client = has_focus && surface_client(g_host.drag_focus) == client;
    if (wmwl_data_device_bind_drag_reenter(
            WM_DATA_WL, g_host.drag_active ? 1u : 0u,
            has_focus ? 1u : 0u, same_client ? 1u : 0u) != 0u) {
        drag_offer_end(&g_host, 0);
        g_host.drag_focus = NULL;
        drag_motion(&g_host);
    }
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
static const struct zwp_primary_selection_source_v1_interface primary_source_impl = {
    .offer = primary_source_offer,
    .destroy = wmwl_resource_release,
};

static void primary_device_set_selection(struct wl_client *client, struct wl_resource *res,
                                         struct wl_resource *source, uint32_t serial) {
    (void)res; (void)serial;
    selection_client_set_primary(&g_host, source, client, 0);
}

static const struct zwp_primary_selection_device_v1_interface primary_device_impl = {
    .set_selection = primary_device_set_selection,
    .destroy = wmwl_resource_release,
};

static void primary_offer_receive(struct wl_client *client, struct wl_resource *res, const char *mime, int32_t fd) {
    (void)client;
    WmwlDataOffer *off = wl_resource_get_user_data(res);
    if (off == NULL || fd < 0) { if (fd >= 0) close(fd); return; }
    uint32_t action = wmwl_data_primary_offer_receive_step(
        off->source != NULL ? 1u : 0u,
        (off->source != NULL && off->source->resource != NULL) ? 1u : 0u);
    if (action == DATA_RECEIVE_SOURCE) {
        source_send(off->source, mime, fd);
    }
    close(fd);
}
static const struct zwp_primary_selection_offer_v1_interface primary_offer_impl = {
    .receive = primary_offer_receive,
    .destroy = wmwl_resource_release,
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
    dev->kind = WM_DATA_PRIMARY;
    wl_list_insert(&g_host.primary_devices, &dev->link);
    wl_resource_set_implementation(r, &primary_device_impl, dev, data_device_resource_destroy);
    if ((wmwl_data_device_bind_plan(WM_DATA_PRIMARY) & DATA_BIND_PRIMARY) != 0u) {
        primary_send_to(&g_host, dev, 0, 0);
    }
}

static const struct zwp_primary_selection_device_manager_v1_interface primary_manager_impl = {
    .create_source = primary_manager_create_source,
    .get_device = primary_manager_get_device,
    .destroy = wmwl_resource_release,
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
    return selection_owner_code_of(h, primary != 0);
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
    uint32_t action = wmwl_data_selection_read_step(
        primary ? 1u : 0u,
        (src != NULL && src->alive) ? 1u : 0u,
        (src != NULL && src->resource != NULL) ? 1u : 0u,
        h->wm_clip_owned ? 1u : 0u,
        (h->wm_clip_mime != NULL && strcmp(h->wm_clip_mime, m) == 0) ? 1u : 0u,
        h->wm_clip_data != NULL ? 1u : 0u);
    if (action == DATA_READ_SOURCE) {
        return selection_transfer(h, src, m, out, out_len);
    }
    if (action == DATA_READ_WM) {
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
    char mbuf[256];
    const char *m = cstr_arg(mime, mime_len, mbuf, sizeof mbuf);
    if (m == NULL) return 0;
    /* Ownership transition is Blood's decision; the bytes stay in C. */
    uint64_t step = wmwl_data_wm_write_step(
        selection_owner_code_of(h, 0), primary ? 1u : 0u);
    if (((step >> 32u) & 1u) == 0u) return 0; /* primary stays client-owned */
    uint32_t flags = (uint32_t)((step >> 8u) & 0xFFu);
    if ((flags & WLSEL_ACT_CLEAR_WM) != 0u) wm_selection_clear(h);
    h->wm_clip_mime = strdup(m);
    if (data != NULL && data_len > 0) {
        h->wm_clip_data = malloc(data_len);
        if (h->wm_clip_data == NULL) { wm_selection_clear(h); return 0; }
        memcpy(h->wm_clip_data, data, data_len);
        h->wm_clip_len = data_len;
    }
    h->wm_clip_owned = 1;
    if ((flags & WLSEL_ACT_CANCEL_OLD) != 0u && h->selection_source != NULL) {
        WmwlDataSource *old = h->selection_source;
        h->selection_source = NULL;
        data_source_cancelled(old);
    }
    if ((flags & WLSEL_ACT_PUSH_XWL) != 0u) h->xwl.sel_push_wayland = 1;
    if ((flags & WLSEL_ACT_BROADCAST) != 0u) selection_broadcast(h, 0, NULL);
    xwl_selection_notify_wayland(h, 0);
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

static const struct ext_data_control_offer_v1_interface ext_dc_offer_impl = {
    .receive = dc_offer_receive,
    .destroy = wmwl_resource_release,
};

static const struct zwlr_data_control_offer_v1_interface wlr_dc_offer_impl = {
    .receive = dc_offer_receive,
    .destroy = wmwl_resource_release,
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

static const struct ext_data_control_source_v1_interface ext_dc_source_impl = {
    .offer = dc_source_offer,
    .destroy = wmwl_resource_release,
};

static const struct zwlr_data_control_source_v1_interface wlr_dc_source_impl = {
    .offer = dc_source_offer,
    .destroy = wmwl_resource_release,
};

static void dc_device_set_selection(struct wl_client *client, struct wl_resource *res,
                                    struct wl_resource *source) {
    (void)res;
    selection_client_set(&g_host, source, client, 1);
}

static void dc_device_set_primary(struct wl_client *client, struct wl_resource *res,
                                  struct wl_resource *source) {
    (void)res;
    selection_client_set_primary(&g_host, source, client, 1);
}

static const struct ext_data_control_device_v1_interface ext_dc_device_impl = {
    .set_selection = dc_device_set_selection,
    .set_primary_selection = dc_device_set_primary,
    .destroy = wmwl_resource_release,
};

static const struct zwlr_data_control_device_v1_interface wlr_dc_device_impl = {
    .set_selection = dc_device_set_selection,
    .set_primary_selection = dc_device_set_primary,
    .destroy = wmwl_resource_release,
};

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
    uint32_t plan = wmwl_data_device_bind_plan(WM_DATA_EXT_CONTROL);
    if ((plan & DATA_BIND_CLIPBOARD) != 0u) clipboard_send_to(&g_host, dev, 0, 0);
    if ((plan & DATA_BIND_PRIMARY) != 0u) primary_send_to(&g_host, dev, 0, 0);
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
    uint32_t plan = wmwl_data_device_bind_plan(WM_DATA_WLR_CONTROL);
    if ((plan & DATA_BIND_CLIPBOARD) != 0u) clipboard_send_to(&g_host, dev, 0, 0);
    if ((plan & DATA_BIND_PRIMARY) != 0u) primary_send_to(&g_host, dev, 0, 0);
}

static const struct ext_data_control_manager_v1_interface ext_dc_manager_impl = {
    .create_data_source = ext_dc_manager_create_source,
    .get_data_device = ext_dc_manager_get_device,
    .destroy = wmwl_resource_release,
};

static const struct zwlr_data_control_manager_v1_interface wlr_dc_manager_impl = {
    .create_data_source = wlr_dc_manager_create_source,
    .get_data_device = wlr_dc_manager_get_device,
    .destroy = wmwl_resource_release,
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

/* ------------------------------------------------------------------------- */
/* Native protocol regression hooks (in-process libwayland clients)           */
/* ------------------------------------------------------------------------- */

#define DD_BIND_DDM 1u
#define DD_BIND_PRIMARY 2u
#define DD_BIND_EXT 4u
#define DD_BIND_WLR 8u
#define DD_TEST_MIME "text/plain"
#define DD_CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "instantwm[data-test]: %s:%d: %s\n", \
                __func__, __LINE__, #cond); \
        goto out; \
    } \
} while (0)

/* Minimal client bindings for wp_primary_selection_unstable_v1: only the
 * server-side header is bundled, so tests speak the wire protocol through the
 * generated interface symbols and libwayland proxy helpers directly. */
struct zwp_primary_selection_device_v1_listener {
    void (*data_offer)(void *data,
                       struct zwp_primary_selection_device_v1 *device,
                       struct zwp_primary_selection_offer_v1 *offer);
    void (*selection)(void *data,
                      struct zwp_primary_selection_device_v1 *device,
                      struct zwp_primary_selection_offer_v1 *offer);
};
struct zwp_primary_selection_offer_v1_listener {
    void (*offer)(void *data, struct zwp_primary_selection_offer_v1 *offer,
                  const char *mime);
};
struct zwp_primary_selection_source_v1_listener {
    void (*send)(void *data, struct zwp_primary_selection_source_v1 *source,
                 const char *mime, int32_t fd);
    void (*cancelled)(void *data, struct zwp_primary_selection_source_v1 *source);
};

static struct zwp_primary_selection_source_v1 *
dd_primary_manager_create_source(struct zwp_primary_selection_device_manager_v1 *mgr) {
    struct wl_proxy *id = wl_proxy_marshal_flags(
        (struct wl_proxy *)mgr, 0, &zwp_primary_selection_source_v1_interface,
        wl_proxy_get_version((struct wl_proxy *)mgr), 0, NULL);
    return (struct zwp_primary_selection_source_v1 *)id;
}
static struct zwp_primary_selection_device_v1 *
dd_primary_manager_get_device(struct zwp_primary_selection_device_manager_v1 *mgr,
                              struct wl_seat *seat) {
    struct wl_proxy *id = wl_proxy_marshal_flags(
        (struct wl_proxy *)mgr, 1, &zwp_primary_selection_device_v1_interface,
        wl_proxy_get_version((struct wl_proxy *)mgr), 0, NULL, seat);
    return (struct zwp_primary_selection_device_v1 *)id;
}
static void dd_primary_source_offer(struct zwp_primary_selection_source_v1 *src,
                                    const char *mime) {
    wl_proxy_marshal_flags((struct wl_proxy *)src, 0, NULL,
                           wl_proxy_get_version((struct wl_proxy *)src), 0, mime);
}
static void dd_primary_source_destroy(struct zwp_primary_selection_source_v1 *src) {
    wl_proxy_marshal_flags((struct wl_proxy *)src, 1, NULL,
                           wl_proxy_get_version((struct wl_proxy *)src),
                           WL_MARSHAL_FLAG_DESTROY);
}
static void dd_primary_device_set_selection(
    struct zwp_primary_selection_device_v1 *dev,
    struct zwp_primary_selection_source_v1 *source, uint32_t serial) {
    wl_proxy_marshal_flags((struct wl_proxy *)dev, 0, NULL,
                           wl_proxy_get_version((struct wl_proxy *)dev), 0,
                           source, serial);
}
static int dd_primary_device_add_listener(
    struct zwp_primary_selection_device_v1 *dev,
    const struct zwp_primary_selection_device_v1_listener *listener, void *data) {
    return wl_proxy_add_listener((struct wl_proxy *)dev,
                                 (void (**)(void))listener, data);
}
static int dd_primary_source_add_listener(
    struct zwp_primary_selection_source_v1 *src,
    const struct zwp_primary_selection_source_v1_listener *listener, void *data) {
    return wl_proxy_add_listener((struct wl_proxy *)src,
                                 (void (**)(void))listener, data);
}
static int dd_primary_offer_add_listener(
    struct zwp_primary_selection_offer_v1 *offer,
    const struct zwp_primary_selection_offer_v1_listener *listener, void *data) {
    return wl_proxy_add_listener((struct wl_proxy *)offer,
                                 (void (**)(void))listener, data);
}
static void dd_primary_offer_receive(struct zwp_primary_selection_offer_v1 *offer,
                                     const char *mime, int32_t fd) {
    wl_proxy_marshal_flags((struct wl_proxy *)offer, 0, NULL,
                           wl_proxy_get_version((struct wl_proxy *)offer), 0,
                           mime, fd);
}

typedef struct DDTestSource {
    char text[128];
    int target_events;
    int send_events;
    int cancelled;
    int drop_performed;
    int finished;
    int action_events;
    uint32_t last_action;
    int target_null;
    char last_target[64];
} DDTestSource;

typedef struct DDCtlOffer {
    void *proxy;
    char mimes[4][64];
    int mime_count;
} DDCtlOffer;

typedef struct DDDeviceState {
    /* Plain wl_data_device state. */
    struct wl_data_offer *offer;
    char mimes[4][64];
    int mime_count;
    int offers;
    int selection_events;
    int selection_nulls;
    int enters, leaves, motions, drops;
    struct wl_surface *entered_surface;
    uint32_t enter_serial;
    uint32_t source_actions;
    int has_source_actions;
    uint32_t action;
    int action_events;
    int accept_on_enter;
    uint32_t auto_target_actions;
    uint32_t auto_preferred;
    /* Primary-selection device state. */
    struct zwp_primary_selection_offer_v1 *primary_offer;
    struct zwp_primary_selection_offer_v1 *primary_selection_offer;
    char primary_mimes[4][64];
    int primary_mime_count;
    int primary_offers;
    int primary_selections;
    int primary_selection_nulls;
    /* Privileged data-control device state. */
    DDCtlOffer ctl_offers[4];
    int ctl_offer_count;
    DDCtlOffer *ctl_last;
    DDCtlOffer *ctl_selection;
    DDCtlOffer *ctl_primary;
    int ctl_selections;
    int ctl_selection_nulls;
    int ctl_primary_events;
    int ctl_primary_nulls;
} DDDeviceState;

typedef struct DDClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct xdg_wm_base *xdg;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_data_device_manager *ddm;
    struct zwp_primary_selection_device_manager_v1 *primary_mgr;
    struct ext_data_control_manager_v1 *ext_mgr;
    struct zwlr_data_control_manager_v1 *wlr_mgr;
    struct wl_data_device *dev;
    struct zwp_primary_selection_device_v1 *primary_dev;
    struct ext_data_control_device_v1 *ext_dev;
    struct zwlr_data_control_device_v1 *wlr_dev;
    unsigned bind_flags;
    uint32_t wlr_version;
} DDClient;

typedef struct DDToplevel {
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    struct wl_buffer *buffer;
    uint8_t *shm_data;
    size_t shm_size;
    int shm_fd;
    uint32_t win;
} DDToplevel;

static const struct wl_data_offer_listener dd_wl_offer_listener;
static const struct zwp_primary_selection_offer_v1_listener dd_primary_offer_listener;
static const struct ext_data_control_offer_v1_listener dd_ext_offer_listener;
static const struct zwlr_data_control_offer_v1_listener dd_wlr_offer_listener;

static int dd_pump(DDClient *c, int rounds) {
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(c->host);
        if (wl_display_dispatch_pending(c->display) < 0) return 0;
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) return 0;
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return 1;
}

static void dd_source_write_text(DDTestSource *s, int32_t fd) {
    if (fd < 0) return;
    if (s != NULL && s->text[0] != '\0') {
        size_t len = strlen(s->text);
        size_t off = 0;
        while (off < len) {
            ssize_t n = write(fd, s->text + off, len - off);
            if (n <= 0) break;
            off += (size_t)n;
        }
    }
    close(fd);
}

static void dd_wl_source_target(void *data, struct wl_data_source *src, const char *mime) {
    (void)src;
    DDTestSource *s = data;
    s->target_events++;
    if (mime != NULL) snprintf(s->last_target, sizeof s->last_target, "%s", mime);
    else s->target_null = 1;
}
static void dd_wl_source_send(void *data, struct wl_data_source *src,
                              const char *mime, int32_t fd) {
    (void)src; (void)mime;
    DDTestSource *s = data;
    s->send_events++;
    dd_source_write_text(s, fd);
}
static void dd_wl_source_cancelled(void *data, struct wl_data_source *src) {
    (void)src;
    ((DDTestSource *)data)->cancelled++;
}
static void dd_wl_source_drop(void *data, struct wl_data_source *src) {
    (void)src;
    ((DDTestSource *)data)->drop_performed++;
}
static void dd_wl_source_finished(void *data, struct wl_data_source *src) {
    (void)src;
    ((DDTestSource *)data)->finished++;
}
static void dd_wl_source_action(void *data, struct wl_data_source *src, uint32_t action) {
    (void)src;
    DDTestSource *s = data;
    s->action_events++;
    s->last_action = action;
}
static const struct wl_data_source_listener dd_wl_source_listener = {
    .target = dd_wl_source_target,
    .send = dd_wl_source_send,
    .cancelled = dd_wl_source_cancelled,
    .dnd_drop_performed = dd_wl_source_drop,
    .dnd_finished = dd_wl_source_finished,
    .action = dd_wl_source_action,
};

static void dd_primary_source_send(void *data,
                                   struct zwp_primary_selection_source_v1 *src,
                                   const char *mime, int32_t fd) {
    (void)src; (void)mime;
    DDTestSource *s = data;
    s->send_events++;
    dd_source_write_text(s, fd);
}
static void dd_primary_source_cancelled(void *data,
                                        struct zwp_primary_selection_source_v1 *src) {
    (void)src;
    ((DDTestSource *)data)->cancelled++;
}
static const struct zwp_primary_selection_source_v1_listener dd_primary_source_listener = {
    .send = dd_primary_source_send,
    .cancelled = dd_primary_source_cancelled,
};

static void dd_ext_source_send(void *data, struct ext_data_control_source_v1 *src,
                               const char *mime, int32_t fd) {
    (void)src; (void)mime;
    DDTestSource *s = data;
    s->send_events++;
    dd_source_write_text(s, fd);
}
static void dd_ext_source_cancelled(void *data, struct ext_data_control_source_v1 *src) {
    (void)src;
    ((DDTestSource *)data)->cancelled++;
}
static const struct ext_data_control_source_v1_listener dd_ext_source_listener = {
    .send = dd_ext_source_send,
    .cancelled = dd_ext_source_cancelled,
};

static void dd_wlr_source_send(void *data, struct zwlr_data_control_source_v1 *src,
                               const char *mime, int32_t fd) {
    (void)src; (void)mime;
    DDTestSource *s = data;
    s->send_events++;
    dd_source_write_text(s, fd);
}
static void dd_wlr_source_cancelled(void *data, struct zwlr_data_control_source_v1 *src) {
    (void)src;
    ((DDTestSource *)data)->cancelled++;
}
static const struct zwlr_data_control_source_v1_listener dd_wlr_source_listener = {
    .send = dd_wlr_source_send,
    .cancelled = dd_wlr_source_cancelled,
};

static void dd_wl_offer_offer(void *data, struct wl_data_offer *offer, const char *mime) {
    (void)offer;
    DDDeviceState *t = data;
    if (t->mime_count < 4) {
        snprintf(t->mimes[t->mime_count], 64, "%s", mime != NULL ? mime : "");
        t->mime_count++;
    }
}
static void dd_wl_offer_source_actions(void *data, struct wl_data_offer *offer,
                                       uint32_t actions) {
    (void)offer;
    DDDeviceState *t = data;
    t->source_actions = actions;
    t->has_source_actions = 1;
}
static void dd_wl_offer_action(void *data, struct wl_data_offer *offer, uint32_t action) {
    (void)offer;
    DDDeviceState *t = data;
    t->action = action;
    t->action_events++;
}
static const struct wl_data_offer_listener dd_wl_offer_listener = {
    .offer = dd_wl_offer_offer,
    .source_actions = dd_wl_offer_source_actions,
    .action = dd_wl_offer_action,
};

static void dd_dd_data_offer(void *data, struct wl_data_device *dd,
                             struct wl_data_offer *offer) {
    (void)dd;
    DDDeviceState *t = data;
    t->offers++;
    t->offer = offer;
    t->mime_count = 0;
    t->has_source_actions = 0;
    t->source_actions = 0;
    t->action = 0;
    if (offer != NULL) wl_data_offer_add_listener(offer, &dd_wl_offer_listener, t);
}
static void dd_dd_enter(void *data, struct wl_data_device *dd, uint32_t serial,
                        struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
                        struct wl_data_offer *offer) {
    (void)dd; (void)x; (void)y;
    DDDeviceState *t = data;
    t->enters++;
    t->entered_surface = surface;
    t->enter_serial = serial;
    if (offer != NULL) t->offer = offer;
    if (t->accept_on_enter && offer != NULL) {
        wl_data_offer_accept(offer, serial, DD_TEST_MIME);
        if (t->auto_target_actions != 0u) {
            wl_data_offer_set_actions(offer, t->auto_target_actions,
                                      t->auto_preferred);
        }
    }
}
static void dd_dd_leave(void *data, struct wl_data_device *dd) {
    (void)dd;
    ((DDDeviceState *)data)->leaves++;
}
static void dd_dd_motion(void *data, struct wl_data_device *dd, uint32_t time,
                         wl_fixed_t x, wl_fixed_t y) {
    (void)dd; (void)time; (void)x; (void)y;
    ((DDDeviceState *)data)->motions++;
}
static void dd_dd_drop(void *data, struct wl_data_device *dd) {
    (void)dd;
    ((DDDeviceState *)data)->drops++;
}
static void dd_dd_selection(void *data, struct wl_data_device *dd,
                            struct wl_data_offer *offer) {
    (void)dd;
    DDDeviceState *t = data;
    t->selection_events++;
    if (offer == NULL) t->selection_nulls++;
}
static const struct wl_data_device_listener dd_wl_dd_listener = {
    .data_offer = dd_dd_data_offer,
    .enter = dd_dd_enter,
    .leave = dd_dd_leave,
    .motion = dd_dd_motion,
    .drop = dd_dd_drop,
    .selection = dd_dd_selection,
};

static void dd_primary_offer_offer(void *data,
                                   struct zwp_primary_selection_offer_v1 *offer,
                                   const char *mime) {
    (void)offer;
    DDDeviceState *t = data;
    if (t->primary_mime_count < 4) {
        snprintf(t->primary_mimes[t->primary_mime_count], 64, "%s",
                 mime != NULL ? mime : "");
        t->primary_mime_count++;
    }
}
static const struct zwp_primary_selection_offer_v1_listener dd_primary_offer_listener = {
    .offer = dd_primary_offer_offer,
};
static void dd_primary_device_offer(void *data,
                                    struct zwp_primary_selection_device_v1 *dev,
                                    struct zwp_primary_selection_offer_v1 *offer) {
    (void)dev;
    DDDeviceState *t = data;
    t->primary_offers++;
    t->primary_offer = offer;
    t->primary_mime_count = 0;
    if (offer != NULL) {
        dd_primary_offer_add_listener(offer, &dd_primary_offer_listener, t);
    }
}
static void dd_primary_device_selection(void *data,
                                        struct zwp_primary_selection_device_v1 *dev,
                                        struct zwp_primary_selection_offer_v1 *offer) {
    (void)dev;
    DDDeviceState *t = data;
    t->primary_selections++;
    if (offer == NULL) {
        t->primary_selection_nulls++;
        t->primary_selection_offer = NULL;
    } else {
        t->primary_selection_offer = offer;
    }
}
static const struct zwp_primary_selection_device_v1_listener dd_primary_device_listener = {
    .data_offer = dd_primary_device_offer,
    .selection = dd_primary_device_selection,
};

static void dd_ctl_offer_store(DDCtlOffer *o, const char *mime) {
    if (o->mime_count < 4) {
        snprintf(o->mimes[o->mime_count], 64, "%s", mime != NULL ? mime : "");
        o->mime_count++;
    }
}
static void dd_ext_offer_offer(void *data, struct ext_data_control_offer_v1 *offer,
                               const char *mime) {
    (void)offer;
    dd_ctl_offer_store(data, mime);
}
static void dd_wlr_offer_offer(void *data, struct zwlr_data_control_offer_v1 *offer,
                               const char *mime) {
    (void)offer;
    dd_ctl_offer_store(data, mime);
}
static const struct ext_data_control_offer_v1_listener dd_ext_offer_listener = {
    .offer = dd_ext_offer_offer,
};
static const struct zwlr_data_control_offer_v1_listener dd_wlr_offer_listener = {
    .offer = dd_wlr_offer_offer,
};

static DDCtlOffer *dd_ctl_new_offer(DDDeviceState *t, void *proxy) {
    if (t->ctl_offer_count >= 4) return NULL;
    DDCtlOffer *o = &t->ctl_offers[t->ctl_offer_count++];
    memset(o, 0, sizeof *o);
    o->proxy = proxy;
    t->ctl_last = o;
    return o;
}
static DDCtlOffer *dd_ctl_find_offer(DDDeviceState *t, void *proxy) {
    if (proxy == NULL) return NULL;
    for (int i = 0; i < t->ctl_offer_count; i++) {
        if (t->ctl_offers[i].proxy == proxy) return &t->ctl_offers[i];
    }
    return NULL;
}
static void dd_ctl_set_selection(DDDeviceState *t, void *proxy) {
    t->ctl_selections++;
    if (proxy == NULL) {
        t->ctl_selection_nulls++;
        t->ctl_selection = NULL;
    } else {
        t->ctl_selection = dd_ctl_find_offer(t, proxy);
    }
}
static void dd_ctl_set_primary(DDDeviceState *t, void *proxy) {
    t->ctl_primary_events++;
    if (proxy == NULL) {
        t->ctl_primary_nulls++;
        t->ctl_primary = NULL;
    } else {
        t->ctl_primary = dd_ctl_find_offer(t, proxy);
    }
}
static void dd_ext_device_offer(void *data, struct ext_data_control_device_v1 *dev,
                                struct ext_data_control_offer_v1 *offer) {
    (void)dev;
    DDDeviceState *t = data;
    DDCtlOffer *o = dd_ctl_new_offer(t, (void *)offer);
    if (o != NULL) {
        ext_data_control_offer_v1_add_listener(offer, &dd_ext_offer_listener, o);
    }
}
static void dd_ext_device_selection(void *data, struct ext_data_control_device_v1 *dev,
                                    struct ext_data_control_offer_v1 *offer) {
    (void)dev;
    dd_ctl_set_selection(data, (void *)offer);
}
static void dd_ext_device_primary(void *data, struct ext_data_control_device_v1 *dev,
                                  struct ext_data_control_offer_v1 *offer) {
    (void)dev;
    dd_ctl_set_primary(data, (void *)offer);
}
static void dd_ext_device_finished(void *data, struct ext_data_control_device_v1 *dev) {
    (void)data; (void)dev;
}
static const struct ext_data_control_device_v1_listener dd_ext_device_listener = {
    .data_offer = dd_ext_device_offer,
    .selection = dd_ext_device_selection,
    .primary_selection = dd_ext_device_primary,
    .finished = dd_ext_device_finished,
};

static void dd_wlr_device_offer(void *data, struct zwlr_data_control_device_v1 *dev,
                                struct zwlr_data_control_offer_v1 *offer) {
    (void)dev;
    DDDeviceState *t = data;
    DDCtlOffer *o = dd_ctl_new_offer(t, (void *)offer);
    if (o != NULL) {
        zwlr_data_control_offer_v1_add_listener(offer, &dd_wlr_offer_listener, o);
    }
}
static void dd_wlr_device_selection(void *data, struct zwlr_data_control_device_v1 *dev,
                                    struct zwlr_data_control_offer_v1 *offer) {
    (void)dev;
    dd_ctl_set_selection(data, (void *)offer);
}
static void dd_wlr_device_primary(void *data, struct zwlr_data_control_device_v1 *dev,
                                  struct zwlr_data_control_offer_v1 *offer) {
    (void)dev;
    dd_ctl_set_primary(data, (void *)offer);
}
static void dd_wlr_device_finished(void *data, struct zwlr_data_control_device_v1 *dev) {
    (void)data; (void)dev;
}
static const struct zwlr_data_control_device_v1_listener dd_wlr_device_listener = {
    .data_offer = dd_wlr_device_offer,
    .selection = dd_wlr_device_selection,
    .primary_selection = dd_wlr_device_primary,
    .finished = dd_wlr_device_finished,
};

static void dd_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    DDClient *c = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   version < 5u ? version : 5u);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        if ((c->bind_flags & DD_BIND_DDM) != 0u) {
            c->ddm = wl_registry_bind(reg, name, &wl_data_device_manager_interface,
                                      version < 3u ? version : 3u);
        }
    } else if (strcmp(iface, zwp_primary_selection_device_manager_v1_interface.name) == 0) {
        if ((c->bind_flags & DD_BIND_PRIMARY) != 0u) {
            c->primary_mgr = wl_registry_bind(
                reg, name, &zwp_primary_selection_device_manager_v1_interface, 1u);
        }
    } else if (strcmp(iface, ext_data_control_manager_v1_interface.name) == 0) {
        if ((c->bind_flags & DD_BIND_EXT) != 0u) {
            c->ext_mgr = wl_registry_bind(
                reg, name, &ext_data_control_manager_v1_interface, 1u);
        }
    } else if (strcmp(iface, zwlr_data_control_manager_v1_interface.name) == 0) {
        if ((c->bind_flags & DD_BIND_WLR) != 0u) {
            uint32_t want = c->wlr_version != 0u ? c->wlr_version : 2u;
            if (want > version) want = version;
            c->wlr_mgr = wl_registry_bind(
                reg, name, &zwlr_data_control_manager_v1_interface, want);
        }
    }
}
static void dd_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener dd_registry_listener = {
    .global = dd_registry_global,
    .global_remove = dd_registry_remove,
};

static int dd_open(WmwlHost *h, DDClient *c, unsigned flags, uint32_t wlr_version) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->bind_flags = flags;
    c->wlr_version = wlr_version;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) return 0;
    c->registry = wl_display_get_registry(c->display);
    wl_registry_add_listener(c->registry, &dd_registry_listener, c);
    if (!dd_pump(c, 6)) return 0;
    return c->compositor != NULL && c->xdg != NULL && c->shm != NULL &&
        c->seat != NULL;
}

static void dd_close(DDClient *c) {
    if (c == NULL || c->display == NULL) return;
    wl_display_flush(c->display);
    wl_display_disconnect(c->display);
    c->display = NULL;
    for (int i = 0; i < 4; i++) host_pump_events(c->host);
}

static int dd_bind_data_device(DDClient *c, DDDeviceState *st) {
    if (c->ddm == NULL || c->seat == NULL) return 0;
    c->dev = wl_data_device_manager_get_data_device(c->ddm, c->seat);
    if (c->dev == NULL) return 0;
    wl_data_device_add_listener(c->dev, &dd_wl_dd_listener, st);
    return 1;
}
static int dd_bind_primary_device(DDClient *c, DDDeviceState *st) {
    if (c->primary_mgr == NULL || c->seat == NULL) return 0;
    c->primary_dev = dd_primary_manager_get_device(c->primary_mgr, c->seat);
    if (c->primary_dev == NULL) return 0;
    dd_primary_device_add_listener(
        c->primary_dev, &dd_primary_device_listener, st);
    return 1;
}
static int dd_bind_ext_device(DDClient *c, DDDeviceState *st) {
    if (c->ext_mgr == NULL || c->seat == NULL) return 0;
    c->ext_dev = ext_data_control_manager_v1_get_data_device(
        c->ext_mgr, c->seat);
    if (c->ext_dev == NULL) return 0;
    ext_data_control_device_v1_add_listener(c->ext_dev, &dd_ext_device_listener, st);
    return 1;
}
static int dd_bind_wlr_device(DDClient *c, DDDeviceState *st) {
    if (c->wlr_mgr == NULL || c->seat == NULL) return 0;
    c->wlr_dev = zwlr_data_control_manager_v1_get_data_device(
        c->wlr_mgr, c->seat);
    if (c->wlr_dev == NULL) return 0;
    zwlr_data_control_device_v1_add_listener(c->wlr_dev, &dd_wlr_device_listener, st);
    return 1;
}

static void dd_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener dd_xs_listener = {
    .configure = dd_xs_configure,
};
static void dd_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                            struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void dd_tl_close(void *data, struct xdg_toplevel *tl) {
    (void)data; (void)tl;
}
static void dd_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void dd_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener dd_tl_listener = {
    .configure = dd_tl_configure,
    .close = dd_tl_close,
    .configure_bounds = dd_tl_bounds,
    .wm_capabilities = dd_tl_caps,
};

static int dd_top_create(DDClient *c, DDToplevel *top, const char *title,
                         int32_t x, int32_t y, int32_t w, int32_t ht) {
    memset(top, 0, sizeof *top);
    top->shm_fd = -1;
    if (c->compositor == NULL || c->xdg == NULL || c->shm == NULL ||
        w <= 0 || ht <= 0) return 0;
    top->surface = wl_compositor_create_surface(c->compositor);
    if (top->surface == NULL) return 0;
    top->xs = xdg_wm_base_get_xdg_surface(c->xdg, top->surface);
    if (top->xs == NULL) return 0;
    xdg_surface_add_listener(top->xs, &dd_xs_listener, top);
    top->tl = xdg_surface_get_toplevel(top->xs);
    if (top->tl == NULL) return 0;
    xdg_toplevel_add_listener(top->tl, &dd_tl_listener, top);
    xdg_toplevel_set_title(top->tl, title);
    wl_surface_commit(top->surface);
    if (!dd_pump(c, 8)) return 0;
    WmwlEvent ev;
    int found = 0;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) {
            top->win = ev.win;
            found = 1;
            break;
        }
    }
    if (!found || top->win == 0u) return 0;
    if (!wmwl_configure(host_handle(), top->win, x, y, w, ht)) return 0;
    if (!wmwl_map(host_handle(), top->win)) return 0;
    if (!dd_pump(c, 8)) return 0;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)ht;
    int fd = memfd_create("instantwm-dd-shm", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    memset(data, 0x80, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return 0; }
    top->buffer = wl_shm_pool_create_buffer(pool, 0, w, ht, (int32_t)stride,
                                            WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (top->buffer == NULL) { munmap(data, size); close(fd); return 0; }
    top->shm_data = data;
    top->shm_size = size;
    top->shm_fd = fd;
    wl_surface_attach(top->surface, top->buffer, 0, 0);
    wl_surface_damage(top->surface, 0, 0, w, ht);
    wl_surface_commit(top->surface);
    if (!dd_pump(c, 4)) return 0;
    return 1;
}

static void dd_top_destroy(DDClient *c, DDToplevel *top) {
    if (c != NULL && c->display != NULL) {
        if (top->tl != NULL) { xdg_toplevel_destroy(top->tl); top->tl = NULL; }
        if (top->xs != NULL) { xdg_surface_destroy(top->xs); top->xs = NULL; }
        if (top->surface != NULL) { wl_surface_destroy(top->surface); top->surface = NULL; }
        if (top->buffer != NULL) { wl_buffer_destroy(top->buffer); top->buffer = NULL; }
        wl_display_flush(c->display);
    }
    if (top->shm_data != NULL && top->shm_size > 0u) {
        munmap(top->shm_data, top->shm_size);
        top->shm_data = NULL;
    }
    if (top->shm_fd >= 0) {
        close(top->shm_fd);
        top->shm_fd = -1;
    }
}

static int dd_collect_pipe(DDClient *target, DDClient *source, int fd,
                           char *out, size_t cap) {
    fcntl(fd, F_SETFL, O_NONBLOCK);
    size_t got = 0;
    int eof = 0;
    uint64_t deadline = (uint64_t)now_ms() + 2000u;
    while ((uint64_t)now_ms() < deadline) {
        if (!dd_pump(target, 1)) break;
        if (source != NULL && !dd_pump(source, 2)) break;
        char buf[256];
        ssize_t n = read(fd, buf, sizeof buf);
        if (n > 0) {
            size_t take = (size_t)n;
            if (take > cap - 1u - got) take = cap - 1u - got;
            if (take > 0u) {
                memcpy(out + got, buf, take);
                got += take;
            }
            if (got >= cap - 1u) break;
        } else if (n == 0) {
            eof = 1;
            break;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
            break;
        }
    }
    close(fd);
    if (cap > 0u) out[got < cap ? got : cap - 1u] = '\0';
    if (got == 0u && !eof) return -1;
    return (int)got;
}

static int dd_mime_present(char mimes[4][64], int count, const char *want) {
    for (int i = 0; i < count; i++) {
        if (strcmp(mimes[i], want) == 0) return 1;
    }
    return 0;
}

static int dd_offer_receive_wl(DDClient *target, DDClient *source,
                               struct wl_data_offer *offer, const char *mime,
                               char *out, size_t cap) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    wl_data_offer_receive(offer, mime, fds[1]);
    close(fds[1]);
    return dd_collect_pipe(target, source, fds[0], out, cap);
}

static int dd_offer_receive_primary(DDClient *target, DDClient *source,
                                    struct zwp_primary_selection_offer_v1 *offer,
                                    const char *mime, char *out, size_t cap) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    dd_primary_offer_receive(offer, mime, fds[1]);
    close(fds[1]);
    return dd_collect_pipe(target, source, fds[0], out, cap);
}

static int dd_offer_receive_ext(DDClient *target, DDClient *source,
                                DDCtlOffer *offer, const char *mime,
                                char *out, size_t cap) {
    if (offer == NULL || offer->proxy == NULL) return -1;
    int fds[2];
    if (pipe(fds) != 0) return -1;
    ext_data_control_offer_v1_receive(
        (struct ext_data_control_offer_v1 *)offer->proxy, mime, fds[1]);
    close(fds[1]);
    return dd_collect_pipe(target, source, fds[0], out, cap);
}

static int dd_offer_receive_wlr(DDClient *target, DDClient *source,
                                DDCtlOffer *offer, const char *mime,
                                char *out, size_t cap) {
    if (offer == NULL || offer->proxy == NULL) return -1;
    int fds[2];
    if (pipe(fds) != 0) return -1;
    zwlr_data_control_offer_v1_receive(
        (struct zwlr_data_control_offer_v1 *)offer->proxy, mime, fds[1]);
    close(fds[1]);
    return dd_collect_pipe(target, source, fds[0], out, cap);
}

int32_t wmwl_test_data_device_selection(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    DDClient a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    DDDeviceState ta, tb;
    memset(&ta, 0, sizeof ta);
    memset(&tb, 0, sizeof tb);
    DDToplevel bt;
    memset(&bt, 0, sizeof bt);
    struct wl_data_source *s1 = NULL, *s2 = NULL, *s3 = NULL;
    struct zwp_primary_selection_source_v1 *ps1 = NULL, *ps2 = NULL;
    DDTestSource src1, src2, src3, psrc1, psrc2;
    memset(&src1, 0, sizeof src1);
    memset(&src2, 0, sizeof src2);
    memset(&src3, 0, sizeof src3);
    memset(&psrc1, 0, sizeof psrc1);
    memset(&psrc2, 0, sizeof psrc2);
    int32_t rc = 0;
    if (!dd_open(h, &a, DD_BIND_DDM | DD_BIND_PRIMARY, 0u)) goto out;
    if (!dd_open(h, &b, DD_BIND_DDM | DD_BIND_PRIMARY, 0u)) goto out;
    DD_CHECK(dd_top_create(&b, &bt, "dd-recipient", 0, 0, 160, 120));
    DD_CHECK(dd_bind_data_device(&a, &ta));
    DD_CHECK(dd_bind_data_device(&b, &tb));
    DD_CHECK(dd_bind_primary_device(&a, &ta));
    DD_CHECK(dd_bind_primary_device(&b, &tb));
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 4));
    DD_CHECK(wmwl_focus(handle, bt.win) == 1);
    DD_CHECK(dd_pump(&b, 4));
    DD_CHECK(tb.selection_events >= 1 && tb.selection_nulls >= 1 && tb.offer == NULL);
    int nulls_before = tb.selection_nulls;

    /* Client clipboard set, replacement, clear and receive. */
    s1 = wl_data_device_manager_create_data_source(a.ddm);
    DD_CHECK(s1 != NULL);
    snprintf(src1.text, sizeof src1.text, "%s", "clip-one");
    wl_data_source_add_listener(s1, &dd_wl_source_listener, &src1);
    wl_data_source_offer(s1, "text/plain;charset=utf-8");
    wl_data_device_set_selection(a.dev, s1, 1u);
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 6));
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_CLIENT);
    DD_CHECK(tb.offer != NULL);
    DD_CHECK(dd_mime_present(tb.mimes, tb.mime_count, "text/plain;charset=utf-8"));
    char buf[128];
    struct wl_data_offer *offer1 = tb.offer;
    DD_CHECK(dd_offer_receive_wl(&b, &a, offer1, "text/plain;charset=utf-8",
                                 buf, sizeof buf) == 8);
    DD_CHECK(strcmp(buf, "clip-one") == 0 && src1.send_events == 1);

    s2 = wl_data_device_manager_create_data_source(a.ddm);
    DD_CHECK(s2 != NULL);
    snprintf(src2.text, sizeof src2.text, "%s", "clip-two");
    wl_data_source_add_listener(s2, &dd_wl_source_listener, &src2);
    wl_data_source_offer(s2, DD_TEST_MIME);
    wl_data_device_set_selection(a.dev, s2, 2u);
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 6));
    DD_CHECK(src1.cancelled == 1);
    DD_CHECK(tb.offer != NULL && tb.offer != offer1);
    DD_CHECK(dd_mime_present(tb.mimes, tb.mime_count, DD_TEST_MIME));
    DD_CHECK(dd_offer_receive_wl(&b, &a, tb.offer, DD_TEST_MIME,
                                 buf, sizeof buf) == 8);
    DD_CHECK(strcmp(buf, "clip-two") == 0 && src2.send_events == 1);

    wl_data_device_set_selection(a.dev, NULL, 3u);
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 6));
    DD_CHECK(src2.cancelled == 1);
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_NONE);
    DD_CHECK(tb.selection_nulls == nulls_before + 1);

    /* Destroying the current source clears and broadcasts the selection. */
    s3 = wl_data_device_manager_create_data_source(a.ddm);
    DD_CHECK(s3 != NULL);
    snprintf(src3.text, sizeof src3.text, "%s", "clip-three");
    wl_data_source_add_listener(s3, &dd_wl_source_listener, &src3);
    wl_data_source_offer(s3, DD_TEST_MIME);
    wl_data_device_set_selection(a.dev, s3, 4u);
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 6));
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_CLIENT);
    DD_CHECK(tb.offer != NULL);
    nulls_before = tb.selection_nulls;
    wl_data_source_destroy(s3);
    s3 = NULL;
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 6));
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_NONE);
    DD_CHECK(tb.selection_nulls == nulls_before + 1);

    /* WM clipboard write, matching MIME read and primary rejection. */
    DD_CHECK(wmwl_selection_write(handle, 0, (const uint8_t *)"text/plain", 10u,
                                  (const uint8_t *)"wm-clip", 7u) == 1);
    DD_CHECK(wmwl_selection_write(handle, 1, (const uint8_t *)"text/plain", 10u,
                                  (const uint8_t *)"x", 1u) == 0);
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_WM);
    DD_CHECK(wmwl_selection_owner(handle, 1) == WLSEL_OWNER_NONE);
    DD_CHECK(dd_pump(&b, 6));
    DD_CHECK(tb.offer != NULL);
    DD_CHECK(dd_mime_present(tb.mimes, tb.mime_count, "text/plain"));
    DD_CHECK(dd_offer_receive_wl(&b, NULL, tb.offer, DD_TEST_MIME,
                                 buf, sizeof buf) == 7);
    DD_CHECK(strcmp(buf, "wm-clip") == 0);
    memset(buf, 0, sizeof buf);
    DD_CHECK(wmwl_selection_read(handle, 0, (const uint8_t *)"text/plain", 10u,
                                 (uint8_t *)buf, sizeof buf) == 7);
    DD_CHECK(strcmp(buf, "wm-clip") == 0);
    DD_CHECK(wmwl_selection_read(handle, 1, (const uint8_t *)"text/plain", 10u,
                                 (uint8_t *)buf, sizeof buf) == -1);

    /* Primary selection stays separate from the WM clipboard. */
    ps1 = dd_primary_manager_create_source(a.primary_mgr);
    DD_CHECK(ps1 != NULL);
    snprintf(psrc1.text, sizeof psrc1.text, "%s", "prim-clip");
    dd_primary_source_add_listener(ps1, &dd_primary_source_listener, &psrc1);
    dd_primary_source_offer(ps1, DD_TEST_MIME);
    dd_primary_device_set_selection(a.primary_dev, ps1, 1u);
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 6));
    DD_CHECK(wmwl_selection_owner(handle, 1) == WLSEL_OWNER_CLIENT);
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_WM);
    DD_CHECK(tb.primary_offer != NULL && tb.primary_selections > 0);
    DD_CHECK(dd_mime_present(tb.primary_mimes, tb.primary_mime_count, DD_TEST_MIME));
    struct zwp_primary_selection_offer_v1 *p_offer = tb.primary_selection_offer;
    DD_CHECK(p_offer != NULL);
    DD_CHECK(dd_offer_receive_primary(&b, &a, p_offer, DD_TEST_MIME,
                                      buf, sizeof buf) == 9);
    DD_CHECK(strcmp(buf, "prim-clip") == 0 && psrc1.send_events == 1);
    /* Clipboard WM bytes still readable through the clipboard offer. */
    memset(buf, 0, sizeof buf);
    DD_CHECK(dd_offer_receive_wl(&b, NULL, tb.offer, DD_TEST_MIME,
                                 buf, sizeof buf) == 7);
    DD_CHECK(strcmp(buf, "wm-clip") == 0);

    /* Clearing primary cancels its source but leaves clipboard WM-owned. */
    int primary_nulls = tb.primary_selection_nulls;
    dd_primary_device_set_selection(a.primary_dev, NULL, 2u);
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 6));
    DD_CHECK(wmwl_selection_owner(handle, 1) == WLSEL_OWNER_NONE);
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_WM);
    DD_CHECK(tb.primary_selection_nulls == primary_nulls + 1);
    DD_CHECK(psrc1.cancelled == 1);

    /* Primary source destruction also leaves the clipboard untouched. */
    ps2 = dd_primary_manager_create_source(a.primary_mgr);
    DD_CHECK(ps2 != NULL);
    snprintf(psrc2.text, sizeof psrc2.text, "%s", "prim-two");
    dd_primary_source_add_listener(ps2, &dd_primary_source_listener, &psrc2);
    dd_primary_source_offer(ps2, DD_TEST_MIME);
    dd_primary_device_set_selection(a.primary_dev, ps2, 3u);
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 6));
    DD_CHECK(wmwl_selection_owner(handle, 1) == WLSEL_OWNER_CLIENT);
    primary_nulls = tb.primary_selection_nulls;
    dd_primary_source_destroy(ps2);
    ps2 = NULL;
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 6));
    DD_CHECK(wmwl_selection_owner(handle, 1) == WLSEL_OWNER_NONE);
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_WM);
    DD_CHECK(tb.primary_selection_nulls == primary_nulls + 1);

    rc = 1;
out:
    if (s1 != NULL) wl_data_source_destroy(s1);
    if (s2 != NULL) wl_data_source_destroy(s2);
    if (s3 != NULL) wl_data_source_destroy(s3);
    if (ps1 != NULL) dd_primary_source_destroy(ps1);
    if (ps2 != NULL) dd_primary_source_destroy(ps2);
    if (a.display != NULL) { wl_display_flush(a.display); dd_pump(&a, 2); }
    if (b.display != NULL) { wl_display_flush(b.display); dd_pump(&b, 2); }
    dd_top_destroy(&b, &bt);
    dd_close(&a);
    dd_close(&b);
    return rc;
}

int32_t wmwl_test_data_control_delivery(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    DDClient a, c, d, e;
    memset(&a, 0, sizeof a);
    memset(&c, 0, sizeof c);
    memset(&d, 0, sizeof d);
    memset(&e, 0, sizeof e);
    DDDeviceState ta, tc, td, te;
    memset(&ta, 0, sizeof ta);
    memset(&tc, 0, sizeof tc);
    memset(&td, 0, sizeof td);
    memset(&te, 0, sizeof te);
    struct zwp_primary_selection_source_v1 *ps = NULL;
    struct ext_data_control_source_v1 *ext_src = NULL;
    struct zwlr_data_control_source_v1 *wlr_src = NULL;
    DDTestSource psrc, esrc, wsrc;
    memset(&psrc, 0, sizeof psrc);
    memset(&esrc, 0, sizeof esrc);
    memset(&wsrc, 0, sizeof wsrc);
    int32_t rc = 0;
    DD_CHECK(dd_open(h, &a, DD_BIND_PRIMARY, 0u));
    DD_CHECK(dd_open(h, &c, DD_BIND_EXT, 0u));
    DD_CHECK(dd_open(h, &d, DD_BIND_WLR, 1u));
    DD_CHECK(dd_open(h, &e, DD_BIND_WLR, 2u));
    DD_CHECK(dd_bind_primary_device(&a, &ta));
    DD_CHECK(c.ext_mgr != NULL && d.wlr_mgr != NULL && e.wlr_mgr != NULL);

    ps = dd_primary_manager_create_source(a.primary_mgr);
    DD_CHECK(ps != NULL);
    snprintf(psrc.text, sizeof psrc.text, "%s", "control-primary");
    dd_primary_source_add_listener(ps, &dd_primary_source_listener, &psrc);
    dd_primary_source_offer(ps, DD_TEST_MIME);
    dd_primary_device_set_selection(a.primary_dev, ps, 1u);
    DD_CHECK(dd_pump(&a, 4));
    DD_CHECK(wmwl_selection_write(handle, 0, (const uint8_t *)"text/plain", 10u,
                                  (const uint8_t *)"wm-clip", 7u) == 1);
    char buf[128];

    /* ext data-control device receives clipboard and primary on bind even
     * though no client holds keyboard focus. */
    DD_CHECK(dd_bind_ext_device(&c, &tc));
    DD_CHECK(dd_pump(&c, 6));
    DD_CHECK(tc.ctl_selections >= 1 && tc.ctl_selection != NULL);
    DD_CHECK(dd_mime_present(tc.ctl_selection->mimes, tc.ctl_selection->mime_count,
                             DD_TEST_MIME));
    DD_CHECK(tc.ctl_primary_events >= 1 && tc.ctl_primary != NULL);
    DD_CHECK(dd_mime_present(tc.ctl_primary->mimes, tc.ctl_primary->mime_count,
                             DD_TEST_MIME));
    DD_CHECK(dd_offer_receive_ext(&c, NULL, tc.ctl_selection, DD_TEST_MIME,
                                  buf, sizeof buf) == 7);
    DD_CHECK(strcmp(buf, "wm-clip") == 0);
    memset(buf, 0, sizeof buf);
    DD_CHECK(dd_offer_receive_ext(&c, &a, tc.ctl_primary, DD_TEST_MIME,
                                  buf, sizeof buf) == 15);
    DD_CHECK(strcmp(buf, "control-primary") == 0 && psrc.send_events == 1);

    /* wlr device v1 receives clipboard but no primary_selection event. */
    DD_CHECK(dd_bind_wlr_device(&d, &td));
    DD_CHECK(dd_pump(&d, 6));
    DD_CHECK(td.ctl_selections >= 1 && td.ctl_selection != NULL);
    DD_CHECK(dd_mime_present(td.ctl_selection->mimes, td.ctl_selection->mime_count,
                             DD_TEST_MIME));
    DD_CHECK(td.ctl_primary_events == 0 && td.ctl_primary == NULL);
    memset(buf, 0, sizeof buf);
    DD_CHECK(dd_offer_receive_wlr(&d, NULL, td.ctl_selection, DD_TEST_MIME,
                                  buf, sizeof buf) == 7);
    DD_CHECK(strcmp(buf, "wm-clip") == 0);

    /* wlr device v2 receives both selections. */
    DD_CHECK(dd_bind_wlr_device(&e, &te));
    DD_CHECK(dd_pump(&e, 6));
    DD_CHECK(te.ctl_selections >= 1 && te.ctl_selection != NULL);
    DD_CHECK(te.ctl_primary_events >= 1 && te.ctl_primary != NULL);
    DD_CHECK(dd_mime_present(te.ctl_primary->mimes, te.ctl_primary->mime_count,
                             DD_TEST_MIME));
    memset(buf, 0, sizeof buf);
    DD_CHECK(dd_offer_receive_wlr(&e, &a, te.ctl_primary, DD_TEST_MIME,
                                  buf, sizeof buf) == 15);
    DD_CHECK(strcmp(buf, "control-primary") == 0 && psrc.send_events == 2);

    /* Clearing primary reaches ext/v2 devices, stays suppressed on wlr v1. */
    int e_primary_nulls = te.ctl_primary_nulls;
    dd_primary_device_set_selection(a.primary_dev, NULL, 2u);
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&c, 4) && dd_pump(&d, 4) && dd_pump(&e, 4));
    DD_CHECK(wmwl_selection_owner(handle, 1) == WLSEL_OWNER_NONE);
    DD_CHECK(td.ctl_primary_events == 0);
    DD_CHECK(te.ctl_primary_nulls == e_primary_nulls + 1);
    DD_CHECK(psrc.cancelled == 1);

    /* A privileged data-control source is delivered to its own device. */
    ext_src = ext_data_control_manager_v1_create_data_source(c.ext_mgr);
    DD_CHECK(ext_src != NULL);
    snprintf(esrc.text, sizeof esrc.text, "%s", "ext-self");
    ext_data_control_source_v1_add_listener(ext_src, &dd_ext_source_listener, &esrc);
    ext_data_control_source_v1_offer(ext_src, DD_TEST_MIME);
    int c_selections = tc.ctl_selections;
    ext_data_control_device_v1_set_selection(c.ext_dev, ext_src);
    DD_CHECK(dd_pump(&c, 6) && dd_pump(&d, 4) && dd_pump(&e, 4));
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_CLIENT);
    DD_CHECK(tc.ctl_selections == c_selections + 1);
    DD_CHECK(tc.ctl_selection != NULL);
    DDCtlOffer *ext_offer = tc.ctl_selection;
    memset(buf, 0, sizeof buf);
    DD_CHECK(dd_offer_receive_ext(&c, &c, ext_offer, DD_TEST_MIME,
                                  buf, sizeof buf) == 8);
    DD_CHECK(strcmp(buf, "ext-self") == 0 && esrc.send_events == 1);

    /* Destroying the source broadcasts NULL and makes the old offer stale. */
    int c_nulls = tc.ctl_selection_nulls;
    ext_data_control_source_v1_destroy(ext_src);
    ext_src = NULL;
    DD_CHECK(dd_pump(&c, 6) && dd_pump(&d, 4) && dd_pump(&e, 4));
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_NONE);
    DD_CHECK(tc.ctl_selection_nulls == c_nulls + 1);
    DD_CHECK(dd_offer_receive_ext(&c, NULL, ext_offer, DD_TEST_MIME,
                                 buf, sizeof buf) == 0);

    /* wlr data-control source interoperability on a v2 device. */
    wlr_src = zwlr_data_control_manager_v1_create_data_source(e.wlr_mgr);
    DD_CHECK(wlr_src != NULL);
    snprintf(wsrc.text, sizeof wsrc.text, "%s", "wlr-self");
    zwlr_data_control_source_v1_add_listener(wlr_src, &dd_wlr_source_listener, &wsrc);
    zwlr_data_control_source_v1_offer(wlr_src, DD_TEST_MIME);
    int e_selections = te.ctl_selections;
    zwlr_data_control_device_v1_set_selection(e.wlr_dev, wlr_src);
    DD_CHECK(dd_pump(&e, 6));
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_CLIENT);
    DD_CHECK(te.ctl_selections == e_selections + 1 && te.ctl_selection != NULL);
    DDCtlOffer *wlr_offer = te.ctl_selection;
    memset(buf, 0, sizeof buf);
    DD_CHECK(dd_offer_receive_wlr(&e, &e, wlr_offer, DD_TEST_MIME,
                                  buf, sizeof buf) == 8);
    DD_CHECK(strcmp(buf, "wlr-self") == 0 && wsrc.send_events == 1);
    zwlr_data_control_source_v1_destroy(wlr_src);
    wlr_src = NULL;
    DD_CHECK(dd_pump(&e, 4));
    DD_CHECK(wmwl_selection_owner(handle, 0) == WLSEL_OWNER_NONE);

    /* Destroyed data-control device stops receiving future broadcasts. */
    int c_events = tc.ctl_selections;
    ext_data_control_device_v1_destroy(c.ext_dev);
    c.ext_dev = NULL;
    DD_CHECK(dd_pump(&c, 4));
    DD_CHECK(wmwl_selection_write(handle, 0, (const uint8_t *)"text/plain", 10u,
                                  (const uint8_t *)"post-destroy", 12u) == 1);
    DD_CHECK(dd_pump(&c, 4));
    DD_CHECK(tc.ctl_selections == c_events);
    DD_CHECK(wl_display_get_error(c.display) == 0);
    rc = 1;
out:
    if (ps != NULL) dd_primary_source_destroy(ps);
    if (ext_src != NULL) ext_data_control_source_v1_destroy(ext_src);
    if (wlr_src != NULL) zwlr_data_control_source_v1_destroy(wlr_src);
    for (int i = 0; i < 4; i++) {
        DDClient *cs = i == 0 ? &a : i == 1 ? &c : i == 2 ? &d : &e;
        if (cs->display != NULL) { wl_display_flush(cs->display); dd_pump(cs, 2); }
    }
    dd_close(&a);
    dd_close(&c);
    dd_close(&d);
    dd_close(&e);
    return rc;
}

int32_t wmwl_test_data_drag_lifecycle(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    DDClient a, b, c;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    memset(&c, 0, sizeof c);
    DDDeviceState ta, tb, tc;
    memset(&ta, 0, sizeof ta);
    memset(&tb, 0, sizeof tb);
    memset(&tc, 0, sizeof tc);
    DDToplevel atop, btop, ctop;
    memset(&atop, 0, sizeof atop);
    memset(&btop, 0, sizeof btop);
    memset(&ctop, 0, sizeof ctop);
    struct wl_data_source *src1 = NULL, *src2 = NULL, *src3 = NULL;
    DDTestSource s1, s2, s3;
    memset(&s1, 0, sizeof s1);
    memset(&s2, 0, sizeof s2);
    memset(&s3, 0, sizeof s3);
    int32_t rc = 0;
    DD_CHECK(dd_open(h, &a, DD_BIND_DDM, 0u));
    DD_CHECK(dd_open(h, &b, DD_BIND_DDM, 0u));
    DD_CHECK(dd_open(h, &c, DD_BIND_DDM, 0u));
    DD_CHECK(dd_top_create(&b, &btop, "dd-drop-target", 100, 100, 200, 200));
    DD_CHECK(dd_top_create(&a, &atop, "dd-drag-source", 20, 20, 80, 60));
    tb.accept_on_enter = 1;
    tb.auto_target_actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    tb.auto_preferred = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    DD_CHECK(dd_bind_data_device(&a, &ta));
    DD_CHECK(dd_bind_data_device(&b, &tb));
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 4));

    /* Start drag, enter target, negotiate MIME/actions and motion. */
    src1 = wl_data_device_manager_create_data_source(a.ddm);
    DD_CHECK(src1 != NULL);
    snprintf(s1.text, sizeof s1.text, "%s", "drag-one");
    wl_data_source_add_listener(src1, &dd_wl_source_listener, &s1);
    wl_data_source_offer(src1, DD_TEST_MIME);
    wl_data_source_set_actions(src1, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl_data_device_start_drag(a.dev, src1, atop.surface, NULL, 1u);
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 4));
    DD_CHECK(wmwl_test_inject_pointer(handle, 150, 150, 0u, 0) == 1);
    DD_CHECK(dd_pump(&b, 6) && dd_pump(&a, 6));
    DD_CHECK(tb.enters >= 1 && tb.entered_surface == btop.surface &&
             tb.offer != NULL);
    DD_CHECK(tb.has_source_actions &&
             tb.source_actions == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    DD_CHECK(s1.target_events >= 1 && strcmp(s1.last_target, DD_TEST_MIME) == 0);
    DD_CHECK(s1.action_events >= 1 &&
             s1.last_action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    DD_CHECK(tb.action_events >= 1 &&
             tb.action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    int motions_before = tb.motions;
    DD_CHECK(wmwl_test_inject_pointer(handle, 160, 160, 0u, 0) == 1);
    DD_CHECK(dd_pump(&b, 4));
    DD_CHECK(tb.motions > motions_before);

    /* Leaving the target revokes the hover offer; re-entry creates a new one. */
    struct wl_data_offer *offer1 = tb.offer;
    int leaves_before = tb.leaves;
    DD_CHECK(wmwl_test_inject_pointer(handle, 500, 500, 0u, 0) == 1);
    DD_CHECK(dd_pump(&b, 4));
    DD_CHECK(tb.leaves == leaves_before + 1);
    char buf[128];
    DD_CHECK(dd_offer_receive_wl(&b, NULL, offer1, DD_TEST_MIME,
                                 buf, sizeof buf) == 0);
    int enters_before = tb.enters;
    DD_CHECK(wmwl_test_inject_pointer(handle, 150, 150, 0u, 0) == 1);
    DD_CHECK(dd_pump(&b, 6) && dd_pump(&a, 6));
    DD_CHECK(tb.enters == enters_before + 1 && tb.offer != NULL &&
             tb.offer != offer1);

    /* Modern drop awaits finish; transfer works before finish; repeat finish
     * is a stale no-op. */
    int drops_before = tb.drops;
    leaves_before = tb.leaves;
    struct wl_data_offer *drop_offer = tb.offer;
    DD_CHECK(wmwl_test_inject_pointer(
        handle, 150, 150, BTN_LEFT, 0) == 1);
    DD_CHECK(dd_pump(&a, 6) && dd_pump(&b, 6));
    DD_CHECK(tb.drops == drops_before + 1);
    DD_CHECK(tb.leaves == leaves_before + 1);
    DD_CHECK(s1.drop_performed == 1 && s1.finished == 0);
    memset(buf, 0, sizeof buf);
    DD_CHECK(dd_offer_receive_wl(&b, &a, drop_offer, DD_TEST_MIME,
                                 buf, sizeof buf) == 8);
    DD_CHECK(strcmp(buf, "drag-one") == 0 && s1.send_events == 1);
    wl_data_offer_finish(drop_offer);
    DD_CHECK(dd_pump(&b, 6) && dd_pump(&a, 6));
    DD_CHECK(s1.finished == 1);
    wl_data_offer_finish(drop_offer);
    DD_CHECK(dd_pump(&b, 4) && dd_pump(&a, 4));
    DD_CHECK(wl_display_get_error(b.display) == 0 && s1.finished == 1);
    wl_data_offer_destroy(drop_offer);
    DD_CHECK(dd_pump(&b, 2));

    /* Source destruction mid-drag revokes the offer and stops motion. */
    src2 = wl_data_device_manager_create_data_source(a.ddm);
    DD_CHECK(src2 != NULL);
    snprintf(s2.text, sizeof s2.text, "%s", "drag-two");
    wl_data_source_add_listener(src2, &dd_wl_source_listener, &s2);
    wl_data_source_offer(src2, DD_TEST_MIME);
    wl_data_source_set_actions(src2, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl_data_device_start_drag(a.dev, src2, atop.surface, NULL, 2u);
    DD_CHECK(dd_pump(&a, 4));
    enters_before = tb.enters;
    DD_CHECK(wmwl_test_inject_pointer(handle, 150, 150, 0u, 0) == 1);
    DD_CHECK(dd_pump(&b, 6) && dd_pump(&a, 6));
    DD_CHECK(tb.enters == enters_before + 1 && tb.offer != NULL);
    struct wl_data_offer *offer2 = tb.offer;
    int motions2 = tb.motions;
    int leaves2 = tb.leaves;
    int enters2 = tb.enters;
    wl_data_source_destroy(src2);
    src2 = NULL;
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 4));
    DD_CHECK(dd_offer_receive_wl(&b, NULL, offer2, DD_TEST_MIME,
                                 buf, sizeof buf) == 0);
    DD_CHECK(wmwl_test_inject_pointer(handle, 160, 160, 0u, 0) == 1);
    DD_CHECK(dd_pump(&b, 4) && dd_pump(&a, 4));
    DD_CHECK(tb.motions == motions2 && tb.enters == enters2 &&
             tb.leaves == leaves2);

    /* Late data-device bind over the current drag focus re-enters. */
    DD_CHECK(dd_top_create(&c, &ctop, "dd-late-target", 100, 100, 200, 200));
    DD_CHECK(wmwl_raise(handle, ctop.win) == 1);
    tc.accept_on_enter = 1;
    tc.auto_target_actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    tc.auto_preferred = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    src3 = wl_data_device_manager_create_data_source(a.ddm);
    DD_CHECK(src3 != NULL);
    snprintf(s3.text, sizeof s3.text, "%s", "drag-three");
    wl_data_source_add_listener(src3, &dd_wl_source_listener, &s3);
    wl_data_source_offer(src3, DD_TEST_MIME);
    wl_data_source_set_actions(src3, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl_data_device_start_drag(a.dev, src3, atop.surface, NULL, 3u);
    DD_CHECK(dd_pump(&a, 4));
    DD_CHECK(wmwl_test_inject_pointer(handle, 150, 150, 0u, 0) == 1);
    DD_CHECK(dd_pump(&c, 4) && dd_pump(&a, 4));
    int b_enters = tb.enters;
    DD_CHECK(dd_bind_data_device(&c, &tc));
    DD_CHECK(dd_pump(&c, 8) && dd_pump(&a, 8));
    DD_CHECK(tc.enters == 1 && tc.offer != NULL &&
             tc.entered_surface == ctop.surface);
    DD_CHECK(tb.enters == b_enters);
    DD_CHECK(tc.has_source_actions &&
             tc.source_actions == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    DD_CHECK(s3.target_events >= 1 &&
             s3.last_action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    DD_CHECK(wmwl_test_inject_pointer(
        handle, 150, 150, BTN_LEFT, 0) == 1);
    DD_CHECK(dd_pump(&a, 6) && dd_pump(&c, 6));
    DD_CHECK(tc.drops >= 1);
    DD_CHECK(s3.drop_performed == 1 && s3.finished == 0);
    wl_data_offer_finish(tc.offer);
    DD_CHECK(dd_pump(&c, 6) && dd_pump(&a, 6));
    DD_CHECK(s3.finished == 1);
    rc = 1;
out:
    if (src1 != NULL) wl_data_source_destroy(src1);
    if (src2 != NULL) wl_data_source_destroy(src2);
    if (src3 != NULL) wl_data_source_destroy(src3);
    if (a.display != NULL) { wl_display_flush(a.display); dd_pump(&a, 2); }
    if (b.display != NULL) { wl_display_flush(b.display); dd_pump(&b, 2); }
    if (c.display != NULL) { wl_display_flush(c.display); dd_pump(&c, 2); }
    dd_top_destroy(&a, &atop);
    dd_top_destroy(&b, &btop);
    dd_top_destroy(&c, &ctop);
    dd_close(&a);
    dd_close(&b);
    dd_close(&c);
    return rc;
}
