/*
 * wayland_image_capture.c - ext-image-copy-capture-v1 and
 * ext-image-capture-source-v1 (output + foreign-toplevel sources).
 *
 * Output captures copy the composited scene readback; foreign-toplevel
 * captures render just that surface tree. Frames can be written into client
 * wl_shm buffers (XRGB8888/ARGB8888) or imported linux-dmabuf wl_buffers
 * rendered through their EGLImage texture (single-plane 32-bit RGB formats
 * advertised by the session constraints). With the paint_cursors option the
 * compositor's current cursor image (theme xcursor pixels when readable,
 * built-in glyph otherwise) is alpha-composited at the pointer position.
 *
 * Pointer-cursor sessions track the source area, emit enter/leave/position/
 * hotspot transitions on creation, pointer motion, cursor changes and source
 * updates, and use the same real cursor pixels for cursor capture frames.
 * Subsequent frames still report full-buffer damage (per-region damage is an
 * optimisation the protocol makes optional).
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "ext-image-copy-capture-v1-server-protocol.h"
#include "ext-image-capture-source-v1-server-protocol.h"
#include <drm_fourcc.h>
#include <math.h>

enum {
    CAP_SRC_OUTPUT = 0,
    CAP_SRC_TOPLEVEL = 1,
};

typedef struct CaptureSource {
    int kind;
    uint32_t surface_id;
} CaptureSource;

typedef struct CaptureSession CaptureSession;
typedef struct CaptureFrame CaptureFrame;
typedef struct CaptureCursorSession CaptureCursorSession;

struct CaptureFrame {
    struct wl_resource *resource;
    CaptureSession *session;
    struct wl_resource *buffer_res;
    struct wl_listener buffer_listener;
    int listener_added;
    int captured;
};

struct CaptureSession {
    struct wl_list link;
    int refs;
    WmwlHost *host;
    struct wl_resource *resource;
    int kind;
    uint32_t surface_id;
    uint32_t options;
    int alive;
    int stopped_sent;
    int cursor_mode;
    int constraints_sent;
    int32_t constraint_w, constraint_h;
    CaptureFrame *frame;
};

struct CaptureCursorSession {
    struct wl_list link;
    struct wl_resource *resource;
    WmwlHost *host;
    int kind;
    uint32_t surface_id;
    int session_created;
    int entered;
    int sent_position;
    int sent_hotspot;
    int32_t last_x, last_y;
    int32_t last_hot_x, last_hot_y;
};

typedef struct CaptureState {
    WmwlHost *host;
    int ready;
    struct wl_list sessions;
    struct wl_list cursor_sessions;
} CaptureState;

static CaptureState g_capture;
static const struct ext_image_copy_capture_session_v1_interface session_impl;
static const struct ext_image_copy_capture_frame_v1_interface frame_impl;
static const struct ext_image_copy_capture_cursor_session_v1_interface cursor_session_impl;
static const struct ext_image_capture_source_v1_interface source_impl;

/* --- helpers -------------------------------------------------------------- */

static int capture_fourcc_allowed(uint32_t format, int cursor_mode) {
    switch (format) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_RGBA8888:
    case DRM_FORMAT_BGRX8888:
    case DRM_FORMAT_BGRA8888:
        if (!cursor_mode) return 1;
        return format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_ABGR8888
            || format == DRM_FORMAT_RGBA8888 || format == DRM_FORMAT_BGRA8888;
    default:
        return 0;
    }
}

static void session_unref(CaptureSession *s) {
    if (s == NULL) return;
    s->refs--;
    if (s->refs > 0) return;
    wl_list_remove(&s->link);
    free(s);
}

static void session_stop(CaptureSession *s) {
    if (s == NULL || !s->alive) return;
    s->alive = 0;
    if (s->resource != NULL && !s->stopped_sent) {
        s->stopped_sent = 1;
        ext_image_copy_capture_session_v1_send_stopped(s->resource);
    }
}

/* Output frames are raw mode pixels, while toplevel frames use logical
 * surface coordinates. Keep cursor buffers, hotspots and positions in the
 * coordinate space of their source. */
static int cursor_snapshot(WmwlHost *h, int kind, uint8_t *out, size_t capacity,
                           int32_t *width, int32_t *height, int32_t *hot_x, int32_t *hot_y) {
    double scale = output_scale_of(h);
    int transform = h->output_transform;
    if (kind != CAP_SRC_OUTPUT || (scale == 1.0 && transform == 0))
        return host_cursor_rgba(h, out, capacity, width, height, hot_x, hot_y);
    int32_t w, ht, hx, hy;
    if (!host_cursor_rgba(h, NULL, 0, &w, &ht, &hx, &hy) || w <= 0 || ht <= 0) return 0;
    double sw = ceil(w * scale), sh = ceil(ht * scale);
    if (sw > WM_MAX_OUTPUT_DIM || sh > WM_MAX_OUTPUT_DIM) return 0;
    int swap = wmwl_transform_swaps(transform);
    *width = (int32_t)(swap ? sh : sw);
    *height = (int32_t)(swap ? sw : sh);
    double x, y;
    wmwl_transform_point(wmwl_transform_invert(transform), sw, sh,
                         hx * scale, hy * scale, &x, &y);
    if (hot_x) *hot_x = (int32_t)round(x);
    if (hot_y) *hot_y = (int32_t)round(y);
    if (!out) return 1;
    if (capacity < (size_t)*width * (size_t)*height * 4) return 0;
    size_t bytes = (size_t)w * (size_t)ht * 4;
    uint8_t *pixels = malloc(bytes);
    if (!pixels) return 0;
    if (!host_cursor_rgba(h, pixels, bytes, &w, &ht, NULL, NULL)) {
        free(pixels);
        return 0;
    }
    for (int row = 0; row < *height; ++row) {
        for (int col = 0; col < *width; ++col) {
            wmwl_transform_point(transform, *width, *height, col + 0.5, row + 0.5, &x, &y);
            size_t source = (size_t)(y * ht / sh) * w + (size_t)(x * w / sw);
            memcpy(out + ((size_t)row * *width + col) * 4, pixels + source * 4, 4);
        }
    }
    free(pixels);
    return 1;
}

static int session_target_size(CaptureSession *s, WmwlHost *h,
                               int32_t *w, int32_t *ht, WmwlSurface **toplevel) {
    *toplevel = NULL;
    if (s->cursor_mode) {
        if (!cursor_snapshot(h, s->kind, NULL, 0, w, ht, NULL, NULL)) {
            *w = 16;
            *ht = 16;
        }
        return s->alive && *w > 0 && *ht > 0;
    }
    if (s->kind == CAP_SRC_OUTPUT) {
        *w = h->width;
        *ht = h->height;
        return s->alive && h->output_enabled && *w > 0 && *ht > 0;
    }
    WmwlSurface *surf = surface_by_id(h, s->surface_id);
    if (surf == NULL || surf->role != WM_ROLE_TOPLEVEL || !surf->wm_mapped) return 0;
    int32_t sw = surf->sw > 0 ? surf->sw : (surf->buffer != NULL ? surface_logical_w(surf) : 0);
    int32_t sh = surf->sh > 0 ? surf->sh : (surf->buffer != NULL ? surface_logical_h(surf) : 0);
    if (sw <= 0 || sh <= 0) return 0;
    *w = sw;
    *ht = sh;
    *toplevel = surf;
    return s->alive;
}

static void session_send_constraints(CaptureSession *s) {
    if (s->resource == NULL) return;
    WmwlHost *h = s->host;
    int32_t w = 1, ht = 1;
    WmwlSurface *toplevel = NULL;
    int alive = session_target_size(s, h, &w, &ht, &toplevel);
    if (!alive || w <= 0 || ht <= 0) { w = 1; ht = 1; }
    s->constraint_w = w;
    s->constraint_h = ht;
    s->constraints_sent = 1;
    ext_image_copy_capture_session_v1_send_buffer_size(s->resource, (uint32_t)w, (uint32_t)ht);
    ext_image_copy_capture_session_v1_send_shm_format(
        s->resource, s->cursor_mode ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);

    dmabuf_probe(h);
    int dmabuf_formats = 0;
    if (h->dmabuf_import_ok && h->dmabuf_format_count > 0) {
        for (int i = 0; i < h->dmabuf_format_count; i++) {
            uint32_t fmt = h->dmabuf_formats[i];
            if (!capture_fourcc_allowed(fmt, s->cursor_mode)) continue;
            int mc = h->dmabuf_mod_counts[i];
            if (mc <= 0) continue;
            struct wl_array mods;
            wl_array_init(&mods);
            uint64_t *dst = wl_array_add(&mods, (size_t)mc * sizeof(uint64_t));
            if (dst == NULL) {
                wl_array_release(&mods);
                continue;
            }
            for (int m = 0; m < mc; m++) dst[m] = h->dmabuf_mods[i][m];
            ext_image_copy_capture_session_v1_send_dmabuf_format(s->resource, fmt, &mods);
            wl_array_release(&mods);
            dmabuf_formats++;
        }
    }
    if (dmabuf_formats > 0 && h->dmabuf_main_device != 0) {
        struct wl_array dev;
        wl_array_init(&dev);
        dev_t d = h->dmabuf_main_device;
        void *p = wl_array_add(&dev, sizeof d);
        if (p != NULL) {
            memcpy(p, &d, sizeof d);
            ext_image_copy_capture_session_v1_send_dmabuf_device(s->resource, &dev);
        }
        wl_array_release(&dev);
    }
    ext_image_copy_capture_session_v1_send_done(s->resource);
    if (!s->alive) session_stop(s);
}

/* --- frame ----------------------------------------------------------------- */

static void frame_buffer_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    CaptureFrame *f = wl_container_of(listener, f, buffer_listener);
    f->buffer_res = NULL;
    f->listener_added = 0;
}

static void frame_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void frame_resource_destroy(struct wl_resource *res) {
    CaptureFrame *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->listener_added && f->buffer_res != NULL)
        wl_list_remove(&f->buffer_listener.link);
    CaptureSession *s = f->session;
    if (s != NULL && s->frame == f) s->frame = NULL;
    free(f);
    if (s != NULL) session_unref(s);
}

static void frame_attach_buffer(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *buffer) {
    (void)client;
    CaptureFrame *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->captured) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
                               "frame already captured");
        return;
    }
    if (f->listener_added && f->buffer_res != NULL)
        wl_list_remove(&f->buffer_listener.link);
    f->listener_added = 0;
    f->buffer_res = buffer;
    if (buffer != NULL) {
        f->buffer_listener.notify = frame_buffer_destroyed;
        wl_resource_add_destroy_listener(buffer, &f->buffer_listener);
        f->listener_added = 1;
    }
}

static void frame_damage_buffer(struct wl_client *client, struct wl_resource *res,
                                int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    CaptureFrame *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->captured) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
                               "frame already captured");
        return;
    }
    if (x < 0 || y < 0 || width <= 0 || height <= 0) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_INVALID_BUFFER_DAMAGE,
                               "invalid buffer damage");
    }
}

static void frame_fail(CaptureFrame *f, uint32_t reason) {
    if (f->resource != NULL)
        ext_image_copy_capture_frame_v1_send_failed(f->resource, reason);
}

static int session_accepts_dmabuf(CaptureSession *s, WmwlBuffer *b, int32_t w, int32_t ht) {
    if (b == NULL || b->kind != WM_BUF_DMABUF || b->w != w || b->h != ht) return 0;
    if (!capture_fourcc_allowed(b->format, s->cursor_mode)) return 0;
    if (b->nplanes != 1 || b->plane_fd[0] < 0) return 0;
    if (b->plane_stride[0] < (uint32_t)w * 4u) return 0;
    dmabuf_probe(s->host);
    if (!s->host->dmabuf_import_ok || !dmabuf_supported(s->host, b->format, b->modifier))
        return 0;
    return 1;
}

static void capture_paint_cursor(WmwlHost *h, CaptureSession *s, WmwlSurface *toplevel,
                                 uint8_t *rgba, int32_t w, int32_t ht) {
    /* Output frames use the projected GL pass. Toplevel capture reads
     * only the surface tree, so composite its cursor in local coordinates. */
    if (s->kind != CAP_SRC_TOPLEVEL) return;
    int32_t cw = 0, ch = 0, hx = 0, hy = 0;
    if (!host_cursor_rgba(h, NULL, 0, &cw, &ch, &hx, &hy)) return;
    if (cw <= 0 || ch <= 0) return;
    size_t clen = (size_t)cw * (size_t)ch * 4u;
    uint8_t *cur = malloc(clen);
    if (cur == NULL) return;
    if (!host_cursor_rgba(h, cur, clen, &cw, &ch, &hx, &hy)) {
        free(cur);
        return;
    }
    int32_t ox = (int32_t)h->pointer_x - hx;
    int32_t oy = (int32_t)h->pointer_y - hy;
    if (s->kind == CAP_SRC_TOPLEVEL) {
        if (toplevel == NULL) {
            free(cur);
            return;
        }
        ox -= toplevel->sx;
        oy -= toplevel->sy;
    }
    for (int32_t sy = 0; sy < ch; sy++) {
        int32_t dy = oy + sy;
        if (dy < 0 || dy >= ht) continue;
        for (int32_t sx = 0; sx < cw; sx++) {
            int32_t dx = ox + sx;
            if (dx < 0 || dx >= w) continue;
            const uint8_t *src = cur + ((size_t)sy * (size_t)cw + (size_t)sx) * 4u;
            uint32_t a = src[3];
            if (a == 0u) continue;
            uint8_t *dst = rgba + ((size_t)dy * (size_t)w + (size_t)dx) * 4u;
            if (a == 255u) {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
                dst[3] = 255u;
                continue;
            }
            uint32_t inv = 255u - a;
            for (int c = 0; c < 3; c++)
                dst[c] = (uint8_t)(src[c] + (dst[c] * inv + 127u) / 255u);
            dst[3] = (uint8_t)(a + (dst[3] * inv + 127u) / 255u);
        }
    }
    free(cur);
}

static void frame_capture(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    CaptureFrame *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->captured) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
                               "frame already captured");
        return;
    }
    if (f->buffer_res == NULL) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_NO_BUFFER,
                               "capture without attach_buffer");
        return;
    }
    f->captured = 1;
    CaptureSession *s = f->session;
    WmwlHost *h = s->host;
    if (!s->alive) {
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
        return;
    }
    int32_t w = 0, ht = 0;
    WmwlSurface *toplevel = NULL;
    if (!session_target_size(s, h, &w, &ht, &toplevel)) {
        session_stop(s);
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
        return;
    }
    WmwlBuffer *b = wl_resource_get_user_data(f->buffer_res);
    int want_cursor = s->cursor_mode;
    uint32_t want_format = want_cursor ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888;
    int is_shm = 0, is_dma = 0;
    if (b != NULL && b->kind == WM_BUF_SHM && b->pool != NULL && b->pool->data != NULL
        && b->w == w && b->h == ht && b->format == want_format
        && b->stride >= w * 4
        && shm_buffer_fits(b->pool->size, b->offset, b->stride, b->h)) {
        is_shm = 1;
    } else if (session_accepts_dmabuf(s, b, w, ht)) {
        is_dma = 1;
    }
    if (!is_shm && !is_dma) {
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
        return;
    }
    size_t len = (size_t)w * (size_t)ht * 4u;
    uint8_t *rgba = malloc(len);
    if (rgba == NULL) {
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
    int ok;
    if (want_cursor) {
        int32_t cw = 0, ch = 0, hx = 0, hy = 0;
        ok = cursor_snapshot(h, s->kind, rgba, len, &cw, &ch, &hx, &hy) && cw == w && ch == ht;
    } else if (s->kind == CAP_SRC_OUTPUT) {
        ok = capture_scene_with_cursor(h, 0, 0, w, ht, rgba,
            s->options & EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS
                ? CURSOR_PASS_ALL : CURSOR_PASS_NONE);
    } else {
        ok = capture_surface_rgba(h, toplevel, w, ht, rgba);
    }
    if (!ok) {
        free(rgba);
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
    if (!want_cursor && (s->options & EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS) != 0u)
        capture_paint_cursor(h, s, toplevel, rgba, w, ht);
    if (is_shm) {
        uint8_t *dst = (uint8_t *)b->pool->data + (size_t)b->offset;
        for (int32_t row = 0; row < ht; row++) {
            const uint8_t *src = rgba + (size_t)row * (size_t)w * 4u;
            uint8_t *drow = dst + (size_t)row * (size_t)b->stride;
            for (int32_t col = 0; col < w; col++) {
                drow[col * 4 + 0] = src[col * 4 + 2];
                drow[col * 4 + 1] = src[col * 4 + 1];
                drow[col * 4 + 2] = src[col * 4 + 0];
                drow[col * 4 + 3] = want_cursor ? src[col * 4 + 3] : 0xFFu;
            }
        }
    } else if (!capture_rgba_to_dmabuf(h, b, w, ht, rgba)) {
        free(rgba);
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
    free(rgba);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ext_image_copy_capture_frame_v1_send_transform(f->resource, WL_OUTPUT_TRANSFORM_NORMAL);
    ext_image_copy_capture_frame_v1_send_damage(f->resource, 0, 0, (uint32_t)w, (uint32_t)ht);
    ext_image_copy_capture_frame_v1_send_presentation_time(
        f->resource, (uint32_t)((uint64_t)ts.tv_sec >> 32), (uint32_t)((uint64_t)ts.tv_sec & 0xFFFFFFFFu),
        (uint32_t)ts.tv_nsec);
    ext_image_copy_capture_frame_v1_send_ready(f->resource);
}

static const struct ext_image_copy_capture_frame_v1_interface frame_impl = {
    .destroy = frame_destroy_req,
    .attach_buffer = frame_attach_buffer,
    .damage_buffer = frame_damage_buffer,
    .capture = frame_capture,
};

/* --- session --------------------------------------------------------------- */

static void session_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void session_resource_destroy(struct wl_resource *res) {
    CaptureSession *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->resource = NULL;
    wl_list_remove(&s->link);
    wl_list_init(&s->link);
    session_unref(s);
}

static void session_create_frame(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    CaptureSession *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if (s->frame != NULL) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_SESSION_V1_ERROR_DUPLICATE_FRAME,
                               "a frame already exists for this session");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &ext_image_copy_capture_frame_v1_interface,
                                               wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    CaptureFrame *f = calloc(1, sizeof *f);
    if (f == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    f->resource = r;
    f->session = s;
    s->refs++;
    s->frame = f;
    wl_resource_set_implementation(r, &frame_impl, f, frame_resource_destroy);
}

static const struct ext_image_copy_capture_session_v1_interface session_impl = {
    .create_frame = session_create_frame,
    .destroy = session_destroy_req,
};

static CaptureSession *session_create(WmwlHost *h, struct wl_client *client, struct wl_resource *mgr_res,
                                      uint32_t id, const CaptureSource *src, uint32_t options,
                                      int cursor_mode) {
    struct wl_resource *r = wl_resource_create(client, &ext_image_copy_capture_session_v1_interface,
                                               wl_resource_get_version(mgr_res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return NULL; }
    CaptureSession *s = calloc(1, sizeof *s);
    if (s == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return NULL; }
    s->refs = 1;
    s->host = h;
    s->resource = r;
    s->kind = src->kind;
    s->surface_id = src->surface_id;
    s->options = options;
    s->alive = 1;
    s->cursor_mode = cursor_mode;
    wl_list_insert(g_capture.sessions.prev, &s->link);
    wl_resource_set_implementation(r, &session_impl, s, session_resource_destroy);
    session_send_constraints(s);
    return s;
}

/* --- source objects -------------------------------------------------------- */

static void source_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void source_resource_destroy(struct wl_resource *res) {
    free(wl_resource_get_user_data(res));
}

static const struct ext_image_capture_source_v1_interface source_impl = {
    .destroy = source_destroy_req,
};

static void source_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void output_source_create(struct wl_client *client, struct wl_resource *res,
                                uint32_t id, struct wl_resource *output) {
    (void)res; (void)output;
    struct wl_resource *r = wl_resource_create(client, &ext_image_capture_source_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    CaptureSource *src = calloc(1, sizeof *src);
    if (src == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    src->kind = CAP_SRC_OUTPUT;
    src->surface_id = 0;
    wl_resource_set_implementation(r, &source_impl, src, source_resource_destroy);
}

static const struct ext_output_image_capture_source_manager_v1_interface output_source_manager_impl = {
    .create_source = output_source_create,
    .destroy = source_manager_destroy_req,
};

static void foreign_source_create(struct wl_client *client, struct wl_resource *res,
                                  uint32_t id, struct wl_resource *toplevel_handle) {
    (void)res;
    uint32_t sid = toplevel_ext_surface_for_handle(toplevel_handle);
    struct wl_resource *r = wl_resource_create(client, &ext_image_capture_source_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    CaptureSource *src = calloc(1, sizeof *src);
    if (src == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    src->kind = CAP_SRC_TOPLEVEL;
    src->surface_id = sid;
    wl_resource_set_implementation(r, &source_impl, src, source_resource_destroy);
}

static const struct ext_foreign_toplevel_image_capture_source_manager_v1_interface foreign_source_manager_impl = {
    .create_source = foreign_source_create,
    .destroy = source_manager_destroy_req,
};

/* --- pointer cursor session ------------------------------------------------ */

static int cursor_session_target_rect(CaptureCursorSession *cs, int32_t *rx, int32_t *ry,
                                      int32_t *rw, int32_t *rh) {
    WmwlHost *h = cs->host;
    if (cs->kind == CAP_SRC_OUTPUT) {
        if (!h->output_enabled || h->width <= 0 || h->height <= 0) return 0;
        *rx = 0; *ry = 0; *rw = h->width; *rh = h->height;
        return 1;
    }
    WmwlSurface *s = surface_by_id(h, cs->surface_id);
    if (s == NULL || s->role != WM_ROLE_TOPLEVEL || !s->wm_mapped) return 0;
    int32_t sw = s->sw > 0 ? s->sw : (s->buffer != NULL ? surface_logical_w(s) : 0);
    int32_t sh = s->sh > 0 ? s->sh : (s->buffer != NULL ? surface_logical_h(s) : 0);
    if (sw <= 0 || sh <= 0) return 0;
    *rx = s->sx; *ry = s->sy; *rw = sw; *rh = sh;
    return 1;
}

static void cursor_session_sync(CaptureCursorSession *cs) {
    if (cs == NULL || cs->resource == NULL) return;
    int32_t tx = 0, ty = 0, tw = 0, th = 0;
    int32_t cw = 0, ch = 0, hx = 0, hy = 0;
    int have_area = cursor_session_target_rect(cs, &tx, &ty, &tw, &th);
    int have_cursor = have_area && cursor_snapshot(cs->host, cs->kind, NULL, 0, &cw, &ch, &hx, &hy)
                   && cw > 0 && ch > 0;
    if (!have_cursor) {
        if (cs->entered) {
            ext_image_copy_capture_cursor_session_v1_send_leave(cs->resource);
            cs->entered = 0;
            cs->sent_position = 0;
            cs->sent_hotspot = 0;
        }
        return;
    }
    double px = cs->host->pointer_x, py = cs->host->pointer_y;
    if (cs->kind == CAP_SRC_OUTPUT) wmwl_output_logical_to_raw(cs->host, px, py, &px, &py);
    int32_t img_x = (int32_t)px - hx;
    int32_t img_y = (int32_t)py - hy;
    int inside = img_x < tx + tw && img_x + cw > tx
              && img_y < ty + th && img_y + ch > ty;
    if (!inside) {
        if (cs->entered) {
            ext_image_copy_capture_cursor_session_v1_send_leave(cs->resource);
            cs->entered = 0;
            cs->sent_position = 0;
            cs->sent_hotspot = 0;
        }
        return;
    }
    int32_t pos_x = (int32_t)px - tx;
    int32_t pos_y = (int32_t)py - ty;
    if (!cs->entered) {
        ext_image_copy_capture_cursor_session_v1_send_enter(cs->resource);
        cs->entered = 1;
        cs->sent_position = 0;
        cs->sent_hotspot = 0;
    }
    if (!cs->sent_position || cs->last_x != pos_x || cs->last_y != pos_y) {
        ext_image_copy_capture_cursor_session_v1_send_position(cs->resource, pos_x, pos_y);
        cs->last_x = pos_x;
        cs->last_y = pos_y;
        cs->sent_position = 1;
    }
    if (!cs->sent_hotspot || cs->last_hot_x != hx || cs->last_hot_y != hy) {
        ext_image_copy_capture_cursor_session_v1_send_hotspot(cs->resource, hx, hy);
        cs->last_hot_x = hx;
        cs->last_hot_y = hy;
        cs->sent_hotspot = 1;
    }
}

static void cursor_session_sync_all(WmwlHost *h) {
    if (!g_capture.ready || g_capture.host != h) return;
    CaptureCursorSession *cs;
    wl_list_for_each(cs, &g_capture.cursor_sessions, link) cursor_session_sync(cs);
}

static void cursor_session_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void cursor_session_resource_destroy(struct wl_resource *res) {
    CaptureCursorSession *cs = wl_resource_get_user_data(res);
    if (cs == NULL) return;
    wl_list_remove(&cs->link);
    free(cs);
}

static void cursor_session_get_capture_session(struct wl_client *client, struct wl_resource *res,
                                               uint32_t id) {
    CaptureCursorSession *cs = wl_resource_get_user_data(res);
    if (cs == NULL) return;
    if (cs->session_created) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_CURSOR_SESSION_V1_ERROR_DUPLICATE_SESSION,
                               "get_capture_session sent twice");
        return;
    }
    cs->session_created = 1;
    CaptureSource src;
    memset(&src, 0, sizeof src);
    src.kind = cs->kind;
    src.surface_id = cs->surface_id;
    session_create(cs->host, client, res, id, &src, 0, 1);
}

static const struct ext_image_copy_capture_cursor_session_v1_interface cursor_session_impl = {
    .destroy = cursor_session_destroy_req,
    .get_capture_session = cursor_session_get_capture_session,
};

/* --- manager --------------------------------------------------------------- */

static void manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void manager_create_session(struct wl_client *client, struct wl_resource *res,
                                   uint32_t id, struct wl_resource *source_res, uint32_t options) {
    if ((options & ~(uint32_t)EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS) != 0u) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_ERROR_INVALID_OPTION,
                               "invalid options bitfield");
        return;
    }
    CaptureSource *src = source_res != NULL ? wl_resource_get_user_data(source_res) : NULL;
    if (src == NULL) return;
    WmwlHost *h = g_capture.host != NULL ? g_capture.host : &g_host;
    session_create(h, client, res, id, src, options, 0);
}

static void manager_create_pointer_cursor_session(struct wl_client *client, struct wl_resource *res,
                                                  uint32_t id, struct wl_resource *source_res,
                                                  struct wl_resource *pointer) {
    (void)pointer;
    CaptureSource *src = source_res != NULL ? wl_resource_get_user_data(source_res) : NULL;
    if (src == NULL) return;
    WmwlHost *h = g_capture.host != NULL ? g_capture.host : &g_host;
    struct wl_resource *r = wl_resource_create(client, &ext_image_copy_capture_cursor_session_v1_interface,
                                               wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    CaptureCursorSession *cs = calloc(1, sizeof *cs);
    if (cs == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    cs->resource = r;
    cs->host = h;
    cs->kind = src->kind;
    cs->surface_id = src->surface_id;
    wl_list_insert(g_capture.cursor_sessions.prev, &cs->link);
    wl_resource_set_implementation(r, &cursor_session_impl, cs, cursor_session_resource_destroy);
    cursor_session_sync(cs);
}

static const struct ext_image_copy_capture_manager_v1_interface manager_impl = {
    .create_session = manager_create_session,
    .create_pointer_cursor_session = manager_create_pointer_cursor_session,
    .destroy = manager_destroy_req,
};

static void manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &ext_image_copy_capture_manager_v1_interface,
                                                version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

static void output_source_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client,
        &ext_output_image_capture_source_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &output_source_manager_impl, NULL, NULL);
}

static void foreign_source_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client,
        &ext_foreign_toplevel_image_capture_source_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &foreign_source_manager_impl, NULL, NULL);
}

/* --- host integration ------------------------------------------------------ */

void image_capture_register(WmwlHost *h) {
    memset(&g_capture, 0, sizeof g_capture);
    wl_list_init(&g_capture.sessions);
    wl_list_init(&g_capture.cursor_sessions);
    g_capture.host = h;
    g_capture.ready = 1;
    wl_global_create(h->display, &ext_image_copy_capture_manager_v1_interface, 1, h, manager_bind);
    wl_global_create(h->display, &ext_output_image_capture_source_manager_v1_interface, 1, h,
                     output_source_manager_bind);
    wl_global_create(h->display, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1, h,
                     foreign_source_manager_bind);
}

void image_capture_teardown(WmwlHost *h) {
    (void)h;
    if (!g_capture.ready) return;
    CaptureSession *s, *tmp;
    wl_list_for_each_safe(s, tmp, &g_capture.sessions, link) {
        wl_list_remove(&s->link);
        wl_list_init(&s->link);
        s->refs = 1;
        s->resource = NULL;
        free(s);
    }
    CaptureCursorSession *cs, *cstmp;
    wl_list_for_each_safe(cs, cstmp, &g_capture.cursor_sessions, link) {
        wl_list_remove(&cs->link);
        free(cs);
    }
    g_capture.ready = 0;
    g_capture.host = NULL;
}

void image_capture_toplevel_gone(WmwlHost *h, uint32_t surface_id) {
    (void)h;
    if (!g_capture.ready || surface_id == 0u) return;
    CaptureSession *s, *tmp;
    wl_list_for_each_safe(s, tmp, &g_capture.sessions, link) {
        if (s->kind == CAP_SRC_TOPLEVEL && s->surface_id == surface_id) session_stop(s);
    }
    cursor_session_sync_all(h);
}

void image_capture_cursor_changed(WmwlHost *h) {
    if (h == NULL || !g_capture.ready || g_capture.host != h) return;
    CaptureSession *s;
    wl_list_for_each(s, &g_capture.sessions, link) {
        if (!s->cursor_mode || s->resource == NULL || !s->alive) continue;
        int32_t cw, ch;
        WmwlSurface *surface;
        if (!session_target_size(s, h, &cw, &ch, &surface)) continue;
        if (!s->constraints_sent || s->constraint_w != cw || s->constraint_h != ch)
            session_send_constraints(s);
    }
    cursor_session_sync_all(h);
}

void image_capture_pointer_motion(WmwlHost *h) {
    if (h == NULL || !g_capture.ready || g_capture.host != h) return;
    cursor_session_sync_all(h);
}

void image_capture_output_changed(WmwlHost *h) {
    if (h == NULL || !g_capture.ready || g_capture.host != h) return;
    CaptureSession *s;
    wl_list_for_each(s, &g_capture.sessions, link) {
        if (s->kind != CAP_SRC_OUTPUT || s->cursor_mode || s->resource == NULL || !s->alive) continue;
        if (!s->constraints_sent || s->constraint_w != h->width || s->constraint_h != h->height)
            session_send_constraints(s);
    }
    image_capture_cursor_changed(h);
}
