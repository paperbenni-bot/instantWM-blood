/* Static libwayland dispatch tables and generated event adapters.
 * backend/transient_seat.blood owns the global through resource user data. */
#define _GNU_SOURCE
#include "wayland_protocols_extra.h"
#include "ext-transient-seat-v1-server-protocol.h"

extern void wmwl_transient_destroy(struct wl_resource *);
extern void wmwl_transient_request(struct wl_client *, struct wl_resource *, uint32_t);

/* Mirrors transient_seat.blood request/capability constants. */
#define TRANSIENT_SEAT_REQUEST_POINTER 1u
#define TRANSIENT_SEAT_REQUEST_KEYBOARD 2u
#define TRANSIENT_SEAT_REQUEST_TOUCH 3u
#define TRANSIENT_SEAT_INERT_ACT_MISSING_CAPABILITY 2u

static uint32_t counter;

static void missing_request(struct wl_resource *res, uint32_t request) {
    if (wmwl_transient_seat_inert_step(request) ==
            TRANSIENT_SEAT_INERT_ACT_MISSING_CAPABILITY) {
        wl_resource_post_error(res, WL_SEAT_ERROR_MISSING_CAPABILITY,
                               "transient seat has no input capabilities");
    }
}

static void missing_pointer(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)client;
    (void)id;
    missing_request(res, TRANSIENT_SEAT_REQUEST_POINTER);
}

static void missing_keyboard(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)client;
    (void)id;
    missing_request(res, TRANSIENT_SEAT_REQUEST_KEYBOARD);
}

static void missing_touch(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)client;
    (void)id;
    missing_request(res, TRANSIENT_SEAT_REQUEST_TOUCH);
}

static const struct wl_seat_interface inert = {
    .get_pointer = missing_pointer,
    .get_keyboard = missing_keyboard,
    .get_touch = missing_touch,
    .release = wmwl_resource_release,
};

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &wl_seat_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &inert, NULL, NULL);
    uint64_t plan = wmwl_transient_seat_bind(version);
    uint32_t capabilities = (uint32_t)(plan & 0xFFFFFFFFu);
    wl_seat_send_capabilities(r, capabilities);
    if (((plan >> 32u) & 1u) != 0u) {
        char name[64];
        snprintf(name, sizeof name, "transient-seat-%u", (unsigned)(uintptr_t)data);
        wl_seat_send_name(r, name);
    }
}

struct wl_resource *wmwl_transient_create(struct wl_client *client, uint32_t id) {
    return wl_resource_create(client, &ext_transient_seat_v1_interface,
                              wmwl_transient_seat_handle_version(), id);
}

struct wl_global *wmwl_transient_publish(struct wl_client *client) {
    /* Opaque integer cookie, never dereferenced or borrowed from a resource. */
    counter = wmwl_transient_seat_publish_cookie(counter);
    return wl_global_create(wl_client_get_display(client), &wl_seat_interface,
                            wmwl_transient_seat_global_version(),
                            (void *)(uintptr_t)counter, bind_seat);
}

void wmwl_transient_install(struct wl_resource *r, struct wl_global *g) {
    static const struct ext_transient_seat_v1_interface impl = {
        .destroy = wmwl_resource_release,
    };
    wl_resource_set_implementation(r, &impl, g, wmwl_transient_destroy);
}

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    static const struct ext_transient_seat_manager_v1_interface impl = {
        .create = wmwl_transient_request, .destroy = wmwl_resource_release,
    };
    struct wl_resource *r = wl_resource_create(client, &ext_transient_seat_manager_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &impl, NULL, NULL);
}

void transient_seat_register(WmwlHost *h) {
    counter = wmwl_transient_seat_counter_init();
    wl_global_create(h->display, &ext_transient_seat_manager_v1_interface,
                     wmwl_transient_seat_manager_version(), NULL, bind_manager);
}
