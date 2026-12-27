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

/* Action bits shared with backend/image_capture.blood. */
#define CAP_ACT_ERROR_INVALID_OPTION (1u << 0)
#define CAP_ACT_SESSION_CREATED (1u << 1)
#define CAP_ACT_SEND_CONSTRAINTS (1u << 2)
#define CAP_ACT_SEND_STOPPED (1u << 3)
#define CAP_ACT_CURSOR_CREATED (1u << 4)
#define CAP_ACT_CURSOR_CREATE_SESSION (1u << 5)
#define CAP_ACT_CURSOR_ENTER (1u << 6)
#define CAP_ACT_CURSOR_LEAVE (1u << 7)
#define CAP_ACT_CURSOR_POSITION (1u << 8)
#define CAP_ACT_CURSOR_HOTSPOT (1u << 9)
#define CAP_ACT_ERROR_DUPLICATE_FRAME (1u << 10)
#define CAP_ACT_FRAME_CREATED (1u << 11)
#define CAP_ACT_FRAME_ATTACHED (1u << 12)
#define CAP_ACT_ERROR_ALREADY_CAPTURED (1u << 13)
#define CAP_ACT_ERROR_INVALID_DAMAGE (1u << 14)
#define CAP_ACT_ERROR_NO_BUFFER (1u << 15)
#define CAP_ACT_FAIL_STOPPED (1u << 16)
#define CAP_ACT_FAIL_BUFFER_CONSTRAINTS (1u << 17)
#define CAP_ACT_COPY_SHM (1u << 18)
#define CAP_ACT_COPY_DMABUF (1u << 19)
#define CAP_ACT_SEND_READY (1u << 20)
#define CAP_ACT_FAIL_UNKNOWN (1u << 21)
#define CAP_ACT_ERROR_DUPLICATE_SESSION (1u << 22)

/* Keep in sync with ImageCaptureState / ImageCaptureBuffer in
 * backend/image_capture.blood. */
typedef struct ImageCaptureState {
    uint32_t kind;
    uint32_t surface_id;
    uint32_t options;
    uint32_t cursor_mode;
    uint32_t alive;
    uint32_t stopped_sent;
    uint32_t has_resource;
    uint32_t constraints_sent;
    int32_t constraint_w;
    int32_t constraint_h;
    uint32_t frame_exists;
    uint32_t frame_captured;
    uint32_t frame_has_buffer;
    uint32_t frame_result;
    uint32_t cursor_session_created;
    uint32_t cursor_entered;
    uint32_t cursor_sent_position;
    uint32_t cursor_sent_hotspot;
    int32_t cursor_last_x;
    int32_t cursor_last_y;
    int32_t cursor_last_hot_x;
    int32_t cursor_last_hot_y;
} ImageCaptureState;

typedef struct ImageCaptureBuffer {
    uint32_t present;
    uint32_t kind;
    uint32_t pool_ready;
    uint32_t format;
    int32_t width;
    int32_t height;
    int32_t stride;
    int32_t offset;
    int64_t pool_size;
    int32_t nplanes;
    uint32_t plane_fd_ok;
    uint32_t plane_stride;
    uint32_t dmabuf_ready;
    uint32_t dmabuf_supported;
} ImageCaptureBuffer;

_Static_assert(sizeof(ImageCaptureState) == 88, "ImageCaptureState layout");
_Static_assert(sizeof(ImageCaptureBuffer) == 64, "ImageCaptureBuffer layout");

/* Mirrors ImageCaptureTargetInput / ImageCaptureTargetResult /
 * ImageCaptureCursorPlan / ImageCapturePoint in backend/extension_host_policy.blood. */
typedef struct ImageCaptureTargetInput {
    uint32_t kind;
    uint32_t cursor_mode;
    uint32_t alive;
    uint32_t output_enabled;
    int32_t output_w;
    int32_t output_h;
    uint32_t surface_found;
    uint32_t surface_toplevel;
    uint32_t surface_mapped;
    int32_t surface_sw;
    int32_t surface_sh;
    uint32_t surface_has_buffer;
    int32_t surface_logical_w;
    int32_t surface_logical_h;
    int32_t surface_x;
    int32_t surface_y;
    uint32_t snapshot_ok;
    int32_t snapshot_w;
    int32_t snapshot_h;
} ImageCaptureTargetInput;

typedef struct ImageCaptureTargetResult {
    uint32_t available;
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
} ImageCaptureTargetResult;

typedef struct ImageCaptureCursorPlan {
    uint32_t valid;
    int32_t width;
    int32_t height;
    int32_t hot_x;
    int32_t hot_y;
} ImageCaptureCursorPlan;

typedef struct ImageCapturePoint {
    int32_t x;
    int32_t y;
} ImageCapturePoint;

_Static_assert(sizeof(ImageCaptureTargetInput) == 76, "ImageCaptureTargetInput layout");
_Static_assert(sizeof(ImageCaptureTargetResult) == 20, "ImageCaptureTargetResult layout");
_Static_assert(sizeof(ImageCaptureCursorPlan) == 20, "ImageCaptureCursorPlan layout");
_Static_assert(sizeof(ImageCapturePoint) == 8, "ImageCapturePoint layout");

#define CAP_PROTO_MANAGER 3u       /* EXT_PROTO_IMAGE_CAPTURE */
#define CAP_PROTO_OUTPUT_SOURCE 4u /* EXT_PROTO_OUTPUT_SOURCE */
#define CAP_PROTO_FOREIGN_SOURCE 5u /* EXT_PROTO_FOREIGN_SOURCE */

extern uint32_t wmwl_protocol_supported_version(uint32_t protocol);
extern uint32_t wmwl_protocol_bind_version(uint32_t protocol, uint32_t requested);
extern uint32_t wmwl_image_capture_target_size(const ImageCaptureTargetInput *input,
                                               ImageCaptureTargetResult *out);
extern uint32_t wmwl_image_capture_cursor_rect(const ImageCaptureTargetInput *input,
                                               ImageCaptureTargetResult *out);
extern uint32_t wmwl_image_capture_cursor_scale_plan(
    double scale, int32_t width, int32_t height, int32_t hot_x, int32_t hot_y,
    ImageCaptureCursorPlan *out);
extern uint32_t wmwl_image_capture_cursor_position(
    uint32_t kind, double pointer_x, double pointer_y,
    double output_x, double output_y, double scale, ImageCapturePoint *out);
extern uint32_t wmwl_image_capture_dmabuf_probe_ready(
    uint32_t main_device_present, uint32_t import_ok, uint32_t format_count);
extern uint32_t wmwl_image_capture_dmabuf_format_emit(
    uint32_t format, int32_t mod_count, uint32_t cursor_mode);
extern uint32_t wmwl_image_capture_fourcc_allowed(uint32_t format, uint32_t cursor_mode);
extern uint32_t wmwl_image_capture_shm_format(uint32_t cursor_mode);
extern uint32_t wmwl_image_capture_session_create(ImageCaptureState *state,
    uint32_t source_valid, uint32_t kind, uint32_t surface_id,
    uint32_t options, uint32_t cursor_mode);
extern uint32_t wmwl_image_capture_session_resource_destroyed(ImageCaptureState *state);
extern uint32_t wmwl_image_capture_session_stop(ImageCaptureState *state);
extern uint32_t wmwl_image_capture_session_constraints(ImageCaptureState *state,
    uint32_t available, int32_t w, int32_t h);
extern uint32_t wmwl_image_capture_session_cursor_changed(ImageCaptureState *state,
    uint32_t available, int32_t w, int32_t h);
extern uint32_t wmwl_image_capture_session_output_changed(ImageCaptureState *state,
    uint32_t output_available, int32_t w, int32_t h);
extern uint32_t wmwl_image_capture_toplevel_gone(ImageCaptureState *state,
    uint32_t surface_id);
extern uint32_t wmwl_image_capture_frame_create(ImageCaptureState *state);
extern uint32_t wmwl_image_capture_frame_destroyed(ImageCaptureState *state);
extern uint32_t wmwl_image_capture_frame_buffer_destroyed(ImageCaptureState *state);
extern uint32_t wmwl_image_capture_frame_attach(ImageCaptureState *state, uint32_t has_buffer);
extern uint32_t wmwl_image_capture_frame_damage(ImageCaptureState *state,
    int32_t x, int32_t y, int32_t w, int32_t h);
extern uint32_t wmwl_image_capture_frame_capture(ImageCaptureState *state,
    uint32_t target_available, int32_t target_w, int32_t target_h,
    const ImageCaptureBuffer *buffer);
extern uint32_t wmwl_image_capture_frame_capture_complete(ImageCaptureState *state,
    uint32_t ok);
extern uint32_t wmwl_image_capture_cursor_create(ImageCaptureState *state,
    uint32_t source_valid, uint32_t kind, uint32_t surface_id);
extern uint32_t wmwl_image_capture_cursor_resource_destroyed(ImageCaptureState *state);
extern uint32_t wmwl_image_capture_cursor_get_session(ImageCaptureState *state);
extern uint32_t wmwl_image_capture_cursor_sync(ImageCaptureState *state,
    uint32_t target_available, int32_t tx, int32_t ty, int32_t tw, int32_t th,
    uint32_t cursor_available, int32_t cw, int32_t ch, int32_t hx, int32_t hy,
    int32_t px, int32_t py);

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
};

struct CaptureSession {
    struct wl_list link;
    int refs;
    WmwlHost *host;
    struct wl_resource *resource;
    ImageCaptureState state;
    CaptureFrame *frame;
};

struct CaptureCursorSession {
    struct wl_list link;
    struct wl_resource *resource;
    WmwlHost *host;
    ImageCaptureState state;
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

static void session_unref(CaptureSession *s) {
    if (s == NULL) return;
    s->refs--;
    if (s->refs > 0) return;
    wl_list_remove(&s->link);
    free(s);
}

static void session_stop(CaptureSession *s) {
    if (s == NULL) return;
    uint32_t actions = wmwl_image_capture_session_stop(&s->state);
    if ((actions & CAP_ACT_SEND_STOPPED) != 0u && s->resource != NULL)
        ext_image_copy_capture_session_v1_send_stopped(s->resource);
}

/* Output frames are upright display pixels, while toplevel frames use logical
 * surface coordinates. Keep cursor buffers, hotspots and positions in the
 * coordinate space of their source. */
static int cursor_snapshot(WmwlHost *h, int kind, uint8_t *out, size_t capacity,
                           int32_t *width, int32_t *height, int32_t *hot_x, int32_t *hot_y) {
    double scale = output_scale_of(h);
    if (kind != CAP_SRC_OUTPUT || scale == 1.0)
        return host_cursor_rgba(h, out, capacity, width, height, hot_x, hot_y);
    int32_t w, ht, hx, hy;
    if (!host_cursor_rgba(h, NULL, 0, &w, &ht, &hx, &hy)) return 0;
    ImageCaptureCursorPlan plan;
    memset(&plan, 0, sizeof plan);
    if (!wmwl_image_capture_cursor_scale_plan(scale, w, ht, hx, hy, &plan) || plan.valid == 0u)
        return 0;
    *width = plan.width;
    *height = plan.height;
    if (hot_x) *hot_x = plan.hot_x;
    if (hot_y) *hot_y = plan.hot_y;
    if (!out) return 1;
    if (capacity < (size_t)plan.width * (size_t)plan.height * 4u) return 0;
    size_t bytes = (size_t)w * (size_t)ht * 4u;
    uint8_t *pixels = malloc(bytes);
    if (!pixels) return 0;
    if (!host_cursor_rgba(h, pixels, bytes, &w, &ht, NULL, NULL)) {
        free(pixels);
        return 0;
    }
    for (int row = 0; row < plan.height; ++row) {
        for (int col = 0; col < plan.width; ++col) {
            double x = col + 0.5, y = row + 0.5;
            size_t source = (size_t)(y * ht / plan.height) * w
                + (size_t)(x * w / plan.width);
            memcpy(out + ((size_t)row * (size_t)plan.width + (size_t)col) * 4u,
                   pixels + source * 4u, 4u);
        }
    }
    free(pixels);
    return 1;
}

// Fill the Blood target-policy observation record from the live host. The
// cursor snapshot query is only made for constraint target sizing.
static void capture_target_input(WmwlHost *h, const ImageCaptureState *state,
                                 int with_snapshot, ImageCaptureTargetInput *in,
                                 WmwlSurface **toplevel_out) {
    memset(in, 0, sizeof *in);
    if (toplevel_out != NULL) *toplevel_out = NULL;
    in->kind = state->kind;
    in->cursor_mode = state->cursor_mode;
    in->alive = state->alive;
    in->output_enabled = h->output_enabled ? 1u : 0u;
    in->output_w = capture_width(h);
    in->output_h = capture_height(h);
    WmwlSurface *surf = NULL;
    if (state->kind != CAP_SRC_OUTPUT) {
        surf = surface_by_id(h, state->surface_id);
        if (surf != NULL) {
            in->surface_found = 1u;
            in->surface_toplevel = surf->role == WM_ROLE_TOPLEVEL ? 1u : 0u;
            in->surface_mapped = surf->wm_mapped ? 1u : 0u;
            in->surface_sw = surf->sw;
            in->surface_sh = surf->sh;
            in->surface_has_buffer = surf->buffer != NULL ? 1u : 0u;
            if (surf->buffer != NULL) {
                in->surface_logical_w = surface_logical_w(surf);
                in->surface_logical_h = surface_logical_h(surf);
            }
            in->surface_x = surf->sx;
            in->surface_y = surf->sy;
        }
    }
    if (toplevel_out != NULL && surf != NULL && surf->role == WM_ROLE_TOPLEVEL
        && surf->wm_mapped) {
        *toplevel_out = surf;
    }
    if (with_snapshot && state->cursor_mode) {
        int32_t cw = 0, ch = 0, hx = 0, hy = 0;
        if (cursor_snapshot(h, state->kind, NULL, 0, &cw, &ch, &hx, &hy)) {
            in->snapshot_ok = 1u;
            in->snapshot_w = cw;
            in->snapshot_h = ch;
        }
    }
}

static int session_target_size(CaptureSession *s, WmwlHost *h,
                               int32_t *w, int32_t *ht, WmwlSurface **toplevel) {
    ImageCaptureTargetInput input;
    ImageCaptureTargetResult out;
    memset(&out, 0, sizeof out);
    capture_target_input(h, &s->state, 1, &input, toplevel);
    wmwl_image_capture_target_size(&input, &out);
    *w = out.w;
    *ht = out.h;
    if (out.available == 0u && toplevel != NULL) *toplevel = NULL;
    return out.available != 0u;
}

static void session_send_constraints_wire(CaptureSession *s) {
    if (s->resource == NULL) return;
    WmwlHost *h = s->host;
    uint32_t w = (uint32_t)(s->state.constraint_w > 0 ? s->state.constraint_w : 1);
    uint32_t ht = (uint32_t)(s->state.constraint_h > 0 ? s->state.constraint_h : 1);
    ext_image_copy_capture_session_v1_send_buffer_size(s->resource, w, ht);
    ext_image_copy_capture_session_v1_send_shm_format(
        s->resource, wmwl_image_capture_shm_format(s->state.cursor_mode));

    dmabuf_probe(h);
    int dmabuf_formats = 0;
    uint32_t format_count = h->dmabuf_format_count > 0
        ? (uint32_t)h->dmabuf_format_count : 0u;
    if (wmwl_image_capture_dmabuf_probe_ready(
            h->dmabuf_main_device != 0 ? 1u : 0u,
            h->dmabuf_import_ok ? 1u : 0u, format_count) != 0u) {
        for (int i = 0; i < h->dmabuf_format_count; i++) {
            uint32_t fmt = h->dmabuf_formats[i];
            int mc = h->dmabuf_mod_counts[i];
            if (!wmwl_image_capture_dmabuf_format_emit(
                    fmt, mc, s->state.cursor_mode != 0u ? 1u : 0u)) continue;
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
    if (dmabuf_formats > 0) {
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
}

static void session_send_constraints(CaptureSession *s) {
    if (s == NULL || s->resource == NULL) return;
    WmwlHost *h = s->host;
    int32_t w = 1, ht = 1;
    WmwlSurface *toplevel = NULL;
    int alive = session_target_size(s, h, &w, &ht, &toplevel);
    uint32_t actions = wmwl_image_capture_session_constraints(
        &s->state, alive ? 1u : 0u, w, ht);
    if ((actions & CAP_ACT_SEND_CONSTRAINTS) != 0u)
        session_send_constraints_wire(s);
    if (!s->state.alive) session_stop(s);
}

/* --- frame ----------------------------------------------------------------- */

static void frame_buffer_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    CaptureFrame *f = wl_container_of(listener, f, buffer_listener);
    f->buffer_res = NULL;
    f->listener_added = 0;
    if (f->session != NULL)
        (void)wmwl_image_capture_frame_buffer_destroyed(&f->session->state);
}

static void frame_resource_destroy(struct wl_resource *res) {
    CaptureFrame *f = wl_resource_get_user_data(res);
    if (f == NULL) return;
    if (f->listener_added && f->buffer_res != NULL)
        wl_list_remove(&f->buffer_listener.link);
    CaptureSession *s = f->session;
    if (s != NULL && s->frame == f) {
        s->frame = NULL;
        (void)wmwl_image_capture_frame_destroyed(&s->state);
    }
    free(f);
    if (s != NULL) session_unref(s);
}

static void frame_attach_buffer(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *buffer) {
    (void)client;
    CaptureFrame *f = wl_resource_get_user_data(res);
    if (f == NULL || f->session == NULL) return;
    uint32_t actions = wmwl_image_capture_frame_attach(
        &f->session->state, buffer != NULL ? 1u : 0u);
    if ((actions & CAP_ACT_ERROR_ALREADY_CAPTURED) != 0u) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
                               "frame already captured");
        return;
    }
    if ((actions & CAP_ACT_FRAME_ATTACHED) == 0u) return;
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
    if (f == NULL || f->session == NULL) return;
    uint32_t actions = wmwl_image_capture_frame_damage(
        &f->session->state, x, y, width, height);
    if ((actions & CAP_ACT_ERROR_ALREADY_CAPTURED) != 0u) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
                               "frame already captured");
        return;
    }
    if ((actions & CAP_ACT_ERROR_INVALID_DAMAGE) != 0u) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_INVALID_BUFFER_DAMAGE,
                               "invalid buffer damage");
    }
}

static void frame_fail(CaptureFrame *f, uint32_t reason) {
    if (f->resource != NULL)
        ext_image_copy_capture_frame_v1_send_failed(f->resource, reason);
}

static void capture_buffer_desc(WmwlHost *h, WmwlBuffer *b, ImageCaptureBuffer *out) {
    memset(out, 0, sizeof *out);
    if (b == NULL) return;
    out->present = 1u;
    out->kind = (uint32_t)b->kind;
    out->format = b->format;
    out->width = b->w;
    out->height = b->h;
    out->stride = b->stride;
    out->offset = b->offset;
    if (b->kind == WM_BUF_SHM && b->pool != NULL) {
        out->pool_ready = b->pool->data != NULL ? 1u : 0u;
        out->pool_size = (int64_t)b->pool->size;
    }
    out->nplanes = b->nplanes;
    out->plane_fd_ok = (b->nplanes > 0 && b->plane_fd[0] >= 0) ? 1u : 0u;
    out->plane_stride = b->nplanes > 0 ? b->plane_stride[0] : 0u;
    if (b->kind == WM_BUF_DMABUF) {
        dmabuf_probe(h);
        int ready = h->dmabuf_main_device && h->dmabuf_import_ok;
        out->dmabuf_ready = ready ? 1u : 0u;
        if (ready && dmabuf_supported(h, b->format, b->modifier))
            out->dmabuf_supported = 1u;
    }
}

static void capture_paint_cursor(WmwlHost *h, CaptureSession *s, WmwlSurface *toplevel,
                                 uint8_t *rgba, int32_t w, int32_t ht) {
    /* Output frames use the projected GL pass. Toplevel capture reads
     * only the surface tree, so composite its cursor in local coordinates. */
    if (s->state.kind != CAP_SRC_TOPLEVEL) return;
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
    if (s->state.kind == CAP_SRC_TOPLEVEL) {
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

static void frame_capture_failed_unknown(CaptureFrame *f) {
    CaptureSession *s = f->session;
    if (s == NULL) return;
    uint32_t complete = wmwl_image_capture_frame_capture_complete(&s->state, 0u);
    if ((complete & CAP_ACT_FAIL_UNKNOWN) != 0u)
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
}

static void frame_capture(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    CaptureFrame *f = wl_resource_get_user_data(res);
    if (f == NULL || f->session == NULL) return;
    CaptureSession *s = f->session;
    WmwlHost *h = s->host;
    int32_t w = 0, ht = 0;
    WmwlSurface *toplevel = NULL;
    int target_available = 0;
    if (s->state.alive != 0u)
        target_available = session_target_size(s, h, &w, &ht, &toplevel);
    WmwlBuffer *b = f->buffer_res != NULL
        ? wl_resource_get_user_data(f->buffer_res) : NULL;
    ImageCaptureBuffer buffer;
    capture_buffer_desc(h, b, &buffer);
    uint32_t actions = wmwl_image_capture_frame_capture(
        &s->state, target_available ? 1u : 0u, w, ht, &buffer);
    if ((actions & CAP_ACT_ERROR_ALREADY_CAPTURED) != 0u) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
                               "frame already captured");
        return;
    }
    if ((actions & CAP_ACT_ERROR_NO_BUFFER) != 0u) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_NO_BUFFER,
                               "capture without attach_buffer");
        return;
    }
    if ((actions & CAP_ACT_SEND_STOPPED) != 0u && s->resource != NULL)
        ext_image_copy_capture_session_v1_send_stopped(s->resource);
    if ((actions & CAP_ACT_FAIL_STOPPED) != 0u) {
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
        return;
    }
    if ((actions & CAP_ACT_FAIL_BUFFER_CONSTRAINTS) != 0u) {
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
        return;
    }
    int is_shm = (actions & CAP_ACT_COPY_SHM) != 0u;
    int is_dma = (actions & CAP_ACT_COPY_DMABUF) != 0u;
    if (!is_shm && !is_dma) return;
    int want_cursor = s->state.cursor_mode != 0u;
    size_t len = (size_t)w * (size_t)ht * 4u;
    uint8_t *rgba = malloc(len);
    if (rgba == NULL) {
        frame_capture_failed_unknown(f);
        return;
    }
    int ok;
    if (want_cursor) {
        int32_t cw = 0, ch = 0, hx = 0, hy = 0;
        ok = cursor_snapshot(h, s->state.kind, rgba, len, &cw, &ch, &hx, &hy)
            && cw == w && ch == ht;
    } else if (s->state.kind == CAP_SRC_OUTPUT) {
        ok = capture_scene_with_cursor(h, 0, 0, w, ht, rgba,
            s->state.options & EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS
                ? CURSOR_PASS_ALL : CURSOR_PASS_NONE);
    } else {
        ok = capture_surface_rgba(h, toplevel, w, ht, rgba);
    }
    if (!ok) {
        free(rgba);
        frame_capture_failed_unknown(f);
        return;
    }
    if (!want_cursor
        && (s->state.options & EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS) != 0u)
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
        frame_capture_failed_unknown(f);
        return;
    }
    free(rgba);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t complete = wmwl_image_capture_frame_capture_complete(&s->state, 1u);
    if ((complete & CAP_ACT_SEND_READY) != 0u && f->resource != NULL) {
        ext_image_copy_capture_frame_v1_send_transform(f->resource, WL_OUTPUT_TRANSFORM_NORMAL);
        ext_image_copy_capture_frame_v1_send_damage(f->resource, 0, 0, (uint32_t)w, (uint32_t)ht);
        ext_image_copy_capture_frame_v1_send_presentation_time(
            f->resource, (uint32_t)((uint64_t)ts.tv_sec >> 32),
            (uint32_t)((uint64_t)ts.tv_sec & 0xFFFFFFFFu), (uint32_t)ts.tv_nsec);
        ext_image_copy_capture_frame_v1_send_ready(f->resource);
    }
}

static const struct ext_image_copy_capture_frame_v1_interface frame_impl = {
    .destroy = wmwl_resource_release,
    .attach_buffer = frame_attach_buffer,
    .damage_buffer = frame_damage_buffer,
    .capture = frame_capture,
};

/* --- session --------------------------------------------------------------- */

static void session_resource_destroy(struct wl_resource *res) {
    CaptureSession *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    s->resource = NULL;
    (void)wmwl_image_capture_session_resource_destroyed(&s->state);
    wl_list_remove(&s->link);
    wl_list_init(&s->link);
    session_unref(s);
}

static void session_create_frame(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    CaptureSession *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    ImageCaptureState next = s->state;
    uint32_t actions = wmwl_image_capture_frame_create(&next);
    if ((actions & CAP_ACT_ERROR_DUPLICATE_FRAME) != 0u) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_SESSION_V1_ERROR_DUPLICATE_FRAME,
                               "a frame already exists for this session");
        return;
    }
    if ((actions & CAP_ACT_FRAME_CREATED) == 0u) return;
    struct wl_resource *r = wl_resource_create(client, &ext_image_copy_capture_frame_v1_interface,
                                               wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    CaptureFrame *f = calloc(1, sizeof *f);
    if (f == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    f->resource = r;
    f->session = s;
    s->state = next;
    s->refs++;
    s->frame = f;
    wl_resource_set_implementation(r, &frame_impl, f, frame_resource_destroy);
}

static const struct ext_image_copy_capture_session_v1_interface session_impl = {
    .create_frame = session_create_frame,
    .destroy = wmwl_resource_release,
};

static CaptureSession *session_create(WmwlHost *h, struct wl_client *client,
                                      struct wl_resource *mgr_res, uint32_t id,
                                      uint32_t kind, uint32_t surface_id,
                                      uint32_t options, uint32_t cursor_mode,
                                      int source_valid) {
    ImageCaptureState next;
    memset(&next, 0, sizeof next);
    uint32_t actions = wmwl_image_capture_session_create(
        &next, source_valid ? 1u : 0u, kind, surface_id, options, cursor_mode);
    if ((actions & CAP_ACT_ERROR_INVALID_OPTION) != 0u) {
        wl_resource_post_error(mgr_res, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_ERROR_INVALID_OPTION,
                               "invalid options bitfield");
        return NULL;
    }
    if ((actions & CAP_ACT_SESSION_CREATED) == 0u) return NULL;
    struct wl_resource *r = wl_resource_create(client, &ext_image_copy_capture_session_v1_interface,
                                               wl_resource_get_version(mgr_res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return NULL; }
    CaptureSession *s = calloc(1, sizeof *s);
    if (s == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return NULL; }
    s->refs = 1;
    s->host = h;
    s->resource = r;
    s->state = next;
    wl_list_insert(g_capture.sessions.prev, &s->link);
    wl_resource_set_implementation(r, &session_impl, s, session_resource_destroy);
    session_send_constraints(s);
    return s;
}

/* --- source objects -------------------------------------------------------- */

static void source_resource_destroy(struct wl_resource *res) {
    free(wl_resource_get_user_data(res));
}

static const struct ext_image_capture_source_v1_interface source_impl = {
    .destroy = wmwl_resource_release,
};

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
    .destroy = wmwl_resource_release,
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
    .destroy = wmwl_resource_release,
};

/* --- pointer cursor session ------------------------------------------------ */

static int cursor_session_target_rect(CaptureCursorSession *cs, int32_t *rx, int32_t *ry,
                                      int32_t *rw, int32_t *rh) {
    ImageCaptureTargetInput input;
    ImageCaptureTargetResult out;
    memset(&out, 0, sizeof out);
    capture_target_input(cs->host, &cs->state, 0, &input, NULL);
    wmwl_image_capture_cursor_rect(&input, &out);
    if (out.available == 0u) return 0;
    *rx = out.x;
    *ry = out.y;
    *rw = out.w;
    *rh = out.h;
    return 1;
}

static void cursor_session_sync(CaptureCursorSession *cs) {
    if (cs == NULL || cs->resource == NULL) return;
    int32_t tx = 0, ty = 0, tw = 0, th = 0;
    int32_t cw = 0, ch = 0, hx = 0, hy = 0;
    int have_area = cursor_session_target_rect(cs, &tx, &ty, &tw, &th);
    int have_snapshot = 0;
    if (have_area)
        have_snapshot = cursor_snapshot(cs->host, cs->state.kind, NULL, 0,
                                        &cw, &ch, &hx, &hy) != 0;
    int have_cursor = have_area && have_snapshot && cw > 0 && ch > 0;
    int32_t px = 0, py = 0;
    if (have_cursor) {
        ImageCapturePoint point;
        memset(&point, 0, sizeof point);
        double scale = output_scale_of(cs->host);
        wmwl_image_capture_cursor_position(
            cs->state.kind, cs->host->pointer_x, cs->host->pointer_y,
            (double)cs->host->output_x, (double)cs->host->output_y, scale, &point);
        px = point.x;
        py = point.y;
    }
    uint32_t actions = wmwl_image_capture_cursor_sync(
        &cs->state, have_area ? 1u : 0u, tx, ty, tw, th,
        have_snapshot ? 1u : 0u, cw, ch, hx, hy, px, py);
    if ((actions & CAP_ACT_CURSOR_LEAVE) != 0u)
        ext_image_copy_capture_cursor_session_v1_send_leave(cs->resource);
    if ((actions & CAP_ACT_CURSOR_ENTER) != 0u)
        ext_image_copy_capture_cursor_session_v1_send_enter(cs->resource);
    if ((actions & CAP_ACT_CURSOR_POSITION) != 0u)
        ext_image_copy_capture_cursor_session_v1_send_position(
            cs->resource, cs->state.cursor_last_x, cs->state.cursor_last_y);
    if ((actions & CAP_ACT_CURSOR_HOTSPOT) != 0u)
        ext_image_copy_capture_cursor_session_v1_send_hotspot(
            cs->resource, cs->state.cursor_last_hot_x, cs->state.cursor_last_hot_y);
}

static void cursor_session_sync_all(WmwlHost *h) {
    if (!g_capture.ready || g_capture.host != h) return;
    CaptureCursorSession *cs;
    wl_list_for_each(cs, &g_capture.cursor_sessions, link) cursor_session_sync(cs);
}

static void cursor_session_resource_destroy(struct wl_resource *res) {
    CaptureCursorSession *cs = wl_resource_get_user_data(res);
    if (cs == NULL) return;
    (void)wmwl_image_capture_cursor_resource_destroyed(&cs->state);
    wl_list_remove(&cs->link);
    free(cs);
}

static void cursor_session_get_capture_session(struct wl_client *client, struct wl_resource *res,
                                               uint32_t id) {
    CaptureCursorSession *cs = wl_resource_get_user_data(res);
    if (cs == NULL) return;
    uint32_t actions = wmwl_image_capture_cursor_get_session(&cs->state);
    if ((actions & CAP_ACT_ERROR_DUPLICATE_SESSION) != 0u) {
        wl_resource_post_error(res, EXT_IMAGE_COPY_CAPTURE_CURSOR_SESSION_V1_ERROR_DUPLICATE_SESSION,
                               "get_capture_session sent twice");
        return;
    }
    if ((actions & CAP_ACT_CURSOR_CREATE_SESSION) == 0u) return;
    session_create(cs->host, client, res, id, cs->state.kind, cs->state.surface_id,
                   0u, 1u, 1);
}

static const struct ext_image_copy_capture_cursor_session_v1_interface cursor_session_impl = {
    .destroy = wmwl_resource_release,
    .get_capture_session = cursor_session_get_capture_session,
};

/* --- manager --------------------------------------------------------------- */

static void manager_create_session(struct wl_client *client, struct wl_resource *res,
                                   uint32_t id, struct wl_resource *source_res, uint32_t options) {
    CaptureSource *src = source_res != NULL ? wl_resource_get_user_data(source_res) : NULL;
    WmwlHost *h = g_capture.host != NULL ? g_capture.host : &g_host;
    session_create(h, client, res, id,
                   src != NULL ? (uint32_t)src->kind : 0u,
                   src != NULL ? src->surface_id : 0u,
                   options, 0u, src != NULL);
}

static void manager_create_pointer_cursor_session(struct wl_client *client, struct wl_resource *res,
                                                  uint32_t id, struct wl_resource *source_res,
                                                  struct wl_resource *pointer) {
    (void)pointer;
    CaptureSource *src = source_res != NULL ? wl_resource_get_user_data(source_res) : NULL;
    WmwlHost *h = g_capture.host != NULL ? g_capture.host : &g_host;
    ImageCaptureState next;
    memset(&next, 0, sizeof next);
    uint32_t actions = wmwl_image_capture_cursor_create(
        &next, src != NULL ? 1u : 0u,
        src != NULL ? (uint32_t)src->kind : 0u,
        src != NULL ? src->surface_id : 0u);
    if ((actions & CAP_ACT_CURSOR_CREATED) == 0u) return;
    struct wl_resource *r = wl_resource_create(client, &ext_image_copy_capture_cursor_session_v1_interface,
                                               wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    CaptureCursorSession *cs = calloc(1, sizeof *cs);
    if (cs == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    cs->resource = r;
    cs->host = h;
    cs->state = next;
    wl_list_insert(g_capture.cursor_sessions.prev, &cs->link);
    wl_resource_set_implementation(r, &cursor_session_impl, cs, cursor_session_resource_destroy);
    cursor_session_sync(cs);
}

static const struct ext_image_copy_capture_manager_v1_interface manager_impl = {
    .create_session = manager_create_session,
    .create_pointer_cursor_session = manager_create_pointer_cursor_session,
    .destroy = wmwl_resource_release,
};

static void manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    uint32_t bind_version = wmwl_protocol_bind_version(CAP_PROTO_MANAGER, version);
    if (bind_version == 0u) return;
    struct wl_resource *res = wl_resource_create(client, &ext_image_copy_capture_manager_v1_interface,
                                                bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

static void output_source_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    uint32_t bind_version = wmwl_protocol_bind_version(CAP_PROTO_OUTPUT_SOURCE, version);
    if (bind_version == 0u) return;
    struct wl_resource *res = wl_resource_create(client,
        &ext_output_image_capture_source_manager_v1_interface, bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &output_source_manager_impl, NULL, NULL);
}

static void foreign_source_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    uint32_t bind_version = wmwl_protocol_bind_version(CAP_PROTO_FOREIGN_SOURCE, version);
    if (bind_version == 0u) return;
    struct wl_resource *res = wl_resource_create(client,
        &ext_foreign_toplevel_image_capture_source_manager_v1_interface, bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &foreign_source_manager_impl, NULL, NULL);
}

/* --- host integration ------------------------------------------------------ */

static uint32_t capture_protocol_version(uint32_t protocol) {
    uint32_t version = wmwl_protocol_supported_version(protocol);
    return version != 0u ? version : 1u;
}

void image_capture_register(WmwlHost *h) {
    memset(&g_capture, 0, sizeof g_capture);
    wl_list_init(&g_capture.sessions);
    wl_list_init(&g_capture.cursor_sessions);
    g_capture.host = h;
    g_capture.ready = 1;
    wl_global_create(h->display, &ext_image_copy_capture_manager_v1_interface,
                     (int)capture_protocol_version(CAP_PROTO_MANAGER), h, manager_bind);
    wl_global_create(h->display, &ext_output_image_capture_source_manager_v1_interface,
                     (int)capture_protocol_version(CAP_PROTO_OUTPUT_SOURCE), h,
                     output_source_manager_bind);
    wl_global_create(h->display, &ext_foreign_toplevel_image_capture_source_manager_v1_interface,
                     (int)capture_protocol_version(CAP_PROTO_FOREIGN_SOURCE), h,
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
        uint32_t actions = wmwl_image_capture_toplevel_gone(&s->state, surface_id);
        if ((actions & CAP_ACT_SEND_STOPPED) != 0u && s->resource != NULL)
            ext_image_copy_capture_session_v1_send_stopped(s->resource);
    }
    cursor_session_sync_all(h);
}

void image_capture_cursor_changed(WmwlHost *h) {
    if (h == NULL || !g_capture.ready || g_capture.host != h) return;
    CaptureSession *s;
    wl_list_for_each(s, &g_capture.sessions, link) {
        if (s->resource == NULL) continue;
        int32_t cw = 0, ch = 0;
        WmwlSurface *surface = NULL;
        int available = session_target_size(s, h, &cw, &ch, &surface);
        uint32_t actions = wmwl_image_capture_session_cursor_changed(
            &s->state, available ? 1u : 0u, cw, ch);
        if ((actions & CAP_ACT_SEND_CONSTRAINTS) != 0u)
            session_send_constraints_wire(s);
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
        if (s->resource == NULL) continue;
        uint32_t actions = wmwl_image_capture_session_output_changed(
            &s->state, h->output_enabled ? 1u : 0u,
            capture_width(h), capture_height(h));
        if ((actions & CAP_ACT_SEND_CONSTRAINTS) != 0u)
            session_send_constraints_wire(s);
    }
    image_capture_cursor_changed(h);
}
