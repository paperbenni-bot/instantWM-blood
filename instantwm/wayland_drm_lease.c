/*
 * wayland_drm_lease.c - wp_drm_lease_device_v1 / connector / request / lease.
 *
 * One lease device global models the host's DRM node. In the nested host
 * (and on hardware without an active DRM session) the connector list is
 * empty; a bound client still gets the device handshake (drm_fd when a DRM
 * node is open, then done). Real connector offers and drmModeCreateLease
 * calls live in wayland_drm.c behind TODO(hw): without a DRM/KMS session a
 * request is denied with wp_drm_lease_v1.finished. Protocol state, validation,
 * release/destroy paths and the denial path are complete and tested.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "drm-lease-v1-server-protocol.h"

#define LEASE_MAX_CONNECTORS 32
#define LEASE_MAX_TEST_CONNECTORS 4
#define LEASE_NAME_MAX 64
#define LEASE_DESC_MAX 128

typedef struct LeaseDevice {
    struct wl_list link;
    struct wl_resource *resource;
    WmwlHost *host;
    uint64_t uid;
} LeaseDevice;

typedef struct LeaseConnector {
    struct wl_list link;
    int withdrawn;
    struct wl_resource *resource;
    uint64_t device_uid;
    uint32_t connector_id;
} LeaseConnector;

typedef struct LeaseRequest {
    struct wl_resource *resource;
    WmwlHost *host;
    uint64_t device_uid;
    uint32_t connector_ids[LEASE_MAX_CONNECTORS];
    uint32_t connector_count;
    int withdrawn;
} LeaseRequest;

typedef struct Lease {
    struct wl_list link;
    struct wl_resource *resource;
    WmwlHost *host;
    int granted;
    int finished;
    uint32_t lessee_id;
} Lease;

typedef struct LeaseConnectorInfo {
    uint32_t id;
    char name[LEASE_NAME_MAX];
    char desc[LEASE_DESC_MAX];
} LeaseConnectorInfo;

typedef struct LeaseState {
    WmwlHost *host;
    int ready;
    uint64_t next_uid;
    struct wl_list devices, connectors, leases;
    int test_count;
    LeaseConnectorInfo test_conns[LEASE_MAX_TEST_CONNECTORS];
} LeaseState;

static LeaseState g_lease;
static const struct wp_drm_lease_connector_v1_interface connector_impl;
static const struct wp_drm_lease_request_v1_interface request_impl;
static const struct wp_drm_lease_v1_interface lease_impl;

/* --- connector ------------------------------------------------------------- */

static void lease_connector_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void lease_connector_resource_destroy(struct wl_resource *res) {
    LeaseConnector *c = wl_resource_get_user_data(res);
    if (c) wl_list_remove(&c->link);
    free(c);
}

static const struct wp_drm_lease_connector_v1_interface connector_impl = {
    .destroy = lease_connector_destroy_req,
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

static void lease_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void lease_resource_destroy(struct wl_resource *res) {
    Lease *l = wl_resource_get_user_data(res);
    if (l == NULL) return;
    wl_list_remove(&l->link);
    if (l->granted && l->lessee_id != 0u) {
        wmwl_drm_lease_revoke(l->lessee_id);
        drm_lease_refresh();
    }
    free(l);
}

static const struct wp_drm_lease_v1_interface lease_impl = {
    .destroy = lease_destroy_req,
};

static void lease_deny(Lease *l) {
    if (l == NULL || l->resource == NULL || l->finished) return;
    l->finished = 1;
    wp_drm_lease_v1_send_finished(l->resource);
}

static void request_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void request_resource_destroy(struct wl_resource *res) {
    LeaseRequest *r = wl_resource_get_user_data(res);
    free(r);
}

static void request_request_connector(struct wl_client *client, struct wl_resource *res,
                                      struct wl_resource *connector_res) {
    (void)client;
    LeaseRequest *r = wl_resource_get_user_data(res);
    LeaseConnector *c = connector_res != NULL ? wl_resource_get_user_data(connector_res) : NULL;
    if (r == NULL || c == NULL) return;
    if (c->device_uid != r->device_uid) {
        wl_resource_post_error(res, WP_DRM_LEASE_REQUEST_V1_ERROR_WRONG_DEVICE,
                               "connector belongs to a different lease device");
        return;
    }
    for (uint32_t i = 0; i < r->connector_count; i++) {
        if (r->connector_ids[i] == c->connector_id) {
            wl_resource_post_error(res, WP_DRM_LEASE_REQUEST_V1_ERROR_DUPLICATE_CONNECTOR,
                                   "connector requested twice");
            return;
        }
    }
    if (r->connector_count >= LEASE_MAX_CONNECTORS) {
        wl_client_post_no_memory(client);
        return;
    }
    if (c->withdrawn) r->withdrawn = 1;
    r->connector_ids[r->connector_count++] = c->connector_id;
}

static void request_submit(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    LeaseRequest *req = wl_resource_get_user_data(res);
    if (req == NULL) {
        wl_resource_destroy(res);
        return;
    }
    if (req->connector_count == 0u) {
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
    int fd = req->withdrawn ? -1 : wmwl_drm_lease_create(req->connector_ids, req->connector_count, &lessee_id);
    /* Submit is a destructor request: the request object goes away now. */
    wl_resource_destroy(res);
    if (fd >= 0) {
        l->granted = 1;
        l->lessee_id = lessee_id;
        drm_lease_refresh();
        wp_drm_lease_v1_send_lease_fd(lr, fd);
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

static void device_send_hardware_connectors(LeaseDevice *dev) {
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
}

/* A withdrawn connector resource remains client-owned until destroyed.
 * Publish the replacement set as a single batch per bound device. */
void drm_lease_refresh(void) {
    if (!g_lease.ready) return;
    LeaseConnector *connector;
    wl_list_for_each(connector, &g_lease.connectors, link) {
        if (connector->withdrawn) continue;
        connector->withdrawn = 1;
        wp_drm_lease_connector_v1_send_withdrawn(connector->resource);
    }
    LeaseDevice *device;
    wl_list_for_each(device, &g_lease.devices, link) {
        device_send_hardware_connectors(device);
        for (int i = 0; i < g_lease.test_count; i++)
            device_offer_connector(device, &g_lease.test_conns[i]);
        device_send_done(device);
    }
}

void drm_lease_finish_all(void) {
    if (!g_lease.ready) return;
    Lease *lease;
    wl_list_for_each(lease, &g_lease.leases, link) {
        if (!lease->granted) continue;
        wmwl_drm_lease_revoke(lease->lessee_id);
        lease->granted = 0;
        lease_deny(lease);
    }
}

static void device_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    struct wl_resource *res = wl_resource_create(client, &wp_drm_lease_device_v1_interface,
                                                version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    LeaseDevice *dev = calloc(1, sizeof *dev);
    if (dev == NULL) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    dev->resource = res;
    dev->host = h;
    dev->uid = ++g_lease.next_uid;
    wl_list_insert(&g_lease.devices, &dev->link);
    wl_resource_set_implementation(res, &device_impl, dev, device_resource_destroy);
    /* drm_fd is a non-master node fd used only for device discovery. */
    if (h->drm_fd >= 0) {
        int fd = fcntl(h->drm_fd, F_DUPFD_CLOEXEC, 0);
        if (fd >= 0) {
            wp_drm_lease_device_v1_send_drm_fd(res, fd);
            close(fd);
        }
    }
    device_send_hardware_connectors(dev);
    for (int i = 0; i < g_lease.test_count; i++)
        device_offer_connector(dev, &g_lease.test_conns[i]);
    device_send_done(dev);
}

/* --- host integration ------------------------------------------------------ */

void drm_lease_register(WmwlHost *h) {
    memset(&g_lease, 0, sizeof g_lease);
    wl_list_init(&g_lease.devices);
    wl_list_init(&g_lease.connectors);
    wl_list_init(&g_lease.leases);
    g_lease.host = h;
    g_lease.ready = 1;
    wl_global_create(h->display, &wp_drm_lease_device_v1_interface, 1, h, device_bind);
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
    if (g_lease.test_count >= LEASE_MAX_TEST_CONNECTORS) return;
    LeaseConnectorInfo *info = &g_lease.test_conns[g_lease.test_count++];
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
