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

typedef struct TsSeatRes {
    struct wl_list link;
    struct wl_resource *resource;
    TransientSeat *seat;
} TsSeatRes;

struct TransientSeat {
    struct wl_list link;   /* g_ts.seats */
    struct wl_resource *resource;
    struct wl_global *seat_global;
    char name[64];
    struct wl_list bound;  /* TsSeatRes.link */
};

typedef struct TsState {
    WmwlHost *host;
    int ready;
    uint32_t counter;
    struct wl_list seats;
} TsState;

static TsState g_ts;

static void ts_seat_resource_destroy(struct wl_resource *res) {
    TsSeatRes *sr = wl_resource_get_user_data(res);
    if (sr == NULL) return;
    wl_list_remove(&sr->link);
    free(sr);
}

/* The protocol states that the generated wl_seat has no capabilities; asking
 * for a device on it is a missing_capability error. */
static void ts_seat_missing(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)client; (void)id;
    wl_resource_post_error(res, WL_SEAT_ERROR_MISSING_CAPABILITY,
                           "transient seat has no input capabilities");
}

static void ts_seat_get_pointer(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    ts_seat_missing(client, res, id);
}

static void ts_seat_get_keyboard(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    ts_seat_missing(client, res, id);
}

static void ts_seat_get_touch(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    ts_seat_missing(client, res, id);
}

static void ts_seat_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_seat_interface ts_seat_impl = {
    .get_pointer = ts_seat_get_pointer,
    .get_keyboard = ts_seat_get_keyboard,
    .get_touch = ts_seat_get_touch,
    .release = ts_seat_release,
};

static void ts_seat_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    TransientSeat *ts = data;
    if (ts == NULL || !g_ts.ready) return;
    struct wl_resource *res = wl_resource_create(client, &wl_seat_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    TsSeatRes *sr = calloc(1, sizeof *sr);
    if (sr == NULL) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    sr->resource = res;
    sr->seat = ts;
    wl_list_insert(ts->bound.prev, &sr->link);
    wl_resource_set_implementation(res, &ts_seat_impl, sr, ts_seat_resource_destroy);
    wl_seat_send_capabilities(res, 0);
    if (version >= 2) wl_seat_send_name(res, ts->name);
}

static void ts_destroy(TransientSeat *ts) {
    if (ts == NULL) return;
    TsSeatRes *sr, *tmp;
    wl_list_for_each_safe(sr, tmp, &ts->bound, link) {
        struct wl_resource *r = sr->resource;
        sr->resource = NULL;
        if (r != NULL) wl_resource_destroy(r);
    }
    if (ts->seat_global != NULL) {
        wl_global_destroy(ts->seat_global);
        ts->seat_global = NULL;
    }
    wl_list_remove(&ts->link);
    free(ts);
}

static void ts_resource_destroy(struct wl_resource *res) {
    TransientSeat *ts = wl_resource_get_user_data(res);
    if (ts == NULL) return;
    ts->resource = NULL;
    ts_destroy(ts);
}

static void ts_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct ext_transient_seat_v1_interface ts_impl = {
    .destroy = ts_destroy_req,
};

static void ts_manager_create(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)res;
    struct wl_resource *r = wl_resource_create(client, &ext_transient_seat_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    TransientSeat *ts = calloc(1, sizeof *ts);
    if (ts == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    ts->resource = r;
    wl_list_init(&ts->bound);
    g_ts.counter++;
    snprintf(ts->name, sizeof ts->name, "transient-seat-%u", (unsigned)g_ts.counter);
    ts->seat_global = wl_global_create(g_ts.host->display, &wl_seat_interface, 5, ts, ts_seat_bind);
    wl_list_insert(g_ts.seats.prev, &ts->link);
    wl_resource_set_implementation(r, &ts_impl, ts, ts_resource_destroy);
    if (ts->seat_global == NULL) {
        ext_transient_seat_v1_send_denied(r);
        return;
    }
    uint32_t gname = wl_global_get_name(ts->seat_global, client);
    ext_transient_seat_v1_send_ready(r, gname);
}

static void ts_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct ext_transient_seat_manager_v1_interface ts_manager_impl = {
    .create = ts_manager_create,
    .destroy = ts_manager_destroy_req,
};

static void ts_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &ext_transient_seat_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &ts_manager_impl, NULL, NULL);
}

void transient_seat_register(WmwlHost *h) {
    memset(&g_ts, 0, sizeof g_ts);
    wl_list_init(&g_ts.seats);
    g_ts.host = h;
    g_ts.ready = 1;
    wl_global_create(h->display, &ext_transient_seat_manager_v1_interface, 1, h, ts_manager_bind);
}

void transient_seat_teardown(WmwlHost *h) {
    (void)h;
    TransientSeat *ts, *tmp;
    wl_list_for_each_safe(ts, tmp, &g_ts.seats, link) {
        wl_list_remove(&ts->link);
        free(ts);
    }
    wl_list_init(&g_ts.seats);
    g_ts.ready = 0;
    g_ts.host = NULL;
    g_ts.counter = 0;
}
