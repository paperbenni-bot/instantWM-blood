/* Static libwayland dispatch tables and generated event adapters.
 * backend/transient_seat.blood owns the global through resource user data. */
#define _GNU_SOURCE
#include "wayland_protocols_extra.h"
#include "ext-transient-seat-v1-server-protocol.h"

extern void wmwl_transient_release(struct wl_client *, struct wl_resource *);
extern void wmwl_transient_destroy(struct wl_resource *);
extern void wmwl_transient_request(struct wl_client *, struct wl_resource *, uint32_t);

static uint32_t counter;

static void missing(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)client;
    (void)id;
    wl_resource_post_error(res, WL_SEAT_ERROR_MISSING_CAPABILITY,
                           "transient seat has no input capabilities");
}

static const struct wl_seat_interface inert = {
    .get_pointer = missing, .get_keyboard = missing, .get_touch = missing,
    .release = wmwl_transient_release,
};

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &wl_seat_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &inert, NULL, NULL);
    wl_seat_send_capabilities(r, 0);
    if (version >= 2) {
        char name[64];
        snprintf(name, sizeof name, "transient-seat-%u", (unsigned)(uintptr_t)data);
        wl_seat_send_name(r, name);
    }
}

struct wl_resource *wmwl_transient_create(struct wl_client *client, uint32_t id) {
    return wl_resource_create(client, &ext_transient_seat_v1_interface, 1, id);
}

struct wl_global *wmwl_transient_publish(struct wl_client *client) {
    /* Opaque integer cookie, never dereferenced or borrowed from a resource. */
    return wl_global_create(wl_client_get_display(client), &wl_seat_interface, 5,
                            (void *)(uintptr_t)++counter, bind_seat);
}

void wmwl_transient_install(struct wl_resource *r, struct wl_global *g) {
    static const struct ext_transient_seat_v1_interface impl = {
        .destroy = wmwl_transient_release,
    };
    wl_resource_set_implementation(r, &impl, g, wmwl_transient_destroy);
}

void wmwl_transient_ready(struct wl_resource *r, uint32_t name) {
    ext_transient_seat_v1_send_ready(r, name);
}

void wmwl_transient_denied(struct wl_resource *r) {
    ext_transient_seat_v1_send_denied(r);
}

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    static const struct ext_transient_seat_manager_v1_interface impl = {
        .create = wmwl_transient_request, .destroy = wmwl_transient_release,
    };
    struct wl_resource *r = wl_resource_create(client, &ext_transient_seat_manager_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &impl, NULL, NULL);
}

void transient_seat_register(WmwlHost *h) {
    counter = 0;
    wl_global_create(h->display, &ext_transient_seat_manager_v1_interface, 1, NULL, bind_manager);
}

void transient_seat_teardown(WmwlHost *h) {
    (void)h;
    counter = 0;
}
