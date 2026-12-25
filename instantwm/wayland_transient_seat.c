/*
 * wayland_transient_seat.c - ext-transient-seat-v1 server.
 *
 * A privileged client binds ext_transient_seat_manager_v1 and creates
 * ext_transient_seat_v1 objects. Each create request publishes a new,
 * independent wl_seat global (with no input capabilities, as the protocol
 * specifies; virtual input protocols assign inputs to it), sends ready with
 * the global name as seen by that client, and wires the global to an inert
 * seat implementation. Destroying the transient seat object destroys the
 * bound wl_seat resources and the wl_seat global (clients receive
 * global_remove). Destroying the manager leaves existing seats alive.
 */

#define _GNU_SOURCE
#include "wayland_protocols_extra.h"

#include "ext-transient-seat-v1-server-protocol.h"

typedef struct TransientSeat TransientSeat;

typedef struct TransientSeatResource {
    struct wl_list link;
    struct wl_resource *resource;
    TransientSeat *seat;
} TransientSeatResource;

struct TransientSeat {
    struct wl_list link;   /* g_transient_seat.seats */
    struct wl_resource *resource;
    struct wl_global *seat_global;
    char name[64];
    struct wl_list bound;  /* TransientSeatResource.link */
};

typedef struct TransientSeatState {
    WmwlHost *host;
    int ready;
    uint32_t counter;
    struct wl_list seats;
} TransientSeatState;

static TransientSeatState g_transient_seat;

static void transient_wl_seat_resource_destroy(struct wl_resource *res) {
    TransientSeatResource *sr = wl_resource_get_user_data(res);
    if (sr == NULL) return;
    wl_list_remove(&sr->link);
    free(sr);
}

/* The protocol states that the generated wl_seat has no capabilities; asking
 * for a device on it is a missing_capability error. */
static void transient_wl_seat_missing(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)client;
    /* get_pointer/get_keyboard/get_touch take a new_id; the id is never
     * consumed because we raise the protocol error immediately. */
    (void)id;
    wl_resource_post_error(res, WL_SEAT_ERROR_MISSING_CAPABILITY,
                           "transient seat has no input capabilities");
}

static void transient_wl_seat_get_pointer(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    transient_wl_seat_missing(client, res, id);
}

static void transient_wl_seat_get_keyboard(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    transient_wl_seat_missing(client, res, id);
}

static void transient_wl_seat_get_touch(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    transient_wl_seat_missing(client, res, id);
}

static void transient_wl_seat_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_seat_interface transient_wl_seat_impl = {
    .get_pointer = transient_wl_seat_get_pointer,
    .get_keyboard = transient_wl_seat_get_keyboard,
    .get_touch = transient_wl_seat_get_touch,
    .release = transient_wl_seat_release,
};

static void transient_wl_seat_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    TransientSeat *seat = data;
    if (seat == NULL || !g_transient_seat.ready) return;
    struct wl_resource *res = wl_resource_create(client, &wl_seat_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    TransientSeatResource *sr = calloc(1, sizeof *sr);
    if (sr == NULL) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    sr->resource = res;
    sr->seat = seat;
    wl_list_insert(seat->bound.prev, &sr->link);
    wl_resource_set_implementation(res, &transient_wl_seat_impl, sr, transient_wl_seat_resource_destroy);
    wl_seat_send_capabilities(res, 0);
    if (version >= 2) wl_seat_send_name(res, seat->name);
}

static void transient_seat_destroy(TransientSeat *seat) {
    if (seat == NULL) return;
    /* Unpublish the global and make already-bound wl_seat objects inert but
     * alive: Wayland clients may legally call wl_seat.release (or simply
     * destroy their proxy on disconnect) after the global disappeared.
     * Destroying the server resource here would turn that harmless request
     * into an invalid-object protocol error. */
    if (seat->seat_global != NULL) {
        wl_global_destroy(seat->seat_global);
        seat->seat_global = NULL;
    }
    TransientSeatResource *sr, *tmp;
    wl_list_for_each_safe(sr, tmp, &seat->bound, link) {
        wl_list_remove(&sr->link);
        wl_list_init(&sr->link);
        if (sr->resource != NULL) wl_resource_set_user_data(sr->resource, NULL);
        free(sr);
    }
    wl_list_init(&seat->bound);
    wl_list_remove(&seat->link);
    free(seat);
}

static void transient_seat_resource_destroy(struct wl_resource *res) {
    TransientSeat *seat = wl_resource_get_user_data(res);
    if (seat == NULL) return;
    seat->resource = NULL;
    transient_seat_destroy(seat);
}

static void transient_seat_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct ext_transient_seat_v1_interface transient_seat_impl = {
    .destroy = transient_seat_destroy_req,
};

static void transient_seat_manager_create(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)res;
    struct wl_resource *r = wl_resource_create(client, &ext_transient_seat_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    TransientSeat *seat = calloc(1, sizeof *seat);
    if (seat == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    seat->resource = r;
    wl_list_init(&seat->bound);
    g_transient_seat.counter++;
    snprintf(seat->name, sizeof seat->name, "transient-seat-%u", (unsigned)g_transient_seat.counter);
    seat->seat_global = wl_global_create(g_transient_seat.host->display, &wl_seat_interface, 5, seat, transient_wl_seat_bind);
    wl_list_insert(g_transient_seat.seats.prev, &seat->link);
    wl_resource_set_implementation(r, &transient_seat_impl, seat, transient_seat_resource_destroy);
    if (seat->seat_global == NULL) {
        ext_transient_seat_v1_send_denied(r);
        return;
    }
    uint32_t gname = wl_global_get_name(seat->seat_global, client);
    ext_transient_seat_v1_send_ready(r, gname);
}

static void transient_seat_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct ext_transient_seat_manager_v1_interface transient_seat_manager_impl = {
    .create = transient_seat_manager_create,
    .destroy = transient_seat_manager_destroy_req,
};

static void transient_seat_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &ext_transient_seat_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &transient_seat_manager_impl, NULL, NULL);
}

void transient_seat_register(WmwlHost *h) {
    memset(&g_transient_seat, 0, sizeof g_transient_seat);
    wl_list_init(&g_transient_seat.seats);
    g_transient_seat.host = h;
    g_transient_seat.ready = 1;
    wl_global_create(h->display, &ext_transient_seat_manager_v1_interface, 1, h, transient_seat_manager_bind);
}

void transient_seat_teardown(WmwlHost *h) {
    (void)h;
    TransientSeat *seat, *tmp;
    wl_list_for_each_safe(seat, tmp, &g_transient_seat.seats, link) {
        wl_list_remove(&seat->link);
        free(seat);
    }
    wl_list_init(&g_transient_seat.seats);
    g_transient_seat.ready = 0;
    g_transient_seat.host = NULL;
    g_transient_seat.counter = 0;
}
