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

/* --- Blood selection/DnD hooks (backend/selection.blood) ------------------
 * Owner changes and DnD focus transitions are rare, so the host reports them
 * to Blood when the hooks are installed (host_hooks_install). The XWayland bridge always has a Blood default. Other slots start
 * NULL; every call site keeps the matching C fallback for that window and the
 * native tests cross-check both. */
extern uint64_t wmwl_selection_step(uint32_t owner, uint32_t event);
WmwlSelectionStepFn g_wmwl_selection_step = wmwl_selection_step;
WmwlSelectionOwnerFn g_wmwl_selection_owner_step = NULL;
WmwlSelectionReceivesFn g_wmwl_selection_device_receives = NULL;
WmwlSelectionMimeFn g_wmwl_selection_mime_match = NULL;
WmwlDndFocusFn g_wmwl_dnd_focus_step = NULL;
WmwlDndDropFn g_wmwl_dnd_drop_step = NULL;

void wmwl_set_selection_hooks(WmwlSelectionStepFn step, WmwlSelectionOwnerFn owner,
                              WmwlSelectionReceivesFn receives, WmwlSelectionMimeFn mime,
                              WmwlDndFocusFn dnd_focus, WmwlDndDropFn dnd_drop) {
    g_wmwl_selection_step = step ? step : wmwl_selection_step;
    g_wmwl_selection_owner_step = owner;
    g_wmwl_selection_device_receives = receives;
    g_wmwl_selection_mime_match = mime;
    g_wmwl_dnd_focus_step = dnd_focus;
    g_wmwl_dnd_drop_step = dnd_drop;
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
    int dnd;
    int in_flight;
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

/* MIME matching: compare the media type before any ';' parameters, matching
 * mime_matches in wayland.blood (C fallback plus installed Blood hook). */
static int mime_matches_ref(const uint8_t *offered, size_t offered_len,
                            const uint8_t *requested, size_t requested_len) {
    if (offered == NULL || requested == NULL) return 0;
    size_t ol = 0;
    while (ol < offered_len && offered[ol] != ';') ol++;
    size_t rl = 0;
    while (rl < requested_len && requested[rl] != ';') rl++;
    if (ol != rl) return 0;
    for (size_t i = 0; i < ol; i++) {
        if (offered[i] != requested[i]) return 0;
    }
    return 1;
}

static int mime_match_apply(int use_hook, const char *offered, const char *requested) {
    if (offered == NULL || requested == NULL) return 0;
    size_t ol = strlen(offered);
    size_t rl = strlen(requested);
    if (use_hook && g_wmwl_selection_mime_match != NULL) {
        return g_wmwl_selection_mime_match((const uint8_t *)offered, ol,
                                           (const uint8_t *)requested, rl) != 0 ? 1 : 0;
    }
    return mime_matches_ref((const uint8_t *)offered, ol,
                            (const uint8_t *)requested, rl);
}

static int mime_offered(WmwlDataSource *src, const char *mime) {
    if (src == NULL || mime == NULL) return 0;
    for (int i = 0; i < src->mime_count; i++) {
        if (mime_match_apply(1, src->mimes[i], mime)) return 1;
    }
    return 0;
}

int32_t wmwl_test_selection_mime_match(const uint8_t *offered, size_t offered_len,
                                       const uint8_t *requested, size_t requested_len) {
    if (g_wmwl_selection_mime_match != NULL) {
        return g_wmwl_selection_mime_match(offered, offered_len, requested, requested_len) != 0 ? 1 : 0;
    }
    return mime_matches_ref(offered, offered_len, requested, requested_len);
}

int32_t wmwl_test_selection_mime_match_fallback(const uint8_t *offered, size_t offered_len,
                                                const uint8_t *requested, size_t requested_len) {
    return mime_matches_ref(offered, offered_len, requested, requested_len);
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
    } else if (wm_owned && h->wm_clip_mime != NULL) {
        offer_send_mime(off, h->wm_clip_mime);
    }
}

static void data_offer_impl_install(WmwlDataOffer *off);

/* --- Selection ownership and broadcast model (backend/selection.blood) --- */

static uint32_t selection_device_receives_ref(uint32_t primary, uint32_t kind) {
    return kind == WM_DATA_EXT_CONTROL || kind == WM_DATA_WLR_CONTROL ||
           kind == (primary ? WM_DATA_PRIMARY : WM_DATA_WL);
}

static uint32_t selection_device_receives_apply(int use_hook, uint32_t primary, uint32_t kind) {
    if (use_hook && g_wmwl_selection_device_receives != NULL) {
        return g_wmwl_selection_device_receives(primary, kind) != 0u ? 1u : 0u;
    }
    return selection_device_receives_ref(primary, kind);
}

uint32_t wmwl_test_selection_device_receives(uint32_t primary, uint32_t kind) {
    return selection_device_receives_apply(1, primary, kind);
}

uint32_t wmwl_test_selection_device_receives_fallback(uint32_t primary, uint32_t kind) {
    return selection_device_receives_ref(primary, kind);
}

static uint64_t selection_owner_step_ref(uint32_t owner, uint32_t ev, uint32_t primary) {
    uint32_t cur = owner <= WLSEL_OWNER_WM ? owner : WLSEL_OWNER_NONE;
    uint32_t next = cur;
    uint32_t flags = WLSEL_ACT_NONE;
    switch (ev) {
    case WLSEL_EV_CLIENT_SET:
        next = WLSEL_OWNER_CLIENT;
        flags = WLSEL_ACT_BROADCAST;
        if (primary == 0u) flags |= WLSEL_ACT_CLEAR_WM | WLSEL_ACT_PUSH_XWL;
        if (cur == WLSEL_OWNER_CLIENT) flags |= WLSEL_ACT_CANCEL_OLD;
        break;
    case WLSEL_EV_CLIENT_SET_SAME:
        next = WLSEL_OWNER_CLIENT;
        flags = WLSEL_ACT_BROADCAST;
        if (primary == 0u) flags |= WLSEL_ACT_CLEAR_WM | WLSEL_ACT_PUSH_XWL;
        break;
    case WLSEL_EV_CLIENT_CLEAR:
        next = WLSEL_OWNER_NONE;
        flags = WLSEL_ACT_BROADCAST;
        if (primary == 0u) flags |= WLSEL_ACT_CLEAR_WM | WLSEL_ACT_PUSH_XWL;
        if (cur == WLSEL_OWNER_CLIENT) flags |= WLSEL_ACT_CANCEL_OLD;
        break;
    case WLSEL_EV_WM_SET:
        if (primary != 0u) {
            next = cur;
            flags = WLSEL_ACT_NONE;
        } else {
            next = WLSEL_OWNER_WM;
            flags = WLSEL_ACT_BROADCAST | WLSEL_ACT_CLEAR_WM | WLSEL_ACT_PUSH_XWL;
            if (cur == WLSEL_OWNER_CLIENT) flags |= WLSEL_ACT_CANCEL_OLD;
        }
        break;
    case WLSEL_EV_SOURCE_GONE:
        if (cur == WLSEL_OWNER_CLIENT) {
            next = WLSEL_OWNER_NONE;
            flags = WLSEL_ACT_BROADCAST;
        }
        break;
    default:
        break;
    }
    return (uint64_t)next | ((uint64_t)flags << 8u);
}

static uint64_t selection_owner_step_decide(int use_hook, uint32_t owner, uint32_t ev, uint32_t primary) {
    if (use_hook && g_wmwl_selection_owner_step != NULL) {
        return g_wmwl_selection_owner_step(owner, ev, primary);
    }
    return selection_owner_step_ref(owner, ev, primary);
}

uint64_t wmwl_test_selection_owner_step(uint32_t owner, uint32_t ev, uint32_t primary) {
    return selection_owner_step_decide(1, owner, ev, primary);
}

uint64_t wmwl_test_selection_owner_step_fallback(uint32_t owner, uint32_t ev, uint32_t primary) {
    return selection_owner_step_ref(owner, ev, primary);
}

static uint32_t selection_owner_code_of(WmwlHost *h, int primary) {
    if (primary) return h->primary_source != NULL ? WLSEL_OWNER_CLIENT : WLSEL_OWNER_NONE;
    if (h->selection_source != NULL) return WLSEL_OWNER_CLIENT;
    if (h->wm_clip_owned) return WLSEL_OWNER_WM;
    return WLSEL_OWNER_NONE;
}

static uint32_t selection_owner_flags(WmwlHost *h, int primary, uint32_t ev) {
    uint32_t owner = selection_owner_code_of(h, primary);
    uint64_t step = selection_owner_step_decide(1, owner, ev, primary ? 1u : 0u);
    return (uint32_t)((step >> 8u) & 0xFFu);
}

extern uint32_t wmwl_selection_delivery(uint32_t kind, uint32_t focused,
                                         uint32_t previous, uint32_t refresh);

static int selection_due(WmwlHost *h, WmwlDataDevice *dev, int refresh) {
    WmwlSurface *target = input_keyboard_target(h);
    int focused = target && surface_client(target) == wl_resource_get_client(dev->resource);
    int deliver = wmwl_selection_delivery(dev->kind, focused, dev->focused, refresh);
    dev->focused = focused;
    return deliver;
}

static void clipboard_send_to(WmwlHost *h, WmwlDataDevice *dev, int refresh) {
    if (!selection_due(h, dev, refresh)) return;
    if (!selection_device_receives_apply(1, 0u, (uint32_t)dev->kind)) return;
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

static void primary_send_to(WmwlHost *h, WmwlDataDevice *dev, int refresh) {
    if (!selection_due(h, dev, refresh)) return;
    if (dev->kind == WM_DATA_WLR_CONTROL && wl_resource_get_version(dev->resource) <
        ZWLR_DATA_CONTROL_DEVICE_V1_PRIMARY_SELECTION_SINCE_VERSION) return;
    if (!selection_device_receives_apply(1, 1u, (uint32_t)dev->kind)) return;
    if (h->primary_source == NULL) {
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
        if (offer->dnd || (offer->kind != WM_DATA_WL && offer->kind != WM_DATA_PRIMARY)) continue;
        if (target && surface_client(target) == wl_resource_get_client(offer->resource)) continue;
        offer->source = NULL;
        offer->wm_owned = 0;
    }
    WmwlDataDevice *dev;
    wl_list_for_each(dev, &h->data_devices, link) clipboard_send_to(h, dev, 1);
    wl_list_for_each(dev, &h->primary_devices, link) primary_send_to(h, dev, 1);
}

void selection_broadcast(WmwlHost *h, int primary, struct wl_client *except) {
    if (primary) {
        WmwlDataDevice *dev;
        wl_list_for_each(dev, &h->primary_devices, link) {
            if (except != NULL && wl_resource_get_client(dev->resource) == except) continue;
            primary_send_to(h, dev, 0);
        }
        wl_list_for_each(dev, &h->data_devices, link) {
            if (except != NULL && wl_resource_get_client(dev->resource) == except) continue;
            primary_send_to(h, dev, 0);
        }
    } else {
        WmwlDataDevice *dev;
        wl_list_for_each(dev, &h->data_devices, link) {
            if (except != NULL && wl_resource_get_client(dev->resource) == except) continue;
            clipboard_send_to(h, dev, 0);
        }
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
            uint32_t flags = selection_owner_flags(&g_host, 0, WLSEL_EV_SOURCE_GONE);
            g_host.selection_source = NULL;
            if ((flags & WLSEL_ACT_BROADCAST) != 0u && !g_host.wm_clip_owned)
                selection_broadcast(&g_host, 0, NULL);
            xwl_selection_notify_wayland(&g_host, 1);
        }
        if (g_host.primary_source == src) {
            uint32_t flags = selection_owner_flags(&g_host, 1, WLSEL_EV_SOURCE_GONE);
            g_host.primary_source = NULL;
            if ((flags & WLSEL_ACT_BROADCAST) != 0u)
                selection_broadcast(&g_host, 1, NULL);
        }
    } else {
        if (g_host.selection_source == src) g_host.selection_source = NULL;
        if (g_host.primary_source == src) g_host.primary_source = NULL;
    }
    if (g_host.drag_source == src) {
        drag_offer_end(&g_host, 0);
        g_host.drag_source = NULL;
        g_host.drag_active = 0;
        g_host.drag_focus = NULL;
    }
    toplevel_drag_source_gone(src);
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
static void selection_client_set(WmwlHost *h, struct wl_resource *source, struct wl_client *except) {
    WmwlDataSource *src = source != NULL ? wl_resource_get_user_data(source) : NULL;
    WmwlDataSource *old = h->selection_source;
    uint32_t ev = WLSEL_EV_CLIENT_CLEAR;
    if (src != NULL) ev = src == old ? WLSEL_EV_CLIENT_SET_SAME : WLSEL_EV_CLIENT_SET;
    uint32_t flags = selection_owner_flags(h, 0, ev);
    if ((flags & WLSEL_ACT_CLEAR_WM) != 0u) wm_selection_clear(h);
    if ((flags & WLSEL_ACT_CANCEL_OLD) != 0u && old != NULL && old != src) {
        data_source_cancelled(old);
    }
    if ((flags & WLSEL_ACT_PUSH_XWL) != 0u) h->xwl.sel_push_wayland = 1;
    h->selection_source = src;
    if ((flags & WLSEL_ACT_BROADCAST) != 0u) {
        selection_broadcast(h, 0, src != NULL ? except : NULL);
    }
    xwl_selection_notify_wayland(h, src == NULL);
}

static void selection_client_set_primary(WmwlHost *h, struct wl_resource *source,
                                         struct wl_client *except) {
    WmwlDataSource *src = source != NULL ? wl_resource_get_user_data(source) : NULL;
    WmwlDataSource *old = h->primary_source;
    uint32_t ev = WLSEL_EV_CLIENT_CLEAR;
    if (src != NULL) ev = src == old ? WLSEL_EV_CLIENT_SET_SAME : WLSEL_EV_CLIENT_SET;
    uint32_t flags = selection_owner_flags(h, 1, ev);
    if ((flags & WLSEL_ACT_CANCEL_OLD) != 0u && old != NULL && old != src) {
        data_source_cancelled(old);
    }
    h->primary_source = src;
    if ((flags & WLSEL_ACT_BROADCAST) != 0u) {
        selection_broadcast(h, 1, src != NULL ? except : NULL);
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
        if (dev->kind == WM_DATA_WL && wl_resource_get_client(dev->resource) == cl) return dev;
    }
    return NULL;
}

/* The recipient owns the offer resource. A leave revokes access, while
 * a successful drop allows the recipient to receive data asynchronously. */
void drag_offer_end(WmwlHost *h, int dropped) {
    WmwlDataOffer *off;
    wl_list_for_each(off, &h->offers, link) {
        if (!off->in_flight) continue;
        off->in_flight = 0;
        if (!dropped) off->source = NULL;
    }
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
    off->dnd = 1;
    off->in_flight = 1;
    wl_list_insert(&h->offers, &off->link);
    wl_resource_set_implementation(offer_res, &data_offer_impl, off, data_offer_resource_destroy);
    wl_data_device_send_data_offer(dev->resource, offer_res);
    if (h->drag_source != NULL) {
        for (int i = 0; i < h->drag_source->mime_count; i++) wl_data_offer_send_offer(offer_res, h->drag_source->mimes[i]);
        if (wl_resource_get_version(offer_res) >= 3) {
            wl_data_offer_send_source_actions(offer_res, h->drag_source->actions);
        }
    }
    return offer_res;
}

/* --- DnD focus/drop model hooks (backend/selection.blood) --- */

static uint64_t dnd_focus_step_ref(uint32_t current, uint32_t target) {
    uint32_t next = target;
    uint32_t acts = DND_ACT_NONE;
    if (current == target) {
        next = current;
        acts = current != 0u ? DND_ACT_MOTION : DND_ACT_NONE;
    } else {
        if (current != 0u) acts |= DND_ACT_LEAVE;
        if (target != 0u) acts |= DND_ACT_ENTER;
    }
    return (uint64_t)next | ((uint64_t)acts << 32u);
}

static uint64_t dnd_focus_decide(int use_hook, uint32_t current, uint32_t target) {
    if (use_hook && g_wmwl_dnd_focus_step != NULL) {
        return g_wmwl_dnd_focus_step(current, target);
    }
    return dnd_focus_step_ref(current, target);
}

uint64_t wmwl_test_dnd_focus_step(uint32_t current, uint32_t target) {
    return dnd_focus_decide(1, current, target);
}

uint64_t wmwl_test_dnd_focus_step_fallback(uint32_t current, uint32_t target) {
    return dnd_focus_step_ref(current, target);
}

static uint32_t dnd_drop_actions_ref(uint32_t has_target, uint32_t has_source) {
    uint32_t flags = 0u;
    if (has_target != 0u) flags |= DND_DROP_SEND_DROP | DND_DROP_LEAVE;
    if (has_source != 0u) {
        if (has_target != 0u) {
            flags |= DND_DROP_PERFORMED | DND_DROP_FINISHED;
        } else {
            flags |= DND_DROP_CANCELLED;
        }
    }
    return flags;
}

static uint32_t dnd_drop_decide(int use_hook, uint32_t has_target, uint32_t has_source) {
    if (use_hook && g_wmwl_dnd_drop_step != NULL) {
        return g_wmwl_dnd_drop_step(has_target, has_source);
    }
    return dnd_drop_actions_ref(has_target, has_source);
}

uint32_t wmwl_test_dnd_drop_step(uint32_t has_target, uint32_t has_source) {
    return dnd_drop_decide(1, has_target, has_source);
}

uint32_t wmwl_test_dnd_drop_step_fallback(uint32_t has_target, uint32_t has_source) {
    return dnd_drop_actions_ref(has_target, has_source);
}

void drag_motion(WmwlHost *h) {
    toplevel_drag_sync(h);
    WmwlSurface *under = drag_target_surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
    uint32_t cur_id = h->drag_focus != NULL ? h->drag_focus->id : 0u;
    uint32_t target_id = under != NULL ? under->id : 0u;
    uint64_t step = dnd_focus_decide(1, cur_id, target_id);
    uint32_t acts = (uint32_t)(step >> 32u);
    uint32_t next_id = (uint32_t)(step & 0xFFFFFFFFu);
    if ((acts & DND_ACT_MOTION) != 0u && under != NULL) {
        WmwlDataDevice *dev = device_for_client(h, surface_client(under));
        if (dev != NULL) {
            wl_data_device_send_motion(dev->resource, now_ms(),
                                       wl_fixed_from_double(h->pointer_x - under->sx),
                                       wl_fixed_from_double(h->pointer_y - under->sy));
        }
        return;
    }
    if ((acts & DND_ACT_LEAVE) != 0u && h->drag_focus != NULL) {
        drag_offer_end(h, 0);
        WmwlDataDevice *old = device_for_client(h, surface_client(h->drag_focus));
        if (old != NULL) {
            wl_data_device_send_leave(old->resource);
        }
    }
    h->drag_focus = next_id != 0u ? surface_by_id(h, next_id) : NULL;
    if ((acts & DND_ACT_ENTER) == 0u || h->drag_focus == NULL) return;
    WmwlSurface *target = h->drag_focus;
    WmwlDataDevice *dev = device_for_client(h, surface_client(target));
    if (dev == NULL) return;
    struct wl_resource *offer = drag_offer_create(h, dev);
    if (!offer) return;
    uint32_t serial = wl_display_next_serial(h->display);
    wl_data_device_send_enter(dev->resource, serial, target->resource,
                              wl_fixed_from_double(h->pointer_x - target->sx),
                              wl_fixed_from_double(h->pointer_y - target->sy),
                              offer);
    if (h->drag_source != NULL && h->drag_source->mime_count > 0 && h->drag_source->resource != NULL) {
        wl_data_source_send_target(h->drag_source->resource, h->drag_source->mimes[0]);
    }
}

void drag_drop(WmwlHost *h) {
    WmwlDataDevice *dev = h->drag_focus != NULL
        ? device_for_client(h, surface_client(h->drag_focus)) : NULL;
    WmwlDataSource *src = h->drag_source != NULL && h->drag_source->resource != NULL
        ? h->drag_source : NULL;
    uint32_t acts = dnd_drop_decide(1, dev != NULL ? 1u : 0u, src != NULL ? 1u : 0u);
    if ((acts & DND_DROP_SEND_DROP) != 0u && dev != NULL) {
        wl_data_device_send_drop(dev->resource);
    }
    if (src != NULL) {
        if ((acts & DND_DROP_PERFORMED) != 0u) {
            wl_data_source_send_dnd_drop_performed(src->resource);
        }
        if ((acts & DND_DROP_FINISHED) != 0u) {
            /* The target's finish is asynchronous; complete right away (the
             * WM does not observe drop completion yet). */
            wl_data_source_send_dnd_finished(src->resource);
        }
        if ((acts & DND_DROP_CANCELLED) != 0u) {
            wl_data_source_send_cancelled(src->resource);
        }
    }
    if ((acts & DND_DROP_LEAVE) != 0u && dev != NULL) {
        wl_data_device_send_leave(dev->resource);
    }
    drag_offer_end(h, (acts & DND_DROP_SEND_DROP) != 0u);
    toplevel_drag_drag_ended(h, src);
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
    clipboard_send_to(&g_host, dev, 0);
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
    selection_client_set_primary(&g_host, source, client);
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
    dev->kind = WM_DATA_PRIMARY;
    wl_list_insert(&g_host.primary_devices, &dev->link);
    wl_resource_set_implementation(r, &primary_device_impl, dev, data_device_resource_destroy);
    primary_send_to(&g_host, dev, 0);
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
    /* Ownership transition is Blood's decision; the bytes stay in C. */
    uint32_t flags = selection_owner_flags(h, 0, WLSEL_EV_WM_SET);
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
    selection_client_set_primary(&g_host, source, NULL);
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
    clipboard_send_to(&g_host, dev, 0);
    primary_send_to(&g_host, dev, 0);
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
    clipboard_send_to(&g_host, dev, 0);
    primary_send_to(&g_host, dev, 0);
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
