/*
 * wayland_gestures.c - wp_pointer_gestures_v1 server side + parent forwarding.
 *
 * Inner clients create swipe/pinch (v1) and hold (v3) gesture objects on their
 * wl_pointer. Gesture events are routed to gesture objects whose pointer has
 * focus, with the focused surface passed in begin and the pointer's own
 * version governing hold availability. When the parent compositor exposes
 * zwp_pointer_gestures_v1 we bind it on our parent seat pointer and forward
 * its events; host_gesture_* entry points are also used by native tests (and
 * any future DRM/libinput gesture source).
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "pointer-gestures-unstable-v1-server-protocol.h"
#include "pointer-gestures-unstable-v1-client-protocol.h"

enum {
    GEST_SWIPE = 0,
    GEST_PINCH,
    GEST_HOLD,
};

typedef struct WmwlGestureObj {
    struct wl_list link;
    struct wl_resource *resource;
    WmwlPtr *ptr;
    int kind;
} WmwlGestureObj;

typedef struct GestureState {
    WmwlHost *host;
    int ready;
    struct wl_list objs;
    struct zwp_pointer_gestures_v1 *parent_mgr;
    uint32_t parent_version;
    struct zwp_pointer_gesture_swipe_v1 *parent_swipe;
    struct zwp_pointer_gesture_pinch_v1 *parent_pinch;
    struct zwp_pointer_gesture_hold_v1 *parent_hold;
} GestureState;

static GestureState g_gest;

/* --- gesture objects ------------------------------------------------------ */

static void gesture_obj_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwp_pointer_gesture_swipe_v1_interface swipe_impl = {
    .destroy = gesture_obj_destroy_req,
};
static const struct zwp_pointer_gesture_pinch_v1_interface pinch_impl = {
    .destroy = gesture_obj_destroy_req,
};
static const struct zwp_pointer_gesture_hold_v1_interface hold_impl = {
    .destroy = gesture_obj_destroy_req,
};

static void gesture_obj_resource_destroy(struct wl_resource *res) {
    WmwlGestureObj *obj = wl_resource_get_user_data(res);
    if (obj == NULL) return;
    wl_list_remove(&obj->link);
    free(obj);
}

static void gesture_obj_create(struct wl_client *client, struct wl_resource *mgr,
                               uint32_t id, struct wl_resource *pointer, int kind) {
    const struct wl_interface *iface = kind == GEST_SWIPE
        ? &zwp_pointer_gesture_swipe_v1_interface
        : kind == GEST_PINCH ? &zwp_pointer_gesture_pinch_v1_interface
        : &zwp_pointer_gesture_hold_v1_interface;
    uint32_t maxver = kind == GEST_HOLD ? 3u : 2u;
    uint32_t ver = wl_resource_get_version(mgr);
    if (ver > maxver) ver = maxver;
    struct wl_resource *res = wl_resource_create(client, iface, ver, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlGestureObj *obj = calloc(1, sizeof *obj);
    if (obj == NULL) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(client);
        return;
    }
    obj->resource = res;
    obj->kind = kind;
    obj->ptr = pointer != NULL ? wl_resource_get_user_data(pointer) : NULL;
    wl_list_insert(&g_gest.objs, &obj->link);
    const void *impl = kind == GEST_SWIPE ? (const void *)&swipe_impl
        : kind == GEST_PINCH ? (const void *)&pinch_impl : (const void *)&hold_impl;
    wl_resource_set_implementation(res, impl, obj, gesture_obj_resource_destroy);
}

static void gestures_get_swipe(struct wl_client *client, struct wl_resource *res,
                               uint32_t id, struct wl_resource *pointer) {
    gesture_obj_create(client, res, id, pointer, GEST_SWIPE);
}

static void gestures_get_pinch(struct wl_client *client, struct wl_resource *res,
                               uint32_t id, struct wl_resource *pointer) {
    gesture_obj_create(client, res, id, pointer, GEST_PINCH);
}

static void gestures_get_hold(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, struct wl_resource *pointer) {
    gesture_obj_create(client, res, id, pointer, GEST_HOLD);
}

static void gestures_mgr_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwp_pointer_gestures_v1_interface gestures_mgr_impl = {
    .get_swipe_gesture = gestures_get_swipe,
    .get_pinch_gesture = gestures_get_pinch,
    .release = gestures_mgr_release,
    .get_hold_gesture = gestures_get_hold,
};

static void gestures_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data != NULL ? data : &g_gest.host;
    if (h == NULL) h = &g_host;
    struct wl_resource *res = wl_resource_create(client, &zwp_pointer_gestures_v1_interface,
                                                 version > 3u ? 3u : version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &gestures_mgr_impl, h, NULL);
}

/* --- forwarding to inner clients ----------------------------------------- */

static void gesture_send_swipe_begin(WmwlHost *h, const WmwlGestureObj *obj, uint32_t time,
                                     uint32_t fingers) {
    struct wl_resource *focused = (obj->ptr != NULL && obj->ptr->focused != NULL)
        ? obj->ptr->focused->resource : NULL;
    if (obj->ptr == NULL || obj->ptr->focused == NULL || focused == NULL) return;
    if (wl_resource_get_client(obj->resource) != surface_client(obj->ptr->focused)) return;
    uint32_t serial = wl_display_next_serial(h->display);
    zwp_pointer_gesture_swipe_v1_send_begin(obj->resource, serial, time, focused, fingers);
}

void host_gesture_swipe_begin(WmwlHost *h, uint32_t time, uint32_t fingers) {
    if (h == NULL) return;
    WmwlGestureObj *obj;
    wl_list_for_each(obj, &g_gest.objs, link) {
        if (obj->kind != GEST_SWIPE || obj->ptr == NULL || obj->ptr->focused == NULL) continue;
        gesture_send_swipe_begin(h, obj, time, fingers);
    }
}

void host_gesture_swipe_update(WmwlHost *h, uint32_t time, wl_fixed_t dx, wl_fixed_t dy) {
    if (h == NULL) return;
    WmwlGestureObj *obj;
    wl_list_for_each(obj, &g_gest.objs, link) {
        if (obj->kind != GEST_SWIPE || obj->ptr == NULL || obj->ptr->focused == NULL) continue;
        if (wl_resource_get_client(obj->resource) != surface_client(obj->ptr->focused)) continue;
        zwp_pointer_gesture_swipe_v1_send_update(obj->resource, time, dx, dy);
    }
}

void host_gesture_swipe_end(WmwlHost *h, uint32_t time, int cancelled) {
    if (h == NULL) return;
    WmwlGestureObj *obj;
    wl_list_for_each(obj, &g_gest.objs, link) {
        if (obj->kind != GEST_SWIPE || obj->ptr == NULL || obj->ptr->focused == NULL) continue;
        if (wl_resource_get_client(obj->resource) != surface_client(obj->ptr->focused)) continue;
        uint32_t serial = wl_display_next_serial(h->display);
        zwp_pointer_gesture_swipe_v1_send_end(obj->resource, serial, time, cancelled != 0 ? 1 : 0);
    }
}

void host_gesture_pinch_begin(WmwlHost *h, uint32_t time, uint32_t fingers) {
    if (h == NULL) return;
    WmwlGestureObj *obj;
    wl_list_for_each(obj, &g_gest.objs, link) {
        if (obj->kind != GEST_PINCH || obj->ptr == NULL || obj->ptr->focused == NULL) continue;
        if (wl_resource_get_client(obj->resource) != surface_client(obj->ptr->focused)) continue;
        uint32_t serial = wl_display_next_serial(h->display);
        zwp_pointer_gesture_pinch_v1_send_begin(obj->resource, serial, time,
                                               obj->ptr->focused->resource, fingers);
    }
}

void host_gesture_pinch_update(WmwlHost *h, uint32_t time, wl_fixed_t dx, wl_fixed_t dy,
                               wl_fixed_t scale, wl_fixed_t rotation) {
    if (h == NULL) return;
    WmwlGestureObj *obj;
    wl_list_for_each(obj, &g_gest.objs, link) {
        if (obj->kind != GEST_PINCH || obj->ptr == NULL || obj->ptr->focused == NULL) continue;
        if (wl_resource_get_client(obj->resource) != surface_client(obj->ptr->focused)) continue;
        zwp_pointer_gesture_pinch_v1_send_update(obj->resource, time, dx, dy, scale, rotation);
    }
}

void host_gesture_pinch_end(WmwlHost *h, uint32_t time, int cancelled) {
    if (h == NULL) return;
    WmwlGestureObj *obj;
    wl_list_for_each(obj, &g_gest.objs, link) {
        if (obj->kind != GEST_PINCH || obj->ptr == NULL || obj->ptr->focused == NULL) continue;
        if (wl_resource_get_client(obj->resource) != surface_client(obj->ptr->focused)) continue;
        uint32_t serial = wl_display_next_serial(h->display);
        zwp_pointer_gesture_pinch_v1_send_end(obj->resource, serial, time, cancelled != 0 ? 1 : 0);
    }
}

void host_gesture_hold_begin(WmwlHost *h, uint32_t time, uint32_t fingers) {
    if (h == NULL) return;
    WmwlGestureObj *obj;
    wl_list_for_each(obj, &g_gest.objs, link) {
        if (obj->kind != GEST_HOLD || obj->ptr == NULL || obj->ptr->focused == NULL) continue;
        if (wl_resource_get_version(obj->resource) < 3) continue;
        if (wl_resource_get_client(obj->resource) != surface_client(obj->ptr->focused)) continue;
        uint32_t serial = wl_display_next_serial(h->display);
        zwp_pointer_gesture_hold_v1_send_begin(obj->resource, serial, time,
                                              obj->ptr->focused->resource, fingers);
    }
}

void host_gesture_hold_end(WmwlHost *h, uint32_t time, int cancelled) {
    if (h == NULL) return;
    WmwlGestureObj *obj;
    wl_list_for_each(obj, &g_gest.objs, link) {
        if (obj->kind != GEST_HOLD || obj->ptr == NULL || obj->ptr->focused == NULL) continue;
        if (wl_resource_get_version(obj->resource) < 3) continue;
        if (wl_resource_get_client(obj->resource) != surface_client(obj->ptr->focused)) continue;
        uint32_t serial = wl_display_next_serial(h->display);
        zwp_pointer_gesture_hold_v1_send_end(obj->resource, serial, time, cancelled != 0 ? 1 : 0);
    }
}

void gestures_pointer_gone(WmwlPtr *p) {
    WmwlGestureObj *obj;
    wl_list_for_each(obj, &g_gest.objs, link) {
        if (obj->ptr == p) obj->ptr = NULL;
    }
}

/* --- parent compositor binding ------------------------------------------- */

static void parent_swipe_begin(void *data, struct zwp_pointer_gesture_swipe_v1 *g,
                               uint32_t serial, uint32_t time, struct wl_surface *surface,
                               uint32_t fingers) {
    (void)data; (void)g; (void)serial; (void)surface;
    host_gesture_swipe_begin(&g_host, time, fingers);
}
static void parent_swipe_update(void *data, struct zwp_pointer_gesture_swipe_v1 *g,
                                uint32_t time, wl_fixed_t dx, wl_fixed_t dy) {
    (void)data; (void)g;
    host_gesture_swipe_update(&g_host, time, dx, dy);
}
static void parent_swipe_end(void *data, struct zwp_pointer_gesture_swipe_v1 *g,
                             uint32_t serial, uint32_t time, int32_t cancelled) {
    (void)data; (void)g; (void)serial;
    host_gesture_swipe_end(&g_host, time, cancelled);
}
static const struct zwp_pointer_gesture_swipe_v1_listener parent_swipe_listener = {
    .begin = parent_swipe_begin,
    .update = parent_swipe_update,
    .end = parent_swipe_end,
};

static void parent_pinch_begin(void *data, struct zwp_pointer_gesture_pinch_v1 *g,
                               uint32_t serial, uint32_t time, struct wl_surface *surface,
                               uint32_t fingers) {
    (void)data; (void)g; (void)serial; (void)surface;
    host_gesture_pinch_begin(&g_host, time, fingers);
}
static void parent_pinch_update(void *data, struct zwp_pointer_gesture_pinch_v1 *g,
                                uint32_t time, wl_fixed_t dx, wl_fixed_t dy,
                                wl_fixed_t scale, wl_fixed_t rotation) {
    (void)data; (void)g;
    host_gesture_pinch_update(&g_host, time, dx, dy, scale, rotation);
}
static void parent_pinch_end(void *data, struct zwp_pointer_gesture_pinch_v1 *g,
                             uint32_t serial, uint32_t time, int32_t cancelled) {
    (void)data; (void)g; (void)serial;
    host_gesture_pinch_end(&g_host, time, cancelled);
}
static const struct zwp_pointer_gesture_pinch_v1_listener parent_pinch_listener = {
    .begin = parent_pinch_begin,
    .update = parent_pinch_update,
    .end = parent_pinch_end,
};

static void parent_hold_begin(void *data, struct zwp_pointer_gesture_hold_v1 *g,
                              uint32_t serial, uint32_t time, struct wl_surface *surface,
                              uint32_t fingers) {
    (void)data; (void)g; (void)serial; (void)surface;
    host_gesture_hold_begin(&g_host, time, fingers);
}
static void parent_hold_end(void *data, struct zwp_pointer_gesture_hold_v1 *g,
                            uint32_t serial, uint32_t time, int32_t cancelled) {
    (void)data; (void)g; (void)serial;
    host_gesture_hold_end(&g_host, time, cancelled);
}
static const struct zwp_pointer_gesture_hold_v1_listener parent_hold_listener = {
    .begin = parent_hold_begin,
    .end = parent_hold_end,
};

void gestures_host_attach(WmwlHost *h) {
    if (h == NULL || g_gest.parent_mgr == NULL || h->host_pointer == NULL) return;
    if (g_gest.parent_swipe == NULL) {
        g_gest.parent_swipe = zwp_pointer_gestures_v1_get_swipe_gesture(g_gest.parent_mgr,
                                                                        h->host_pointer);
        if (g_gest.parent_swipe != NULL)
            zwp_pointer_gesture_swipe_v1_add_listener(g_gest.parent_swipe,
                                                      &parent_swipe_listener, h);
    }
    if (g_gest.parent_pinch == NULL) {
        g_gest.parent_pinch = zwp_pointer_gestures_v1_get_pinch_gesture(g_gest.parent_mgr,
                                                                        h->host_pointer);
        if (g_gest.parent_pinch != NULL)
            zwp_pointer_gesture_pinch_v1_add_listener(g_gest.parent_pinch,
                                                      &parent_pinch_listener, h);
    }
    if (g_gest.parent_version >= 3u && g_gest.parent_hold == NULL) {
        g_gest.parent_hold = zwp_pointer_gestures_v1_get_hold_gesture(g_gest.parent_mgr,
                                                                      h->host_pointer);
        if (g_gest.parent_hold != NULL)
            zwp_pointer_gesture_hold_v1_add_listener(g_gest.parent_hold,
                                                     &parent_hold_listener, h);
    }
}

void gestures_host_global(WmwlHost *h, struct wl_registry *reg, uint32_t name, uint32_t version) {
    if (h == NULL || reg == NULL || g_gest.parent_mgr != NULL) return;
    uint32_t ver = version > 3u ? 3u : version;
    if (ver < 1u) ver = 1u;
    g_gest.parent_version = ver;
    g_gest.parent_mgr = wl_registry_bind(reg, name, &zwp_pointer_gestures_v1_interface, ver);
    gestures_host_attach(h);
}

void gestures_host_disconnect(WmwlHost *h) {
    (void)h;
    if (g_gest.parent_hold != NULL) {
        zwp_pointer_gesture_hold_v1_destroy(g_gest.parent_hold);
        g_gest.parent_hold = NULL;
    }
    if (g_gest.parent_pinch != NULL) {
        zwp_pointer_gesture_pinch_v1_destroy(g_gest.parent_pinch);
        g_gest.parent_pinch = NULL;
    }
    if (g_gest.parent_swipe != NULL) {
        zwp_pointer_gesture_swipe_v1_destroy(g_gest.parent_swipe);
        g_gest.parent_swipe = NULL;
    }
    if (g_gest.parent_mgr != NULL) {
        if (g_gest.parent_version >= 2u)
            zwp_pointer_gestures_v1_release(g_gest.parent_mgr);
        else
            zwp_pointer_gestures_v1_destroy(g_gest.parent_mgr);
        g_gest.parent_mgr = NULL;
    }
    g_gest.parent_version = 0;
}

void gestures_register(WmwlHost *h) {
    memset(&g_gest, 0, sizeof g_gest);
    wl_list_init(&g_gest.objs);
    g_gest.host = h;
    g_gest.ready = 1;
    wl_global_create(h->display, &zwp_pointer_gestures_v1_interface, 3, h, gestures_bind);
}

void gestures_teardown(WmwlHost *h) {
    (void)h;
    WmwlGestureObj *obj, *tmp;
    wl_list_for_each_safe(obj, tmp, &g_gest.objs, link) {
        wl_list_remove(&obj->link);
        free(obj);
    }
    wl_list_init(&g_gest.objs);
    g_gest.host = NULL;
    g_gest.ready = 0;
}
