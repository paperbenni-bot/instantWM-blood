/*
 * wayland_render_tests.c - native pixel/geometry tests for output scale,
 * output transforms, mirror contain/cover projection and surface buffer
 * transforms. Exercised through the WlHost test hooks declared in
 * backend/wayland/core/wayland.blood and the Blood tests in backend/wayland/core/wayland_tests.blood.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"

#include <math.h>

/* Internal renderer/test seams (not part of the stable header ABI). */
void host_pointer_parent_motion(WmwlHost *h, double sx, double sy);
void wmwl_output_logical_size(const WmwlHost *h, int32_t *w, int32_t *ht);
int32_t wmwl_set_output_mirror(uint64_t handle, int32_t enabled,
                               int32_t content_w, int32_t content_h, int32_t fit);

/* Blood render policy ABI entries exercised by the strict native regression
 * hooks below (backend/wayland/render/render_policy.blood). */
extern void wmwl_render_projection_build(int32_t width, int32_t height, int32_t x, int32_t y,
                                         int32_t transform, double scale,
                                         uint32_t mirror_enabled, int32_t content_w,
                                         int32_t content_h, int32_t fit,
                                         RenderProjection *out);
extern void wmwl_render_projection_forward(const RenderProjection *p, double lx, double ly,
                                           WmwlRenderPoint *out);
extern void wmwl_render_projection_inverse(const RenderProjection *p, double rx, double ry,
                                           WmwlRenderPoint *out);
extern void wmwl_render_projection_map_rect(const RenderProjection *p, double x, double y,
                                            double w, double ht, RenderRawRect *out);
extern int32_t wmwl_render_projection_clip(const RenderProjection *p, uint32_t has_scissor,
                                           double sx, double sy, double sw, double sh,
                                           WmwlRect *out);
extern uint32_t wmwl_render_frame_gate(uint32_t tearing_async, uint32_t host_frame_pending,
                                       uint64_t requested_age_ns, uint64_t last_present_ns,
                                       uint64_t present_age_ns);
extern uint32_t wmwl_render_present_begin(uint32_t sync_blocked);
extern uint32_t wmwl_render_present_surface_plan(uint32_t acquire_set, uint32_t has_buffer,
                                                 uint32_t buffer_is_pending, uint32_t attached,
                                                 uint32_t busy);
extern void wmwl_render_surface_uv_at(double nx, double ny, int32_t bw, int32_t bh,
                                      int32_t transform, int32_t scale, uint32_t vp_src_set,
                                      double vp_src_x, double vp_src_y, double vp_src_w,
                                      double vp_src_h, WmwlRenderPoint *out);
extern uint32_t wmwl_render_shm_sample_plan(int32_t w, int32_t h, int32_t offset,
                                            int32_t stride, int64_t pool_size,
                                            uint32_t pool_has_data, uint32_t tex_valid);
extern uint32_t wmwl_render_buffer_mode(uint32_t kind, uint32_t format, uint32_t solid_argb);
extern int32_t wmwl_render_shm_buffer_fits(int64_t pool_size, int32_t offset,
                                           int32_t stride, int32_t height);
extern double wmwl_render_alpha_modifier(uint32_t alpha);
extern int32_t wmwl_render_opaque_rect_covers(int32_t rx, int32_t ry, int32_t rw,
                                             int32_t rh, int32_t w, int32_t h);
extern uint32_t wmwl_render_draw_mode_opaque(uint32_t mode);
extern int32_t wmwl_render_tree_below(int32_t pending_below, int32_t count);
extern int32_t wmwl_render_surface_draw_visible(uint32_t wm_mapped, uint32_t layer_mapped,
                                                uint32_t role);
extern void wmwl_render_cursor_origin(double pointer_x, double pointer_y, int32_t hot_x,
                                      int32_t hot_y, double scale, WmwlRenderPoint *out);

static const uint8_t k_quad_rgb[4][3] = {
    { 0xFF, 0x00, 0x00 }, /* 0 TL red */
    { 0x00, 0xFF, 0x00 }, /* 1 TR green */
    { 0x00, 0x00, 0xFF }, /* 2 BL blue */
    { 0xFF, 0xFF, 0xFF }, /* 3 BR white */
};

static int pixel_is(const uint8_t *px, size_t width, int32_t x, int32_t y, int quad) {
    const uint8_t *p = px + ((size_t)y * width + (size_t)x) * 4u;
    const uint8_t *want = k_quad_rgb[quad];
    return abs((int)p[0] - (int)want[0]) < 12
        && abs((int)p[1] - (int)want[1]) < 12
        && abs((int)p[2] - (int)want[2]) < 12;
}

static int pixel_is_dark(const uint8_t *px, size_t width, int32_t x, int32_t y) {
    const uint8_t *p = px + ((size_t)y * width + (size_t)x) * 4u;
    return p[0] < 80 && p[1] < 80 && p[2] < 80;
}

static uint32_t draw_quadrant_bar(uint64_t handle, int32_t x, int32_t y,
                                  int32_t w, int32_t ht) {
    uint32_t bar = wmwl_create_bar(handle, x, y, w, ht);
    if (bar == 0u) return 0u;
    if (!wmwl_draw_begin(handle, bar, w, ht)) return 0u;
    static const uint32_t colors[4] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu };
    int32_t hw = w / 2, hh = ht / 2;
    (void)wmwl_draw_rect(handle, 0, 0, hw, hh, colors[0]);
    (void)wmwl_draw_rect(handle, hw, 0, w - hw, hh, colors[1]);
    (void)wmwl_draw_rect(handle, 0, hh, hw, ht - hh, colors[2]);
    (void)wmwl_draw_rect(handle, hw, hh, w - hw, ht - hh, colors[3]);
    if (!wmwl_draw_present(handle, bar)) return 0u;
    return bar;
}

static void drain_events(WmwlHost *h) {
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(h, &ev)) break;
    }
}

/* Output scale + each wl_output_transform: the bar overlay is drawn in
 * logical WM coordinates and captured from the raw mode-sized framebuffer.
 * Raw corner quadrant expectations encode the Smithay transform semantics:
 * raw framebuffer = logical upright scene through vT(transform.invert). */
int32_t wmwl_test_render_output_projection(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    struct {
        int32_t mode_w, mode_h, transform, scale;
        int32_t logical_w, logical_h;
    } cases[] = {
        { 320, 240, 0, 1, 320, 240 },
        { 320, 240, 0, 2, 160, 120 },
        { 320, 240, 1, 1, 240, 320 },
        { 320, 240, 2, 1, 320, 240 },
        { 320, 240, 3, 1, 240, 320 },
        { 320, 240, 4, 1, 320, 240 },
        { 320, 240, 5, 1, 240, 320 },
        { 320, 240, 6, 1, 320, 240 },
        { 320, 240, 7, 1, 240, 320 },
        { 240, 320, 1, 2, 160, 120 },
        /* Fractional scale: 1500 milli = 1.5x. Logical = ceil(mode / 1.5). */
        { 300, 200, 0, 1500, 200, 134 },
        { 300, 200, 1, 1500, 134, 200 },
    };
    /* Raw framebuffer corner quadrants [TL, TR, BL, BR] for each transform. */
    static const int corner_quad[8][4] = {
        { 0, 1, 2, 3 }, /* normal */
        { 1, 3, 0, 2 }, /* 90 */
        { 3, 2, 1, 0 }, /* 180 */
        { 2, 0, 3, 1 }, /* 270 */
        { 1, 0, 3, 2 }, /* flipped */
        { 3, 1, 2, 0 }, /* flipped-90 */
        { 2, 3, 0, 1 }, /* flipped-180 */
        { 0, 2, 1, 3 }, /* flipped-270 */
    };
    int32_t rc = 0;
    size_t ncases = sizeof(cases) / sizeof(cases[0]);
    for (size_t ci = 0; ci < ncases; ci++) {
        int32_t W = cases[ci].mode_w, H = cases[ci].mode_h;
        int32_t t = cases[ci].transform, s = cases[ci].scale;
        if (!wmwl_apply_output_config(handle, 1, W, H, 60000, 0, 0, t, s)) goto out;
        WmwlScreen scr;
        memset(&scr, 0, sizeof scr);
        if (!wmwl_screen(handle, &scr)
            || scr.width != cases[ci].logical_w || scr.height != cases[ci].logical_h) {
            fprintf(stderr, "instantwm[render-test]: output case %zu logical %dx%d want %dx%d\n",
                    ci, scr.width, scr.height, cases[ci].logical_w, cases[ci].logical_h);
            goto out;
        }
        WmwlOutput raw;
        memset(&raw, 0, sizeof raw);
        uint32_t want_scale_milli = (s > 0 && s <= 16) ? (uint32_t)s * 1000u : (uint32_t)s;
        int32_t want_wl_scale = (int32_t)((want_scale_milli + 999u) / 1000u);
        if (wmwl_outputs(handle, &raw, 1) != 1u
            || raw.w != W || raw.h != H || raw.transform != t
            || raw.scale_milli != want_scale_milli) {
            fprintf(stderr, "instantwm[render-test]: output case %zu raw state mismatch (scale_milli=%u want %u)\n",
                    ci, raw.scale_milli, want_scale_milli);
            goto out;
        }
        if (wmwl_output_scale(handle) != want_wl_scale) {
            fprintf(stderr, "instantwm[render-test]: output case %zu wl_output scale %d want %d\n",
                    ci, wmwl_output_scale(handle), want_wl_scale);
            goto out;
        }
        uint32_t bar = draw_quadrant_bar(handle, 0, 0, cases[ci].logical_w, cases[ci].logical_h);
        if (bar == 0u) goto out;
        size_t len = (size_t)W * (size_t)H * 4u;
        uint8_t *px = malloc(len);
        if (px == NULL) goto out;
        if (!capture_scene_rgba(h, 0, 0, W, H, px)) {
            free(px);
            rc = -1; /* no GL driver: skip */
            goto out;
        }
        const int32_t xs[4] = { 1, W - 2, 1, W - 2 };
        const int32_t ys[4] = { 1, 1, H - 2, H - 2 };
        for (int c = 0; c < 4; c++) {
            int q = corner_quad[t][c];
            /* At 1.5x, 60% lies beyond the midpoint even though a rounded
             * 2x projection would still show the first quadrant there. */
            if (s == 1500 && !pixel_is(px, (size_t)W, W * ((c & 1) ? 6 : 4) / 10,
                                        H * ((c & 2) ? 6 : 4) / 10, q)) {
                fprintf(stderr, "instantwm[render-test]: fractional boundary case %zu quadrant %d failed\n", ci, c);
                free(px);
                goto out;
            }
            if (!pixel_is(px, (size_t)W, xs[c], ys[c], q)) {
                const uint8_t *p = px + ((size_t)ys[c] * (size_t)W + (size_t)xs[c]) * 4u;
                fprintf(stderr,
                        "instantwm[render-test]: case %zu t=%d s=%d raw corner %d got %02x%02x%02x want q%d\n",
                        ci, t, s, c, p[0], p[1], p[2], q);
                free(px);
                goto out;
            }
        }
        /* Scale must stretch logical content: sample mid-quadrant at a
         * non-corner raw point and verify the logical half boundary. */
        if (s == 2 && t == 0) {
            if (!pixel_is(px, (size_t)W, W / 4, H / 4, 0)
                || !pixel_is(px, (size_t)W, W * 3 / 4, H / 4, 1)
                || !pixel_is(px, (size_t)W, W / 4, H * 3 / 4, 2)
                || !pixel_is(px, (size_t)W, W * 3 / 4, H * 3 / 4, 3)) {
                fprintf(stderr, "instantwm[render-test]: scale quadrant case %zu failed\n", ci);
                free(px);
                goto out;
            }
        }
        free(px);
        (void)wmwl_kill(handle, bar);

        /* Pointer raw -> logical round trip through the same projection. */
        drain_events(h);
        double raw_x = 10.0, raw_y = 10.0;
        host_pointer_parent_motion(h, raw_x, raw_y);
        WmwlPoint pt;
        memset(&pt, 0, sizeof pt);
        if (!wmwl_pointer_location(handle, &pt)) goto out;
        double ex = 0.0, ey = 0.0;
        switch (t) {
        case 0: ex = raw_x; ey = raw_y; break;
        case 1: ex = H - raw_y; ey = raw_x; break;
        case 2: ex = W - raw_x; ey = H - raw_y; break;
        case 3: ex = raw_y; ey = W - raw_x; break;
        case 4: ex = W - raw_x; ey = raw_y; break;
        case 5: ex = H - raw_y; ey = W - raw_x; break;
        case 6: ex = raw_x; ey = H - raw_y; break;
        case 7: ex = raw_y; ey = raw_x; break;
        }
        {
            double s_factor = (s > 0 && s <= 16) ? (double)s : (double)s / 1000.0;
            ex /= s_factor;
            ey /= s_factor;
        }
        if (pt.x != (int32_t)ex || pt.y != (int32_t)ey) {
            fprintf(stderr,
                    "instantwm[render-test]: pointer case %zu t=%d s=%d raw(10,10) -> (%d,%d) want (%d,%d)\n",
                    ci, t, s, pt.x, pt.y, (int32_t)ex, (int32_t)ey);
            goto out;
        }
    }
    rc = 1;
out:
    drain_events(h);
    (void)wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1);
    return rc;
}

/* Mirror projection: contain letterboxes and cover crops the same source
 * quadrant bar; a yellow element outside the source content must not leak
 * into contain bars. */

/* Verify output raw->logical coordinate conversion under fractional scale.
 * 200x100 mode at 2.0x scale => 100x50 logical. Raw (50,25) -> logical (25,12).
 * 320x240 at 1.5x scale => 214x160 logical. Raw (150,120) -> logical (100,80). */
int32_t wmwl_test_output_raw_to_logical_scaled(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return -1;
    if (!wmwl_apply_output_config(handle, 1, 200, 100, 60000, 0, 0, 0, 2000)) return 0;
    double lx = 0.0, ly = 0.0;
    wmwl_output_raw_to_logical(h, 50.0, 25.0, &lx, &ly);
    if ((int32_t)lx != 25 || (int32_t)ly != 12) {
        fprintf(stderr, "instantwm[render-test]: raw->logical 2.0x got (%d,%d) want (25,12)\n", (int32_t)lx, (int32_t)ly);
        return 0;
    }
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1500)) return 0;
    wmwl_output_raw_to_logical(h, 150.0, 120.0, &lx, &ly);
    if ((int32_t)lx != 100 || (int32_t)ly != 80) {
        fprintf(stderr, "instantwm[render-test]: raw->logical 1.5x got (%d,%d) want (100,80)\n", (int32_t)lx, (int32_t)ly);
        return 0;
    }
    /* Transformed (90deg) + 2.0x: transformed 240x320, logical 120x160. */
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 1, 2000)) return 0;
    wmwl_output_raw_to_logical(h, 10.0, 10.0, &lx, &ly);
    WmwlScreen scr; memset(&scr, 0, sizeof scr);
    if (!wmwl_screen(handle, &scr)) return 0;
    if (lx < 0.0 || ly < 0.0 || lx > (double)scr.width || ly > (double)scr.height) {
        fprintf(stderr, "instantwm[render-test]: raw->logical rotated out of bounds (%d,%d) logical %dx%d\n", (int32_t)lx, (int32_t)ly, scr.width, scr.height);
        return 0;
    }
    (void)wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1);
    return 1;
}

int32_t wmwl_test_render_mirror_projection(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 200, 100, 60000, 0, 0, 0, 1)) return 0;
    uint32_t bar = draw_quadrant_bar(handle, 0, 0, 100, 100);
    if (bar == 0u) return 0;
    /* Element outside the 100x100 source content. */
    uint32_t outside = wmwl_create_bar(handle, 120, 0, 40, 40);
    if (outside == 0u) { (void)wmwl_kill(handle, bar); return 0; }
    (void)wmwl_draw_begin(handle, outside, 40, 40);
    (void)wmwl_draw_rect(handle, 0, 0, 40, 40, 0xFFFFFF00u);
    (void)wmwl_draw_present(handle, outside);

    int32_t rc = 0;
    size_t n = 200u * 100u * 4u;
    uint8_t *px = malloc(n * 2u);
    if (px == NULL) goto out;
    uint8_t *contain = px;
    uint8_t *cover = px + n;
    if (!wmwl_set_output_mirror(handle, 1, 100, 100, 0)
        || !capture_scene_rgba(h, 0, 0, 200, 100, contain)) {
        rc = -1; /* no GL */
        goto out;
    }
    if (!wmwl_set_output_mirror(handle, 1, 100, 100, 1)
        || !capture_scene_rgba(h, 0, 0, 200, 100, cover)) {
        rc = -1; /* no GL */
        goto out;
    }
    /* contain: scale 1, offset (50,0). */
    int ok = pixel_is_dark(contain, 200, 25, 50)
          && pixel_is(contain, 200, 60, 10, 0)
          && pixel_is(contain, 200, 140, 10, 1)
          && pixel_is(contain, 200, 60, 90, 2)
          && pixel_is(contain, 200, 140, 90, 3)
          && pixel_is_dark(contain, 200, 180, 20); /* outside element cropped */
    /* cover: scale 2, offset (0,-50). */
    ok = ok && pixel_is(cover, 200, 10, 10, 0)
            && pixel_is(cover, 200, 190, 10, 1)
            && pixel_is(cover, 200, 10, 90, 2)
            && pixel_is(cover, 200, 190, 90, 3);
    if (!ok) {
        const uint8_t *a = contain + ((size_t)50 * 200u + 25u) * 4u;
        const uint8_t *b = contain + ((size_t)10 * 200u + 60u) * 4u;
        const uint8_t *c = cover + ((size_t)10 * 200u + 10u) * 4u;
        fprintf(stderr,
                "instantwm[render-test]: mirror pixels contain(bar)=%02x%02x%02x contain(tl)=%02x%02x%02x cover(tl)=%02x%02x%02x\n",
                a[0], a[1], a[2], b[0], b[1], b[2], c[0], c[1], c[2]);
        goto out;
    }
    rc = 1;
out:
    (void)wmwl_set_output_mirror(handle, 0, 0, 0, 0);
    free(px);
    (void)wmwl_kill(handle, outside);
    (void)wmwl_kill(handle, bar);
    return rc;
}

/* Fake in-process surface for buffer transform pixel tests: 4x4 quadrant
 * texture or 4x2 left-red/right-blue texture, no protocol client needed. */
static int setup_fake_surface(WmwlHost *h, WmwlSurface *s, WmwlBuffer *b,
                              WmwlShmPool *pool, int32_t bw, int32_t bh,
                              int32_t transform, int layout_kind, size_t padding) {
    memset(s, 0, sizeof *s);
    memset(b, 0, sizeof *b);
    memset(pool, 0, sizeof *pool);
    size_t stride = (size_t)bw * 4u + padding;
    size_t size = stride * (size_t)bh;
    int fd = memfd_create("instantwm-render-test", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size) != 0) {
        if (fd >= 0) close(fd);
        return 0;
    }
    uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return 0;
    }
    for (int32_t y = 0; y < bh; y++) {
        for (int32_t x = 0; x < bw; x++) {
            int q;
            if (layout_kind == 0) {
                q = (y >= bh / 2 ? 2 : 0) + (x >= bw / 2 ? 1 : 0);
            } else {
                q = x >= bw / 2 ? 2 : 0; /* left red, right blue (rows same) */
            }
            uint8_t *p = data + (size_t)y * stride + (size_t)x * 4u;
            const uint8_t *rgb = k_quad_rgb[q];
            p[0] = rgb[2]; p[1] = rgb[1]; p[2] = rgb[0]; p[3] = 0xFFu;
        }
    }
    pool->refs = 1;
    pool->data = data;
    pool->size = size;
    pool->fd = fd;
    b->kind = WM_BUF_SHM;
    b->pool = pool;
    b->w = bw; b->h = bh;
    b->stride = (int32_t)stride;
    b->format = WL_SHM_FORMAT_XRGB8888;
    s->host = h;
    s->buffer = b;
    s->bw = bw;
    s->bh = bh;
    s->buffer_scale = 1;
    s->buffer_transform = transform;
    s->role = WM_ROLE_LAYER;
    s->wm_mapped = 1;
    s->alpha_modifier = 65536u;
    s->sx = 10;
    s->sy = 10;
    s->sw = 0;
    s->sh = 0;
    wl_list_init(&s->subsurfaces);
    wl_list_init(&s->link_layer);
    wl_list_insert(&h->layers[0], &s->link_layer);
    return 1;
}

static void teardown_fake_surface(WmwlHost *h, WmwlSurface *s, WmwlBuffer *b,
                                  WmwlShmPool *pool) {
    wl_list_remove(&s->link_layer);
    if (b->tex != 0 && h->gl_ready) {
        GLuint tex = b->tex;
        glDeleteTextures(1, &tex);
    }
    if (pool->data != NULL) munmap(pool->data, pool->size);
    if (pool->fd >= 0) close(pool->fd);
}

/* wl_surface.buffer_transform rendering: all 8 transforms on a 4x4 quadrant
 * buffer, and a non-square 4x2 buffer whose content logical size swaps for
 * 90/270 transforms without an explicit xdg window geometry. */
int32_t wmwl_test_render_buffer_transform(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (!wmwl_apply_output_config(handle, 1, 64, 64, 60000, 0, 0, 0, 1)) return 0;
    static const int expected[8][4] = {
        { 0, 1, 2, 3 },
        { 2, 0, 3, 1 },
        { 3, 2, 1, 0 },
        { 1, 3, 0, 2 },
        { 1, 0, 3, 2 },
        { 3, 1, 2, 0 },
        { 2, 3, 0, 1 },
        { 0, 2, 1, 3 },
    };
    int32_t rc = 0;
    uint8_t px[64 * 64 * 4];
    for (int t = 0; t < 8; t++) {
        WmwlSurface s;
        WmwlBuffer b;
        WmwlShmPool pool;
        if (!setup_fake_surface(h, &s, &b, &pool, 4, 4, t, 0, 0)) return 0;
        int ok = capture_scene_rgba(h, 0, 0, 64, 64, px);
        if (!ok) {
            teardown_fake_surface(h, &s, &b, &pool);
            rc = -1;
            goto out;
        }
        int got = pixel_is(px, 64, 11, 11, expected[t][0])
               && pixel_is(px, 64, 13, 11, expected[t][1])
               && pixel_is(px, 64, 11, 13, expected[t][2])
               && pixel_is(px, 64, 13, 13, expected[t][3]);
        teardown_fake_surface(h, &s, &b, &pool);
        if (!got) {
            fprintf(stderr, "instantwm[render-test]: buffer transform %d pixels mismatch\n", t);
            goto out;
        }
    }
    /* Both GL row-length and byte-padded scratch paths must copy just the
     * damage, starting at an interior pixel. Poison the rest of SHM so a
     * full reupload or wrong row pitch is observable in the second capture. */
    for (size_t padding = 4; padding <= 5; padding++) {
        WmwlSurface s;
        WmwlBuffer b;
        WmwlShmPool pool;
        if (!setup_fake_surface(h, &s, &b, &pool, 4, 4, 0, 0, padding)) return 0;
        WmwlRegionRect damage = {1, 1, 1, 2};
        int ok = capture_scene_rgba(h, 0, 0, 64, 64, px);
        memset(pool.data, 0, pool.size);
        for (size_t y = 1; y <= 2; y++)
            memset((uint8_t *)pool.data + y * b.stride + 4, 255, 4);
        b.shm_damage_rects = &damage;
        b.shm_damage_count = 1;
        b.shm_damage_cap = 1;
        ok = ok && capture_scene_rgba(h, 0, 0, 64, 64, px)
                && pixel_is(px, 64, 11, 11, 3) && pixel_is(px, 64, 11, 12, 3)
                && pixel_is(px, 64, 10, 11, 0) && pixel_is(px, 64, 10, 12, 2)
                && pixel_is(px, 64, 12, 11, 1) && b.shm_damage_count == 0;
        teardown_fake_surface(h, &s, &b, &pool);
        if (!ok) {
            fprintf(stderr, "instantwm[render-test]: partial SHM padding %zu mismatch\n", padding);
            goto out;
        }
    }
    /* Non-square buffer: logical content size swaps for 90/270 (2x4 vs 4x2).
     * Left half red, right half blue. At transform 90 the top row samples
     * buffer-left (red) and the bottom row buffer-right (blue). */
    for (int t = 0; t < 2; t++) {
        WmwlSurface s;
        WmwlBuffer b;
        WmwlShmPool pool;
        if (!setup_fake_surface(h, &s, &b, &pool, 4, 2, t == 0 ? 0 : 1, 1, 0)) return 0;
        s.sx = 20; s.sy = 20;
        int ok = capture_scene_rgba(h, 0, 0, 64, 64, px);
        if (!ok) {
            teardown_fake_surface(h, &s, &b, &pool);
            rc = -1;
            goto out;
        }
        int got;
        if (t == 0) {
            /* 4x2: left red at x20, right blue at x23. */
            got = pixel_is(px, 64, 20, 20, 0) && pixel_is(px, 64, 23, 20, 2);
        } else {
            /* 2x4 rotated: top red rows, bottom blue rows. */
            got = pixel_is(px, 64, 20, 20, 0) && pixel_is(px, 64, 20, 23, 2)
               && pixel_is(px, 64, 21, 20, 0) && pixel_is(px, 64, 21, 23, 2);
        }
        teardown_fake_surface(h, &s, &b, &pool);
        if (!got) {
            fprintf(stderr, "instantwm[render-test]: non-square buffer transform %d mismatch\n",
                    t == 0 ? 0 : 1);
            goto out;
        }
    }
    rc = 1;
out:
    return rc;
}

/* Strict native regression for the C->Blood render policy boundary: output
 * transforms, logical/physical mapping, projection/mirror layout and frame
 * bookkeeping action decoders. No GL context is required; returns 1 on
 * success and 0 on any mismatch. */
int32_t wmwl_test_render_policy_math(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;

    static const int swaps[8] = { 0, 1, 0, 1, 0, 1, 0, 1 };
    static const int invert[8] = { 0, 3, 2, 1, 4, 5, 6, 7 };
    static const double point_x[8] = { 10, 220, 310, 20, 310, 220, 10, 20 };
    static const double point_y[8] = { 20, 10, 220, 310, 20, 310, 220, 10 };
    for (int32_t t = 0; t < 8; t++) {
        if (wmwl_transform_swaps(t) != swaps[t]) return 0;
        if (wmwl_transform_invert(t) != invert[t]) return 0;
        double ox = 0, oy = 0;
        wmwl_transform_point(t, 320.0, 240.0, 10.0, 20.0, &ox, &oy);
        if (fabs(ox - point_x[t]) > 1e-9 || fabs(oy - point_y[t]) > 1e-9) return 0;
    }

    static const struct { int32_t w, h, t, scale, lw, lh; } out_cases[] = {
        { 320, 240, 0, 1, 320, 240 },
        { 320, 240, 1, 1, 240, 320 },
        { 300, 200, 0, 1500, 200, 134 },
        { 320, 240, 1, 2000, 120, 160 },
    };
    for (size_t i = 0; i < sizeof(out_cases) / sizeof(out_cases[0]); i++) {
        if (!wmwl_apply_output_config(handle, 1, out_cases[i].w, out_cases[i].h,
                                      60000, 0, 0, out_cases[i].t, out_cases[i].scale))
            return 0;
        WmwlScreen scr;
        memset(&scr, 0, sizeof scr);
        if (!wmwl_screen(handle, &scr)) return 0;
        if (scr.width != out_cases[i].lw || scr.height != out_cases[i].lh) return 0;
        int32_t lw = 0, lh = 0;
        wmwl_output_logical_size(h, &lw, &lh);
        if (lw != out_cases[i].lw || lh != out_cases[i].lh) return 0;
        if (capture_width(h) != (swaps[out_cases[i].t] ? out_cases[i].h : out_cases[i].w))
            return 0;
        if (capture_height(h) != (swaps[out_cases[i].t] ? out_cases[i].w : out_cases[i].h))
            return 0;
    }

    static const double raw_log_x[8] = { 10, 230, 310, 10, 310, 230, 10, 10 };
    static const double raw_log_y[8] = { 10, 10, 230, 310, 10, 310, 230, 10 };
    for (int32_t t = 0; t < 8; t++) {
        if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, t, 1)) return 0;
        double lx = 0, ly = 0;
        wmwl_output_raw_to_logical(h, 10.0, 10.0, &lx, &ly);
        if (fabs(lx - raw_log_x[t]) > 1e-9 || fabs(ly - raw_log_y[t]) > 1e-9) return 0;
        double rx = 0, ry = 0;
        wmwl_output_logical_to_raw(h, raw_log_x[t], raw_log_y[t], &rx, &ry);
        if (fabs(rx - 10.0) > 1e-9 || fabs(ry - 10.0) > 1e-9) return 0;
    }
    if (!wmwl_apply_output_config(handle, 1, 200, 100, 60000, 0, 0, 0, 2000)) return 0;
    double lx = 0, ly = 0, rx = 0, ry = 0;
    wmwl_output_raw_to_logical(h, 50.0, 25.0, &lx, &ly);
    if (fabs(lx - 25.0) > 1e-9 || fabs(ly - 12.5) > 1e-9) return 0;
    wmwl_output_logical_to_raw(h, 25.0, 12.5, &rx, &ry);
    if (fabs(rx - 50.0) > 1e-9 || fabs(ry - 25.0) > 1e-9) return 0;
    if (!wmwl_apply_output_config(handle, 1, 320, 240, 60000, 0, 0, 0, 1)) return 0;

    /* RenderProjection layout and projection helpers across the C ABI. */
    RenderProjection p;
    memset(&p, 0, sizeof p);
    wmwl_render_projection_build(200, 100, 0, 0, 0, 1.0, 1, 100, 100, 0, &p);
    if (p.active != 1 || p.mirror != 1 || p.mode_w != 200 || p.mode_h != 100
        || p.origin_x != 0 || p.origin_y != 0 || p.transform != 0 || p.scale != 1.0
        || p.mirror_scale != 1.0 || p.mirror_off_x != 50.0 || p.mirror_off_y != 0.0
        || p.mirror_src_x != 0.0 || p.mirror_src_y != 0.0
        || p.mirror_src_w != 100.0 || p.mirror_src_h != 100.0
        || p.base_clip != 1 || p.base_clip_x != 50 || p.base_clip_y != 0
        || p.base_clip_w != 100 || p.base_clip_h != 100) return 0;
    WmwlRenderPoint pt = { 0.0, 0.0 };
    wmwl_render_projection_forward(&p, 50.0, 50.0, &pt);
    if (pt.x != 100.0 || pt.y != 50.0) return 0;
    wmwl_render_projection_inverse(&p, 100.0, 50.0, &pt);
    if (fabs(pt.x - 50.0) > 1e-9 || fabs(pt.y - 50.0) > 1e-9) return 0;
    RenderRawRect rr;
    memset(&rr, 0, sizeof rr);
    wmwl_render_projection_map_rect(&p, 0.0, 0.0, 100.0, 100.0, &rr);
    if (rr.x0 != 50.0 || rr.y0 != 0.0 || rr.x1 != 150.0 || rr.y1 != 100.0) return 0;
    WmwlRect clip;
    memset(&clip, 0, sizeof clip);
    if (!wmwl_render_projection_clip(&p, 0, 0.0, 0.0, 0.0, 0.0, &clip)) return 0;
    if (clip.x != 50 || clip.y != 0 || clip.w != 100 || clip.h != 100) return 0;
    memset(&clip, 0, sizeof clip);
    if (!wmwl_render_projection_clip(&p, 1, 20.0, 10.0, 40.0, 20.0, &clip)) return 0;
    if (clip.x != 70 || clip.y != 10 || clip.w != 40 || clip.h != 20) return 0;
    memset(&p, 0, sizeof p);
    wmwl_render_projection_build(200, 100, 0, 0, 0, 1.0, 1, 100, 100, 1, &p);
    if (p.mirror_scale != 2.0 || p.mirror_off_y != -50.0
        || p.base_clip_x != 0 || p.base_clip_y != 0
        || p.base_clip_w != 200 || p.base_clip_h != 100) return 0;
    memset(&p, 0, sizeof p);
    wmwl_render_projection_build(0, 100, 0, 0, 0, 1.0, 0, 0, 0, 0, &p);
    if (p.active != 0 || p.base_clip != 0) return 0;

    /* Frame gate/present action decoders. */
    if (wmwl_render_frame_gate(0, 0, 0, 0, 0) != 1u) return 0;
    if (wmwl_render_frame_gate(0, 1, 50000000u, 1000, 10000000u) != 0u) return 0;
    if (wmwl_render_frame_gate(0, 1, 200000000u, 1000, 4000000u) != 2u) return 0;
    if (wmwl_render_frame_gate(0, 1, 200000000u, 1000, 10000000u) != 3u) return 0;
    if (wmwl_render_frame_gate(1, 1, 50000000u, 1000, 1000u) != 1u) return 0;
    if (wmwl_render_present_begin(0) != 0u) return 0;
    if (wmwl_render_present_begin(1) != 1u) return 0;
    if (wmwl_render_present_surface_plan(1, 1, 0, 1, 1) != 1u) return 0;
    if (wmwl_render_present_surface_plan(0, 1, 0, 1, 1) != 14u) return 0;
    if (wmwl_render_present_surface_plan(0, 1, 1, 1, 1) != 10u) return 0;
    return 1;
}

/* Strict native regression for C render wrappers: surface sizes, UV mapping,
 * buffer sampling policy and ordering/clip helpers through the Blood ABI. */
int32_t wmwl_test_render_policy_surface(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    (void)h;

    WmwlSurface s;
    WmwlBuffer b;
    memset(&s, 0, sizeof s);
    memset(&b, 0, sizeof b);
    b.kind = WM_BUF_SHM;
    b.w = 100;
    b.h = 50;
    s.buffer = &b;
    s.bw = 100;
    s.bh = 50;
    s.buffer_scale = 1;
    s.buffer_transform = 0;
    int32_t w = 0, ht = 0;
    surface_render_size(&s, &w, &ht);
    if (w != 100 || ht != 50) return 0;
    s.buffer_transform = 1;
    surface_render_size(&s, &w, &ht);
    if (w != 50 || ht != 100) return 0;
    s.buffer_scale = 2;
    surface_render_size(&s, &w, &ht);
    if (w != 25 || ht != 50) return 0;
    s.buffer_scale = 1;
    s.buffer_transform = 0;
    b.kind = WM_BUF_SOLID;
    s.sw = 300;
    s.sh = 0;
    surface_render_size(&s, &w, &ht);
    if (w != 300 || ht != 300) return 0;
    b.kind = WM_BUF_SHM;
    s.vp_dst_set = 1;
    s.vp_dst_w = 10;
    s.vp_dst_h = 0;
    surface_render_size(&s, &w, &ht);
    if (w != 10 || ht != 1) return 0;
    s.vp_dst_set = 0;

    /* Cursor logical size uses the same Blood surface size policy. */
    s.buffer_transform = 1;
    s.buffer_scale = 2;
    cursor_surface_logical_size(&s, &b, &w, &ht);
    if (w != 25 || ht != 50) return 0;
    s.buffer_transform = 0;
    s.buffer_scale = 1;

    /* UV corner mapping across the C ABI (90-degree buffer transform). */
    static const double expect_u[4] = { 0.0, 0.0, 1.0, 1.0 };
    static const double expect_v[4] = { 1.0, 0.0, 0.0, 1.0 };
    static const double nx[4] = { 0.0, 1.0, 1.0, 0.0 };
    static const double ny[4] = { 0.0, 0.0, 1.0, 1.0 };
    for (int i = 0; i < 4; i++) {
        WmwlRenderPoint uv = { 0.0, 0.0 };
        wmwl_render_surface_uv_at(nx[i], ny[i], 100, 50, 1, 1, 0,
                                  0.0, 0.0, 0.0, 0.0, &uv);
        if (fabs(uv.x - expect_u[i]) > 1e-9 || fabs(uv.y - expect_v[i]) > 1e-9)
            return 0;
    }

    /* shm bounds check entry and sample plan. */
    if (shm_buffer_fits(1024u, 0, 16, 4) != 1) return 0;
    if (shm_buffer_fits(1024u, 961, 16, 4) != 0) return 0;
    if (wmwl_render_shm_buffer_fits(1024, 0, 16, 4) != 1) return 0;
    if (wmwl_render_shm_sample_plan(100, 50, 0, 400, 20000, 1, 0) != 2u) return 0;
    if (wmwl_render_shm_sample_plan(100, 50, 0, 512, 25600, 1, 0) != 3u) return 0;
    if (wmwl_render_shm_sample_plan(100, 50, 0, 512, 25600, 1, 1) != 1u) return 0;
    if (wmwl_render_shm_sample_plan(100, 50, 0, 400, 20000, 0, 1) != 0u) return 0;
    if (wmwl_render_buffer_mode(WM_BUF_SHM, 1u, 0u) != WM_DRAW_SWAP_OPAQUE) return 0;
    if (wmwl_render_buffer_mode(WM_BUF_DMABUF, 0x34325241u, 0u) != WM_DRAW_RGBA) return 0;

    /* Blend alpha, tree split, draw visibility and cursor origin. */
    if (wmwl_render_alpha_modifier(32768u) != 0.5) return 0;
    if (!wmwl_render_opaque_rect_covers(0, 0, 100, 50, 100, 50)) return 0;
    if (wmwl_render_opaque_rect_covers(1, 0, 100, 50, 100, 50)) return 0;
    if (wmwl_render_opaque_rect_covers(0, 0, 99, 50, 100, 50)) return 0;
    if (wmwl_render_draw_mode_opaque(WM_DRAW_RGBA) != WM_DRAW_RGBA_OPAQUE) return 0;
    if (wmwl_render_draw_mode_opaque(WM_DRAW_SWAP) != WM_DRAW_SWAP_OPAQUE) return 0;
    if (wmwl_render_draw_mode_opaque(WM_DRAW_SOLID) != WM_DRAW_SOLID) return 0;
    if (wmwl_render_tree_below(-2, 2) != 0) return 0;
    if (wmwl_render_tree_below(5, 2) != 2) return 0;
    if (!wmwl_render_surface_draw_visible(0, 0, WM_ROLE_POPUP)) return 0;
    if (wmwl_render_surface_draw_visible(0, 0, WM_ROLE_LAYER)) return 0;
    WmwlRenderPoint org = { 0.0, 0.0 };
    wmwl_render_cursor_origin(10.25, 20.25, 0, 0, 2.0, &org);
    if (org.x != 10.5 || org.y != 20.5) return 0;
    return 1;
}
