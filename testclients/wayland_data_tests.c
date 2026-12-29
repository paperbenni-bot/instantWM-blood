/*
 * wayland_data_tests.c - native data-device protocol regression clients moved
 * out of the production data device host translation unit.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include "../instantwm/protocols/ext-data-control-v1-server-protocol.h"
#include "../instantwm/protocols/wlr-data-control-unstable-v1-server-protocol.h"
#include "../instantwm/protocols/ext-data-control-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-data-control-unstable-v1-client-protocol.h"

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

/* Observe actual protocol order across objects, as a GTK seat does. */
static void dd_focus_trace(void *data, enum wl_protocol_logger_type direction,
                           const struct wl_protocol_logger_message *msg) {
    if (direction != WL_PROTOCOL_LOGGER_EVENT) return;
    int *step = data;
    const char *iface = wl_resource_get_class(msg->resource);
    const char *event = msg->message->name;
    if (!strcmp(iface, "wl_keyboard") && !strcmp(event, "enter"))
        *step = 1;
    if (!strcmp(iface, "zwp_primary_selection_device_v1") &&
        !strcmp(event, "selection") && msg->arguments[0].o)
        *step = *step == 1 ? 2 : -1;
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

    /* Refocusing with an existing PRIMARY must send enter before selection. */
    DD_CHECK(wmwl_focus(handle, 0) == 1);
    struct wl_keyboard *kbd = wl_seat_get_keyboard(b.seat);
    DD_CHECK(kbd && dd_pump(&b, 4));
    int order = 0;
    struct wl_protocol_logger *logger =
        wl_display_add_protocol_logger(h->display, dd_focus_trace, &order);
    DD_CHECK(logger);
    int focused = wmwl_focus(handle, bt.win);
    wl_protocol_logger_destroy(logger);
    wl_keyboard_destroy(kbd);
    DD_CHECK(focused && order == 2 && dd_pump(&b, 4));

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

    /* Keep a regular pointer over B across drop and cancellation. */
    struct wl_pointer *pointer = wl_seat_get_pointer(b.seat);
    DD_CHECK(pointer != NULL && dd_pump(&b, 4));
    DD_CHECK(!wl_list_empty(&h->pointer_resources));
    WmwlPtr *ptr = wl_container_of(h->pointer_resources.next, ptr, link);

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
    DD_CHECK(tb.motions > motions_before && ptr->focused == NULL);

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
    DD_CHECK(ptr->focused == surface_by_id(h, btop.win));
    uint32_t first_enter = ptr->enter_serial;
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
    DD_CHECK(ptr->focused == NULL);
    struct wl_data_offer *offer2 = tb.offer;
    int motions2 = tb.motions;
    int leaves2 = tb.leaves;
    int enters2 = tb.enters;
    wl_data_source_destroy(src2);
    src2 = NULL;
    DD_CHECK(dd_pump(&a, 4) && dd_pump(&b, 4));
    DD_CHECK(ptr->focused == surface_by_id(h, btop.win) && ptr->enter_serial != first_enter);
    wl_pointer_destroy(pointer);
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
