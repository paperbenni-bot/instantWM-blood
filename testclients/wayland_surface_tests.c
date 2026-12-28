/*
 * wayland_surface_tests.c - native libwayland regression clients and test
 * hooks for backend/wayland/surface/surface_lifecycle.blood, moved out of the production host.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

extern int32_t wmwl_surface_logical_size(uint32_t has_geometry, int32_t geo,
                                         int32_t buffer_len, int32_t scale,
                                         int32_t fallback);

/* ------------------------------------------------------------------------- */
/* Native protocol regression hooks for backend/wayland/surface/surface_lifecycle.blood              */
/* ------------------------------------------------------------------------- */

typedef struct SlTestClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_shm *shm;
    struct xdg_wm_base *xdg;
    struct wl_output *output;
    struct wl_proxy *layer_shell;
    struct wl_proxy *layer_proxy;
    struct wl_surface *layer_surface;
    uint32_t layer_serial, layer_w, layer_h;
    int layer_configured, layer_configure_count;
} SlTestClient;

static void sl_test_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                    const char *iface, uint32_t version) {
    SlTestClient *c = data;
    if (iface == NULL) return;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_subcompositor_interface.name) == 0) {
        c->subcompositor = wl_registry_bind(reg, name, &wl_subcompositor_interface, 1u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && c->output == NULL) {
        c->output = wl_registry_bind(reg, name, &wl_output_interface,
                                     version < 4u ? version : 4u);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        c->layer_shell = (struct wl_proxy *)wl_registry_bind(
            reg, name, &zwlr_layer_shell_v1_interface, 1u);
    }
}

static void sl_test_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener sl_test_registry_listener = {
    .global = sl_test_registry_global,
    .global_remove = sl_test_registry_remove,
};

static int sl_test_pump(SlTestClient *c, int rounds) {
    if (c == NULL || c->display == NULL) return 0;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        host_pump_events(c->host);
        if (wl_display_dispatch_pending(c->display) < 0) return 0;
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) return 0;
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return 1;
}

static SlTestClient *sl_test_open(WmwlHost *h, uint64_t handle) {
    if (h == NULL || h->socket[0] == 0) return NULL;
    SlTestClient *c = calloc(1, sizeof *c);
    if (c == NULL) return NULL;
    c->host = h;
    c->handle = handle;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { free(c); return NULL; }
    c->registry = wl_display_get_registry(c->display);
    if (c->registry == NULL) { wl_display_disconnect(c->display); free(c); return NULL; }
    wl_registry_add_listener(c->registry, &sl_test_registry_listener, c);
    if (!sl_test_pump(c, 8)) { wl_display_disconnect(c->display); free(c); return NULL; }
    if (c->compositor == NULL || c->subcompositor == NULL || c->shm == NULL ||
        c->xdg == NULL || c->output == NULL) {
        wl_display_disconnect(c->display);
        free(c);
        return NULL;
    }
    return c;
}

static void sl_test_close(SlTestClient *c) {
    if (c == NULL) return;
    WmwlHost *h = c->host;
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
    }
    free(c);
    if (h != NULL) {
        for (int i = 0; i < 8; i++) host_pump_events(h);
    }
}

static int sl_test_expect_error(SlTestClient *c, const struct wl_interface *iface,
                                uint32_t code, const char *label) {
    if (c == NULL || c->display == NULL) return 0;
    for (int i = 0; i < 32; i++) {
        if (wl_display_get_error(c->display) == EPROTO) break;
        sl_test_pump(c, 1);
    }
    if (wl_display_get_error(c->display) != EPROTO) {
        fprintf(stderr, "instantwm[surface-test]: %s: no protocol error (err=%d)\n",
                label, wl_display_get_error(c->display));
        return 0;
    }
    const struct wl_interface *got_iface = NULL;
    uint32_t got_id = 0;
    uint32_t got_code = wl_display_get_protocol_error(c->display, &got_iface, &got_id);
    if (got_iface != iface || got_code != code) {
        fprintf(stderr, "instantwm[surface-test]: %s: expected %s(%u), got %s(%u)\n",
                label, iface != NULL ? iface->name : "?", (unsigned)code,
                got_iface != NULL ? got_iface->name : "?", (unsigned)got_code);
        return 0;
    }
    return 1;
}

static struct wl_buffer *sl_test_shm_buffer(SlTestClient *c, int32_t w, int32_t h) {
    if (c->shm == NULL || w <= 0 || h <= 0) return NULL;
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("instantwm-surface-test", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return NULL; }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    memset(data, 0x40, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, w, h, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    munmap(data, size);
    close(fd);
    return buf;
}

static WmwlSurface *sl_test_find_role(WmwlHost *h, int role) {
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role == role) return s;
    }
    return NULL;
}

static WmwlSurface *sl_test_find_child(WmwlHost *h, WmwlSurface *parent,
                                       WmwlSurface *skip) {
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        if (s->role == WM_ROLE_SUBSURFACE && s->parent == parent && s != skip)
            return s;
    }
    return NULL;
}

static void sl_test_layer_configure(void *data, struct wl_proxy *proxy, uint32_t serial,
                                    uint32_t w, uint32_t h) {
    SlTestClient *c = data;
    c->layer_serial = serial;
    c->layer_w = w;
    c->layer_h = h;
    c->layer_configured = 1;
    c->layer_configure_count++;
    (void)proxy;
}

static void sl_test_layer_closed(void *data, struct wl_proxy *proxy) {
    (void)data; (void)proxy;
}

static const struct {
    void (*configure)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*closed)(void *, struct wl_proxy *);
} sl_test_layer_listener = { sl_test_layer_configure, sl_test_layer_closed };

enum {
    SL_LAYER_GET_SURFACE = 0,
    SL_LAYER_SET_SIZE = 0,
    SL_LAYER_SET_ANCHOR = 1,
    SL_LAYER_SET_EXCLUSIVE = 2,
    SL_LAYER_SET_MARGIN = 3,
    SL_LAYER_SET_KEYBOARD = 4,
    SL_LAYER_ACK = 6,
    SL_LAYER_DESTROY = 7,
};

int32_t wmwl_test_surface_protocol(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    int stage = 0;

    /* Role conflicts through real protocol errors: duplicate xdg roles,
     * subsurface on a role-bearing surface, parent cycles, popup validation. */
    {
        SlTestClient *c = sl_test_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *s = wl_compositor_create_surface(c->compositor);
        (void)xdg_wm_base_get_xdg_surface(c->xdg, s);
        (void)xdg_wm_base_get_xdg_surface(c->xdg, s);
        int ok = sl_test_expect_error(c, &xdg_wm_base_interface,
                                      XDG_WM_BASE_ERROR_ROLE, "duplicate xdg role");
        sl_test_close(c);
        if (!ok) { stage = 1; goto fail; }
    }
    {
        SlTestClient *c = sl_test_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *s = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, s);
        (void)xdg_surface_get_toplevel(xs);
        (void)xdg_surface_get_toplevel(xs);
        int ok = sl_test_expect_error(c, &xdg_surface_interface,
                                      XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                                      "duplicate toplevel role");
        sl_test_close(c);
        if (!ok) { stage = 2; goto fail; }
    }
    {
        SlTestClient *c = sl_test_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *s = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, s);
        (void)xdg_surface_get_toplevel(xs);
        struct wl_surface *plain_parent = wl_compositor_create_surface(c->compositor);
        (void)wl_subcompositor_get_subsurface(c->subcompositor, s, plain_parent);
        int ok = sl_test_expect_error(c, &wl_subcompositor_interface,
                                      WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                                      "subsurface on toplevel role");
        sl_test_close(c);
        if (!ok) { stage = 3; goto fail; }
    }
    {
        SlTestClient *c = sl_test_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *a = wl_compositor_create_surface(c->compositor);
        struct wl_surface *b = wl_compositor_create_surface(c->compositor);
        (void)wl_subcompositor_get_subsurface(c->subcompositor, b, a);
        sl_test_pump(c, 2);
        (void)wl_subcompositor_get_subsurface(c->subcompositor, a, b);
        int ok = sl_test_expect_error(c, &wl_subcompositor_interface,
                                      WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                                      "subsurface parent cycle");
        sl_test_close(c);
        if (!ok) { stage = 4; goto fail; }
    }
    {
        SlTestClient *c = sl_test_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *plain = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *plain_xs = xdg_wm_base_get_xdg_surface(c->xdg, plain);
        struct wl_surface *ps = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c->xdg, ps);
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
        xdg_positioner_set_size(pos, 40, 30);
        xdg_positioner_set_anchor_rect(pos, 0, 0, 10, 10);
        (void)xdg_surface_get_popup(pxs, plain_xs, pos);
        int ok = sl_test_expect_error(c, &xdg_surface_interface,
                                      XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT,
                                      "popup roleless parent");
        sl_test_close(c);
        if (!ok) { stage = 5; goto fail; }
    }
    {
        SlTestClient *c = sl_test_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *parent = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *pxs = xdg_wm_base_get_xdg_surface(c->xdg, parent);
        (void)xdg_surface_get_toplevel(pxs);
        struct wl_surface *child = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *cxs = xdg_wm_base_get_xdg_surface(c->xdg, child);
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(c->xdg);
        (void)xdg_surface_get_popup(cxs, pxs, pos);
        int ok = sl_test_expect_error(c, &xdg_surface_interface,
                                      XDG_WM_BASE_ERROR_INVALID_POSITIONER,
                                      "popup incomplete positioner");
        sl_test_close(c);
        if (!ok) { stage = 6; goto fail; }
    }

    /* Geometry/input/transform/scale double-buffering through requests. */
    {
        SlTestClient *c = sl_test_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
        (void)xdg_surface_get_toplevel(xs);
        sl_test_pump(c, 3);
        WmwlSurface *ds = sl_test_find_role(h, WM_ROLE_TOPLEVEL);
        int ok = ds != NULL;
        if (ok) {
            struct wl_region *region = wl_compositor_create_region(c->compositor);
            struct wl_region *opaque = wl_compositor_create_region(c->compositor);
            wl_region_add(region, 2, 3, 10, 20);
            wl_region_add(opaque, 0, 0, 60, 50);
            xdg_surface_set_window_geometry(xs, 4, 5, 60, 50);
            wl_surface_set_input_region(surf, region);
            wl_surface_set_opaque_region(surf, opaque);
            wl_surface_set_buffer_transform(surf, 3);
            wl_surface_set_buffer_scale(surf, 0);
            sl_test_pump(c, 3);
            ok = ds->has_geometry == 0 && ds->geo_pending_valid == 1 &&
                 ds->geo_pending_x == 4 && ds->geo_pending_y == 5 &&
                 ds->geo_pending_w == 60 && ds->geo_pending_h == 50 &&
                 ds->input_region_set == 0 && ds->input_pending == 1 &&
                 ds->input_pending_set == 1 && ds->input_pending_count == 1 &&
                 ds->opaque_region_set == 0 && ds->opaque_pending == 1 &&
                 ds->opaque_pending_set == 1 && ds->opaque_pending_count == 1 &&
                 ds->buffer_transform == 3 && ds->buffer_scale == 1;
            wl_surface_commit(surf);
            sl_test_pump(c, 3);
            ok = ok && ds->has_geometry == 1 && ds->geo_x == 4 && ds->geo_y == 5 &&
                 ds->geo_w == 60 && ds->geo_h == 50 && ds->geo_pending_valid == 0 &&
                 ds->input_region_set == 1 && ds->input_count == 1 &&
                 ds->input_pending == 0 &&
                 ds->opaque_region_set == 1 && ds->opaque_count == 1 &&
                 ds->opaque_pending == 0 &&
                 surface_accepts_input_local(ds, 5, 6) == 1 &&
                 surface_accepts_input_local(ds, 0, 0) == 0 &&
                 ds->buffer_transform == 3 && ds->buffer_scale == 1;
            wl_surface_set_opaque_region(surf, NULL);
            wl_surface_commit(surf);
            sl_test_pump(c, 3);
            ok = ok && ds->opaque_region_set == 0 && ds->opaque_count == 0 &&
                 ds->opaque_pending == 0;
            wl_surface_set_buffer_transform(surf, 99);
            wl_surface_set_buffer_scale(surf, 70000);
            sl_test_pump(c, 2);
            ok = ok && ds->buffer_transform == 3 && ds->buffer_scale == 65536;
            wl_region_destroy(opaque);
            wl_region_destroy(region);
        }
        sl_test_close(c);
        if (!ok) { stage = 7; goto fail; }
    }
    {
        SlTestClient *c = sl_test_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *surf = wl_compositor_create_surface(c->compositor);
        struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(c->xdg, surf);
        (void)xdg_surface_get_toplevel(xs);
        xdg_surface_set_window_geometry(xs, 0, 0, 0, 10);
        int ok = sl_test_expect_error(c, &xdg_surface_interface,
                                      XDG_SURFACE_ERROR_INVALID_SIZE,
                                      "invalid window geometry");
        sl_test_close(c);
        if (!ok) { stage = 8; goto fail; }
    }

    /* Synchronized subsurface staging, parent commit order, stacking and
     * parent teardown with cached child state. */
    {
        SlTestClient *c = sl_test_open(h, handle);
        if (c == NULL) return 0;
        struct wl_surface *parent = wl_compositor_create_surface(c->compositor);
        struct wl_surface *child = wl_compositor_create_surface(c->compositor);
        struct wl_subsurface *sub = wl_subcompositor_get_subsurface(
            c->subcompositor, child, parent);
        int ok = sub != NULL;
        int parent_destroyed = 0;
        WmwlSurface *cs = NULL;
        WmwlSurface *cs2 = NULL;
        struct wl_region *region = NULL;
        if (ok) {
            wl_subsurface_set_position(sub, 10, 20);
            wl_surface_set_buffer_transform(child, 1);
            wl_surface_set_buffer_scale(child, 2);
            region = wl_compositor_create_region(c->compositor);
            wl_region_add(region, 2, 3, 10, 20);
            wl_surface_set_input_region(child, region);
            struct wl_region *opaque = wl_compositor_create_region(c->compositor);
            wl_region_add(opaque, 0, 0, 8, 9);
            wl_surface_set_opaque_region(child, opaque);
            wl_region_destroy(opaque);
            wl_surface_commit(child);
            sl_test_pump(c, 4);
            WmwlSurface *root = NULL;
            WmwlSurface *it;
            wl_list_for_each(it, &h->surfaces, link) {
                if (it->role == WM_ROLE_SUBSURFACE) {
                    cs = it;
                    root = it->parent;
                    if (root != NULL) break;
                }
            }
            ok = cs != NULL && root != NULL;
            stage = 10;
            if (ok) {
                ok = cs->sub_cached_valid == 1 && cs->buffer_transform == 0 &&
                     cs->buffer_scale == 1 && cs->input_region_set == 0 &&
                     cs->sub_x == 0 && cs->sub_position_pending == 1 &&
                     cs->sub_cached_transform_valid == 1 &&
                     cs->sub_cached_transform == 1 &&
                     cs->sub_cached_scale_valid == 1 && cs->sub_cached_scale == 2 &&
                     cs->sub_cached_input_valid == 1 &&
                     cs->sub_cached_input_count == 1 &&
                     cs->sub_cached_opaque_valid == 1 &&
                     cs->sub_cached_opaque_count == 1 &&
                     cs->opaque_region_set == 0;
                wl_subsurface_set_position(sub, 30, 40);
                wl_surface_commit(parent);
                sl_test_pump(c, 4);
                stage = 11;
                ok = ok && cs->sub_x == 30 && cs->sub_y == 40 &&
                     cs->buffer_transform == 1 && cs->buffer_scale == 2 &&
                     cs->input_region_set == 1 && cs->input_count == 1 &&
                     cs->opaque_region_set == 1 && cs->opaque_count == 1 &&
                     cs->sub_cached_valid == 0 &&
                     surface_accepts_input_local(cs, 3, 4) == 1 &&
                     surface_accepts_input_local(cs, 0, 0) == 0;
            }
            stage = 12;
            if (ok) {
                struct wl_surface *child2 = wl_compositor_create_surface(c->compositor);
                struct wl_subsurface *sub2 = wl_subcompositor_get_subsurface(
                    c->subcompositor, child2, parent);
                sl_test_pump(c, 2);
                cs2 = sl_test_find_child(h, root, cs);
                wl_subsurface_set_position(sub2, 50, 10);
                /* child is placed below the parent, then above child2. */
                wl_subsurface_place_below(sub, parent);
                wl_surface_commit(parent);
                sl_test_pump(c, 4);
                WmwlSurface *first = NULL;
                WmwlSurface *second = NULL;
                WmwlSurface *walker;
                wl_list_for_each(walker, &root->subsurfaces, link_sub) {
                    if (first == NULL) first = walker;
                    else if (second == NULL) second = walker;
                }
                ok = cs2 != NULL && root->sub_parent_below == 1 &&
                     first == cs && second == cs2;
                stage = 13;
                if (ok) {
                    wl_subsurface_place_above(sub, child2);
                    wl_surface_commit(parent);
                    sl_test_pump(c, 4);
                    first = NULL;
                    second = NULL;
                    wl_list_for_each(walker, &root->subsurfaces, link_sub) {
                        if (first == NULL) first = walker;
                        else if (second == NULL) second = walker;
                    }
                    ok = root->sub_parent_below == 0 &&
                         first == cs2 && second == cs;
                }
                stage = 14;
                if (ok) {
                    wl_subsurface_set_sync(sub2);
                    wl_subsurface_set_position(sub2, 5, 6);
                    wl_surface_commit(child2);
                    sl_test_pump(c, 4);
                    ok = cs2->sub_cached_valid == 1;
                }
                stage = 15;
                if (ok) {
                    wl_surface_destroy(parent);
                    parent_destroyed = 1;
                    sl_test_pump(c, 6);
                    ok = wl_display_get_error(c->display) == 0 &&
                         h->open && cs->parent == NULL && cs2->parent == NULL &&
                         cs2->sub_cached_valid == 0 &&
                         cs2->sub_pending_attach_valid == 0 &&
                         cs2->sub_pending_attach_buffer == NULL;
                }
                if (sub2 != NULL) wl_subsurface_destroy(sub2);
                if (child2 != NULL) wl_surface_destroy(child2);
            }
            if (region != NULL) wl_region_destroy(region);
        }
        if (sub != NULL) wl_subsurface_destroy(sub);
        if (child != NULL) wl_surface_destroy(child);
        if (!parent_destroyed && wl_display_get_error(c->display) == 0)
            wl_surface_destroy(parent);
        sl_test_close(c);
        if (!ok) goto fail;
    }
    return 1;
fail:
    fprintf(stderr, "instantwm[surface-test]: protocol failed at stage %d\n", stage);
    return 0;
}

int32_t wmwl_test_surface_layer_protocol(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return 0;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;
    SlTestClient *c = sl_test_open(h, handle);
    if (c == NULL) return 0;
    int ok = 0;
    struct wl_buffer *buf = NULL;
    struct wl_buffer *buf2 = NULL;
    if (c->layer_shell != NULL) {
        c->layer_surface = wl_compositor_create_surface(c->compositor);
        c->layer_proxy = wl_proxy_marshal_flags(
            c->layer_shell, SL_LAYER_GET_SURFACE, &zwlr_layer_surface_v1_interface,
            wl_proxy_get_version(c->layer_shell), 0, NULL,
            c->layer_surface, c->output, 1u, "surface-test");
        if (c->layer_proxy != NULL) {
            wl_proxy_add_listener(c->layer_proxy, (void (**)(void))&sl_test_layer_listener, c);
            wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_ANCHOR, NULL,
                                   wl_proxy_get_version(c->layer_proxy), 0,
                                   2u | 8u);
            wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_MARGIN, NULL,
                                   wl_proxy_get_version(c->layer_proxy), 0,
                                   0, 6, 8, 0);
            wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_SIZE, NULL,
                                   wl_proxy_get_version(c->layer_proxy), 0, 64u, 20u);
            wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_KEYBOARD, NULL,
                                   wl_proxy_get_version(c->layer_proxy), 0, 0u);
            wl_surface_commit(c->layer_surface);
            sl_test_pump(c, 4);
            ok = c->layer_configured == 1 && c->layer_w == 64u && c->layer_h == 20u;
            buf = sl_test_shm_buffer(c, 64, 20);
            if (ok && buf != NULL) {
                wl_surface_attach(c->layer_surface, buf, 0, 0);
                wl_surface_damage(c->layer_surface, 0, 0, 64, 20);
                wl_surface_commit(c->layer_surface);
                sl_test_pump(c, 4);
                WmwlSurface *ls = sl_test_find_role(h, WM_ROLE_LAYER);
                ok = ls != NULL && ls->layer_mapped == 1 &&
                     ls->sw == 64 && ls->sh == 20 &&
                     ls->sx == 250 && ls->sy == 212;
                if (ok) {
                    wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_ANCHOR, NULL,
                                           wl_proxy_get_version(c->layer_proxy), 0,
                                           1u | 4u);
                    wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_MARGIN, NULL,
                                           wl_proxy_get_version(c->layer_proxy), 0,
                                           7, 0, 0, 4);
                    wl_surface_commit(c->layer_surface);
                    sl_test_pump(c, 4);
                    ok = ls->sx == 4 && ls->sy == 7;
                }
                if (ok) {
                    wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_ANCHOR, NULL,
                                           wl_proxy_get_version(c->layer_proxy),
                                           0, 2u | 8u);
                    wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_MARGIN, NULL,
                                           wl_proxy_get_version(c->layer_proxy), 0,
                                           0, 6, 8, 0);
                    wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_SIZE, NULL,
                                           wl_proxy_get_version(c->layer_proxy), 0,
                                           100u, 40u);
                    wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_SET_EXCLUSIVE, NULL,
                                           wl_proxy_get_version(c->layer_proxy), 0, 0);
                    wl_surface_commit(c->layer_surface);
                    sl_test_pump(c, 6);
                    buf2 = sl_test_shm_buffer(c, 100, 40);
                    if (buf2 != NULL) {
                        wl_surface_attach(c->layer_surface, buf2, 0, 0);
                        wl_surface_damage(c->layer_surface, 0, 0, 100, 40);
                        wl_surface_commit(c->layer_surface);
                        sl_test_pump(c, 6);
                    }
                    ok = ok && ls->sw == 100 && ls->sh == 40 &&
                         ls->sx == 214 && ls->sy == 192 &&
                         c->layer_configure_count >= 2;
                }
            }
        }
    }
    if (c->layer_proxy != NULL)
        wl_proxy_marshal_flags(c->layer_proxy, SL_LAYER_DESTROY, NULL,
                               wl_proxy_get_version(c->layer_proxy), WL_MARSHAL_FLAG_DESTROY);
    if (c->layer_surface != NULL) wl_surface_destroy(c->layer_surface);
    if (buf != NULL) wl_buffer_destroy(buf);
    if (buf2 != NULL) wl_buffer_destroy(buf2);
    sl_test_close(c);
    return ok ? 1 : 0;
}

/* Pure mirror of the window geometry selection (wm_logical_size above). */
int32_t wmwl_test_geometry_select(int32_t has_geometry, int32_t geo, int32_t buffer_len,
                                  int32_t scale, int32_t fallback) {
    return wmwl_surface_logical_size(has_geometry != 0 ? 1u : 0u, geo,
                                     buffer_len, scale, fallback);
}

