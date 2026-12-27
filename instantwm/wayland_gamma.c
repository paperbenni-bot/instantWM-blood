/*
 * wayland_gamma.c - zwlr_gamma_control_manager_v1 / zwlr_gamma_control_v1.
 *
 * Holds the validated per-output gamma table (three 256-entry 16-bit ramps)
 * and applies it in the GLES2 scene path (see wayland_render.c) because the
 * nested host has no KMS gamma property. One control owns the output at a
 * time; destroying it (or its client) restores the identity table. Controls
 * request a live wl_output resource of this host; invalid or later-bound
 * output requests follow the same exclusive/failed path. Invalid table sizes
 * are rejected with the protocol's invalid_gamma error.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "wlr-gamma-control-unstable-v1-server-protocol.h"

#define GAMMA_RAMP_SIZE 256u
#define GAMMA_TABLE_COUNT (3u * GAMMA_RAMP_SIZE)

extern void wmwl_gamma_set(struct wl_client *, struct wl_resource *, int32_t);
extern void wmwl_gamma_identity(uint16_t *, size_t);

typedef struct GammaState {
    WmwlHost *host;
    int ready;
    struct wl_resource *control_res;
    int active;
    uint32_t generation;
    uint16_t table[3][GAMMA_RAMP_SIZE];
} GammaState;

static GammaState g_gamma;

static void gamma_identity(GammaState *g) {
    wmwl_gamma_identity(&g->table[0][0], GAMMA_TABLE_COUNT);
    g->active = 0;
    g->generation++;
}

const uint16_t *gamma_table_current(WmwlHost *h) {
    if (!g_gamma.ready || g_gamma.host != h || !g_gamma.active) return NULL;
    return &g_gamma.table[0][0];
}

uint32_t gamma_generation(WmwlHost *h) {
    if (!g_gamma.ready || g_gamma.host != h) return 0u;
    return g_gamma.generation;
}

static void gamma_control_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void gamma_control_resource_destroy(struct wl_resource *res) {
    if (g_gamma.control_res != res) return;
    g_gamma.control_res = NULL;
    if (g_gamma.active) {
        gamma_identity(&g_gamma);
        if (g_gamma.host) mark_dirty(g_gamma.host);
    }
}

int32_t wmwl_gamma_owner(struct wl_resource *res) {
    return g_gamma.host && g_gamma.control_res == res;
}

int64_t wmwl_gamma_size(int32_t fd) {
    struct stat st;
    return fstat(fd, &st) == 0 ? st.st_size : -1;
}

void wmwl_gamma_invalid(struct wl_resource *res) {
    wl_resource_post_error(res, ZWLR_GAMMA_CONTROL_V1_ERROR_INVALID_GAMMA,
                           "expected three complete gamma ramps");
}

void wmwl_gamma_publish(const uint8_t *table, size_t len) {
    if (len != sizeof g_gamma.table) return;
    memcpy(g_gamma.table, table, len);
    g_gamma.active = 1;
    g_gamma.generation++;
    mark_dirty(g_gamma.host);
}

static const struct zwlr_gamma_control_v1_interface gamma_control_impl = {
    .set_gamma = wmwl_gamma_set,
    .destroy = gamma_control_destroy_req,
};

static int gamma_output_valid(WmwlHost *h, struct wl_client *client,
                              struct wl_resource *output) {
    if (h == NULL || client == NULL || output == NULL
        || wl_resource_get_client(output) != client)
        return 0;
    WmwlOutputRes *o;
    wl_list_for_each(o, &h->output_resources, link) {
        if (o->resource == output) return 1;
    }
    return 0;
}

static void gamma_manager_get(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, struct wl_resource *output) {
    struct wl_resource *r = wl_resource_create(client, &zwlr_gamma_control_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &gamma_control_impl, NULL, gamma_control_resource_destroy);
    if (g_gamma.control_res || !gamma_output_valid(g_gamma.host, client, output)) {
        zwlr_gamma_control_v1_send_failed(r);
        return;
    }
    g_gamma.control_res = r;
    zwlr_gamma_control_v1_send_gamma_size(r, GAMMA_RAMP_SIZE);
}

static void gamma_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwlr_gamma_control_manager_v1_interface gamma_manager_impl = {
    .get_gamma_control = gamma_manager_get,
    .destroy = gamma_manager_destroy_req,
};

static void gamma_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwlr_gamma_control_manager_v1_interface,
                                                version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &gamma_manager_impl, NULL, NULL);
}

void gamma_register(WmwlHost *h) {
    memset(&g_gamma, 0, sizeof g_gamma);
    g_gamma.host = h;
    g_gamma.ready = 1;
    gamma_identity(&g_gamma);
    wl_global_create(h->display, &zwlr_gamma_control_manager_v1_interface, 1, h,
                     gamma_manager_bind);
}

void gamma_teardown(WmwlHost *h) {
    (void)h;
    if (!g_gamma.ready) return;
    g_gamma.control_res = NULL;
    g_gamma.active = 0;
    g_gamma.ready = 0;
    g_gamma.host = NULL;
}

/* --- query/test hooks ----------------------------------------------------- */

int32_t wmwl_gamma_active(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_gamma.ready || g_gamma.host != h) return 0;
    return g_gamma.active ? 1 : 0;
}

int32_t wmwl_gamma_table(uint64_t handle, uint16_t *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || !g_gamma.ready || g_gamma.host != h) return -1;
    if (out_len < GAMMA_TABLE_COUNT) return -1;
    memcpy(out, &g_gamma.table[0][0], sizeof g_gamma.table);
    return (int32_t)GAMMA_TABLE_COUNT;
}
