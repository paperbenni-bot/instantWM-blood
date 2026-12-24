/*
 * wayland_image_capture.c - ext-image-copy-capture-v1 and
 * ext-image-capture-source-v1 (output + foreign-toplevel sources).
 *
 * Output captures copy the composited scene readback; foreign-toplevel
 * captures render just that surface tree. SHM frames are implemented for
 * real (XRGB8888 for scene/output/toplevel, ARGB8888 for pointer-cursor
 * sessions backed by the built-in fallback cursor bitmap); dmabuf frame
 * constraints are intentionally not advertised. The pointer-cursor session
 * tracks the protocol handshake and emits cursor enter/position/hotspot from
 * the compositor pointer position, but update events are not pushed on every
 * pointer move and the captured cursor image is the fallback bitmap (theme
 * pixels are not exported by libwayland-cursor).
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "ext-image-copy-capture-v1-server-protocol.h"
#include "ext-image-capture-source-v1-server-protocol.h"

enum {
    CAP_SRC_OUTPUT = 0,
    CAP_SRC_TOPLEVEL = 1,
    CAP_SRC_CURSOR = 2,
};

typedef struct CaptureSource {
    int kind;
    uint32_t surface_id;
} CaptureSource;

typedef struct CaptureSession CaptureSession;
typedef struct CaptureFrame CaptureFrame;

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
    CaptureFrame *frame;
};

typedef struct CaptureCursorSession {
    struct wl_resource *resource;
    WmwlHost *host;
    int kind;
    uint32_t surface_id;
    int session_created;
} CaptureCursorSession;

typedef struct CaptureState {
    WmwlHost *host;
    int ready;
    struct wl_list sessions;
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
    if (s == NULL || !s->alive) return;
    s->alive = 0;
    if (s->resource != NULL && !s->stopped_sent) {
        s->stopped_sent = 1;
        ext_image_copy_capture_session_v1_send_stopped(s->resource);
    }
}

static int session_target_size(CaptureSession *s, WmwlHost *h,
                               int32_t *w, int32_t *ht, WmwlSurface **toplevel) {
    *toplevel = NULL;
    if (s->cursor_mode) {
        *w = 16;
        *ht = 16;
        return s->alive;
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
    ext_image_copy_capture_session_v1_send_buffer_size(s->resource, (uint32_t)w, (uint32_t)ht);
    ext_image_copy_capture_session_v1_send_shm_format(
        s->resource, s->cursor_mode ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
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
    if (b == NULL || b->kind != WM_BUF_SHM || b->pool == NULL || b->pool->data == NULL
        || b->w != w || b->h != ht || b->format != want_format
        || b->stride < w * 4
        || !shm_buffer_fits(b->pool->size, b->offset, b->stride, b->h)) {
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
        ok = host_cursor_bitmap_rgba(h, rgba, len);
    } else if (s->kind == CAP_SRC_OUTPUT) {
        ok = capture_scene_rgba(h, 0, 0, w, ht, rgba);
    } else {
        ok = capture_surface_rgba(h, toplevel, w, ht, rgba);
    }
    if (!ok) {
        free(rgba);
        frame_fail(f, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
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
    s->kind = cursor_mode ? CAP_SRC_CURSOR : src->kind;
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

static void cursor_session_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void cursor_session_resource_destroy(struct wl_resource *res) {
    free(wl_resource_get_user_data(res));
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
    wl_resource_set_implementation(r, &cursor_session_impl, cs, cursor_session_resource_destroy);
    int32_t ox = 0, oy = 0;
    if (src->kind == CAP_SRC_TOPLEVEL) {
        WmwlSurface *s = surface_by_id(h, src->surface_id);
        if (s != NULL) { ox = s->sx; oy = s->sy; }
    }
    ext_image_copy_capture_cursor_session_v1_send_enter(r);
    ext_image_copy_capture_cursor_session_v1_send_position(r,
        (int32_t)h->pointer_x - ox, (int32_t)h->pointer_y - oy);
    ext_image_copy_capture_cursor_session_v1_send_hotspot(r, 0, 0);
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
}
