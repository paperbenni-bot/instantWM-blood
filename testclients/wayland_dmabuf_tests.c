/*
 * wayland_dmabuf_tests.c - native linux-dmabuf/wl_drm/syncobj protocol
 * regression hooks and policy fixtures moved out of the production dmabuf host
 * translation unit. These symbols are only linked for tests.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include <drm_fourcc.h>

#include "../instantwm/protocols/linux-dmabuf-v1-client-protocol.h"
#include "../instantwm/protocols/linux-dmabuf-v1-server-protocol.h"
#include "../instantwm/protocols/linux-drm-syncobj-v1-client-protocol.h"
#include "../instantwm/protocols/linux-drm-syncobj-v1-server-protocol.h"
#include "../instantwm/protocols/wayland-drm-client-protocol.h"

extern uint32_t wmwl_dmabuf_rgb_bpp(uint32_t format);
extern uint32_t wmwl_dmabuf_extension_has(const uint8_t *list, size_t list_len,
                                          const uint8_t *name, size_t name_len);
extern uint32_t wmwl_dmabuf_select_formats(const int32_t *fmts, size_t fmts_len,
                                           int32_t *out, size_t out_len, uint32_t cap);
extern uint32_t wmwl_dmabuf_select_modifiers(const uint64_t *mods, size_t mods_len,
                                             const int32_t *external, size_t external_len,
                                             uint64_t *out, size_t out_len, uint32_t cap);
extern uint32_t wmwl_dmabuf_encode_entry(uint32_t format, uint64_t modifier,
                                         uint8_t *out, size_t out_len);
extern uint32_t wmwl_dmabuf_encode_device(uint64_t device, uint8_t *out, size_t out_len);

/* ------------------------------------------------------------------------- */
/* Moved test hooks (existing Blood/native suites)                            */
/* ------------------------------------------------------------------------- */

int32_t wmwl_test_dmabuf_import(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    dmabuf_probe(h);
    if (h->dmabuf_format_count == 0 || !h->dmabuf_import_ok) return -1;
    int tried = 0, ok = 0;
    for (int i = 0; i < h->dmabuf_format_count; i++) {
        if (wmwl_dmabuf_rgb_bpp(h->dmabuf_formats[i]) == 0u) continue;
        for (int m = 0; m < h->dmabuf_mod_counts[i]; m++) {
            tried++;
            if (dmabuf_can_import(h, h->dmabuf_formats[i], h->dmabuf_mods[i][m])) ok++;
        }
    }
    if (tried == 0) return -1;
    if (ok == 0) {
        fprintf(stderr, "instantwm[test]: EGL cannot import memfd dma-bufs here, skipping\n");
        return -1;
    }
    if (ok != tried) {
        fprintf(stderr, "instantwm[test]: %d of %d advertised dmabuf entries failed to import\n",
                tried - ok, tried);
        return 0;
    }
    return 1;
}

/* Serialization hooks for the native Blood tests: the exact bytes written
 * into the feedback table / device arrays, independent of EGL/DRM. */
int32_t wmwl_test_dmabuf_encode_entry(uint32_t format, uint64_t modifier,
                                      uint8_t *out, size_t cap) {
    return (int32_t)wmwl_dmabuf_encode_entry(format, modifier, out, cap);
}

int32_t wmwl_test_dmabuf_encode_device(uint64_t device_bits, uint8_t *out, size_t cap) {
    return (int32_t)wmwl_dmabuf_encode_device(device_bits, out, cap);
}

/* Deterministic format/modifier table for protocol tests on headless hosts
 * without an import-capable EGL stack. Production probing is unchanged: this
 * only fills an empty table with three linear formats (two 32-bit RGB and one
 * 16-bit RGB) so feedback/tranche/wl_drm protocol behavior can be checked
 * without a GPU. */
int32_t wmwl_test_dmabuf_seed_formats(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    if (h->dmabuf_format_count == 0) {
        h->dmabuf_probed = 1;
        h->dmabuf_import_ok = 1;
        h->dmabuf_format_count = 3;
        const uint32_t fmts[3] = { DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888, DRM_FORMAT_RGB565 };
        for (int i = 0; i < 3; i++) {
            h->dmabuf_formats[i] = fmts[i];
            h->dmabuf_mod_counts[i] = 1;
            h->dmabuf_mods[i][0] = DRM_FORMAT_MOD_LINEAR;
        }
    }
    return h->dmabuf_format_count > 0 ? 1 : 0;
}

int32_t wmwl_test_dmabuf_select_priority(void) {
    static const char *overlap = "EGL_EXT_device_drm_render_node";
    static const char *name = "EGL_EXT_device_drm";
    static const char *spaced = "A EGL_EXT_device_drm B";
    if (wmwl_dmabuf_extension_has((const uint8_t *)overlap, strlen(overlap),
                                  (const uint8_t *)name, strlen(name)) != 0u ||
        wmwl_dmabuf_extension_has((const uint8_t *)spaced, strlen(spaced),
                                  (const uint8_t *)name, strlen(name)) != 1u ||
        EGL_DMA_BUF_PLANE3_FD_EXT + 2 != EGL_DMA_BUF_PLANE3_PITCH_EXT) return 0;
    int32_t fmts[40];
    for (int i = 0; i < 38; i++) fmts[i] = (int32_t)DRM_FORMAT_NV12;
    fmts[38] = (int32_t)DRM_FORMAT_XRGB8888;
    fmts[39] = (int32_t)DRM_FORMAT_ARGB8888;
    int32_t order[40];
    uint32_t n = wmwl_dmabuf_select_formats(fmts, 40, order, 40, 32u);
    if (n != 32u) return 0;
    if (fmts[order[0]] != DRM_FORMAT_XRGB8888) return 0;
    if (fmts[order[1]] != DRM_FORMAT_ARGB8888) return 0;

    uint64_t mods[24];
    int32_t ext[24];
    for (int i = 0; i < 24; i++) {
        mods[i] = (uint64_t)(0x100u + (unsigned)i);
        ext[i] = i == 0 ? 1 : 0;
    }
    mods[23] = DRM_FORMAT_MOD_LINEAR;
    ext[23] = 0;
    uint64_t picked[16];
    uint32_t kept = wmwl_dmabuf_select_modifiers(mods, 24, ext, 24, picked, 16, 16u);
    if (kept != 16u) return 0;
    if (picked[0] != DRM_FORMAT_MOD_LINEAR) return 0;
    for (uint32_t i = 0; i < kept; i++) {
        if (picked[i] == 0x100u) return 0;
    }
    return 1;
}

int32_t wmwl_test_wl_drm_enable(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->display == NULL) return 0;
    const char *device = h->drm_node_path;
    if (device[0] == 0) device = "/dev/dri/renderD128";
    wl_drm_register_with_device(h, device);
    return h->wl_drm_global != NULL ? 1 : 0;
}

int32_t wmwl_test_dmabuf_set_scanout(uint64_t handle, uint64_t device_bits) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    h->dmabuf_scanout_device = (dev_t)device_bits;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Minimal in-process libwayland client helper for the new policy regressions */
/* ------------------------------------------------------------------------- */

#define DM_MAX_GLOBALS 96
#define DM_GLOBAL_NAME 80

typedef struct DmSeen {
    char name[DM_GLOBAL_NAME];
    uint32_t name_id;
    uint32_t version;
} DmSeen;

typedef struct DmClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    int seen_count;
    DmSeen seen[DM_MAX_GLOBALS];
    int alive;
} DmClient;

static int dm_pump(DmClient *c, int rounds) {
    WmwlHost *h = c->host;
    if (!c->alive || c->display == NULL) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(h);
        if (wl_display_dispatch_pending(c->display) < 0) { c->alive = 0; return 0; }
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                if (wl_display_read_events(c->display) < 0) { c->alive = 0; return 0; }
                if (wl_display_dispatch_pending(c->display) < 0) { c->alive = 0; return 0; }
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return c->alive;
}

static void dm_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    DmClient *c = data;
    if (iface == NULL) return;
    if (c->seen_count < DM_MAX_GLOBALS) {
        DmSeen *s = &c->seen[c->seen_count++];
        snprintf(s->name, sizeof s->name, "%s", iface);
        s->name_id = name;
        s->version = version;
    }
    if (strcmp(iface, wl_compositor_interface.name) == 0)
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4 ? version : 4);
    else if (strcmp(iface, wl_shm_interface.name) == 0)
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
}

static void dm_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener dm_registry_listener = {
    .global = dm_registry_global,
    .global_remove = dm_registry_remove,
};

static int dm_open(WmwlHost *h, DmClient *c) {
    memset(c, 0, sizeof *c);
    c->host = h;
    c->alive = 1;
    if (h == NULL || h->socket[0] == 0) { c->alive = 0; return 0; }
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { c->alive = 0; return 0; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) { wl_display_disconnect(c->display); c->display = NULL; c->alive = 0; return 0; }
    wl_registry_add_listener(c->registry, &dm_registry_listener, c);
    return dm_pump(c, 6);
}

static void dm_close(DmClient *c) {
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
    }
    c->alive = 0;
    if (c->host != NULL) host_pump_events(c->host);
}

static void *dm_bind(DmClient *c, const char *iface_name,
                     const struct wl_interface *iface, uint32_t want_version) {
    for (int i = 0; i < c->seen_count; i++) {
        if (strcmp(c->seen[i].name, iface_name) != 0) continue;
        uint32_t v = c->seen[i].version;
        if (want_version != 0u && v > want_version) v = want_version;
        return wl_registry_bind(c->registry, c->seen[i].name_id, iface, v);
    }
    return NULL;
}

static int dm_expect_error(DmClient *c, const struct wl_interface *iface,
                           uint32_t code, const char *label) {
    if (c == NULL || c->display == NULL) return 0;
    for (int i = 0; i < 32; i++) {
        if (wl_display_get_error(c->display) == EPROTO) break;
        dm_pump(c, 1);
    }
    if (wl_display_get_error(c->display) != EPROTO) {
        fprintf(stderr, "instantwm[dm-test]: %s: no protocol error (err=%d)\n",
                label, wl_display_get_error(c->display));
        return 0;
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t got_code = wl_display_get_protocol_error(c->display, &got_iface, &got_id);
    if (got_iface == NULL || strcmp(got_iface->name, iface->name) != 0 || got_code != code) {
        fprintf(stderr, "instantwm[dm-test]: %s: error %s.%u want %s.%u\n", label,
                got_iface != NULL ? got_iface->name : "?", got_code,
                iface->name, code);
        return 0;
    }
    return 1;
}

static int dm_make_fd(size_t size) {
    int fd = memfd_create("instantwm-dmabuf-test", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return -1; }
    return fd;
}

typedef struct DmShm {
    int fd;
    uint8_t *data;
    size_t size;
    struct wl_buffer *buffer;
} DmShm;

static int dm_shm_buffer(DmClient *c, int32_t w, int32_t h, DmShm *out) {
    memset(out, 0, sizeof *out);
    out->fd = -1;
    size_t size = (size_t)w * (size_t)h * 4u;
    out->fd = dm_make_fd(size);
    if (out->fd < 0) return 0;
    out->data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, out->fd, 0);
    if (out->data == MAP_FAILED) { out->data = NULL; close(out->fd); out->fd = -1; return 0; }
    out->size = size;
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, out->fd, (int32_t)size);
    if (pool == NULL) return 0;
    out->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    return out->buffer != NULL;
}

static void dm_shm_cleanup(DmShm *s) {
    if (s->buffer != NULL) wl_buffer_destroy(s->buffer);
    if (s->data != NULL) munmap(s->data, s->size);
    if (s->fd >= 0) close(s->fd);
    memset(s, 0, sizeof *s);
    s->fd = -1;
}

/* ------------------------------------------------------------------------- */
/* Strict native regression hooks for backend/wayland/surface/dmabuf_policy_protocol_tests.blood      */
/* ------------------------------------------------------------------------- */

typedef struct DmParamsEvents {
    int created;
    int failed;
    struct wl_buffer *buffer;
} DmParamsEvents;

static void dm_params_created(void *data, struct zwp_linux_buffer_params_v1 *p,
                              struct wl_buffer *buf) {
    (void)p;
    DmParamsEvents *e = data;
    e->created++;
    e->buffer = buf;
}

static void dm_params_failed(void *data, struct zwp_linux_buffer_params_v1 *p) {
    (void)p;
    ((DmParamsEvents *)data)->failed++;
}

static const struct zwp_linux_buffer_params_v1_listener dm_params_listener = {
    .created = dm_params_created,
    .failed = dm_params_failed,
};

int32_t wmwl_test_dmabuf_params_policy(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    if (!wmwl_test_dmabuf_seed_formats(handle)) return 0;
    /* Planes with conflicting modifiers raise INVALID_FORMAT. */
    {
        DmClient c;
        if (!dm_open(h, &c)) return 0;
        struct zwp_linux_dmabuf_v1 *dm = dm_bind(
            &c, "zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, 4);
        if (dm == NULL) { dm_close(&c); return 0; }
        struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dm);
        int fd = dm_make_fd(4096);
        if (p == NULL || fd < 0) { if (fd >= 0) close(fd); dm_close(&c); return 0; }
        zwp_linux_buffer_params_v1_add(p, fd, 0, 0, 64, 0, 0);
        zwp_linux_buffer_params_v1_add(p, fd, 1, 0, 64, 0, 1);
        close(fd);
        zwp_linux_buffer_params_v1_create(p, 64, 64, DRM_FORMAT_ARGB8888, 0);
        int ok = dm_expect_error(&c, &zwp_linux_buffer_params_v1_interface,
                                 ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                                 "dmabuf modifier mismatch");
        dm_close(&c);
        if (!ok) return 0;
    }

    /* A failed create still consumes the params: a later add is ALREADY_USED. */
    {
        DmClient c;
        if (!dm_open(h, &c)) return 0;
        struct zwp_linux_dmabuf_v1 *dm = dm_bind(
            &c, "zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, 4);
        if (dm == NULL) { dm_close(&c); return 0; }
        struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dm);
        DmParamsEvents ev;
        memset(&ev, 0, sizeof ev);
        int fd = dm_make_fd(4096);
        if (p == NULL || fd < 0) { if (fd >= 0) close(fd); dm_close(&c); return 0; }
        zwp_linux_buffer_params_v1_add_listener(p, &dm_params_listener, &ev);
        zwp_linux_buffer_params_v1_add(p, fd, 0, 0, 64, 0, 0);
        zwp_linux_buffer_params_v1_create(p, 64, 64, 0xdeadbeefu, 0);
        dm_pump(&c, 8);
        if (ev.failed != 1 || ev.created != 0 || !c.alive) {
            fprintf(stderr, "instantwm[dm-test]: unsupported format outcome failed=%d created=%d\n",
                    ev.failed, ev.created);
            close(fd);
            dm_close(&c);
            return 0;
        }
        zwp_linux_buffer_params_v1_add(p, fd, 1, 0, 64, 0, 0);
        int ok = dm_expect_error(&c, &zwp_linux_buffer_params_v1_interface,
                                 ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                                 "dmabuf add after failed create");
        close(fd);
        dm_close(&c);
        if (!ok) return 0;
    }
    return 1;
}

int32_t wmwl_test_dmabuf_sync_gating(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;

    /* Missing acquire point on a live syncobj surface (protocol error). */
    {
        DmClient c;
        if (!dm_open(h, &c)) return 0;
        struct wl_surface *s = wl_compositor_create_surface(c.compositor);
        DmShm shm;
        if (s == NULL || !dm_shm_buffer(&c, 64, 64, &shm)) {
            dm_close(&c);
            return 0;
        }
        struct wp_linux_drm_syncobj_manager_v1 *mgr = dm_bind(
            &c, "wp_linux_drm_syncobj_manager_v1",
            &wp_linux_drm_syncobj_manager_v1_interface, 1);
        if (mgr == NULL) { dm_shm_cleanup(&shm); dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_surface_v1 *ss =
            wp_linux_drm_syncobj_manager_v1_get_surface(mgr, s);
        wl_surface_attach(s, shm.buffer, 0, 0);
        wl_surface_commit(s);
        int ok = dm_expect_error(&c, &wp_linux_drm_syncobj_surface_v1_interface,
                                 WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
                                 "syncobj missing acquire");
        (void)ss;
        dm_close(&c);
        if (!ok) return 0;
    }

    /* Staged points must survive an event-loop pump between set_*_point and
     * the attach/commit that applies them. */
    {
        DmClient c;
        if (!dm_open(h, &c)) return 0;
        struct wl_surface *s = wl_compositor_create_surface(c.compositor);
        DmShm shm;
        if (s == NULL || !dm_shm_buffer(&c, 64, 64, &shm)) {
            dm_close(&c);
            return 0;
        }
        struct wp_linux_drm_syncobj_manager_v1 *mgr = dm_bind(
            &c, "wp_linux_drm_syncobj_manager_v1",
            &wp_linux_drm_syncobj_manager_v1_interface, 1);
        if (mgr == NULL) { dm_shm_cleanup(&shm); dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_surface_v1 *ss =
            wp_linux_drm_syncobj_manager_v1_get_surface(mgr, s);
        int tfd = dm_make_fd(4096);
        if (tfd < 0) { dm_shm_cleanup(&shm); dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_timeline_v1 *tl =
            wp_linux_drm_syncobj_manager_v1_import_timeline(mgr, tfd);
        close(tfd);
        if (tl == NULL) { dm_shm_cleanup(&shm); dm_close(&c); return 0; }
        wp_linux_drm_syncobj_surface_v1_set_acquire_point(ss, tl, 0, 1);
        wp_linux_drm_syncobj_surface_v1_set_release_point(ss, tl, 0, 2);
        if (!dm_pump(&c, 2)) { dm_shm_cleanup(&shm); dm_close(&c); return 0; }
        (void)wmwl_flush(handle);
        wl_surface_attach(s, shm.buffer, 0, 0);
        wl_surface_commit(s);
        if (!dm_pump(&c, 8) || wl_display_get_error(c.display) != 0) {
            fprintf(stderr,
                    "instantwm[dm-test]: syncobj staged points lost across pump (err=%d)\n",
                    wl_display_get_error(c.display));
            dm_shm_cleanup(&shm);
            dm_close(&c);
            return 0;
        }
        dm_shm_cleanup(&shm);
        dm_close(&c);
    }

    /* Acquire point without a committed buffer (NO_BUFFER), using the
     * unimportable-fd fallback on a host with no render node. */
    {
        DmClient c;
        if (!dm_open(h, &c)) return 0;
        struct wl_surface *s = wl_compositor_create_surface(c.compositor);
        if (s == NULL) { dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_manager_v1 *mgr = dm_bind(
            &c, "wp_linux_drm_syncobj_manager_v1",
            &wp_linux_drm_syncobj_manager_v1_interface, 1);
        if (mgr == NULL) { dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_surface_v1 *ss =
            wp_linux_drm_syncobj_manager_v1_get_surface(mgr, s);
        int tfd = dm_make_fd(4096);
        if (tfd < 0) { dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_timeline_v1 *tl =
            wp_linux_drm_syncobj_manager_v1_import_timeline(mgr, tfd);
        close(tfd);
        if (tl == NULL) { dm_close(&c); return 0; }
        wp_linux_drm_syncobj_surface_v1_set_acquire_point(ss, tl, 0, 1);
        wl_surface_commit(s);
        int ok = dm_expect_error(&c, &wp_linux_drm_syncobj_surface_v1_interface,
                                 WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
                                 "syncobj acquire without buffer");
        dm_close(&c);
        if (!ok) return 0;
    }

    /* Duplicate syncobj surface on one wl_surface raises SURFACE_EXISTS. */
    {
        DmClient c;
        if (!dm_open(h, &c)) return 0;
        struct wl_surface *s = wl_compositor_create_surface(c.compositor);
        if (s == NULL) { dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_manager_v1 *mgr = dm_bind(
            &c, "wp_linux_drm_syncobj_manager_v1",
            &wp_linux_drm_syncobj_manager_v1_interface, 1);
        if (mgr == NULL) { dm_close(&c); return 0; }
        (void)wp_linux_drm_syncobj_manager_v1_get_surface(mgr, s);
        (void)wp_linux_drm_syncobj_manager_v1_get_surface(mgr, s);
        int ok = dm_expect_error(&c, &wp_linux_drm_syncobj_manager_v1_interface,
                                 WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
                                 "syncobj duplicate surface");
        dm_close(&c);
        if (!ok) return 0;
    }

    /* Destroying the syncobj object leaves committed/current points intact,
     * drops staged points, and allows a fresh object; destroying the surface
     * afterwards is clean. */
    {
        DmClient c;
        if (!dm_open(h, &c)) return 0;
        struct wl_surface *s = wl_compositor_create_surface(c.compositor);
        if (s == NULL) { dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_manager_v1 *mgr = dm_bind(
            &c, "wp_linux_drm_syncobj_manager_v1",
            &wp_linux_drm_syncobj_manager_v1_interface, 1);
        if (mgr == NULL) { dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_surface_v1 *ss =
            wp_linux_drm_syncobj_manager_v1_get_surface(mgr, s);
        int tfd = dm_make_fd(4096);
        if (tfd < 0) { dm_close(&c); return 0; }
        struct wp_linux_drm_syncobj_timeline_v1 *tl =
            wp_linux_drm_syncobj_manager_v1_import_timeline(mgr, tfd);
        close(tfd);
        if (tl == NULL) { dm_close(&c); return 0; }
        wp_linux_drm_syncobj_surface_v1_set_acquire_point(ss, tl, 0, 1);
        wp_linux_drm_syncobj_surface_v1_set_release_point(ss, tl, 0,2);
        wp_linux_drm_syncobj_surface_v1_destroy(ss);
        dm_pump(&c, 4);
        struct wp_linux_drm_syncobj_surface_v1 *ss2 =
            wp_linux_drm_syncobj_manager_v1_get_surface(mgr, s);
        dm_pump(&c, 4);
        if (ss2 == NULL || !c.alive || wl_display_get_error(c.display) != 0) {
            fprintf(stderr, "instantwm[dm-test]: syncobj reacquire failed\n");
            dm_close(&c);
            return 0;
        }
        wp_linux_drm_syncobj_surface_v1_destroy(ss2);
        wl_surface_destroy(s);
        dm_pump(&c, 6);
        int ok = c.alive && wl_display_get_error(c.display) == 0;
        dm_close(&c);
        if (!ok) return 0;
    }

    return 1;
}


/* Feedback/version gating: v1/v2 format only, v3 format+modifier, v4
 * feedback object; a zero main device sends only done. */
typedef struct DmManagerEvents {
    int formats;
    int modifiers;
    uint32_t first_format;
    uint64_t first_modifier;
} DmManagerEvents;

static void dm_v1_format(void *data, struct zwp_linux_dmabuf_v1 *dm, uint32_t format) {
    (void)dm;
    DmManagerEvents *e = data;
    if (e->formats == 0) e->first_format = format;
    e->formats++;
}
static void dm_v1_modifier(void *data, struct zwp_linux_dmabuf_v1 *dm, uint32_t format,
                           uint32_t hi, uint32_t lo) {
    (void)dm;
    DmManagerEvents *e = data;
    if (e->modifiers == 0) {
        e->first_format = format;
        e->first_modifier = ((uint64_t)hi << 32) | lo;
    }
    e->modifiers++;
}
static const struct zwp_linux_dmabuf_v1_listener dm_v1_listener = {
    .format = dm_v1_format,
    .modifier = dm_v1_modifier,
};

typedef struct DmFeedbackEvents {
    int done;
    int tranche_done;
    int have_main;
    dev_t main_device;
    int have_target;
    dev_t target;
    int have_flags;
    uint32_t flags;
    int table_entries;
    int indices;
} DmFeedbackEvents;

static void dm_fb_table(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                        int32_t fd, uint32_t size) {
    (void)fb;
    ((DmFeedbackEvents *)data)->table_entries = (int)(size / 16u);
    close(fd);
}
static void dm_fb_main(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                       struct wl_array *device) {
    (void)fb;
    DmFeedbackEvents *e = data;
    if (device->size == sizeof(dev_t)) {
        memcpy(&e->main_device, device->data, sizeof e->main_device);
        e->have_main = 1;
    }
}
static void dm_fb_target(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                         struct wl_array *device) {
    (void)fb;
    DmFeedbackEvents *e = data;
    if (device->size == sizeof(dev_t)) {
        memcpy(&e->target, device->data, sizeof e->target);
        e->have_target = 1;
    }
}
static void dm_fb_formats(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                          struct wl_array *indices) {
    (void)fb;
    ((DmFeedbackEvents *)data)->indices = (int)(indices->size / sizeof(uint16_t));
}
static void dm_fb_flags(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb, uint32_t flags) {
    (void)fb;
    DmFeedbackEvents *e = data;
    e->flags = flags;
    e->have_flags = 1;
}
static void dm_fb_tranche_done(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb) {
    (void)fb;
    ((DmFeedbackEvents *)data)->tranche_done++;
}
static void dm_fb_done(void *data, struct zwp_linux_dmabuf_feedback_v1 *fb) {
    (void)fb;
    ((DmFeedbackEvents *)data)->done = 1;
}
static const struct zwp_linux_dmabuf_feedback_v1_listener dm_fb_listener = {
    .format_table = dm_fb_table,
    .main_device = dm_fb_main,
    .tranche_target_device = dm_fb_target,
    .tranche_formats = dm_fb_formats,
    .tranche_flags = dm_fb_flags,
    .tranche_done = dm_fb_tranche_done,
    .done = dm_fb_done,
};

static void dm_recreate_dmabuf_v4(WmwlHost *h) {
    if (h->dmabuf_global != NULL) {
        wl_global_destroy(h->dmabuf_global);
        h->dmabuf_global = NULL;
    }
    h->dmabuf_global = wl_global_create(h->display, &zwp_linux_dmabuf_v1_interface,
                                        4, h, dmabuf_bind);
}

int32_t wmwl_test_dmabuf_feedback_versions(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    if (!wmwl_test_dmabuf_seed_formats(handle)) return 0;

    /* Zero main device: v4 feedback must only emit done (no zero dev_t). */
    h->dmabuf_main_device = 0;
    dm_recreate_dmabuf_v4(h);
    {
        DmClient c;
        if (!dm_open(h, &c)) return 0;
        struct zwp_linux_dmabuf_v1 *dm = dm_bind(
            &c, "zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, 4);
        if (dm == NULL) { dm_close(&c); return 0; }
        DmFeedbackEvents ev;
        memset(&ev, 0, sizeof ev);
        struct zwp_linux_dmabuf_feedback_v1 *fb =
            zwp_linux_dmabuf_v1_get_default_feedback(dm);
        zwp_linux_dmabuf_feedback_v1_add_listener(fb, &dm_fb_listener, &ev);
        dm_pump(&c, 8);
        int ok = ev.done == 1 && ev.table_entries == 0 && !ev.have_main
            && ev.tranche_done == 0;
        zwp_linux_dmabuf_feedback_v1_destroy(fb);
        zwp_linux_dmabuf_v1_destroy(dm);
        dm_close(&c);
        if (!ok) {
            fprintf(stderr, "instantwm[dm-test]: zero-device feedback leaked events\n");
            return 0;
        }
    }

    dev_t fake = (dev_t)0x12345670u;
    h->dmabuf_main_device = fake;
    dm_recreate_dmabuf_v4(h);

    const uint32_t versions[4] = { 1u, 2u, 3u, 4u };
    const int want_formats[4] = { 3, 3, 3, 0 };
    const int want_modifiers[4] = { 0, 0, 3, 0 };
    for (int k = 0; k < 4; k++) {
        DmClient c;
        if (!dm_open(h, &c)) return 0;
        struct zwp_linux_dmabuf_v1 *dm = dm_bind(
            &c, "zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, versions[k]);
        if (dm == NULL) { dm_close(&c); return 0; }
        DmManagerEvents me;
        memset(&me, 0, sizeof me);
        zwp_linux_dmabuf_v1_add_listener(dm, &dm_v1_listener, &me);
        dm_pump(&c, 8);
        int ok = me.formats == want_formats[k] && me.modifiers == want_modifiers[k];
        if (ok && k == 2) {
            ok = me.first_format == DRM_FORMAT_ARGB8888
                && me.first_modifier == DRM_FORMAT_MOD_LINEAR;
        }
        if (ok && k == 3) {
            DmFeedbackEvents fe;
            memset(&fe, 0, sizeof fe);
            struct zwp_linux_dmabuf_feedback_v1 *fb =
                zwp_linux_dmabuf_v1_get_default_feedback(dm);
            zwp_linux_dmabuf_feedback_v1_add_listener(fb, &dm_fb_listener, &fe);
            dm_pump(&c, 8);
            ok = fe.done == 1 && fe.have_main && fe.main_device == fake
                && fe.have_target && fe.target == fake
                && fe.have_flags && fe.flags == 0u
                && fe.table_entries == 3 && fe.indices == 3 && fe.tranche_done == 1;
            zwp_linux_dmabuf_feedback_v1_destroy(fb);
        }
        zwp_linux_dmabuf_v1_destroy(dm);
        dm_close(&c);
        if (!ok) {
            fprintf(stderr, "instantwm[dm-test]: dmabuf v%u events f=%d m=%d\n",
                    versions[k], me.formats, me.modifiers);
            return 0;
        }
    }
    return 1;
}
