/*
 * wayland_extension_host_tests.c - native protocol regression clients for the
 * extension host policy shared with backend/wayland/protocol/extension_host_policy.blood.
 *
 * Covers binding every extension global and checking its v1 events (libwayland
 * rejects registry binds above the advertised global version before the host
 * handler; the defensive clamp is covered by ProtocolBindModel), ext-workspace
 * group/output/rename/id policy, toplevel-icon preferred scale selection and
 * name truncation, image-capture output disable/restore constraints,
 * security-context listener/client lifecycle and capability filtering, and
 * DRM-lease test connector capacity/refresh/withdrawal. Every hook expects a
 * live headless host socket and returns 1 on success, 0 on failure; the Blood
 * integration tests assert rc == 1.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include "../instantwm/wayland_protocols_extra.h"

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/mman.h>

#include "../instantwm/protocols/ext-workspace-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-toplevel-icon-v1-client-protocol.h"
#include "../instantwm/protocols/ext-image-copy-capture-v1-client-protocol.h"
#include "../instantwm/protocols/ext-image-capture-source-v1-client-protocol.h"
#include "../instantwm/protocols/wlr-gamma-control-unstable-v1-client-protocol.h"
#include "../instantwm/protocols/drm-lease-v1-client-protocol.h"
#include "../instantwm/protocols/security-context-v1-client-protocol.h"

#define EH_MAX_GLOBALS 128
#define EH_GLOBAL_NAME 80

typedef struct EhClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    int seen_count;
    int alive;
    char seen_name[EH_MAX_GLOBALS][EH_GLOBAL_NAME];
    uint32_t seen_id[EH_MAX_GLOBALS];
    uint32_t seen_ver[EH_MAX_GLOBALS];
    struct wl_output *output;
} EhClient;

typedef struct EhShm {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int fd;
    int32_t w, h;
} EhShm;

static int eh_pump(EhClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, 0);
        toplevel_icon_sync(h);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(c->display) < 0) {
            c->alive = 0;
            return 0;
        }
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) {
                    c->alive = 0;
                    return 0;
                }
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return c->alive;
}

static void eh_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    EhClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < EH_MAX_GLOBALS) {
        snprintf(c->seen_name[c->seen_count], EH_GLOBAL_NAME, "%s", iface);
        c->seen_id[c->seen_count] = name;
        c->seen_ver[c->seen_count] = version;
        c->seen_count++;
    }
    if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL) {
        uint32_t v = version < 2u ? version : 2u;
        c->output = wl_registry_bind(reg, name, &wl_output_interface, v);
    }
}

static void eh_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener eh_registry_listener = {
    .global = eh_registry_global,
    .global_remove = eh_registry_remove,
};

static int eh_open_fd(WmwlHost *h, uint64_t handle, EhClient *c, int fd) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->display = wl_display_connect_to_fd(fd);
    if (c->display == NULL) return 0;
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        c->alive = 0;
        return 0;
    }
    wl_registry_add_listener(c->registry, &eh_registry_listener, c);
    eh_pump(c, 6);
    return c->alive;
}

static int eh_open(WmwlHost *h, uint64_t handle, EhClient *c) {
    if (h == NULL || h->socket[0] == 0) return 0;
    memset(c, 0, sizeof *c);
    c->host = h;
    c->handle = handle;
    c->alive = 1;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) {
        c->alive = 0;
        return 0;
    }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) {
        wl_display_disconnect(c->display);
        c->display = NULL;
        c->alive = 0;
        return 0;
    }
    wl_registry_add_listener(c->registry, &eh_registry_listener, c);
    eh_pump(c, 6);
    return c->alive;
}

static void eh_close(EhClient *c) {
    if (c == NULL) return;
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    WmwlHost *h = c->host;
    if (h != NULL && h->display != NULL && h->loop != NULL) {
        for (int i = 0; i < 6; i++) {
            wl_event_loop_dispatch(h->loop, 0);
            wl_display_flush_clients(h->display);
        }
    }
    c->alive = 0;
}

static int eh_find_global(const EhClient *c, const char *iface) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen_name[i], iface) == 0) return i;
    }
    return -1;
}

static int eh_has_global(const EhClient *c, const char *iface) {
    return eh_find_global(c, iface) >= 0;
}

static void *eh_bind(EhClient *c, const char *iface,
                     const struct wl_interface *iface_ptr, uint32_t maxv) {
    int i = eh_find_global(c, iface);
    if (i < 0) return NULL;
    uint32_t v = c->seen_ver[i];
    if (maxv != 0u && v > maxv) v = maxv;
    if (v == 0u) v = 1u;
    return wl_registry_bind(c->registry, c->seen_id[i], iface_ptr, v);
}

static int eh_shm_new(EhClient *c, struct wl_shm *shm, int32_t w, int32_t h,
                      uint32_t format, uint32_t argb, EhShm *b) {
    (void)c;
    memset(b, 0, sizeof *b);
    b->fd = -1;
    if (shm == NULL || w <= 0 || h <= 0) return 0;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("instantwm-eh-shm", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return 0; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
        data[i * 4u + 0] = (uint8_t)(argb & 0xFFu);
        data[i * 4u + 1] = (uint8_t)((argb >> 8) & 0xFFu);
        data[i * 4u + 2] = (uint8_t)((argb >> 16) & 0xFFu);
        data[i * 4u + 3] = (uint8_t)((argb >> 24) & 0xFFu);
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    if (pool == NULL) { munmap(data, size); close(fd); return 0; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride, format);
    wl_shm_pool_destroy(pool);
    if (b->buffer == NULL) { munmap(data, size); close(fd); return 0; }
    b->data = data;
    b->size = size;
    b->fd = fd;
    b->w = w;
    b->h = h;
    return 1;
}

static void eh_shm_destroy(EhShm *b) {
    if (b == NULL) return;
    if (b->buffer != NULL) wl_buffer_destroy(b->buffer);
    if (b->data != NULL && b->size > 0) munmap(b->data, b->size);
    if (b->fd >= 0) close(b->fd);
    memset(b, 0, sizeof *b);
    b->fd = -1;
}

/* ========================================================================= */
/* Workspace listeners                                                       */
/* ========================================================================= */

typedef struct EhWsEvent {
    int groups;
    int workspaces;
    int done;
} EhWsEvent;

static void eh_ws_handle_noop(void *d, struct ext_workspace_handle_v1 *h) {
    (void)d; (void)h;
}
static void eh_ws_handle_id(void *d, struct ext_workspace_handle_v1 *h, const char *id) {
    (void)d; (void)h; (void)id;
}
static void eh_ws_handle_name(void *d, struct ext_workspace_handle_v1 *h, const char *name) {
    (void)d; (void)h; (void)name;
}
static void eh_ws_handle_coordinates(void *d, struct ext_workspace_handle_v1 *h,
                                     struct wl_array *coords) {
    (void)d; (void)h; (void)coords;
}
static void eh_ws_handle_state(void *d, struct ext_workspace_handle_v1 *h, uint32_t state) {
    (void)d; (void)h; (void)state;
}
static void eh_ws_handle_caps(void *d, struct ext_workspace_handle_v1 *h, uint32_t caps) {
    (void)d; (void)h; (void)caps;
}
static const struct ext_workspace_handle_v1_listener eh_ws_handle_listener = {
    .id = eh_ws_handle_id, .name = eh_ws_handle_name,
    .coordinates = eh_ws_handle_coordinates, .state = eh_ws_handle_state,
    .capabilities = eh_ws_handle_caps, .removed = eh_ws_handle_noop,
};

static void eh_ws_group_caps(void *d, struct ext_workspace_group_handle_v1 *g, uint32_t caps) {
    (void)d; (void)g; (void)caps;
}
static void eh_ws_group_output_enter(void *d, struct ext_workspace_group_handle_v1 *g,
                                     struct wl_output *o) {
    (void)d; (void)g; (void)o;
}
static void eh_ws_group_output_leave(void *d, struct ext_workspace_group_handle_v1 *g,
                                     struct wl_output *o) {
    (void)d; (void)g; (void)o;
}
static void eh_ws_group_workspace_enter(void *d, struct ext_workspace_group_handle_v1 *g,
                                        struct ext_workspace_handle_v1 *w) {
    (void)d; (void)g; (void)w;
}
static void eh_ws_group_workspace_leave(void *d, struct ext_workspace_group_handle_v1 *g,
                                        struct ext_workspace_handle_v1 *w) {
    (void)d; (void)g; (void)w;
}
static const struct ext_workspace_group_handle_v1_listener eh_ws_group_listener = {
    .capabilities = eh_ws_group_caps,
    .output_enter = eh_ws_group_output_enter,
    .output_leave = eh_ws_group_output_leave,
    .workspace_enter = eh_ws_group_workspace_enter,
    .workspace_leave = eh_ws_group_workspace_leave,
};

static void eh_ws_event_group(void *d, struct ext_workspace_manager_v1 *m,
                              struct ext_workspace_group_handle_v1 *g) {
    (void)m;
    EhWsEvent *e = d;
    e->groups++;
    ext_workspace_group_handle_v1_add_listener(g, &eh_ws_group_listener, e);
}
static void eh_ws_event_workspace(void *d, struct ext_workspace_manager_v1 *m,
                                  struct ext_workspace_handle_v1 *w) {
    (void)m;
    EhWsEvent *e = d;
    e->workspaces++;
    ext_workspace_handle_v1_add_listener(w, &eh_ws_handle_listener, e);
}
static void eh_ws_event_done(void *d, struct ext_workspace_manager_v1 *m) {
    (void)m;
    ((EhWsEvent *)d)->done++;
}
static void eh_ws_event_finished(void *d, struct ext_workspace_manager_v1 *m) {
    (void)d; (void)m;
}
static const struct ext_workspace_manager_v1_listener eh_ws_event_listener = {
    .workspace_group = eh_ws_event_group,
    .workspace = eh_ws_event_workspace,
    .done = eh_ws_event_done,
    .finished = eh_ws_event_finished,
};

/* ========================================================================= */
/* Icon listeners/toplevel helper                                            */
/* ========================================================================= */

typedef struct EhIconMgr {
    int sizes[8];
    int size_count;
    int done;
} EhIconMgr;

static void eh_icon_size(void *d, struct xdg_toplevel_icon_manager_v1 *m, int32_t size) {
    (void)m;
    EhIconMgr *s = d;
    if (s->size_count < 8) s->sizes[s->size_count++] = size;
}
static void eh_icon_done(void *d, struct xdg_toplevel_icon_manager_v1 *m) {
    (void)m;
    ((EhIconMgr *)d)->done++;
}
static const struct xdg_toplevel_icon_manager_v1_listener eh_icon_listener = {
    .icon_size = eh_icon_size,
    .done = eh_icon_done,
};

typedef struct EhIconSetup {
    EhClient c;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct xdg_wm_base *xdg;
    struct wl_surface *surf;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    int configured;
    uint32_t serial;
    uint32_t win;
    int setup_stage;
} EhIconSetup;

static void eh_xs_configure(void *d, struct xdg_surface *xs, uint32_t serial) {
    EhIconSetup *s = d;
    s->serial = serial;
    s->configured = 1;
    xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener eh_xs_listener = {
    .configure = eh_xs_configure,
};
static void eh_tl_configure(void *d, struct xdg_toplevel *tl, int32_t w, int32_t h,
                            struct wl_array *states) {
    (void)d; (void)tl; (void)w; (void)h; (void)states;
}
static void eh_tl_close(void *d, struct xdg_toplevel *tl) {
    (void)d; (void)tl;
}
static const struct xdg_toplevel_listener eh_tl_listener = {
    .configure = eh_tl_configure,
    .close = eh_tl_close,
};

static int eh_icon_setup_open(WmwlHost *h, uint64_t handle, EhIconSetup *s) {
    memset(s, 0, sizeof *s);
    s->setup_stage = 1;
    if (!eh_open(h, handle, &s->c)) return 0;
    s->setup_stage = 2;
    s->comp = eh_bind(&s->c, "wl_compositor", &wl_compositor_interface, 4u);
    s->shm = eh_bind(&s->c, "wl_shm", &wl_shm_interface, 1u);
    s->xdg = eh_bind(&s->c, "xdg_wm_base", &xdg_wm_base_interface, 2u);
    s->setup_stage = 3;
    if (s->comp == NULL || s->shm == NULL || s->xdg == NULL) return 0;
    s->surf = wl_compositor_create_surface(s->comp);
    s->xs = xdg_wm_base_get_xdg_surface(s->xdg, s->surf);
    s->tl = xdg_surface_get_toplevel(s->xs);
    s->setup_stage = 4;
    if (s->surf == NULL || s->xs == NULL || s->tl == NULL) return 0;
    xdg_surface_add_listener(s->xs, &eh_xs_listener, s);
    xdg_toplevel_add_listener(s->tl, &eh_tl_listener, s);
    wl_surface_commit(s->surf);
    s->setup_stage = 5;
    if (!eh_pump(&s->c, 8)) return 0;
    s->setup_stage = 6;
    WmwlEvent ev;
    for (int i = 0; i < 256; i++) {
        if (!pop_event(h, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) {
            s->win = ev.win;
            break;
        }
    }
    s->setup_stage = 7;
    return s->win != 0u;
}

static void eh_icon_setup_close(EhIconSetup *s) {
    if (s->tl != NULL) xdg_toplevel_destroy(s->tl);
    if (s->xs != NULL) xdg_surface_destroy(s->xs);
    if (s->surf != NULL) wl_surface_destroy(s->surf);
    if (s->xdg != NULL) xdg_wm_base_destroy(s->xdg);
    if (s->shm != NULL) wl_shm_destroy(s->shm);
    if (s->comp != NULL) wl_compositor_destroy(s->comp);
    eh_close(&s->c);
}

/* ========================================================================= */
/* Image-capture listeners                                                   */
/* ========================================================================= */

typedef struct EhCaptureSession {
    int buffer_size_events;
    uint32_t w, h;
    int shm_format_events;
    uint32_t format;
    int dmabuf_events;
    int done;
    int stopped;
} EhCaptureSession;

static void eh_ses_size(void *d, struct ext_image_copy_capture_session_v1 *s,
                        uint32_t w, uint32_t h) {
    (void)s;
    EhCaptureSession *st = d;
    st->w = w;
    st->h = h;
    st->buffer_size_events++;
}
static void eh_ses_shm(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t fmt) {
    (void)s;
    EhCaptureSession *st = d;
    st->format = fmt;
    st->shm_format_events++;
}
static void eh_ses_dmabuf_device(void *d, struct ext_image_copy_capture_session_v1 *s,
                                 struct wl_array *a) {
    (void)s; (void)a;
    ((EhCaptureSession *)d)->dmabuf_events++;
}
static void eh_ses_dmabuf_format(void *d, struct ext_image_copy_capture_session_v1 *s,
                                 uint32_t fmt, struct wl_array *a) {
    (void)s; (void)fmt; (void)a;
    ((EhCaptureSession *)d)->dmabuf_events++;
}
static void eh_ses_done(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)s;
    ((EhCaptureSession *)d)->done++;
}
static void eh_ses_stopped(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)s;
    ((EhCaptureSession *)d)->stopped++;
}
static const struct ext_image_copy_capture_session_v1_listener eh_capture_listener = {
    .buffer_size = eh_ses_size,
    .shm_format = eh_ses_shm,
    .dmabuf_device = eh_ses_dmabuf_device,
    .dmabuf_format = eh_ses_dmabuf_format,
    .done = eh_ses_done,
    .stopped = eh_ses_stopped,
};

/* ========================================================================= */
/* Gamma and lease listeners                                                 */
/* ========================================================================= */

typedef struct EhGamma {
    int size_events;
    uint32_t size;
    int failed;
} EhGamma;

static void eh_gamma_size(void *d, struct zwlr_gamma_control_v1 *g, uint32_t size) {
    (void)g;
    EhGamma *s = d;
    s->size = size;
    s->size_events++;
}
static void eh_gamma_failed(void *d, struct zwlr_gamma_control_v1 *g) {
    (void)g;
    ((EhGamma *)d)->failed++;
}
static const struct zwlr_gamma_control_v1_listener eh_gamma_listener = {
    .gamma_size = eh_gamma_size,
    .failed = eh_gamma_failed,
};

typedef struct EhLeaseConn {
    int withdrawn;
    char name[64];
    uint32_t id;
    int id_events;
    int done;
} EhLeaseConn;

typedef struct EhLeaseDev {
    int drm_fd_events;
    int connector_events;
    int done_events;
    int released_events;
    int con_count;
    struct wp_drm_lease_connector_v1 *connectors[16];
    EhLeaseConn conns[16];
} EhLeaseDev;

static void eh_lc_withdrawn(void *d, struct wp_drm_lease_connector_v1 *c) {
    (void)c;
    ((EhLeaseConn *)d)->withdrawn++;
}
static void eh_lc_name(void *d, struct wp_drm_lease_connector_v1 *c, const char *n) {
    (void)c;
    if (n != NULL) snprintf(((EhLeaseConn *)d)->name, 64, "%s", n);
}
static void eh_lc_desc(void *d, struct wp_drm_lease_connector_v1 *c, const char *s) {
    (void)d; (void)c; (void)s;
}
static void eh_lc_id(void *d, struct wp_drm_lease_connector_v1 *c, uint32_t id) {
    (void)c;
    EhLeaseConn *lc = d;
    lc->id = id;
    lc->id_events++;
}
static void eh_lc_done(void *d, struct wp_drm_lease_connector_v1 *c) {
    (void)c;
    ((EhLeaseConn *)d)->done++;
}
static const struct wp_drm_lease_connector_v1_listener eh_lc_listener = {
    .withdrawn = eh_lc_withdrawn,
    .name = eh_lc_name,
    .description = eh_lc_desc,
    .connector_id = eh_lc_id,
    .done = eh_lc_done,
};

static void eh_ld_drm_fd(void *d, struct wp_drm_lease_device_v1 *dev, int32_t fd) {
    (void)dev;
    if (fd >= 0) close(fd);
    ((EhLeaseDev *)d)->drm_fd_events++;
}
static void eh_ld_connector(void *d, struct wp_drm_lease_device_v1 *dev,
                            struct wp_drm_lease_connector_v1 *id) {
    (void)dev;
    EhLeaseDev *ld = d;
    ld->connector_events++;
    if (ld->con_count >= 16) return;
    int i = ld->con_count++;
    ld->connectors[i] = id;
    memset(&ld->conns[i], 0, sizeof ld->conns[i]);
    wp_drm_lease_connector_v1_add_listener(id, &eh_lc_listener, &ld->conns[i]);
}
static void eh_ld_done(void *d, struct wp_drm_lease_device_v1 *dev) {
    (void)dev;
    ((EhLeaseDev *)d)->done_events++;
}
static void eh_ld_released(void *d, struct wp_drm_lease_device_v1 *dev) {
    (void)dev;
    ((EhLeaseDev *)d)->released_events++;
}
static const struct wp_drm_lease_device_v1_listener eh_ld_listener = {
    .drm_fd = eh_ld_drm_fd,
    .connector = eh_ld_connector,
    .done = eh_ld_done,
    .released = eh_ld_released,
};

/* ========================================================================= */
/* 1. Bind extension globals and initial events                              */
/* ========================================================================= */

int32_t wmwl_test_extension_bind_events(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    int ok = 1;

    /* Workspace manager bound above its v1 global version still sends init. */
    {
        EhClient c;
        EhWsEvent ev;
        memset(&ev, 0, sizeof ev);
        if (!eh_open(h, handle, &c)) return 0;
        struct ext_workspace_manager_v1 *mgr =
            eh_bind(&c, "ext_workspace_manager_v1", &ext_workspace_manager_v1_interface, 1u);
        if (mgr == NULL) ok = 0;
        else {
            ext_workspace_manager_v1_add_listener(mgr, &eh_ws_event_listener, &ev);
            eh_pump(&c, 10);
            if (ev.groups != 1 || ev.workspaces < 20 || ev.done < 1) ok = 0;
        }
        eh_close(&c);
        if (!ok) return 0;
    }

    /* Icon manager bound above v1 still advertises 16/32 and done. */
    {
        EhClient c;
        EhIconMgr ev;
        memset(&ev, 0, sizeof ev);
        if (!eh_open(h, handle, &c)) return 0;
        struct xdg_toplevel_icon_manager_v1 *mgr =
            eh_bind(&c, "xdg_toplevel_icon_manager_v1", &xdg_toplevel_icon_manager_v1_interface, 1u);
        if (mgr == NULL) ok = 0;
        else {
            xdg_toplevel_icon_manager_v1_add_listener(mgr, &eh_icon_listener, &ev);
            eh_pump(&c, 8);
            int have16 = 0, have32 = 0;
            for (int i = 0; i < ev.size_count; i++) {
                if (ev.sizes[i] == 16) have16 = 1;
                if (ev.sizes[i] == 32) have32 = 1;
            }
            if (ev.done < 1 || !have16 || !have32) ok = 0;
            xdg_toplevel_icon_manager_v1_destroy(mgr);
        }
        eh_close(&c);
        if (!ok) return 0;
    }

    /* Gamma manager bound above v1 still grants the single v1 control. */
    {
        EhClient c;
        EhGamma ev;
        memset(&ev, 0, sizeof ev);
        if (!eh_open(h, handle, &c)) return 0;
        struct zwlr_gamma_control_manager_v1 *mgr =
            eh_bind(&c, "zwlr_gamma_control_manager_v1", &zwlr_gamma_control_manager_v1_interface, 1u);
        if (mgr == NULL || c.output == NULL) ok = 0;
        else {
            struct zwlr_gamma_control_v1 *ctl =
                zwlr_gamma_control_manager_v1_get_gamma_control(mgr, c.output);
            if (ctl == NULL) ok = 0;
            else {
                zwlr_gamma_control_v1_add_listener(ctl, &eh_gamma_listener, &ev);
                eh_pump(&c, 8);
                if (ev.size_events != 1 || ev.size != 256u || ev.failed != 0) ok = 0;
                zwlr_gamma_control_v1_destroy(ctl);
            }
            zwlr_gamma_control_manager_v1_destroy(mgr);
        }
        eh_close(&c);
        if (!ok) return 0;
    }

    /* DRM lease device bound above v1 still performs its initial done. */
    {
        EhClient c;
        EhLeaseDev ld;
        memset(&ld, 0, sizeof ld);
        if (!eh_open(h, handle, &c)) return 0;
        struct wp_drm_lease_device_v1 *dev =
            eh_bind(&c, "wp_drm_lease_device_v1", &wp_drm_lease_device_v1_interface, 1u);
        if (dev == NULL) ok = 0;
        else {
            wp_drm_lease_device_v1_add_listener(dev, &eh_ld_listener, &ld);
            eh_pump(&c, 8);
            if (ld.done_events != 1 || ld.connector_events != 0 || ld.released_events != 0)
                ok = 0;
            wp_drm_lease_device_v1_release(dev);
            eh_pump(&c, 6);
            if (ld.released_events != 1) ok = 0;
        }
        eh_close(&c);
        if (!ok) return 0;
    }

    /* Capture managers bound above v1 still send session constraints. */
    {
        EhClient c;
        EhCaptureSession st;
        memset(&st, 0, sizeof st);
        if (!eh_open(h, handle, &c)) return 0;
        struct ext_image_copy_capture_manager_v1 *mgr =
            eh_bind(&c, "ext_image_copy_capture_manager_v1", &ext_image_copy_capture_manager_v1_interface, 1u);
        struct ext_output_image_capture_source_manager_v1 *osrc_mgr =
            eh_bind(&c, "ext_output_image_capture_source_manager_v1", &ext_output_image_capture_source_manager_v1_interface, 1u);
        struct ext_foreign_toplevel_image_capture_source_manager_v1 *fsrc_mgr =
            eh_bind(&c, "ext_foreign_toplevel_image_capture_source_manager_v1", &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1u);
        if (mgr == NULL || osrc_mgr == NULL || fsrc_mgr == NULL || c.output == NULL) ok = 0;
        else {
            struct ext_image_capture_source_v1 *src =
                ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
            struct ext_image_copy_capture_session_v1 *ses = src != NULL
                ? ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u)
                : NULL;
            if (ses == NULL) ok = 0;
            else {
                ext_image_copy_capture_session_v1_add_listener(ses, &eh_capture_listener, &st);
                eh_pump(&c, 8);
                if (st.done < 1 || st.buffer_size_events != 1
                    || st.w != (uint32_t)h->width || st.h != (uint32_t)h->height
                    || st.format != WL_SHM_FORMAT_XRGB8888 || st.stopped != 0)
                    ok = 0;
                ext_image_copy_capture_session_v1_destroy(ses);
            }
            if (src != NULL) ext_image_capture_source_v1_destroy(src);
            ext_foreign_toplevel_image_capture_source_manager_v1_destroy(fsrc_mgr);
            ext_output_image_capture_source_manager_v1_destroy(osrc_mgr);
            ext_image_copy_capture_manager_v1_destroy(mgr);
        }
        eh_close(&c);
        if (!ok) return 0;
    }

    /* Security manager bound above v1 still validates the listener fds. */
    {
        EhClient c;
        int p[2] = { -1, -1 };
        int badfd = -1;
        if (!eh_open(h, handle, &c)) return 0;
        struct wp_security_context_manager_v1 *mgr =
            eh_bind(&c, "wp_security_context_manager_v1", &wp_security_context_manager_v1_interface, 1u);
        if (mgr == NULL) ok = 0;
        else if (pipe2(p, O_CLOEXEC) != 0) ok = 0;
        else {
            badfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
            if (badfd < 0) ok = 0;
            else {
                (void)wp_security_context_manager_v1_create_listener(mgr, badfd, p[0]);
                eh_pump(&c, 8);
                const struct wl_interface *iface = NULL;
                uint32_t id = 0;
                uint32_t code = wl_display_get_protocol_error(c.display, &iface, &id);
                if (code != WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_INVALID_LISTEN_FD
                    || iface != &wp_security_context_manager_v1_interface)
                    ok = 0;
            }
        }
        if (badfd >= 0) close(badfd);
        if (p[0] >= 0) close(p[0]);
        if (p[1] >= 0) close(p[1]);
        eh_close(&c);
    }
    return ok ? 1 : 0;
}

/* ========================================================================= */
/* 2. Workspace host policy                                                  */
/* ========================================================================= */

typedef struct EhWsSlot {
    struct ext_workspace_handle_v1 *proxy;
    uint32_t coord;
    int have_coord;
    char id[64];
    char name[64];
    int removed;
} EhWsSlot;

typedef struct EhWsPolicy {
    EhClient *c;
    struct ext_workspace_manager_v1 *mgr;
    struct ext_workspace_group_handle_v1 *group;
    int groups;
    int workspaces;
    int done;
    int finished;
    uint32_t group_caps;
    int output_enters;
    EhWsSlot slots[64];
    int slot_count;
} EhWsPolicy;

static void eh_wsp_handle_id(void *d, struct ext_workspace_handle_v1 *h, const char *id) {
    (void)h;
    if (id != NULL) snprintf(((EhWsSlot *)d)->id, 64, "%s", id);
}
static void eh_wsp_handle_name(void *d, struct ext_workspace_handle_v1 *h, const char *name) {
    (void)h;
    if (name != NULL) snprintf(((EhWsSlot *)d)->name, 64, "%s", name);
}
static void eh_wsp_handle_coordinates(void *d, struct ext_workspace_handle_v1 *h,
                                      struct wl_array *coords) {
    (void)h;
    EhWsSlot *s = d;
    if (coords != NULL && coords->size >= sizeof(uint32_t)) {
        uint32_t *v = coords->data;
        s->coord = v[0];
        s->have_coord = 1;
    }
}
static void eh_wsp_handle_state(void *d, struct ext_workspace_handle_v1 *h, uint32_t state) {
    (void)d; (void)h; (void)state;
}
static void eh_wsp_handle_caps(void *d, struct ext_workspace_handle_v1 *h, uint32_t caps) {
    (void)d; (void)h; (void)caps;
}
static void eh_wsp_handle_removed(void *d, struct ext_workspace_handle_v1 *h) {
    (void)h;
    ((EhWsSlot *)d)->removed = 1;
}
static const struct ext_workspace_handle_v1_listener eh_wsp_handle_listener = {
    .id = eh_wsp_handle_id, .name = eh_wsp_handle_name,
    .coordinates = eh_wsp_handle_coordinates, .state = eh_wsp_handle_state,
    .capabilities = eh_wsp_handle_caps, .removed = eh_wsp_handle_removed,
};
static void eh_wsp_group_caps(void *d, struct ext_workspace_group_handle_v1 *g, uint32_t caps) {
    (void)g;
    ((EhWsPolicy *)d)->group_caps = caps;
}
static void eh_wsp_group_out_enter(void *d, struct ext_workspace_group_handle_v1 *g,
                                   struct wl_output *o) {
    (void)g; (void)o;
    ((EhWsPolicy *)d)->output_enters++;
}
static void eh_wsp_group_out_leave(void *d, struct ext_workspace_group_handle_v1 *g,
                                   struct wl_output *o) {
    (void)d; (void)g; (void)o;
}
static void eh_wsp_group_ws_enter(void *d, struct ext_workspace_group_handle_v1 *g,
                                  struct ext_workspace_handle_v1 *w) {
    (void)d; (void)g; (void)w;
}
static void eh_wsp_group_ws_leave(void *d, struct ext_workspace_group_handle_v1 *g,
                                  struct ext_workspace_handle_v1 *w) {
    (void)d; (void)g; (void)w;
}
static const struct ext_workspace_group_handle_v1_listener eh_wsp_group_listener = {
    .capabilities = eh_wsp_group_caps,
    .output_enter = eh_wsp_group_out_enter,
    .output_leave = eh_wsp_group_out_leave,
    .workspace_enter = eh_wsp_group_ws_enter,
    .workspace_leave = eh_wsp_group_ws_leave,
};
static void eh_wsp_manager_group(void *d, struct ext_workspace_manager_v1 *m,
                                 struct ext_workspace_group_handle_v1 *g) {
    (void)m;
    EhWsPolicy *p = d;
    p->groups++;
    p->group = g;
    ext_workspace_group_handle_v1_add_listener(g, &eh_wsp_group_listener, p);
}
static void eh_wsp_manager_workspace(void *d, struct ext_workspace_manager_v1 *m,
                                     struct ext_workspace_handle_v1 *w) {
    (void)m;
    EhWsPolicy *p = d;
    p->workspaces++;
    if (p->slot_count >= 64) return;
    EhWsSlot *s = &p->slots[p->slot_count++];
    memset(s, 0, sizeof *s);
    s->proxy = w;
    ext_workspace_handle_v1_add_listener(w, &eh_wsp_handle_listener, s);
}
static void eh_wsp_manager_done(void *d, struct ext_workspace_manager_v1 *m) {
    (void)m;
    ((EhWsPolicy *)d)->done++;
}
static void eh_wsp_manager_finished(void *d, struct ext_workspace_manager_v1 *m) {
    (void)m;
    ((EhWsPolicy *)d)->finished++;
}
static const struct ext_workspace_manager_v1_listener eh_wsp_manager_listener = {
    .workspace_group = eh_wsp_manager_group,
    .workspace = eh_wsp_manager_workspace,
    .done = eh_wsp_manager_done,
    .finished = eh_wsp_manager_finished,
};

static EhWsSlot *eh_wsp_find(EhWsPolicy *p, uint32_t coord) {
    for (int i = 0; i < p->slot_count; i++) {
        if (!p->slots[i].removed && p->slots[i].have_coord
            && p->slots[i].coord == coord)
            return &p->slots[i];
    }
    return NULL;
}

int32_t wmwl_test_extension_workspace_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    EhClient c;
    if (!eh_open(h, handle, &c)) return 0;
    EhWsPolicy p;
    memset(&p, 0, sizeof p);
    p.c = &c;
    int32_t rc = 0;
    int stage = 0;
    p.mgr = eh_bind(&c, "ext_workspace_manager_v1", &ext_workspace_manager_v1_interface, 1u);
    if (p.mgr == NULL) goto out;
    stage = 1;
    ext_workspace_manager_v1_add_listener(p.mgr, &eh_wsp_manager_listener, &p);
    eh_pump(&c, 10);
    stage = 2;
    if (p.groups != 1 || p.workspaces < 20 || p.done < 1 || p.group == NULL) goto out;
    if ((p.group_caps & EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE) == 0u
        || p.output_enters < 1)
        goto out;
    EhWsSlot *tag0 = eh_wsp_find(&p, 0u);
    if (tag0 == NULL || strcmp(tag0->id, "tag-1") != 0 || strcmp(tag0->name, "1") != 0)
        goto out;
    stage = 3;

    /* Host rename stops at the first embedded NUL. */
    {
        const uint8_t embedded[5] = { 'a', 'b', 0, 'c', 'd' };
        if (wmwl_workspace_set_name(handle, 0u, embedded, 5u) != 1) goto out;
        eh_pump(&c, 8);
        tag0 = eh_wsp_find(&p, 0u);
        if (tag0 == NULL || strcmp(tag0->name, "ab") != 0) goto out;
    }
    /* Host rename caps at WORKSPACE_NAME_MAX-1 = 63 bytes. */
    {
        char longn[90];
        memset(longn, 'x', sizeof longn);
        if (wmwl_workspace_set_name(handle, 0u, (const uint8_t *)longn, sizeof longn) != 1)
            goto out;
        eh_pump(&c, 8);
        tag0 = eh_wsp_find(&p, 0u);
        if (tag0 == NULL || strlen(tag0->name) != 63u) goto out;
        for (size_t i = 0; i < 63u; i++) {
            if (tag0->name[i] != 'x') goto out;
        }
        if (tag0->name[63] != '\0') goto out;
    }
    /* Empty rename clears the custom name. */
    if (wmwl_workspace_set_name(handle, 0u, (const uint8_t *)"", 0u) != 1) goto out;
    eh_pump(&c, 8);
    tag0 = eh_wsp_find(&p, 0u);
    if (tag0 == NULL || tag0->name[0] != '\0') goto out;

    /* Dynamic create keeps seq-based ids and numeric fallback names. */
    ext_workspace_group_handle_v1_create_workspace(p.group, "dyn");
    ext_workspace_manager_v1_commit(p.mgr);
    eh_pump(&c, 10);
    EhWsSlot *dyn = eh_wsp_find(&p, 20u);
    if (dyn == NULL || strcmp(dyn->id, "ws-21") != 0 || strcmp(dyn->name, "dyn") != 0)
        goto out;
    ext_workspace_group_handle_v1_create_workspace(p.group, "");
    ext_workspace_manager_v1_commit(p.mgr);
    eh_pump(&c, 10);
    EhWsSlot *num = eh_wsp_find(&p, 21u);
    if (num == NULL || strcmp(num->id, "ws-22") != 0 || strcmp(num->name, "22") != 0)
        goto out;
    ext_workspace_manager_v1_stop(p.mgr);
    eh_pump(&c, 6);
    if (p.finished != 1) goto out;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: workspace policy failed stage %d groups=%d ws=%d done=%d\n",
                          stage, p.groups, p.workspaces, p.done);
    eh_close(&c);
    return rc;
}

/* ========================================================================= */
/* 3. Toplevel-icon host policy                                              */
/* ========================================================================= */

int32_t wmwl_test_extension_icon_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    EhIconSetup s;
    if (!eh_icon_setup_open(h, handle, &s)) {
        fprintf(stderr, "instantwm[test]: icon setup failed stage %d configured=%d win=%u alive=%d\n",
                s.setup_stage, s.configured, s.win, s.c.alive);
        eh_icon_setup_close(&s);
        return 0;
    }
    int32_t rc = 0;
    EhIconMgr im;
    memset(&im, 0, sizeof im);
    struct xdg_toplevel_icon_manager_v1 *mgr = NULL;
    struct xdg_toplevel_icon_v1 *icon = NULL;
    struct xdg_toplevel_icon_v1 *icon2 = NULL;
    EhShm red, green;
    memset(&red, 0, sizeof red);
    memset(&green, 0, sizeof green);
    red.fd = green.fd = -1;
    int stage = 0;

    mgr = eh_bind(&s.c, "xdg_toplevel_icon_manager_v1",
                  &xdg_toplevel_icon_manager_v1_interface, 1u);
    if (mgr == NULL) goto out;
    stage = 1;
    xdg_toplevel_icon_manager_v1_add_listener(mgr, &eh_icon_listener, &im);
    eh_pump(&s.c, 8);
    {
        int have16 = 0, have32 = 0;
        for (int i = 0; i < im.size_count; i++) {
            if (im.sizes[i] == 16) have16 = 1;
            if (im.sizes[i] == 32) have32 = 1;
        }
        if (im.done != 1 || !have16 || !have32) goto out;
    }
    stage = 2;
    if (!eh_shm_new(&s.c, s.shm, 16, 16, WL_SHM_FORMAT_ARGB8888, 0xFFFF0000u, &red))
        goto out;
    if (!eh_shm_new(&s.c, s.shm, 8, 8, WL_SHM_FORMAT_ARGB8888, 0xFF00FF00u, &green))
        goto out;
    stage = 3;
    icon = xdg_toplevel_icon_manager_v1_create_icon(mgr);
    if (icon == NULL) goto out;
    {
        char long_name[201];
        memset(long_name, 'n', sizeof long_name);
        long_name[200] = '\0';
        xdg_toplevel_icon_v1_set_name(icon, long_name);
    }
    xdg_toplevel_icon_v1_add_buffer(icon, red.buffer, 2);
    xdg_toplevel_icon_v1_add_buffer(icon, green.buffer, 1);
    xdg_toplevel_icon_manager_v1_set_icon(mgr, s.tl, icon);
    wl_surface_commit(s.surf);
    eh_pump(&s.c, 10);
    stage = 4;
    {
        int32_t sz[3] = { 0, 0, 0 };
        if (wmwl_toplevel_icon_size(handle, s.win, sz, 3u) != 1) goto out;
        if (sz[0] != 8 || sz[1] != 8 || sz[2] != 1) goto out;
        uint8_t px[8 * 8 * 4];
        int32_t got = wmwl_toplevel_icon_pixels(handle, s.win, px, sizeof px);
        if (got != (int32_t)sizeof px) goto out;
        if (px[0] != 0u || px[1] != 255u || px[2] != 0u || px[3] != 255u) goto out;
        uint8_t name[256];
        memset(name, 0, sizeof name);
        int32_t n = wmwl_toplevel_icon_name(handle, s.win, name, sizeof name);
        if (n != 127) goto out;
        for (int i = 0; i < 127; i++) {
            if (name[i] != (uint8_t)'n') goto out;
        }
        if (name[127] != 0u) goto out;
    }
    stage = 5;
    /* With only a scale-2 buffer, the first buffer is selected. */
    icon2 = xdg_toplevel_icon_manager_v1_create_icon(mgr);
    if (icon2 == NULL) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon2, red.buffer, 2);
    xdg_toplevel_icon_manager_v1_set_icon(mgr, s.tl, icon2);
    wl_surface_commit(s.surf);
    eh_pump(&s.c, 10);
    stage = 6;
    {
        int32_t sz[3] = { 0, 0, 0 };
        if (wmwl_toplevel_icon_size(handle, s.win, sz, 3u) != 1) goto out;
        if (sz[0] != 16 || sz[1] != 16 || sz[2] != 2) goto out;
        uint8_t px[16 * 16 * 4];
        int32_t got = wmwl_toplevel_icon_pixels(handle, s.win, px, sizeof px);
        if (got != (int32_t)sizeof px) goto out;
        if (px[0] != 255u || px[1] != 0u || px[2] != 0u || px[3] != 255u) goto out;
    }
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: icon host policy failed at stage %d\n", stage);
    if (icon2 != NULL) xdg_toplevel_icon_v1_destroy(icon2);
    if (icon != NULL) xdg_toplevel_icon_v1_destroy(icon);
    if (mgr != NULL) xdg_toplevel_icon_manager_v1_destroy(mgr);
    eh_shm_destroy(&green);
    eh_shm_destroy(&red);
    eh_icon_setup_close(&s);
    return rc;
}

/* ========================================================================= */
/* 4. Image-capture host policy                                              */
/* ========================================================================= */

int32_t wmwl_test_extension_image_capture_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    EhClient c;
    if (!eh_open(h, handle, &c)) return 0;
    int32_t orig_w = h->width, orig_h = h->height;
    int32_t rc = 0;
    struct ext_image_copy_capture_manager_v1 *mgr = NULL;
    struct ext_output_image_capture_source_manager_v1 *osrc_mgr = NULL;
    struct ext_image_capture_source_v1 *src = NULL;
    struct ext_image_copy_capture_session_v1 *ses = NULL;
    struct ext_image_capture_source_v1 *src2 = NULL;
    struct ext_image_copy_capture_session_v1 *ses2 = NULL;
    EhCaptureSession st, st2;
    memset(&st, 0, sizeof st);
    memset(&st2, 0, sizeof st2);
    int stage = 0;
    mgr = eh_bind(&c, "ext_image_copy_capture_manager_v1", &ext_image_copy_capture_manager_v1_interface, 1u);
    osrc_mgr = eh_bind(&c, "ext_output_image_capture_source_manager_v1", &ext_output_image_capture_source_manager_v1_interface, 1u);
    if (mgr == NULL || osrc_mgr == NULL || c.output == NULL) goto out;
    stage = 1;
    src = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src == NULL) goto out;
    ses = ext_image_copy_capture_manager_v1_create_session(mgr, src, 0u);
    if (ses == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(ses, &eh_capture_listener, &st);
    eh_pump(&c, 8);
    if (!c.alive || st.done < 1 || st.buffer_size_events != 1
        || st.w != (uint32_t)orig_w || st.h != (uint32_t)orig_h
        || st.format != WL_SHM_FORMAT_XRGB8888 || st.stopped != 0)
        goto out;
    stage = 2;
    /* Disable the output with a source-range-unchanged constraint: the existing
     * session compares raw extents and stays alive without stopping. */
    if (wmwl_apply_output_config(handle, 0, 0, 0, 0, 0, 0, 0, 1000) != 1) goto out;
    eh_pump(&c, 8);
    if (!c.alive || st.stopped != 0) goto out;
    stage = 3;
    /* A session created while the output is disabled falls back to 1x1. */
    src2 = ext_output_image_capture_source_manager_v1_create_source(osrc_mgr, c.output);
    if (src2 == NULL) goto out;
    ses2 = ext_image_copy_capture_manager_v1_create_session(mgr, src2, 0u);
    if (ses2 == NULL) goto out;
    ext_image_copy_capture_session_v1_add_listener(ses2, &eh_capture_listener, &st2);
    eh_pump(&c, 8);
    if (!c.alive || st2.done < 1 || st2.buffer_size_events != 1
        || st2.w != 1u || st2.h != 1u || st2.stopped != 0)
        goto out;
    stage = 4;
    /* Re-enabling publishes the output-sized constraints to that session. */
    if (wmwl_apply_output_config(handle, 1, orig_w, orig_h, 60000, 0, 0, 0, 1000) != 1)
        goto out;
    eh_pump(&c, 8);
    if (!c.alive || st2.buffer_size_events != 2
        || st2.w != (uint32_t)orig_w || st2.h != (uint32_t)orig_h
        || st2.done < 2 || st2.stopped != 0)
        goto out;
    stage = 5;
    rc = 1;
out:
    if (rc != 1) fprintf(stderr, "instantwm[test]: capture policy failed stage %d alive=%d ev=%d w=%u h=%u done=%d stop=%d\n",
                         stage, c.alive, st2.buffer_size_events, st2.w, st2.h, st2.done, st2.stopped);
    if (h != NULL && h->open && (h->width != orig_w || h->height != orig_h
                                 || !h->output_enabled)) {
        (void)wmwl_apply_output_config(handle, 1, orig_w, orig_h, 60000, 0, 0, 0, 1000);
    }
    if (ses2 != NULL) ext_image_copy_capture_session_v1_destroy(ses2);
    if (src2 != NULL) ext_image_capture_source_v1_destroy(src2);
    if (ses != NULL) ext_image_copy_capture_session_v1_destroy(ses);
    if (src != NULL) ext_image_capture_source_v1_destroy(src);
    if (osrc_mgr != NULL) ext_output_image_capture_source_manager_v1_destroy(osrc_mgr);
    if (mgr != NULL) ext_image_copy_capture_manager_v1_destroy(mgr);
    eh_close(&c);
    return rc;
}

/* ========================================================================= */
/* 5. Security-context host policy                                           */
/* ========================================================================= */

static int eh_make_listener_socket(struct sockaddr_un *addr, socklen_t *addr_len) {
    static unsigned counter = 0;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    memset(addr, 0, sizeof *addr);
    addr->sun_family = AF_UNIX;
    int n = snprintf(addr->sun_path + 1, sizeof addr->sun_path - 1,
                     "instantwm-eh-sec-%d-%u", (int)getpid(), counter++);
    if (n <= 0) { close(fd); return -1; }
    *addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + (size_t)n);
    if (bind(fd, (struct sockaddr *)addr, *addr_len) != 0) { close(fd); return -1; }
    if (listen(fd, 8) != 0) { close(fd); return -1; }
    return fd;
}

static int eh_connect_abstract(const struct sockaddr_un *addr, socklen_t addr_len) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (const struct sockaddr *)addr, addr_len) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int eh_sec_restricted_name(const char *name) {
    static const char *const restricted[] = {
        "wp_security_context_manager_v1",
        "ext_transient_seat_manager_v1",
        "ext_data_control_manager_v1",
        "zwlr_data_control_manager_v1",
        "zwlr_screencopy_manager_v1",
        "ext_image_copy_capture_manager_v1",
        "ext_output_image_capture_source_manager_v1",
        "ext_foreign_toplevel_image_capture_source_manager_v1",
        "zwlr_output_manager_v1",
        "zxdg_output_manager_v1",
        "zwlr_output_power_manager_v1",
        "zwp_input_method_manager_v2",
        "zwp_virtual_keyboard_manager_v1",
        "zwlr_virtual_pointer_manager_v1",
        "zwp_keyboard_shortcuts_inhibit_manager_v1",
        "ext_session_lock_manager_v1",
        "xwayland_shell_v1",
        "zwlr_gamma_control_manager_v1",
        "wp_drm_lease_device_v1",
        "ext_workspace_manager_v1",
        "zwlr_foreign_toplevel_manager_v1",
        "ext_foreign_toplevel_list_v1",
        "zwlr_layer_shell_v1",
        "ext_idle_notifier_v1",
        "zxdg_exporter_v1",
        "zxdg_importer_v1",
        "zxdg_exporter_v2",
        "zxdg_importer_v2",
        NULL,
    };
    for (int i = 0; restricted[i] != NULL; i++) {
        if (strcmp(name, restricted[i]) == 0) return 1;
    }
    return 0;
}

static int eh_sec_check_sandbox_globals(const EhClient *c) {
    if (!eh_has_global(c, "wl_compositor") || !eh_has_global(c, "wl_shm")
        || !eh_has_global(c, "xdg_wm_base") || !eh_has_global(c, "wl_data_device_manager")
        || !eh_has_global(c, "wp_cursor_shape_manager_v1")
        || !eh_has_global(c, "zxdg_decoration_manager_v1"))
        return 0;
    for (int i = 0; i < c->seen_count; i++) {
        if (eh_sec_restricted_name(c->seen_name[i])) return 0;
    }
    return 1;
}

int32_t wmwl_test_extension_security_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    EhClient creator, sandbox;
    memset(&creator, 0, sizeof creator);
    memset(&sandbox, 0, sizeof sandbox);
    struct wp_security_context_manager_v1 *mgr = NULL;
    struct wp_security_context_v1 *ctx = NULL;
    struct sockaddr_un addr;
    socklen_t addr_len = 0;
    int lfd = -1;
    int pipefd[2] = { -1, -1 };
    int32_t rc = 0;
    if (!eh_open(h, handle, &creator)) return 0;
    mgr = eh_bind(&creator, "wp_security_context_manager_v1", &wp_security_context_manager_v1_interface, 1u);
    if (mgr == NULL) goto out;
    lfd = eh_make_listener_socket(&addr, &addr_len);
    if (lfd < 0) goto out;
    if (pipe2(pipefd, O_CLOEXEC) != 0) goto out;
    ctx = wp_security_context_manager_v1_create_listener(mgr, lfd, pipefd[0]);
    if (ctx == NULL) goto out;
    wp_security_context_v1_set_sandbox_engine(ctx, "org.example.HostPolicy");
    wp_security_context_v1_set_app_id(ctx, "app.host-policy");
    wp_security_context_v1_set_instance_id(ctx, "instance-host");
    wp_security_context_v1_commit(ctx);
    eh_pump(&creator, 4);
    close(lfd); lfd = -1;
    close(pipefd[0]); pipefd[0] = -1;

    {
        int sfd = eh_connect_abstract(&addr, addr_len);
        if (sfd < 0) goto out;
        if (!eh_open_fd(h, handle, &sandbox, sfd)) { close(sfd); goto out; }
        if (!eh_sec_check_sandbox_globals(&sandbox)) goto out;
        if (wmwl_security_context_accepted(handle) != 1u
            || wmwl_security_context_clients(handle) != 1u)
            goto out;
        uint8_t eng[64], app[64], inst[64];
        uint32_t bits = wmwl_security_context_client_meta(
            handle, 0u, eng, sizeof eng, app, sizeof app, inst, sizeof inst);
        if (bits != 7u || strcmp((const char *)eng, "org.example.HostPolicy") != 0
            || strcmp((const char *)app, "app.host-policy") != 0
            || strcmp((const char *)inst, "instance-host") != 0)
            goto out;
        eh_close(&sandbox);
        if (wmwl_security_context_clients(handle) != 0u
            || wmwl_security_context_accepted(handle) != 1u)
            goto out;
    }
    /* Destroying the creator and context keeps the committed listener. */
    wp_security_context_v1_destroy(ctx);
    ctx = NULL;
    wp_security_context_manager_v1_destroy(mgr);
    mgr = NULL;
    eh_close(&creator);
    {
        int sfd = eh_connect_abstract(&addr, addr_len);
        if (sfd < 0) goto out;
        if (!eh_open_fd(h, handle, &sandbox, sfd)) { close(sfd); goto out; }
        if (!eh_sec_check_sandbox_globals(&sandbox)) goto out;
        if (wmwl_security_context_accepted(handle) != 2u
            || wmwl_security_context_clients(handle) != 1u)
            goto out;
        eh_close(&sandbox);
        if (wmwl_security_context_clients(handle) != 0u
            || wmwl_security_context_accepted(handle) != 2u)
            goto out;
    }
    close(pipefd[1]);
    pipefd[1] = -1;
    for (int i = 0; i < 8; i++) {
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
    }
    {
        int sfd = eh_connect_abstract(&addr, addr_len);
        if (sfd >= 0) { close(sfd); goto out; }
    }
    rc = 1;
out:
    if (ctx != NULL) wp_security_context_v1_destroy(ctx);
    if (mgr != NULL) wp_security_context_manager_v1_destroy(mgr);
    if (lfd >= 0) close(lfd);
    if (pipefd[0] >= 0) close(pipefd[0]);
    if (pipefd[1] >= 0) close(pipefd[1]);
    eh_close(&sandbox);
    eh_close(&creator);
    return rc;
}

/* ========================================================================= */
/* 6. DRM-lease host policy                                                  */
/* ========================================================================= */

int32_t wmwl_test_extension_lease_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    EhClient c;
    if (!eh_open(h, handle, &c)) return 0;
    int32_t rc = 0;
    EhLeaseDev ld;
    memset(&ld, 0, sizeof ld);
    struct wp_drm_lease_device_v1 *dev =
        eh_bind(&c, "wp_drm_lease_device_v1", &wp_drm_lease_device_v1_interface, 1u);
    if (dev == NULL) goto out;
    wp_drm_lease_device_v1_add_listener(dev, &eh_ld_listener, &ld);
    eh_pump(&c, 8);
    if (ld.done_events != 1 || ld.connector_events != 0) goto out;

    /* The fixed test list accepts four connectors and ignores the fifth. */
    for (uint32_t i = 0; i < 5u; i++) drm_lease_test_offer(h, 100u + i);
    eh_pump(&c, 8);
    if (ld.connector_events != 4 || ld.con_count != 4 || ld.done_events != 5)
        goto out;
    for (int i = 0; i < 4; i++) {
        if (ld.conns[i].id != 100u + (uint32_t)i || ld.conns[i].id_events != 1
            || ld.conns[i].done != 1 || ld.conns[i].withdrawn != 0)
            goto out;
        char want[32];
        snprintf(want, sizeof want, "TEST-%u", 100u + (uint32_t)i);
        if (strcmp(ld.conns[i].name, want) != 0) goto out;
    }
    /* Refresh withdraws old connectors once and re-offers the four tests. */
    drm_lease_refresh();
    eh_pump(&c, 10);
    if (ld.connector_events != 8 || ld.con_count != 8 || ld.done_events != 6)
        goto out;
    for (int i = 0; i < 4; i++) {
        if (ld.conns[i].withdrawn != 1) goto out;
        if (ld.conns[4 + i].id != 100u + (uint32_t)i
            || ld.conns[4 + i].id_events != 1 || ld.conns[4 + i].done != 1
            || ld.conns[4 + i].withdrawn != 0)
            goto out;
    }
    wp_drm_lease_device_v1_release(dev);
    eh_pump(&c, 8);
    if (ld.released_events != 1) goto out;
    rc = 1;
out:
    eh_close(&c);
    return rc;
}
