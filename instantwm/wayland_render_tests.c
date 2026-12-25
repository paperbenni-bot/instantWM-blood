/*
 * wayland_render_tests.c - native pixel/geometry tests for output scale,
 * output transforms, mirror contain/cover projection and surface buffer
 * transforms. Exercised through the WlHost test hooks declared in
 * backend/wayland.blood and the Blood tests in backend/wayland_tests.blood.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include <math.h>

/* Internal renderer/test seams (not part of the stable header ABI). */
void host_pointer_parent_motion(WmwlHost *h, double sx, double sy);
void wmwl_output_logical_size(const WmwlHost *h, int32_t *w, int32_t *ht);
int32_t wmwl_set_output_mirror(uint64_t handle, int32_t enabled,
                               int32_t content_w, int32_t content_h, int32_t fit);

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
                              int32_t transform, int layout_kind) {
    memset(s, 0, sizeof *s);
    memset(b, 0, sizeof *b);
    memset(pool, 0, sizeof *pool);
    size_t stride = (size_t)bw * 4u;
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
        if (!setup_fake_surface(h, &s, &b, &pool, 4, 4, t, 0)) return 0;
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
    /* Non-square buffer: logical content size swaps for 90/270 (2x4 vs 4x2).
     * Left half red, right half blue. At transform 90 the top row samples
     * buffer-left (red) and the bottom row buffer-right (blue). */
    for (int t = 0; t < 2; t++) {
        WmwlSurface s;
        WmwlBuffer b;
        WmwlShmPool pool;
        if (!setup_fake_surface(h, &s, &b, &pool, 4, 2, t == 0 ? 0 : 1, 1)) return 0;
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
