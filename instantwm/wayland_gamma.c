/*
 * wayland_gamma.c - zwlr_gamma_control_manager_v1 / zwlr_gamma_control_v1.
 *
 * Holds the validated per-output gamma table (three 256-entry 16-bit ramps)
 * and applies it in the GLES2 scene path (see wayland_render.c) because the
 * nested host has no KMS gamma property. Blood (backend/gamma.blood) owns the
 * single-control slot and decides grant, reject, publish, invalid read and
 * identity restoration; this host only checks live resource identity and
 * stores the ramp. Controls request a live wl_output resource of this host;
 * invalid or later-bound output requests follow the same failed path.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "wlr-gamma-control-unstable-v1-server-protocol.h"

#define GAMMA_RAMP_SIZE 256u
#define GAMMA_TABLE_COUNT (3u * GAMMA_RAMP_SIZE)
#define GAMMA_PHASE_ACTIVE 2u
#define GAMMA_PROTO 6u /* EXT_PROTO_GAMMA in backend/extension_host_policy.blood */

#define GAMMA_RAMP_ACT_FILL_IDENTITY 1u
#define GAMMA_RAMP_ACT_COPY_TABLE 2u
#define GAMMA_RAMP_ACT_MARK_DIRTY 4u

/* Keep in sync with GammaControlState and GammaRampState in backend/gamma.blood. */
typedef struct GammaControlCState {
    uint64_t owner;
    uint32_t phase;
    uint32_t pad;
} GammaControlCState;

typedef struct GammaRampState {
    uint32_t generation;
    uint32_t pad;
} GammaRampState;

_Static_assert(sizeof(GammaControlCState) == 16, "GammaControlCState layout");
_Static_assert(sizeof(GammaRampState) == 8, "GammaRampState layout");

extern uint32_t wmwl_protocol_supported_version(uint32_t protocol);
extern uint32_t wmwl_protocol_bind_version(uint32_t protocol, uint32_t requested);
extern uint32_t wmwl_gamma_ramp_init(GammaRampState *state);
extern uint32_t wmwl_gamma_ramp_publish(GammaRampState *state, size_t len);
extern uint32_t wmwl_gamma_ramp_restore(GammaRampState *state);
extern void wmwl_gamma_set(struct wl_client *, struct wl_resource *, int32_t,
                           GammaControlCState *);
extern void wmwl_gamma_get(struct wl_client *, struct wl_resource *, uint32_t,
                           struct wl_resource *, GammaControlCState *);
extern void wmwl_gamma_destroy(struct wl_resource *, GammaControlCState *);
extern void wmwl_gamma_reset(GammaControlCState *);
extern void wmwl_gamma_identity(uint16_t *, size_t);

typedef struct GammaState {
    WmwlHost *host;
    int ready;
    GammaControlCState control;
    GammaRampState ramp;
    uint16_t table[3][GAMMA_RAMP_SIZE];
} GammaState;

static GammaState g_gamma;

static void gamma_fill_identity(GammaState *g) {
    wmwl_gamma_identity(&g->table[0][0], GAMMA_TABLE_COUNT);
}

const uint16_t *gamma_table_current(WmwlHost *h) {
    if (!g_gamma.ready || g_gamma.host != h
        || g_gamma.control.phase != GAMMA_PHASE_ACTIVE) return NULL;
    return &g_gamma.table[0][0];
}

uint32_t gamma_generation(WmwlHost *h) {
    if (!g_gamma.ready || g_gamma.host != h) return 0u;
    return g_gamma.ramp.generation;
}

static void gamma_control_resource_destroy(struct wl_resource *res) {
    if (!g_gamma.ready) return;
    wmwl_gamma_destroy(res, &g_gamma.control);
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
    if (!g_gamma.ready || table == NULL) return;
    uint32_t actions = wmwl_gamma_ramp_publish(&g_gamma.ramp, len);
    if ((actions & GAMMA_RAMP_ACT_COPY_TABLE) == 0u) return;
    memcpy(g_gamma.table, table, sizeof g_gamma.table);
    if ((actions & GAMMA_RAMP_ACT_MARK_DIRTY) != 0u && g_gamma.host != NULL) {
        mark_dirty(g_gamma.host);
    }
}

void wmwl_gamma_restore(void) {
    if (!g_gamma.ready) return;
    uint32_t actions = wmwl_gamma_ramp_restore(&g_gamma.ramp);
    if ((actions & GAMMA_RAMP_ACT_FILL_IDENTITY) != 0u) gamma_fill_identity(&g_gamma);
    if ((actions & GAMMA_RAMP_ACT_MARK_DIRTY) != 0u && g_gamma.host != NULL) {
        mark_dirty(g_gamma.host);
    }
}

static void gamma_set_request(struct wl_client *client, struct wl_resource *res, int32_t fd) {
    wmwl_gamma_set(client, res, fd, &g_gamma.control);
}

static const struct zwlr_gamma_control_v1_interface gamma_control_impl = {
    .set_gamma = gamma_set_request,
    .destroy = wmwl_resource_release,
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

int32_t wmwl_gamma_output_valid(struct wl_client *client, struct wl_resource *output) {
    return gamma_output_valid(g_gamma.host, client, output);
}

struct wl_resource *wmwl_gamma_create(struct wl_client *client, struct wl_resource *manager, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &zwlr_gamma_control_v1_interface,
                                              wl_resource_get_version(manager), id);
    if (!r) return NULL;
    wl_resource_set_implementation(r, &gamma_control_impl, NULL, gamma_control_resource_destroy);
    return r;
}

static void gamma_get_request(struct wl_client *client, struct wl_resource *manager,
                              uint32_t id, struct wl_resource *output) {
    wmwl_gamma_get(client, manager, id, output, &g_gamma.control);
}

static const struct zwlr_gamma_control_manager_v1_interface gamma_manager_impl = {
    .get_gamma_control = gamma_get_request,
    .destroy = wmwl_resource_release,
};

static void gamma_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    uint32_t bind_version = wmwl_protocol_bind_version(GAMMA_PROTO, version);
    if (bind_version == 0u) return;
    struct wl_resource *res = wl_resource_create(client, &zwlr_gamma_control_manager_v1_interface,
                                                bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &gamma_manager_impl, NULL, NULL);
}

void gamma_register(WmwlHost *h) {
    memset(&g_gamma, 0, sizeof g_gamma);
    g_gamma.host = h;
    g_gamma.ready = 1;
    wmwl_gamma_reset(&g_gamma.control);
    uint32_t actions = wmwl_gamma_ramp_init(&g_gamma.ramp);
    if ((actions & GAMMA_RAMP_ACT_FILL_IDENTITY) != 0u) gamma_fill_identity(&g_gamma);
    uint32_t version = wmwl_protocol_supported_version(GAMMA_PROTO);
    if (version == 0u) version = 1u;
    wl_global_create(h->display, &zwlr_gamma_control_manager_v1_interface, (int)version, h,
                     gamma_manager_bind);
}

void gamma_teardown(WmwlHost *h) {
    (void)h;
    if (!g_gamma.ready) return;
    wmwl_gamma_reset(&g_gamma.control);
    g_gamma.ready = 0;
    g_gamma.host = NULL;
}

/* --- query/test hooks ----------------------------------------------------- */

int32_t wmwl_gamma_active(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_gamma.ready || g_gamma.host != h) return 0;
    return g_gamma.control.phase == GAMMA_PHASE_ACTIVE ? 1 : 0;
}

int32_t wmwl_gamma_generation(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_gamma.ready || g_gamma.host != h) return -1;
    return (int32_t)g_gamma.ramp.generation;
}

int32_t wmwl_gamma_table(uint64_t handle, uint16_t *out, size_t out_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || !g_gamma.ready || g_gamma.host != h) return -1;
    if (out_len < GAMMA_TABLE_COUNT) return -1;
    memcpy(out, &g_gamma.table[0][0], sizeof g_gamma.table);
    return (int32_t)GAMMA_TABLE_COUNT;
}
