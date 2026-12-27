/*
 * wayland_drm_lease.c - wp_drm_lease_device_v1 / connector / request / lease.
 *
 * Only the DRM desktop and the headless protocol fixtures export this
 * global. The DRM host supplies an independent discovery fd and performs
 * kernel lease operations. Fixtures exercise offer, validation and denial.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "drm-lease-v1-server-protocol.h"

#define LEASE_MAX_CONNECTORS 32
#define LEASE_MAX_TEST_CONNECTORS 4
#define LEASE_NAME_MAX 64
#define LEASE_DESC_MAX 128
#define LEASE_PROTO 7u /* EXT_PROTO_DRM_LEASE in backend/extension_host_policy.blood */

/* Request error codes and lease action bits shared with backend/drm_lease.blood. */
#define LEASE_WRONG_DEVICE 1u
#define LEASE_DUPLICATE_CONNECTOR 2u
#define LEASE_NO_MEMORY 3u
#define LEASE_SUBMIT_EMPTY 1u
#define LEASE_SUBMIT_CREATE 2u
#define LEASE_ACT_SEND_FD 1u
#define LEASE_ACT_FINISH 2u
#define LEASE_ACT_REVOKE 4u

/* Host device/connector policy action bits shared with
 * backend/extension_host_policy.blood. */
#define LEASE_CONN_ACT_WITHDRAW 1u
#define LEASE_DEV_ACT_SEND_FD 1u
#define LEASE_DEV_ACT_DEFER 2u

typedef struct LeaseRequestState {
    uint32_t connector_ids[LEASE_MAX_CONNECTORS];
    uint32_t connector_count;
    uint32_t withdrawn;
    uint32_t pad;
} LeaseRequestState;

typedef struct LeaseResourceState {
    uint32_t lessee_id;
    uint32_t flags;
} LeaseResourceState;

/* Mirrors LeaseConnectorPolicy / LeaseDevicePolicy / LeaseHostPolicy in
 * backend/extension_host_policy.blood. */
typedef struct LeaseConnectorPolicy {
    uint32_t withdrawn;
} LeaseConnectorPolicy;

typedef struct LeaseDevicePolicy {
    uint32_t sent_fd;
} LeaseDevicePolicy;

typedef struct LeaseHostPolicy {
    uint64_t next_uid;
    uint32_t test_count;
    uint32_t pad;
} LeaseHostPolicy;

_Static_assert(sizeof(LeaseRequestState) == 140, "LeaseRequestState layout");
_Static_assert(sizeof(LeaseResourceState) == 8, "LeaseResourceState layout");
_Static_assert(sizeof(LeaseConnectorPolicy) == 4, "LeaseConnectorPolicy layout");
_Static_assert(sizeof(LeaseDevicePolicy) == 4, "LeaseDevicePolicy layout");
_Static_assert(sizeof(LeaseHostPolicy) == 16, "LeaseHostPolicy layout");

extern uint32_t wmwl_protocol_supported_version(uint32_t protocol);
extern uint32_t wmwl_protocol_bind_version(uint32_t protocol, uint32_t requested);
extern uint32_t wmwl_lease_connector_refresh(LeaseConnectorPolicy *state);
extern uint32_t wmwl_lease_device_needs_fd(const LeaseDevicePolicy *state,
                                           uint32_t has_card);
extern uint32_t wmwl_lease_device_handshake(LeaseDevicePolicy *state,
                                            uint32_t has_card,
                                            uint32_t discovery_ok);
extern void wmwl_lease_host_reset(LeaseHostPolicy *state);
extern uint64_t wmwl_lease_host_device_uid(LeaseHostPolicy *state);
extern int32_t wmwl_lease_host_test_offer(LeaseHostPolicy *state, uint32_t capacity);
extern uint32_t wmwl_lease_request_connector(LeaseRequestState *state,
                                             uint64_t request_device,
                                             uint64_t connector_device,
                                             uint32_t connector_id,
                                             uint32_t connector_withdrawn);
extern uint32_t wmwl_lease_request_submit(const LeaseRequestState *state);
extern uint32_t wmwl_lease_grant(LeaseResourceState *state, uint32_t lessee_id);
extern uint32_t wmwl_lease_deny(LeaseResourceState *state);
extern uint32_t wmwl_lease_revoke(LeaseResourceState *state);
extern uint32_t wmwl_lease_destroy_action(const LeaseResourceState *state);

typedef struct LeaseDevice {
    struct wl_list link;
    struct wl_resource *resource;
    WmwlHost *host;
    uint64_t uid;
    LeaseDevicePolicy policy;
} LeaseDevice;

typedef struct LeaseConnector {
    struct wl_list link;
    LeaseConnectorPolicy policy;
    struct wl_resource *resource;
    uint64_t device_uid;
    uint32_t connector_id;
} LeaseConnector;

typedef struct LeaseRequest {
    struct wl_resource *resource;
    WmwlHost *host;
    uint64_t device_uid;
    LeaseRequestState state;
} LeaseRequest;

typedef struct Lease {
    struct wl_list link;
    struct wl_resource *resource;
    WmwlHost *host;
    LeaseResourceState state;
} Lease;

typedef struct LeaseConnectorInfo {
    uint32_t id;
    char name[LEASE_NAME_MAX];
    char desc[LEASE_DESC_MAX];
} LeaseConnectorInfo;

typedef struct LeaseState {
    WmwlHost *host;
    int ready;
    LeaseHostPolicy policy;
    struct wl_list devices, connectors, leases;
    LeaseConnectorInfo test_conns[LEASE_MAX_TEST_CONNECTORS];
} LeaseState;

static LeaseState g_lease;
static const struct wp_drm_lease_connector_v1_interface connector_impl;
static const struct wp_drm_lease_request_v1_interface request_impl;
static const struct wp_drm_lease_v1_interface lease_impl;

/* --- connector ------------------------------------------------------------- */

static void lease_connector_resource_destroy(struct wl_resource *res) {
    LeaseConnector *c = wl_resource_get_user_data(res);
    if (c) wl_list_remove(&c->link);
    free(c);
}

static const struct wp_drm_lease_connector_v1_interface connector_impl = {
    .destroy = wmwl_resource_release,
};

static void device_offer_connector(LeaseDevice *dev, const LeaseConnectorInfo *info) {
    if (dev == NULL || dev->resource == NULL) return;
    struct wl_client *client = wl_resource_get_client(dev->resource);
    struct wl_resource *r = wl_resource_create(client, &wp_drm_lease_connector_v1_interface,
                                               wl_resource_get_version(dev->resource), 0);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    LeaseConnector *c = calloc(1, sizeof *c);
    if (c == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    wl_list_insert(&g_lease.connectors, &c->link);
    c->resource = r;
    c->device_uid = dev->uid;
    c->connector_id = info->id;
    wl_resource_set_implementation(r, &connector_impl, c, lease_connector_resource_destroy);
    wp_drm_lease_device_v1_send_connector(dev->resource, r);
    wp_drm_lease_connector_v1_send_name(r, info->name);
    wp_drm_lease_connector_v1_send_description(r, info->desc);
    wp_drm_lease_connector_v1_send_connector_id(r, info->id);
    wp_drm_lease_connector_v1_send_done(r);
}

static void device_send_done(LeaseDevice *dev) {
    if (dev != NULL && dev->resource != NULL)
        wp_drm_lease_device_v1_send_done(dev->resource);
}

/* --- lease ----------------------------------------------------------------- */

static void lease_apply_actions(Lease *l, uint32_t actions) {
    if ((actions & LEASE_ACT_REVOKE) != 0u) {
        wmwl_drm_lease_revoke(l->state.lessee_id);
    }
    if ((actions & LEASE_ACT_FINISH) != 0u && l->resource != NULL) {
        wp_drm_lease_v1_send_finished(l->resource);
    }
}

static void lease_resource_destroy(struct wl_resource *res) {
    Lease *l = wl_resource_get_user_data(res);
    if (l == NULL) return;
    wl_list_remove(&l->link);
    if ((wmwl_lease_destroy_action(&l->state) & LEASE_ACT_REVOKE) != 0u) {
        wmwl_drm_lease_revoke(l->state.lessee_id);
        drm_lease_refresh();
    }
    free(l);
}

static const struct wp_drm_lease_v1_interface lease_impl = {
    .destroy = wmwl_resource_release,
};

static void lease_deny(Lease *l) {
    if (l == NULL || l->resource == NULL) return;
    uint32_t actions = wmwl_lease_deny(&l->state);
    lease_apply_actions(l, actions);
}

static void request_resource_destroy(struct wl_resource *res) {
    LeaseRequest *r = wl_resource_get_user_data(res);
    free(r);
}

static void request_request_connector(struct wl_client *client, struct wl_resource *res,
                                      struct wl_resource *connector_res) {
    LeaseRequest *r = wl_resource_get_user_data(res);
    LeaseConnector *c = connector_res != NULL ? wl_resource_get_user_data(connector_res) : NULL;
    if (r == NULL || c == NULL) return;
    uint32_t result = wmwl_lease_request_connector(
        &r->state, r->device_uid, c->device_uid, c->connector_id,
        c->policy.withdrawn);
    if (result == LEASE_WRONG_DEVICE) {
        wl_resource_post_error(res, WP_DRM_LEASE_REQUEST_V1_ERROR_WRONG_DEVICE,
                               "connector belongs to a different lease device");
        return;
    }
    if (result == LEASE_DUPLICATE_CONNECTOR) {
        wl_resource_post_error(res, WP_DRM_LEASE_REQUEST_V1_ERROR_DUPLICATE_CONNECTOR,
                               "connector requested twice");
        return;
    }
    if (result == LEASE_NO_MEMORY) {
        wl_client_post_no_memory(client);
    }
}

static void request_submit(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    LeaseRequest *req = wl_resource_get_user_data(res);
    if (req == NULL) {
        wl_resource_destroy(res);
        return;
    }
    uint32_t plan = wmwl_lease_request_submit(&req->state);
    if (plan == LEASE_SUBMIT_EMPTY) {
        wl_resource_post_error(res, WP_DRM_LEASE_REQUEST_V1_ERROR_EMPTY_LEASE,
                               "lease request without connectors");
        return;
    }
    struct wl_resource *lr = wl_resource_create(client, &wp_drm_lease_v1_interface,
                                               wl_resource_get_version(res), id);
    if (lr == NULL) { wl_client_post_no_memory(client); return; }
    Lease *l = calloc(1, sizeof *l);
    if (l == NULL) { wl_resource_destroy(lr); wl_client_post_no_memory(client); return; }
    wl_list_insert(&g_lease.leases, &l->link);
    l->resource = lr;
    l->host = req->host;
    wl_resource_set_implementation(lr, &lease_impl, l, lease_resource_destroy);
    uint32_t lessee_id = 0;
    int fd = plan == LEASE_SUBMIT_CREATE
        ? wmwl_drm_lease_create(req->state.connector_ids, req->state.connector_count, &lessee_id)
        : -1;
    /* Submit is a destructor request: the request object goes away now. */
    wl_resource_destroy(res);
    if (fd >= 0) {
        uint32_t actions = wmwl_lease_grant(&l->state, lessee_id);
        if ((actions & LEASE_ACT_SEND_FD) != 0u) {
            drm_lease_refresh();
            wp_drm_lease_v1_send_lease_fd(lr, fd);
        }
        close(fd);
    } else {
        lease_deny(l);
    }
}

static const struct wp_drm_lease_request_v1_interface request_impl = {
    .request_connector = request_request_connector,
    .submit = request_submit,
};

/* --- device ---------------------------------------------------------------- */

static void device_create_request(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    LeaseDevice *dev = wl_resource_get_user_data(res);
    if (dev == NULL) return;
    struct wl_resource *r = wl_resource_create(client, &wp_drm_lease_request_v1_interface,
                                               wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    LeaseRequest *req = calloc(1, sizeof *req);
    if (req == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    req->resource = r;
    req->host = dev->host;
    req->device_uid = dev->uid;
    wl_resource_set_implementation(r, &request_impl, req, request_resource_destroy);
}

static void device_release(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    if (wl_resource_get_user_data(res) != NULL) {
        wp_drm_lease_device_v1_send_released(res);
        /* released is a destructor event: destroy the device resource. */
        wl_resource_destroy(res);
    }
}

static const struct wp_drm_lease_device_v1_interface device_impl = {
    .create_lease_request = device_create_request,
    .release = device_release,
};

static void device_resource_destroy(struct wl_resource *res) {
    LeaseDevice *dev = wl_resource_get_user_data(res);
    if (dev == NULL) return;
    wl_list_remove(&dev->link);
    free(dev);
}

/* Defer the initial handshake during seat loss. Refresh retries on
 * resume. Headless fixtures have no hardware descriptor or connectors. */
static int device_send_hardware_connectors(LeaseDevice *dev) {
    uint32_t has_card = wmwl_drm_lease_has_card() != 0 ? 1u : 0u;
    int fd = -1;
    uint32_t discovery_ok = 0u;
    if (wmwl_lease_device_needs_fd(&dev->policy, has_card) != 0u) {
        fd = wmwl_drm_lease_discovery_fd();
        if (fd >= 0) discovery_ok = 1u;
    }
    uint32_t actions = wmwl_lease_device_handshake(
        &dev->policy, has_card, discovery_ok);
    if ((actions & LEASE_DEV_ACT_DEFER) != 0u) {
        if (fd >= 0) close(fd);
        return 0;
    }
    if ((actions & LEASE_DEV_ACT_SEND_FD) != 0u) {
        wp_drm_lease_device_v1_send_drm_fd(dev->resource, fd);
        close(fd);
        fd = -1;
    } else if (fd >= 0) {
        close(fd);
        fd = -1;
    }
    int32_t count = wmwl_drm_lease_connector_count();
    for (int32_t i = 0; i < count; i++) {
        uint32_t id = 0;
        char name[LEASE_NAME_MAX];
        char desc[LEASE_DESC_MAX];
        name[0] = 0;
        desc[0] = 0;
        if (!wmwl_drm_lease_connector_info(i, &id, name, sizeof name, desc, sizeof desc)) continue;
        LeaseConnectorInfo info;
        memset(&info, 0, sizeof info);
        info.id = id;
        snprintf(info.name, sizeof info.name, "%s", name);
        snprintf(info.desc, sizeof info.desc, "%s", desc);
        device_offer_connector(dev, &info);
    }
    return 1;
}

/* A withdrawn connector resource remains client-owned until destroyed.
 * Publish the replacement set as a single batch per bound device. */
void drm_lease_refresh(void) {
    if (!g_lease.ready) return;
    LeaseConnector *connector;
    wl_list_for_each(connector, &g_lease.connectors, link) {
        uint32_t action = wmwl_lease_connector_refresh(&connector->policy);
        if ((action & LEASE_CONN_ACT_WITHDRAW) != 0u)
            wp_drm_lease_connector_v1_send_withdrawn(connector->resource);
    }
    LeaseDevice *device;
    wl_list_for_each(device, &g_lease.devices, link) {
        if (!device_send_hardware_connectors(device)) continue;
        for (uint32_t i = 0; i < g_lease.policy.test_count
                 && i < LEASE_MAX_TEST_CONNECTORS; i++)
            device_offer_connector(device, &g_lease.test_conns[i]);
        device_send_done(device);
    }
}

void drm_lease_finish_all(void) {
    if (!g_lease.ready) return;
    Lease *lease;
    wl_list_for_each(lease, &g_lease.leases, link) {
        uint32_t actions = wmwl_lease_revoke(&lease->state);
        lease_apply_actions(lease, actions);
    }
}

static void device_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    uint32_t bind_version = wmwl_protocol_bind_version(LEASE_PROTO, version);
    if (bind_version == 0u) return;
    struct wl_resource *res = wl_resource_create(client, &wp_drm_lease_device_v1_interface,
                                                bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    LeaseDevice *dev = calloc(1, sizeof *dev);
    if (dev == NULL) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    dev->resource = res;
    dev->host = h;
    dev->uid = wmwl_lease_host_device_uid(&g_lease.policy);
    wl_list_insert(&g_lease.devices, &dev->link);
    wl_resource_set_implementation(res, &device_impl, dev, device_resource_destroy);
    if (!device_send_hardware_connectors(dev)) return;
    for (uint32_t i = 0; i < g_lease.policy.test_count
             && i < LEASE_MAX_TEST_CONNECTORS; i++)
        device_offer_connector(dev, &g_lease.test_conns[i]);
    device_send_done(dev);
}

/* --- host integration ------------------------------------------------------ */

void drm_lease_register(WmwlHost *h) {
    memset(&g_lease, 0, sizeof g_lease);
    wl_list_init(&g_lease.devices);
    wl_list_init(&g_lease.connectors);
    wl_list_init(&g_lease.leases);
    wmwl_lease_host_reset(&g_lease.policy);
    g_lease.host = h;
    g_lease.ready = 1;
    uint32_t version = wmwl_protocol_supported_version(LEASE_PROTO);
    if (version == 0u) version = 1u;
    wl_global_create(h->display, &wp_drm_lease_device_v1_interface, (int)version, h,
                     device_bind);
}

void drm_lease_teardown(WmwlHost *h) {
    (void)h;
    if (!g_lease.ready) return;
    g_lease.ready = 0;
    g_lease.host = NULL;
}

/* Test-only connector offer: lets native tests exercise the request/deny path
 * on a machine with no leasable DRM connectors. */
void drm_lease_test_offer(WmwlHost *h, uint32_t connector_id) {
    if (h == NULL || !g_lease.ready || g_lease.host != h) return;
    int32_t slot = wmwl_lease_host_test_offer(
        &g_lease.policy, LEASE_MAX_TEST_CONNECTORS);
    if (slot < 0 || slot >= LEASE_MAX_TEST_CONNECTORS) return;
    LeaseConnectorInfo *info = &g_lease.test_conns[slot];
    memset(info, 0, sizeof *info);
    info->id = connector_id;
    snprintf(info->name, sizeof info->name, "TEST-%u", connector_id);
    snprintf(info->desc, sizeof info->desc, "instantWM test connector");
    LeaseDevice *dev;
    wl_list_for_each(dev, &g_lease.devices, link) {
        device_offer_connector(dev, info);
        device_send_done(dev);
    }
}
